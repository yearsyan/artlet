#include "platform/thread_scheduling.hpp"
#include "platform/resource_limits.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef __linux__
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace artlet::threads {
#ifdef __linux__
namespace detail {
bool live_thread(int tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d", tid);
    return ::access(path, F_OK) == 0;
}

int resolve(int& tid, bool& self) {
    if (tid < 0) return ESRCH;
    thread_local int cached_self_tid = -1;
    if (cached_self_tid < 0) {
        cached_self_tid = static_cast<int>(::syscall(SYS_gettid));
    }
    if (!tid) {
        tid = cached_self_tid;
        self = true;
        return 0;
    }
    if (tid == cached_self_tid) {
        self = true;
        return 0;
    }
    self = false;
    if (live_thread(tid)) return 0;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d", tid);
    return ::access(path, F_OK) == 0 || errno == EACCES ? EPERM : ESRCH;
}
}  // namespace detail
#endif

namespace {
// Logical settings never pin a host worker or irreversibly lower its priority.
// This table lives in the shared platform library, not in each loader.
struct ThreadState {
    std::atomic<int> nice{0};
    std::atomic<bool> has_affinity{false};
    std::atomic<bool> owner_registered{false};
    uint64_t generation = 0;
    // Protected by the owning shard mutex:
    uint64_t peer_revision = 0;
    CpuMask affinity;  // Empty means all online CPUs.
    std::optional<std::string> name;

    int set_nice(int value) {
        // A lowered RLIMIT_NICE only restricts subsequent priority increases.
        if (value >= resource_limits::minimum_nice()) {
            nice.store(value, std::memory_order_relaxed);
            return 0;
        }
        int current = nice.load(std::memory_order_relaxed);
        do {
            if (value < current) return EACCES;
        } while (!nice.compare_exchange_weak(current, value, std::memory_order_relaxed));
        return 0;
    }

    bool peer_empty() const {
        return nice.load(std::memory_order_relaxed) == 0 && affinity.empty() && !name;
    }
};

constexpr size_t kShardCount = 32;
struct alignas(64) Shard {
    std::mutex mutex;
    std::unordered_map<int, std::shared_ptr<ThreadState>> states;
    unsigned peer_insertions = 0;
};

std::array<Shard, kShardCount> shards;
std::atomic<uint64_t> next_generation{1};

Shard& shard_for(int tid) {
    uint32_t h = static_cast<uint32_t>(tid);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    return shards[h & (kShardCount - 1)];
}

struct SelfRegistration {
    int tid = 0;
    std::shared_ptr<ThreadState> state;

    explicit SelfRegistration(int id) : tid(id) {
        Shard& s = shard_for(id);
        std::lock_guard lock(s.mutex);
        auto it = s.states.find(id);
        if (it != s.states.end()) {
            // Adopt any peer-created state so priorities/names set before this thread
            // entered Artlet are preserved.
            state = it->second;
            state->owner_registered.store(true, std::memory_order_release);
        } else {
            state = std::make_shared<ThreadState>();
            state->generation = next_generation.fetch_add(1, std::memory_order_relaxed);
            state->owner_registered.store(true, std::memory_order_release);
            s.states.emplace(id, state);
        }
    }

    ~SelfRegistration() {
        Shard& s = shard_for(tid);
        std::lock_guard lock(s.mutex);
        auto it = s.states.find(tid);
        if (it != s.states.end() && it->second.get() == state.get() &&
            it->second->generation == state->generation) {
            s.states.erase(it);
        }
    }
};

// Trivially destructible TLS handle so late re-entry from pthread destructors
// after C++ thread_local teardown never touches a destroyed SelfRegistration.
thread_local SelfRegistration* tl_self_reg = nullptr;
thread_local bool tl_self_torn_down = false;

struct SelfRegistrationGuard {
    ~SelfRegistrationGuard() {
        tl_self_torn_down = true;
        delete tl_self_reg;
        tl_self_reg = nullptr;
    }
};

SelfRegistration* try_self_registration(int tid) {
    if (tl_self_torn_down) return nullptr;
    if (!tl_self_reg) {
        tl_self_reg = new SelfRegistration(tid);
        thread_local SelfRegistrationGuard guard;
        (void)guard;
    }
    return tl_self_reg;
}

void sweep_dead_peers(Shard& s, int skip_tid) {
    struct Candidate {
        int tid;
        const ThreadState* ptr;
        uint64_t generation;
        uint64_t peer_revision;
    };
    std::vector<Candidate> candidates;
    {
        std::lock_guard lock(s.mutex);
        for (const auto& [entry_tid, st] : s.states) {
            if (entry_tid == skip_tid) continue;
            if (st->owner_registered.load(std::memory_order_acquire)) continue;
            candidates.push_back({entry_tid, st.get(), st->generation, st->peer_revision});
        }
    }
    if (candidates.empty()) return;
    std::vector<Candidate> dead;
    for (const auto& c : candidates) {
        if (!detail::live_thread(c.tid)) dead.push_back(c);
    }
    if (dead.empty()) return;
    std::lock_guard lock(s.mutex);
    for (const auto& c : dead) {
        auto it = s.states.find(c.tid);
        if (it != s.states.end() && it->second.get() == c.ptr &&
            it->second->generation == c.generation &&
            it->second->peer_revision == c.peer_revision &&
            !it->second->owner_registered.load(std::memory_order_acquire)) {
            s.states.erase(it);
        }
    }
}

template<class F>
int with_thread_locked(int tid, bool create_if_missing, F operation) {
    bool self = false;
    int error = detail::resolve(tid, self);
    if (error) {
        Shard& s = shard_for(tid);
        std::lock_guard lock(s.mutex);
        auto it = s.states.find(tid);
        if (it != s.states.end() && !it->second->owner_registered.load(std::memory_order_acquire)) {
            s.states.erase(it);
        }
        return error;
    }
    if (self) {
        if (auto* reg = try_self_registration(tid)) {
            Shard& s = shard_for(tid);
            std::lock_guard lock(s.mutex);
            operation(*reg->state, true);
            return 0;
        }
    }
    bool should_sweep = false;
    Shard& s = shard_for(tid);
    {
        std::lock_guard lock(s.mutex);
        auto it = s.states.find(tid);
        if (it != s.states.end()) {
            operation(*it->second, self);
            ++it->second->peer_revision;
            if (!it->second->owner_registered.load(std::memory_order_acquire) &&
                it->second->peer_empty()) {
                s.states.erase(it);
            }
            return 0;
        }
        if (!create_if_missing) {
            ThreadState empty_state;
            operation(empty_state, self);
            return 0;
        }
        auto st = std::make_shared<ThreadState>();
        st->generation = next_generation.fetch_add(1, std::memory_order_relaxed);
        st->peer_revision = 1;
        operation(*st, self);
        if (st->peer_empty()) return 0;
        s.states.emplace(tid, std::move(st));
        if (++s.peer_insertions >= 32) {
            s.peer_insertions = 0;
            should_sweep = true;
        }
    }
    if (should_sweep) sweep_dead_peers(s, tid);
    return 0;
}

const CpuMask& online() {
    static const CpuMask mask = [] {
        CpuMask bits((cpu_count() + 63) / 64, UINT64_MAX);
        if (unsigned tail = cpu_count() % 64) bits.back() = (uint64_t{1} << tail) - 1;
        return bits;
    }();
    return mask;
}
}  // namespace

unsigned cpu_count() {
    static const unsigned count = std::max(1u, std::thread::hardware_concurrency());
    return count;
}

int get_thread_nice(int tid, int& nice) {
    bool self = false;
    int error = detail::resolve(tid, self);
    if (!error && self) {
        if (auto* reg = try_self_registration(tid)) {
            nice = reg->state->nice.load(std::memory_order_relaxed);
            return 0;
        }
    }
    return with_thread_locked(tid, false, [&](const ThreadState& state, bool) {
        nice = state.nice.load(std::memory_order_relaxed);
    });
}

int set_thread_name(int tid, const char* name) {
    if (!name) return EFAULT;
    return with_thread_locked(tid, true, [&](ThreadState& state, bool) {
        state.name.emplace(name, strnlen(name, 15));
    });
}

int get_thread_name(int tid, std::string& name) {
    bool named = false;
    int error = with_thread_locked(tid, false, [&](const ThreadState& state, bool) {
        named = state.name.has_value();
        if (named) name = *state.name;
    });
    if (!error && !named) name = vfs::process_name().substr(0, 15);
    return error;
}

int set_thread_nice(int tid, int nice) {
    if (nice < -20 || nice > 19) return EINVAL;
    bool self = false;
    int error = detail::resolve(tid, self);
    if (!error && self) {
        if (auto* reg = try_self_registration(tid)) {
            if (int err = reg->state->set_nice(nice)) return err;
#ifdef __APPLE__
            detail::update_self_qos(nice);
#endif
            return 0;
        }
    }
    int rc = with_thread_locked(tid, true, [&](ThreadState& state, bool) {
        error = state.set_nice(nice);
    });
    if (rc) return rc;
#ifdef __APPLE__
    if (!error && self) detail::update_self_qos(nice);
#endif
    return error;
}

int get_affinity(int tid, CpuMask& mask) {
    return with_thread_locked(tid, false, [&](const ThreadState& state, bool) {
        mask = state.affinity.empty() ? online() : state.affinity;
    });
}

int set_affinity(int tid, const void* bytes, size_t size) {
    if (!bytes) return EFAULT;
    CpuMask mask(online().size());
    std::memcpy(mask.data(), bytes, std::min(size, mask.size() * sizeof(uint64_t)));
    mask.back() &= online().back();
    if (std::none_of(mask.begin(), mask.end(), [](auto word) { return word != 0; })) return EINVAL;
    if (mask == online()) mask.clear();
    return with_thread_locked(tid, true, [&](ThreadState& state, bool) {
        state.has_affinity.store(!mask.empty(), std::memory_order_relaxed);
        state.affinity = std::move(mask);
    });
}

int current_cpu() {
    int tid = 0;
    bool self = false;
    if (detail::resolve(tid, self) == 0 && self) {
        if (auto* reg = try_self_registration(tid);
            reg && !reg->state->has_affinity.load(std::memory_order_relaxed)) {
#ifdef __linux__
            int host = ::sched_getcpu();
            if (host >= 0 && static_cast<unsigned>(host) < cpu_count()) return host;
#endif
            return 0;
        }
    }
    int cpu = 0;
    with_thread_locked(0, false, [&](const ThreadState& state, bool) {
        const auto& mask = state.affinity.empty() ? online() : state.affinity;
#ifdef __linux__
        int host = ::sched_getcpu();
        if (host >= 0 && static_cast<unsigned>(host) < cpu_count() &&
            (mask[host / 64] & (uint64_t{1} << (host % 64)))) {
            cpu = host;
            return;
        }
#endif
        for (size_t i = 0; i < mask.size(); ++i) {
            if (mask[i]) {
                cpu = static_cast<int>(i * 64) + std::countr_zero(mask[i]);
                break;
            }
        }
    });
    return cpu;
}

int scheduler(int tid, int& policy) {
    bool self;
    if (int error = detail::resolve(tid, self)) return error;
    policy = 0;  // Linux SCHED_OTHER
    return 0;
}

int priority_limit(int policy, bool maximum) {
    switch (policy) {
        case 0: case 3: case 5: case 6: return 0;  // OTHER, BATCH, IDLE, DEADLINE
        case 1: case 2: return maximum ? 99 : 1;  // FIFO, RR
        default: return -EINVAL;
    }
}

int set_scheduler(int tid, int policy, int priority) {
    int current = 0;
    if (int error = scheduler(tid, current)) return error;
    int min = priority_limit(policy, false);
    if (min < 0 || priority < min || priority > priority_limit(policy, true)) return EINVAL;
    return policy == current ? 0 : EPERM;
}

}  // namespace artlet::threads
