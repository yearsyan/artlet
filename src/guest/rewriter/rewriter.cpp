#include "guest/compatibility.hpp"
#include "guest/libdl.hpp"
#include "guest/rewriter/rewriter.hpp"
#include "guest/rewriter/code.hpp"
#include "guest/rewriter/platform.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/guest_process.hpp"
#include "platform/startup_trace.hpp"
#include "guest/abi/bionic_system.hpp"

#include <libkern/OSCacheControl.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace artlet::guest::a64 {
namespace {

constexpr size_t kCapacity = 120u << 20; // within a single B immediate range

extern "C" Result artlet_a64_enter(const Arguments*, void*, uintptr_t*);
static_assert(sizeof(Arguments) == 144 && offsetof(Arguments, stack) == 128 &&
              offsetof(Arguments, slots) == 136);
static_assert(offsetof(Registers, resume_sp) == 248 &&
              offsetof(Registers, nzcv) == 256 && offsetof(Registers, host_sp) == 280 &&
              offsetof(Registers, q) == 288 && sizeof(Registers) == 800);

struct Invocation {
    Rewriter::Impl& engine;
    std::string& error;
    uintptr_t host_sp = 0;
    uint64_t x18 = 0;
    uint64_t saved = 0;
};
thread_local Invocation* current;
// A distinct per-thread Android thread pointer for initial-exec loads. This
// does not implement the dynamic ELF TLS module table.
alignas(16) thread_local uintptr_t slots[32]{};
thread_local bool slots_initialized = false;

// Android's process-private WAIT / WAKE and their bitset variants. Test and enqueue under
// the same address-sharded lock. A timeout slice is also a safe point for guest signals.
int64_t futex(const uint64_t* args) {
    struct Waiter {
        uint32_t mask;
        std::condition_variable cv;
        bool ready = false;
    };
    constexpr size_t kFutexShards = 128;
    struct alignas(64) FutexShard {
        std::mutex mu;
        std::unordered_map<uint64_t, std::list<Waiter>> queues;
    };
    static std::array<FutexShard, kFutexShards> shards;

    const auto addr = args[0];
    if (!addr || (addr & 3)) return -EINVAL;
    const unsigned op = unsigned(args[1]) & ~(128u | 256u);
    const bool realtime = args[1] & 256u;
    if (realtime && op != 9) return -38;
    const uint32_t mask = op == 9 || op == 10 ? uint32_t(args[5]) : UINT32_MAX;
    if (!mask) return -EINVAL;

    uint64_t h = addr >> 2;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    FutexShard& shard = shards[h & (kFutexShards - 1)];

    std::unique_lock lock(shard.mu);
    switch (op) {
        case 0: case 9: {
            if (__atomic_load_n(reinterpret_cast<uint32_t*>(addr), __ATOMIC_SEQ_CST) != uint32_t(args[2]))
                return -11;
            using namespace std::chrono;
            auto deadline = steady_clock::time_point::max();
            if (args[3]) {
                auto ts = *reinterpret_cast<const timespec*>(args[3]);
                if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return -EINVAL;
                // WAIT_BITSET takes an absolute Linux clock time. Darwin's
                // steady_clock epoch need not equal CLOCK_MONOTONIC.
                auto now = steady_clock::now();
                timespec base{};
                if (op == 9) clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &base);
                __int128 delta = (__int128(ts.tv_sec) - base.tv_sec) * 1000000000 +
                                 ts.tv_nsec - base.tv_nsec;
                if (delta <= 0) return -110;
                if (delta < duration_cast<nanoseconds>(deadline - now).count())
                    deadline = now + nanoseconds(int64_t(delta));
            }
            auto& queue = shard.queues[addr];
            auto it = queue.emplace(queue.end());
            it->mask = mask;
            int status = 0;
            while (!it->ready) {
                auto now = steady_clock::now();
                if (now >= deadline) { status = -110; break; }
                it->cv.wait_until(lock, std::min(deadline, now + milliseconds(20)));
                if (it->ready) break;
                lock.unlock();
                bool interrupted = Arm64Signals::current().poll();
                lock.lock();
                if (interrupted && !it->ready) { status = -EINTR; break; }
            }
            // Re-lookup map entry after unlock/relock in case rehashing occurred.
            auto qit = shard.queues.find(addr);
            if (qit != shard.queues.end()) {
                qit->second.erase(it);
                if (qit->second.empty()) shard.queues.erase(qit);
            }
            return status;
        }
        case 1: case 10: {
            auto qit = shard.queues.find(addr);
            if (qit == shard.queues.end()) return 0;
            int count = 0;
            for (auto& waiter : qit->second) {
                if (count >= int(args[2])) break;
                if (waiter.ready || !(waiter.mask & mask)) continue;
                ++count;
                waiter.ready = true;
                waiter.cv.notify_one();
            }
            return count;
        }
        default: return -38;
    }
}

class Arena {
public:
    ~Arena() { if (base_) munmap(base_, kCapacity); }

