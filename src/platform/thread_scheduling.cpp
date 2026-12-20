#include "platform/thread_scheduling.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>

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
    int current = static_cast<int>(::syscall(SYS_gettid));
    if (!tid) tid = current;
    self = tid == current;
    if (self || live_thread(tid)) return 0;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d", tid);
    return ::access(path, F_OK) == 0 || errno == EACCES ? EPERM : ESRCH;
}
}  // namespace detail
#endif

namespace {
// Logical settings never pin a host worker or irreversibly lower its priority.
// This table lives in the shared platform library, not in each loader.
struct State {
    int nice = 0;
    CpuMask affinity;  // Empty means all online CPUs.
    std::optional<std::string> name;

    bool empty() const { return !nice && affinity.empty() && !name; }
};
std::mutex mutex;
std::unordered_map<int, State> states;
unsigned insertions = 0;

void track_thread(int tid) {
    struct Registration {
        int tid;
        ~Registration() {
            std::lock_guard lock(mutex);
            states.erase(tid);
        }
    };
    thread_local Registration registration{tid};
}

template<class F>
int with_thread(int tid, F operation) {
    bool self = false;
    int error = detail::resolve(tid, self);
    if (!error && self) track_thread(tid);
    std::lock_guard lock(mutex);
    if (error) {
        states.erase(tid);
        return error;
    }
    auto it = states.find(tid);
    if (it != states.end()) {
        operation(it->second, self);
        if (it->second.empty()) states.erase(it);
        return 0;
    }
    // Queries of a default thread don't need an entry or a liveness sweep.
    State state;
    operation(state, self);
    if (state.empty()) return 0;
    states.emplace(tid, std::move(state));
    if (++insertions == 64) {
        // Peers can exit without ever entering the native bridge themselves.
        std::erase_if(states, [tid](const auto& entry) {
            return entry.first != tid && !detail::live_thread(entry.first);
        });
        insertions = 0;
    }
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
    return with_thread(tid, [&](const State& state, bool) { nice = state.nice; });
}

int set_thread_name(int tid, const char* name) {
    if (!name) return EFAULT;
    return with_thread(tid, [&](State& state, bool) {
        state.name.emplace(name, strnlen(name, 15));
    });
}

int get_thread_name(int tid, std::string& name) {
    bool named = false;
    int error = with_thread(tid, [&](const State& state, bool) {
        named = state.name.has_value();
        if (named) name = *state.name;
    });
    if (!error && !named) name = vfs::process_name().substr(0, 15);
    return error;
}

int set_thread_nice(int tid, int nice) {
    if (nice < -20 || nice > 19) return EINVAL;
    // Match Android app scheduling policy (allows THREAD_PRIORITY_VIDEO=-10,
    // THREAD_PRIORITY_AUDIO=-16, THREAD_PRIORITY_URGENT_AUDIO=-19; rejects -20).
    if (nice < -19) return EACCES;
    return with_thread(tid, [&](State& state, bool self) {
        state.nice = nice;
#ifdef __APPLE__
        if (self) detail::update_self_qos(nice);
#else
        (void)self;
#endif
    });
}

int get_affinity(int tid, CpuMask& mask) {
    return with_thread(tid, [&](const State& state, bool) {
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
    return with_thread(tid, [&](State& state, bool) { state.affinity = std::move(mask); });
}

int current_cpu() {
    int cpu = 0;
    with_thread(0, [&](const State& state, bool) {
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