    uint32_t* publish(const Code& words, std::string& error) {
        if (!base_) {
            // Virtualized macOS ARM64 guests (e.g. Apple Virtualization.framework VMs)
            // may omit APRR hardware support and report pthread_jit_write_protect_supported_np() == 0;
            // on those systems MAP_JIT mappings remain simultaneously writable and executable.
            write_protect_ = pthread_jit_write_protect_supported_np() != 0;
            void* p = mmap(nullptr, kCapacity, PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
            if (p == MAP_FAILED) {
                error = std::string("cannot create rewriter MAP_JIT arena: ") + std::strerror(errno);
                return nullptr;
            }
            base_ = static_cast<uint8_t*>(p);
        }
        const size_t bytes = words.size() * sizeof(uint32_t);
        const size_t size = (bytes + 15) & ~size_t(15);
        uint8_t* addr;
        if (auto slot = free_.find(size); slot != free_.end()) {
            addr = slot->second;
            free_.erase(slot);
        } else {
            if (size > kCapacity - used) {
                error = "AArch64 code cache full";
                return nullptr;
            }
            addr = base_ + used;
            used += size;
        }
        if (write_protect_) pthread_jit_write_protect_np(0);
        std::memcpy(addr, words.data(), bytes);
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(addr, bytes);
        return reinterpret_cast<uint32_t*>(addr);
    }

    // One aligned B -> B transition. Other threads can safely finish the old exit.
    bool link(const Edge* edge, uint32_t* body) {
        auto* slot = reinterpret_cast<uint32_t*>(const_cast<Edge*>(edge)) - 5;
        std::atomic_ref<uint32_t> word(*slot);
        if (word.load(std::memory_order_relaxed) != 0x14000001) return false;
        const auto displacement = (reinterpret_cast<intptr_t>(body) - reinterpret_cast<intptr_t>(slot)) / 4;
        if (displacement < -(1LL << 25) || displacement >= (1LL << 25)) return false;
        const auto branch = 0x14000000u | (uint32_t(displacement) & 0x03ffffffu);
        if (write_protect_) pthread_jit_write_protect_np(0);
        word.store(branch, std::memory_order_release);
        if (write_protect_) pthread_jit_write_protect_np(1);
        sys_icache_invalidate(slot, 4);
        links_.push_back(slot);
        return true;
    }

    // Direct B instructions bypass lookup, including cross-image branches.
    // Return them to their original dispatcher exits before recycling code.
    void unlink() {
        if (links_.empty()) return;
        if (write_protect_) pthread_jit_write_protect_np(0);
        for (auto* slot : links_)
            std::atomic_ref<uint32_t>(*slot).store(0x14000001u, std::memory_order_release);
        if (write_protect_) pthread_jit_write_protect_np(1);
        for (auto* slot : links_) sys_icache_invalidate(slot, 4);
        links_.clear();
    }

    void recycle(uint32_t* entry, size_t bytes) {
        free_.emplace((bytes + 15) & ~size_t(15), reinterpret_cast<uint8_t*>(entry));
    }

    size_t used = 0;
private:
    std::vector<uint32_t*> links_;
    std::multimap<size_t, uint8_t*> free_;
    uint8_t* base_ = nullptr;
    bool write_protect_ = false;
};

// Append-only segmented table of immutable import callables.
// Fast-path tokens occupy [kReturn - 4 * kMaxFastImports, kReturn - 4]; any
// overflow beyond kMaxFastImports falls back to a synchronized stable map.
struct ImportTable {
    static constexpr size_t kPageSize = 256;
    static constexpr size_t kMaxPages = 1024;
    static constexpr size_t kMaxFastImports = kPageSize * kMaxPages;
    struct Page {
        std::array<Import, kPageSize> slots;
    };

    mutable std::mutex write_mu;
    std::array<std::atomic<Page*>, kMaxPages> pages{};
    std::atomic<size_t> count{0};
    std::atomic<bool> has_overflow{false};
    std::unordered_map<uintptr_t, std::unique_ptr<Import>> overflow;

    ~ImportTable() {
        for (auto& p : pages) delete p.load(std::memory_order_relaxed);
    }

    uintptr_t add(Import fn) {
        std::lock_guard lock(write_mu);
        const size_t idx = count.load(std::memory_order_relaxed);
        const uintptr_t token = Rewriter::kReturn - 4 * (idx + 1);
        if (idx < kMaxFastImports) {
            const size_t page_idx = idx / kPageSize;
            const size_t slot_idx = idx % kPageSize;
            Page* page = pages[page_idx].load(std::memory_order_relaxed);
            if (!page) {
                page = new Page();
                pages[page_idx].store(page, std::memory_order_release);
            }
            page->slots[slot_idx] = std::move(fn);
        } else {
            overflow.emplace(token, std::make_unique<Import>(std::move(fn)));
            has_overflow.store(true, std::memory_order_release);
        }
        count.store(idx + 1, std::memory_order_release);
        return token;
    }

    const Import* find(uintptr_t token) const noexcept {
        if (token >= Rewriter::kReturn || (token & 3u) != 0) return nullptr;
        const uint64_t diff = static_cast<uint64_t>(Rewriter::kReturn - token);
        const uint64_t idx = (diff >> 2) - 1;
        const size_t n = count.load(std::memory_order_acquire);
        if (idx >= n) return nullptr;
        if (idx < kMaxFastImports) {
            const Page* page = pages[idx / kPageSize].load(std::memory_order_acquire);
            return &page->slots[idx % kPageSize];
        }
        if (!has_overflow.load(std::memory_order_acquire)) return nullptr;
        std::lock_guard lock(write_mu);
        auto it = overflow.find(token);
        return it != overflow.end() ? it->second.get() : nullptr;
    }
};

// Per-thread cache-line-isolated reader epoch and hot counters.
struct alignas(128) ReaderSlot {
    std::atomic<uint64_t> epoch{0};  // 0 = inactive, >0 = pinned epoch
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> syscalls{0};
    std::atomic<uint64_t> unsupported_syscalls{0};
    std::atomic<bool> alive{true};
    uint64_t seen_code_gen = 0;  // Owned exclusively by this thread
    uint32_t depth = 0;          // Owned exclusively by this thread
};

struct ThreadSlotCache {
    uint64_t last_id = 0;
    std::shared_ptr<ReaderSlot> last_slot;
    std::unordered_map<uint64_t, std::shared_ptr<ReaderSlot>> slots;
    ~ThreadSlotCache() {
        for (auto& [_, s] : slots) {
            s->epoch.store(0, std::memory_order_seq_cst);
            s->alive.store(false, std::memory_order_release);
        }
    }
};

// Trivially destructible TLS handle so late re-entry from guest pthread TLS
// destructors after C++ thread_local teardown never accesses a destroyed cache.
thread_local ThreadSlotCache* tl_slot_cache = nullptr;
thread_local bool tl_slot_torn_down = false;
thread_local ReaderSlot* tl_active_slot = nullptr;
thread_local uint64_t tl_active_engine_id = 0;

struct ThreadSlotCacheGuard {
    ~ThreadSlotCacheGuard() {
        tl_slot_torn_down = true;
        delete tl_slot_cache;
        tl_slot_cache = nullptr;
    }
};

std::atomic<uint64_t> g_next_engine_id{1};

} // namespace

struct Rewriter::Impl {
    Rewriter& owner;
    const uint64_t engine_id;
    mutable std::mutex mu;  // Code-cache writer mutex (compilation, arena, ranges, retirement)
    std::map<uintptr_t, uintptr_t> ranges;
    // Live host block intervals [start, end) inside arena, maintained under mu for stale-edge checks.
    std::map<uintptr_t, uintptr_t> live_host_blocks;
    explicit Impl(Rewriter& self) : owner(self), engine_id(g_next_engine_id.fetch_add(1, std::memory_order_relaxed)) {}
    // The return gateway reads this index without entering C++ and disturbing
    // a live LDXR reservation. Unlink nodes before retiring their storage.
    struct Block {
        uintptr_t pc;
        uint32_t* entry;
        std::atomic<Block*> next;
        size_t bytes;
        size_t guest_bytes;
    };
    static_assert(offsetof(Block, pc) == 0 && offsetof(Block, entry) == 8 && offsetof(Block, next) == 16);
    static_assert(std::atomic<Block*>::is_always_lock_free);
    std::atomic<Block*> returns[65536]{};
    std::unordered_map<uintptr_t, std::unique_ptr<Block>> blocks;
    struct RetiredBatch {
        uint64_t cutoff_epoch = 0;
        std::vector<std::unique_ptr<Block>> blocks;
    };
    std::list<RetiredBatch> retired_batches;
    alignas(128) std::atomic<uint64_t> global_epoch{1};
    alignas(128) std::atomic<uint64_t> code_gen{1};
    alignas(128) std::atomic<uint64_t> unlink_gen{0};
    std::atomic<bool> pending{false};

    mutable std::mutex slot_mu;
    mutable std::list<std::shared_ptr<ReaderSlot>> reader_slots;
    mutable uint64_t folded_hits = 0;
    mutable uint64_t folded_syscalls = 0;
    mutable uint64_t folded_unsupported_syscalls = 0;

    ImportTable imports;
    Arena arena;
    Decoder decoder;
    Code scratch;  // Scratch storage. Serialized by mu.
    Statistics counters{};
    struct Callback {
        Rewriter* engine;
        uintptr_t pc;
        void* entry;
    };
    std::mutex callback_mu;
    std::map<uintptr_t, Callback> callbacks;

    std::atomic<Block*>& bucket(uintptr_t pc) {
        return returns[((pc ^ (pc >> 16)) >> 2) & 0xffff];
    }

    const std::atomic<Block*>& bucket(uintptr_t pc) const {
        return returns[((pc ^ (pc >> 16)) >> 2) & 0xffff];
    }

    // Fold exited slots under slot_mu (strict lock order: always mu -> slot_mu).
    uint64_t reap_and_min_epoch_locked() const {
        uint64_t min_active = UINT64_MAX;
        for (auto it = reader_slots.begin(); it != reader_slots.end();) {
            auto& s = *it;
            const uint64_t ep = s->epoch.load(std::memory_order_seq_cst);
            if (ep != 0) {
                if (ep < min_active) min_active = ep;
                ++it;
            } else if (!s->alive.load(std::memory_order_acquire)) {
                folded_hits += s->hits.load(std::memory_order_relaxed);
                folded_syscalls += s->syscalls.load(std::memory_order_relaxed);
                folded_unsupported_syscalls += s->unsupported_syscalls.load(std::memory_order_relaxed);
                it = reader_slots.erase(it);
            } else {
                ++it;
            }
        }
        return min_active;
    }

    std::shared_ptr<ReaderSlot> register_slot() {
        auto slot = std::make_shared<ReaderSlot>();
        std::lock_guard lock(slot_mu);
        (void)reap_and_min_epoch_locked();
        reader_slots.push_back(slot);
        return slot;
    }

    ReaderSlot* try_cached_slot() {
        if (tl_slot_torn_down) return nullptr;
        if (!tl_slot_cache) {
            tl_slot_cache = new ThreadSlotCache();
            thread_local ThreadSlotCacheGuard guard;
            (void)guard;
        }
        if (tl_slot_cache->last_id == engine_id && tl_slot_cache->last_slot) {
            return tl_slot_cache->last_slot.get();
        }
        auto it = tl_slot_cache->slots.find(engine_id);
        if (it == tl_slot_cache->slots.end()) {
            it = tl_slot_cache->slots.emplace(engine_id, register_slot()).first;
        }
        tl_slot_cache->last_id = engine_id;
        tl_slot_cache->last_slot = it->second;
        return it->second.get();
    }

    void ensure_icache_sync(ReaderSlot& slot) const noexcept {
        const uint64_t cur = code_gen.load(std::memory_order_acquire);
        if (slot.seen_code_gen != cur) {
            asm volatile("isb" ::: "memory");
            slot.seen_code_gen = cur;
        }
    }

    // Reclaim any retired batches whose cutoff epoch is strictly older than every active reader.
    // Must be called with mu held.
    void collect_locked() {
        uint64_t min_active = UINT64_MAX;
        {
            std::lock_guard slock(slot_mu);
            min_active = reap_and_min_epoch_locked();
        }
        for (auto bit = retired_batches.begin(); bit != retired_batches.end();) {
            if (bit->cutoff_epoch < min_active) {
                for (auto& node : bit->blocks) arena.recycle(node->entry, node->bytes);
                bit = retired_batches.erase(bit);
            } else {
                ++bit;
            }
        }
        pending.store(!retired_batches.empty(), std::memory_order_release);
    }

    struct Running {
        Impl& impl;
        std::shared_ptr<ReaderSlot> temp_slot;
        ReaderSlot* slot = nullptr;
        ReaderSlot* prev_active = nullptr;
        uint64_t prev_engine_id = 0;
        explicit Running(Impl& owner)
            : impl(owner), prev_active(tl_active_slot), prev_engine_id(tl_active_engine_id) {
            slot = impl.try_cached_slot();
            if (!slot) {
                // Late re-entry during thread teardown (e.g. guest pthread TLS destructor):
                // allocate a temporary epoch-tracked slot that retires cleanly on exit.
                temp_slot = impl.register_slot();
                slot = temp_slot.get();
            }
            tl_active_slot = slot;
            tl_active_engine_id = impl.engine_id;
            if (slot->depth++ == 0) {
                uint64_t e = 0;
                do {
                    e = impl.global_epoch.load(std::memory_order_seq_cst);
                    slot->epoch.store(e, std::memory_order_seq_cst);
                } while (impl.global_epoch.load(std::memory_order_seq_cst) != e);
                impl.ensure_icache_sync(*slot);
            }
        }
        ~Running() {
            tl_active_slot = prev_active;
            tl_active_engine_id = prev_engine_id;
            if (--slot->depth == 0) {
                slot->epoch.store(0, std::memory_order_seq_cst);
                if (temp_slot) {
                    slot->alive.store(false, std::memory_order_release);
                }
                if (impl.pending.load(std::memory_order_acquire)) {
                    if (std::unique_lock lock(impl.mu, std::try_to_lock); lock.owns_lock()) {
                        impl.collect_locked();
                    }
                }
            }
        }
    };

    size_t available(uintptr_t pc) const {
        auto i = ranges.upper_bound(pc);
        if (i == ranges.begin()) return 0;
        const auto end = std::prev(i)->second;
        return end > pc ? end - pc : 0;
    }

    bool is_live_host_edge_locked(const Edge* edge) const {
        const auto addr = reinterpret_cast<uintptr_t>(edge);
        auto it = live_host_blocks.upper_bound(addr);
        if (it == live_host_blocks.begin()) return false;
        const auto prev = std::prev(it);
        return addr >= prev->first + 5 * sizeof(uint32_t) && addr + sizeof(Edge) <= prev->second;
    }

    // Lock-free probe of the atomic return index. Caller must hold a Running guard.
    Block* find_published(uintptr_t pc) const noexcept {
        for (Block* b = bucket(pc).load(std::memory_order_acquire);
             b;
             b = b->next.load(std::memory_order_acquire)) {
            if (b->pc == pc) return b;
        }
        return nullptr;
    }

    uint32_t* lookup(uintptr_t pc, ReaderSlot& slot, std::string& error) {
        if (Block* hit = find_published(pc)) {
            slot.hits.fetch_add(1, std::memory_order_relaxed);
            ensure_icache_sync(slot);
            return hit->entry;
        }
        uint32_t* entry = nullptr;
        {
            std::lock_guard lock(mu);
            if (pending.load(std::memory_order_relaxed)) collect_locked();
            auto it = blocks.find(pc);
            if (it != blocks.end()) {
                slot.hits.fetch_add(1, std::memory_order_relaxed);
                entry = it->second->entry;
            } else {
                const auto bytes = available(pc);
                if ((pc & 3) || bytes < 4) {
                    char addr[64];
                    std::snprintf(addr, sizeof(addr), "0x%llx", uint64_t(pc));
                    error = std::string("AArch64 branch target outside registered executable guest segments: ") + addr;
                    return nullptr;
                }
                scratch.clear();
                const bool trace_startup = startup::enabled();
                const auto begin = trace_startup ? clock_gettime_nsec_np(CLOCK_MONOTONIC) : 0;
                size_t guest_bytes = 0;
                if (!decoder.translate(pc, bytes, scratch, error, uintptr_t(returns), &guest_bytes)) return nullptr;
                const auto decoded = trace_startup ? clock_gettime_nsec_np(CLOCK_MONOTONIC) : 0;
                entry = arena.publish(scratch, error);
                if (entry) {
                    const size_t host_bytes = scratch.size() * sizeof(uint32_t);
                    auto& head = bucket(pc);
                    auto& node = blocks[pc];
                    node.reset(new Block{pc, entry, head.load(std::memory_order_relaxed),
                                         host_bytes, guest_bytes});
                    const auto host_start = reinterpret_cast<uintptr_t>(entry);
                    live_host_blocks[host_start] = host_start + host_bytes;
                    // Publish new instruction generation before exposing the block to readers.
                    code_gen.fetch_add(1, std::memory_order_release);
                    head.store(node.get(), std::memory_order_release);
                    if (trace_startup) {
                        startup::record_block(pc, decoded - begin, clock_gettime_nsec_np(CLOCK_MONOTONIC) - decoded);
                    }
                    static const bool trace = std::getenv("ARTLET_TRACE_BLOCKS") != nullptr;
                    if (trace) std::fprintf(stderr, "[block] %p %llx %zu\n", static_cast<void*>(entry), uint64_t(pc), scratch.size());
                }
            }
        }
        if (entry) ensure_icache_sync(slot);
        return entry;
    }

    uint64_t syscall(uint64_t nr, const uint64_t* args) {
        ReaderSlot* slot = (tl_active_slot && tl_active_engine_id == engine_id)
                               ? tl_active_slot
                               : try_cached_slot();
        if (slot) {
            slot->syscalls.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::lock_guard slock(slot_mu);
            ++folded_syscalls;
        }
        if (auto result = bionic_system::dispatch(nr, args, true)) return uint64_t(*result);
        if (args) {
            if (auto io_res = io_syscall(nr, args)) return static_cast<uint64_t>(*io_res);
            if (auto net_res = net_syscall(nr, args)) return static_cast<uint64_t>(*net_res);
        }
        switch (nr) {
            case 93: // __NR_exit
                pthread_exit(reinterpret_cast<void*>(static_cast<uintptr_t>(args ? args[0] : 0)));
            case 94: // __NR_exit_group
                _exit(args ? static_cast<int>(args[0]) : 0);
            case 96: { // __NR_set_tid_address
                uint64_t tid = 0;
                return pthread_threadid_np(nullptr, &tid) == 0 ? tid : uint64_t(-5);
            }
            case 98: // __NR_futex
                if (!args) return uint64_t(-EFAULT);
                return static_cast<uint64_t>(futex(args));
            case 99: // __NR_set_robust_list
                if (!args) return uint64_t(-EFAULT);
                return args[1] == 24 ? 0 : uint64_t(-EINVAL);
            case 101: { // __NR_nanosleep
                if (!args || !args[0]) return uint64_t(-EFAULT);
                const auto* req = reinterpret_cast<const timespec*>(args[0]);
                auto* rem = reinterpret_cast<timespec*>(args[1]);
                const int rc = nanosleep(req, rem);
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 113: case 114: { // __NR_clock_gettime / __NR_clock_getres
                if (!args) return uint64_t(-EFAULT);
                clockid_t id = CLOCK_REALTIME;
                switch (static_cast<int>(args[0])) {
                    case 0: case 5: break;
                    case 1: case 4: case 6: case 7: id = CLOCK_MONOTONIC; break;
                    case 2: id = CLOCK_PROCESS_CPUTIME_ID; break;
                    case 3: id = CLOCK_THREAD_CPUTIME_ID; break;
                    default: return uint64_t(-EINVAL);
                }
                auto* ts = reinterpret_cast<timespec*>(args[1]);
                const int rc = nr == 113 ? clock_gettime(id, ts) : clock_getres(id, ts);
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 115: { // __NR_clock_nanosleep
                if (!args || !args[2]) return uint64_t(-EFAULT);
                clockid_t id = CLOCK_REALTIME;
                switch (static_cast<int>(args[0])) {
                    case 0: break;
                    case 1: case 7: id = CLOCK_MONOTONIC; break;
                    default: return uint64_t(-EINVAL);
                }
                const int flags = static_cast<int>(args[1]);
                if (flags & ~1) return uint64_t(-EINVAL);
                const auto* req = reinterpret_cast<const timespec*>(args[2]);
                auto* rem = reinterpret_cast<timespec*>(args[3]);
                if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
                    return uint64_t(-EINVAL);
                }
                timespec rel = *req;
                if (flags & 1) {  // TIMER_ABSTIME
                    timespec now{};
                    clock_gettime(id, &now);
                    if (req->tv_sec < now.tv_sec ||
                        (req->tv_sec == now.tv_sec && req->tv_nsec <= now.tv_nsec)) {
                        return 0;
                    }
                    rel.tv_sec = req->tv_sec - now.tv_sec;
                    rel.tv_nsec = req->tv_nsec - now.tv_nsec;
                    if (rel.tv_nsec < 0) {
                        --rel.tv_sec;
                        rel.tv_nsec += 1000000000L;
                    }
                }
                const int rc = nanosleep(&rel, (flags & 1) ? nullptr : rem);
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 130: case 131: { // __NR_tkill / __NR_tgkill
                if (!args) return uint64_t(-EFAULT);
                const unsigned sig = static_cast<unsigned>(nr == 130 ? args[1] : args[2]);
                if (sig == 0) return 0;
                const uint64_t tid = nr == 130 ? args[0] : args[1];
                uint64_t self_tid = 0;
                pthread_threadid_np(nullptr, &self_tid);
                if (tid == self_tid) {
                    const int rc = Arm64Signals::send(reinterpret_cast<uintptr_t>(pthread_self()), sig);
                    return rc == 0 ? 0 : uint64_t(-darwin_to_linux_errno(rc));
                }
                return uint64_t(-ESRCH);
            }
            case 132: { // __NR_sigaltstack
                if (!args) return uint64_t(-EFAULT);
                const int rc = arm64_sigaltstack(
                    reinterpret_cast<const Arm64AltStack*>(args[0]),
                    reinterpret_cast<Arm64AltStack*>(args[1]));
                return rc == 0 ? 0 : uint64_t(-darwin_to_linux_errno(rc));
            }
            case 134: { // __NR_rt_sigaction (Linux kernel sigaction layout differs from Bionic sigaction64)
                if (!args || static_cast<size_t>(args[3]) != sizeof(uint64_t)) return uint64_t(-EINVAL);
                struct KernelSigaction {
                    uint64_t handler, flags, restorer, mask;
                };
                Arm64Action in{}, out{};
                const Arm64Action* in_ptr = nullptr;
                if (auto* k_in = reinterpret_cast<const KernelSigaction*>(args[1])) {
                    in = {k_in->flags, k_in->handler, k_in->mask, k_in->restorer};
                    in_ptr = &in;
                }
                auto* k_out = reinterpret_cast<KernelSigaction*>(args[2]);
                const int rc = arm64_sigaction(static_cast<unsigned>(args[0]), in_ptr, k_out ? &out : nullptr);
                if (rc != 0) return uint64_t(-darwin_to_linux_errno(rc));
                if (k_out) *k_out = {out.handler, out.flags, out.restorer, out.mask};
                return 0;
            }
            case 135: { // __NR_rt_sigprocmask
                if (!args || static_cast<size_t>(args[3]) != sizeof(uint64_t)) return uint64_t(-EINVAL);
                const int rc = Arm64Signals::current().change_mask(
                    static_cast<int>(args[0]),
                    reinterpret_cast<const uint64_t*>(args[1]),
                    reinterpret_cast<uint64_t*>(args[2]));
                return rc == 0 ? 0 : uint64_t(-darwin_to_linux_errno(rc));
            }
            case 136: { // __NR_rt_sigpending
                if (!args || static_cast<size_t>(args[1]) != sizeof(uint64_t)) return uint64_t(-EINVAL);
                if (!args[0]) return uint64_t(-EFAULT);
                *reinterpret_cast<uint64_t*>(args[0]) = Arm64Signals::current().pending_signals();
                return 0;
            }
            case 166: // __NR_umask
                if (!args) return uint64_t(-EFAULT);
                return static_cast<uint64_t>(::umask(static_cast<mode_t>(args[0])));
            case 169: { // __NR_gettimeofday (Linux AArch64 timeval uses 64-bit tv_usec)
                if (!args) return uint64_t(-EFAULT);
                timeval tv{};
                struct timezone tz{};
                const int rc = gettimeofday(args[0] ? &tv : nullptr, args[1] ? &tz : nullptr);
                if (rc < 0) return uint64_t(-darwin_to_linux_errno(errno));
                if (args[0]) {
                    auto* out = reinterpret_cast<int64_t*>(args[0]);
                    out[0] = static_cast<int64_t>(tv.tv_sec);
                    out[1] = static_cast<int64_t>(tv.tv_usec);
                }
                if (args[1]) {
                    std::memcpy(reinterpret_cast<void*>(args[1]), &tz, sizeof(tz));
                }
                return 0;
            }
            case 172: return getpid(); // __NR_getpid
            case 174: case 175: case 176: case 177: // __NR_getuid/geteuid/getgid/getegid
                return rewriter_logical_uid();
            case 178: {
                uint64_t tid = 0;
                return pthread_threadid_np(nullptr, &tid) == 0 ? tid : uint64_t(-5);
            }
            case 214: // __NR_brk (never disturb host allocator break)
                return uint64_t(-ENOMEM);
            case 220:  // __NR_clone
                return uint64_t(-process::clone_error(args ? args[0] : 0));
            case 221:  // __NR_execve
            case 281:  // __NR_execveat
                return uint64_t(-EPERM);
            case 435:  // __NR_clone3
                return uint64_t(-38);
            case 215: case 222: case 226: case 233: // munmap / mmap / mprotect / madvise
                if (!args) return uint64_t(-EFAULT);
                return static_cast<uint64_t>(vm_syscall(owner, nr, args));
            case 232: { // __NR_mincore
                if (!args) return uint64_t(-EFAULT);
                int rc = mincore(reinterpret_cast<const void*>(args[0]),
                                 static_cast<size_t>(args[1]),
                                 reinterpret_cast<char*>(args[2]));
                return rc < 0 ? uint64_t(-darwin_to_linux_errno(errno)) : 0;
            }
            case 278: { // __NR_getrandom
                if (!args || (args[2] & ~7ULL)) return uint64_t(-EINVAL);
                if (!args[0] && args[1]) return uint64_t(-EFAULT);
                size_t n = std::min<uint64_t>(args[1], 0x1ffffff);
                if (n) arc4random_buf(reinterpret_cast<void*>(args[0]), n);
                return n;
            }
            default:
                if (slot) {
                    slot->unsupported_syscalls.fetch_add(1, std::memory_order_relaxed);
                } else {
                    std::lock_guard slock(slot_mu);
                    ++folded_unsupported_syscalls;
                }
                artlet::guest::compat::missing_syscall(nr);
                return uint64_t(-38); // Linux -ENOSYS. Never issue a Darwin syscall by number.
        }
    }

    void* resolve(Registers& regs, const Edge* edge, std::string& error) {
        // Capture unlink generation before reading the edge so optional direct-branch
        // linking can reject stale edges after a concurrent remove_code().
        const uint64_t unlink_before = unlink_gen.load(std::memory_order_acquire);
        // Copy all metadata before any JIT write-protection toggle.
        Edge metadata;
        std::memcpy(&metadata, edge, sizeof(metadata));
        const auto [pc, kind, op] = metadata;
        uintptr_t target = pc + 4;
        auto& inv = *current;
        switch (kind) {
            case Exit::Borrow:
                inv.saved = regs.x[op];
                regs.x[op] = inv.x18;
                return reinterpret_cast<uint8_t*>(const_cast<Edge*>(edge) + 1) + sizeof(uintptr_t);
            case Exit::Release:
                inv.x18 = regs.x[op];
                regs.x[op] = inv.saved;
                break;
            case Exit::Address:
                std::memcpy(&inv.x18, reinterpret_cast<const uint8_t*>(edge + 1) + sizeof(uintptr_t), 8);
                break;
            case Exit::Test: {
                const bool bit = (op & 0x7e000000) == 0x36000000;
                const unsigned shift = ((op >> 26) & 32) | ((op >> 19) & 31);
                const auto value = bit ? ((inv.x18 >> shift) & 1) :
                                   (op >> 31 ? inv.x18 : uint32_t(inv.x18));
                const unsigned bits = bit ? 14 : 19;
                if ((value != 0) == bool(op & (1u << 24))) {
                    const auto delta = int32_t(op << (27 - bits)) >> (32 - bits);
                    target = pc + intptr_t(delta) * 4;
                }
                break;
            }
            case Exit::Direct:
                target = pc;
                break;
            case Exit::Branch:
            case Exit::Call:
                target = ((op >> 5) & 31) == 18 ? inv.x18 : regs.x[(op >> 5) & 31];
                if (kind == Exit::Call) regs.x[30] = pc + 4;
                break;
            case Exit::Syscall:
                regs.x[0] = syscall(regs.x[8], regs.x);
                break;
            case Exit::ThreadPointer:
                if ((op & 31) != 31) {
                    const uintptr_t tp = Rewriter::thread_pointer();
                    if ((op & 31) == 18) inv.x18 = tp;
                    else regs.x[op & 31] = tp;
                }
                break;
        }
        if (const Import* fn = imports.find(target)) {
            Arm64Signals::current().poll();
            if (!(*fn)(regs, error)) return nullptr;
            target = regs.x[30];
        }
        if (target == kReturn) return nullptr;
        ReaderSlot* slot = (tl_active_slot && tl_active_engine_id == engine_id)
                               ? tl_active_slot
                               : try_cached_slot();
        auto* entry = lookup(target, *slot, error);
        if (!entry && !error.empty()) {
            char context[96];
            std::snprintf(context, sizeof(context), " (from %#llx, lr=%#llx, op=%#x)",
                          static_cast<unsigned long long>(pc),
                          static_cast<unsigned long long>(regs.x[30]), op);
            error += context;
        }
        if (entry && kind == Exit::Direct && pc == target) {
            auto* patch_slot = reinterpret_cast<uint32_t*>(const_cast<Edge*>(edge)) - 5;
            if (std::atomic_ref<uint32_t>(*patch_slot).load(std::memory_order_relaxed) == 0x14000001u) {
                if (std::unique_lock link_lock(mu, std::try_to_lock); link_lock.owns_lock()) {
                    if (unlink_gen.load(std::memory_order_relaxed) == unlink_before &&
                        is_live_host_edge_locked(edge)) {
                        auto bit = blocks.find(target);
                        if (bit != blocks.end() && bit->second->entry == entry &&
                            arena.link(edge, entry + 1)) {
                            ++counters.linked;
                        }
                    }
                }
            }
        }
        return entry;
    }
};

extern "C" void* artlet_a64_resolve(Registers* regs, const Edge* edge) {
    auto& inv = *current;
    regs->host_sp = inv.host_sp;
    return inv.engine.resolve(*regs, edge, inv.error);
}

Rewriter::Rewriter() : impl_(std::make_unique<Impl>(*this)) {}
Rewriter::~Rewriter() = default;

uintptr_t Rewriter::thread_pointer() {
    if (!slots_initialized) {
        slots[8] = reinterpret_cast<uintptr_t>(&slots[8]);       // TLS_SLOT_SELF (TPIDR_EL0 + 0)
        slots[9] = reinterpret_cast<uintptr_t>(pthread_self());  // TLS_SLOT_THREAD_ID (TPIDR_EL0 + 8)
        arc4random_buf(&slots[13], sizeof(slots[13]));           // TLS_SLOT_STACK_GUARD (TPIDR_EL0 + 40)
        slots_initialized = true;
    }
    return reinterpret_cast<uintptr_t>(&slots[8]);
}

bool Rewriter::add_code(std::span<const std::byte> code, std::string& error) {
    return add_code_batch({&code, 1}, error);
}

bool Rewriter::add_code_batch(std::span<const std::span<const std::byte>> code, std::string& error) {
    std::lock_guard lock(impl_->mu);
    for (size_t i = 0; i < code.size(); ++i) {
        const auto start = reinterpret_cast<uintptr_t>(code[i].data());
        const auto end = start + code[i].size();
        auto next = impl_->ranges.lower_bound(start);
        if (!start || start >= end || (start & 3) || code[i].size() < 4 ||
            (next != impl_->ranges.end() && end > next->first) ||
            (next != impl_->ranges.begin() && std::prev(next)->second > start)) {
            // No other thread can observe or translate these unpublished ranges.
            for (const auto& previous : code.first(i))
                impl_->ranges.erase(reinterpret_cast<uintptr_t>(previous.data()));
            error = "invalid or overlapping AArch64 code range";
            return false;
        }
        impl_->ranges.emplace_hint(next, start, end);
    }
    return true;
}

void Rewriter::remove_code(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    std::lock_guard lock(impl_->mu);
    auto& ranges = impl_->ranges;
    auto it = ranges.lower_bound(start);
    if (it != ranges.begin() && std::prev(it)->second > start) {
        --it;
    }
    while (it != ranges.end() && it->first < end) {
        const uintptr_t r_start = it->first;
        const uintptr_t r_end = it->second;
        it = ranges.erase(it);
        if (r_start < start) {
            ranges.emplace_hint(it, r_start, start);
        }
        if (r_end > end) {
            it = ranges.emplace_hint(it, end, r_end);
            break;
        }
    }
    std::vector<std::unique_ptr<Impl::Block>> removed;
    removed.reserve(impl_->blocks.size());
    for (auto bit = impl_->blocks.begin(); bit != impl_->blocks.end();) {
        const uintptr_t pc = bit->first;
        const size_t len = bit->second->guest_bytes;
        if (pc >= end || (pc < start && start - pc >= len)) {
            ++bit;
            continue;
        }
        auto* link = &impl_->bucket(pc);
        auto& node = bit->second;
        while (link->load(std::memory_order_relaxed) != node.get()) {
            link = &link->load(std::memory_order_relaxed)->next;
        }
        link->store(node->next.load(std::memory_order_relaxed), std::memory_order_release);
        impl_->live_host_blocks.erase(reinterpret_cast<uintptr_t>(node->entry));
        removed.push_back(std::move(node));
        bit = impl_->blocks.erase(bit);
    }
    if (!removed.empty()) {
        impl_->arena.unlink();
        impl_->unlink_gen.fetch_add(1, std::memory_order_release);
        impl_->code_gen.fetch_add(1, std::memory_order_release);
        const uint64_t cutoff = impl_->global_epoch.fetch_add(1, std::memory_order_seq_cst);
        impl_->retired_batches.push_back(Impl::RetiredBatch{cutoff, std::move(removed)});
        impl_->pending.store(true, std::memory_order_release);
    }
    impl_->collect_locked();
}

bool Rewriter::contains(uintptr_t pc) const {
    std::lock_guard lock(impl_->mu);
    return impl_->available(pc) >= 4;
}

bool Rewriter::is_import(uintptr_t pc) const {
    return impl_->imports.find(pc) != nullptr;
}

uintptr_t Rewriter::add_import(Import fn) {
    return impl_->imports.add(std::move(fn));
}

bool Rewriter::invoke(uintptr_t pc, const Arguments& args, Result* result, std::string& error) {
    error.clear();
    // DEX method parameters occupy at most 255 words. Bound the dynamic
    // allocation in the entry gateway, including for non-JNI callers.
    if (args.slots > 255 || (args.slots && !args.stack)) {
        error = "invalid AArch64 argument frame";
        return false;
    }
    // A TLS destructor or other callback can itself be an imported
    // function pointer. Import tokens have no corresponding ELF code.
    if (const Import* fn = impl_->imports.find(pc)) {
        struct DirectFrame {
            Registers regs{};
            uint64_t spill[Registers::kExitFrameBytes / sizeof(uint64_t)]{};
            uint64_t stack[255]{};
        };
        static_assert(offsetof(DirectFrame, stack) ==
                      sizeof(Registers) + Registers::kExitFrameBytes);
        DirectFrame frame;
        std::memcpy(frame.regs.x, args.x, sizeof(args.x));
        if (args.slots) std::memcpy(frame.stack, args.stack, args.slots * sizeof(uint64_t));
        for (unsigned i = 0; i < 8; ++i)
            std::memcpy(frame.regs.q[i], &args.d[i], sizeof(uint64_t));
        if (!(*fn)(frame.regs, error)) return false;
        if (result) {
            result->x0 = frame.regs.x[0];
            std::memcpy(&result->d0, frame.regs.q[0], sizeof(uint64_t));
        }
        return true;
    }
    Impl::Running running(*impl_);
    uint32_t* entry = impl_->lookup(pc, *running.slot, error);
    if (!entry) return false;
    Arm64Signals::current().attach(this, [](void* ctx, uintptr_t handler, unsigned sig, const void* info) {
        Arguments a;
        a.x[0] = sig;
        a.x[1] = uintptr_t(info);
        a.x[2] = 0;
        std::string why;
        if (!static_cast<Rewriter*>(ctx)->invoke(handler,a,nullptr,why))
            std::fprintf(stderr, "[signal] %s\n",why.c_str());
    });
    Invocation inv{*impl_, error};
    auto* previous = current;
    current = &inv;
    Result value = artlet_a64_enter(&args, entry + 1, &inv.host_sp);
    current = previous;
    if (result) *result = value;
    return error.empty();
}

void* Rewriter::make_entry(void* binding, NativeCall call, std::string& error) {
    std::lock_guard lock(impl_->mu);
    if (impl_->pending.load(std::memory_order_relaxed)) impl_->collect_locked();
    Code code;
    constant(code, 16, reinterpret_cast<uintptr_t>(binding));
    constant(code, 15, reinterpret_cast<uintptr_t>(call));
    constant(code, 17, reinterpret_cast<uintptr_t>(&artlet_a64_native));
    code.push_back(0xd61f0220); // br x17
    void* entry = impl_->arena.publish(code, error);
    if (entry) impl_->code_gen.fetch_add(1, std::memory_order_release);
    return entry;
}

int64_t Rewriter::linux_syscall(uint64_t nr, const uint64_t* args) {
    return int64_t(impl_->syscall(nr, args));
}

void* Rewriter::callback(uintptr_t pc, std::string& error, bool persistent) {
    if (!pc) return nullptr;
    if (!contains(pc)) {
        error = "callback outside guest code";
        return nullptr;
    }
    if (persistent) dl::pin_address(pc);
    std::lock_guard lock(impl_->callback_mu);
    auto& cb = impl_->callbacks[pc];
    if (!cb.entry) {
        cb = {this, pc, nullptr};
        cb.entry = make_entry(&cb, [](void* ctx, const Arguments& in, const uint8_t*) {
            auto& callback = *static_cast<Impl::Callback*>(ctx);
            Arguments args;
            std::memcpy(args.x, in.x, sizeof(in.x));
            std::memcpy(args.d, in.d, sizeof(in.d));
            std::string why;
            Result value{};
            if (!callback.engine->invoke(callback.pc, args, &value, why)) {
                std::fprintf(stderr, "[Rewriter] callback %llx: %s\n", uint64_t(callback.pc), why.c_str());
                return Result{};
            }
            return value;
        }, error);
    }
    return cb.entry;
}

Statistics Rewriter::stats() const {
    std::lock_guard lock(impl_->mu);
    auto ret = impl_->counters;
    ret.blocks = impl_->blocks.size();
    ret.used_bytes = impl_->arena.used;
    std::lock_guard slock(impl_->slot_mu);
    (void)impl_->reap_and_min_epoch_locked();
    ret.hits = impl_->folded_hits;
    ret.syscalls = impl_->folded_syscalls;
    ret.unsupported_syscalls = impl_->folded_unsupported_syscalls;
    for (const auto& s : impl_->reader_slots) {
        ret.hits += s->hits.load(std::memory_order_relaxed);
        ret.syscalls += s->syscalls.load(std::memory_order_relaxed);
        ret.unsupported_syscalls += s->unsupported_syscalls.load(std::memory_order_relaxed);
    }
    return ret;
}
} // namespace artlet::guest::a64
