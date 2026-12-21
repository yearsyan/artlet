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
#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <list>
#include <chrono>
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
// the same lock. A timeout slice is also a safe point for guest signals.
int64_t futex(const uint64_t* args) {
    struct Waiter {
        uint64_t address;
        uint32_t mask;
        std::condition_variable cv;
        bool ready = false;
    };
    static std::mutex mu;
    static std::list<Waiter> waiters;
    const auto addr = args[0];
    if (!addr || (addr & 3)) return -EINVAL;
    std::unique_lock lock(mu);
    const unsigned op = unsigned(args[1]) & ~(128u | 256u);
    const bool realtime = args[1] & 256u;
    if (realtime && op != 9) return -38;
    const uint32_t mask = op == 9 || op == 10 ? uint32_t(args[5]) : UINT32_MAX;
    if (!mask) return -EINVAL;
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
            auto it = waiters.emplace(waiters.end());
            it->address = addr;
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
            waiters.erase(it);
            return status;
        }
        case 1: case 10: {
            int count = 0;
            for (auto& waiter : waiters) {
                if (count >= int(args[2])) break;
                if (waiter.address != addr || waiter.ready || !(waiter.mask & mask)) continue;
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

} // namespace

struct Rewriter::Impl {
    Rewriter& owner;
    mutable std::mutex mu;
    std::map<uintptr_t, uintptr_t> ranges;
    explicit Impl(Rewriter& self) : owner(self) {}
    // The return gateway reads this index without entering C++ and disturbing
    // a live LDXR reservation. Unlink nodes before retiring their storage.
    struct Block {
        uintptr_t pc;
        uint32_t* entry;
        std::atomic<Block*> next;
        size_t bytes;
        size_t guest_bytes;
    };
    static_assert(offsetof(Block, entry) == 8 && offsetof(Block, next) == 16);
    std::atomic<Block*> returns[65536]{};
    std::unordered_map<uintptr_t, std::unique_ptr<Block>> blocks;
    std::vector<std::unique_ptr<Block>> retired;
    std::atomic<size_t> active{0};
    std::atomic<bool> pending{false};
    std::unordered_map<uintptr_t, Import> imports;
    Arena arena;
    Decoder decoder;
    Code scratch;  // Scratch storage. lookup() is serialized by mu.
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

    // A return may already have read a node, or a CPU may be finishing
    // a patched branch. Only reuse the arena slots after all callers leave.
    void collect() {
        if (active.load() != 0) return;
        for (auto& node : retired) arena.recycle(node->entry, node->bytes);
        retired.clear();
        pending.store(false);
    }

    struct Running {
        Impl& impl;
        explicit Running(Impl& owner) : impl(owner) { ++impl.active; }
        ~Running() {
            if (--impl.active == 0 && impl.pending.load()) {
                std::lock_guard lock(impl.mu);
                impl.collect();
            }
        }
    };

    size_t available(uintptr_t pc) const {
        auto i = ranges.upper_bound(pc);
        if (i == ranges.begin()) return 0;
        const auto end = std::prev(i)->second;
        return end > pc ? end - pc : 0;
    }

    uint32_t* lookup(uintptr_t pc, std::string& error) {
        auto it = blocks.find(pc);
        if (it != blocks.end()) {
            ++counters.hits;
            return it->second->entry;
        }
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
        uint32_t* entry = arena.publish(scratch, error);
        if (entry) {
            auto& head = bucket(pc);
            auto& node = blocks[pc];
            node.reset(new Block{pc, entry, head.load(std::memory_order_relaxed),
                                 scratch.size() * sizeof(uint32_t), guest_bytes});
            head.store(node.get(), std::memory_order_release);
            if (trace_startup) {
                startup::record_block(pc, decoded - begin, clock_gettime_nsec_np(CLOCK_MONOTONIC) - decoded);
            }
            static const bool trace = std::getenv("ARTLET_TRACE_BLOCKS") != nullptr;
            if (trace) std::fprintf(stderr, "[block] %p %llx %zu\n", static_cast<void*>(entry), uint64_t(pc), scratch.size());
        }
        return entry;
    }

    uint64_t syscall(uint64_t nr, const uint64_t* args, std::unique_lock<std::mutex>& lock) {
        ++counters.syscalls;
        if (auto result = bionic_system::dispatch(nr, args, true)) return uint64_t(*result);
        if (args) {
            // Unlock rewriter mu around I/O and network syscalls so blocking calls
            // never stall JIT compilation or other guest threads.
            lock.unlock();
            if (auto io_res = io_syscall(nr, args)) {
                lock.lock();
                return static_cast<uint64_t>(*io_res);
            }
            if (auto net_res = net_syscall(nr, args)) {
                lock.lock();
                return static_cast<uint64_t>(*net_res);
            }
            lock.lock();
        }
        switch (nr) {
            case 93: { // __NR_exit
                const uint64_t code = args ? args[0] : 0;
                lock.unlock();
                pthread_exit(reinterpret_cast<void*>(static_cast<uintptr_t>(code)));
            }
            case 94: // __NR_exit_group
                _exit(args ? static_cast<int>(args[0]) : 0);
            case 96: { // __NR_set_tid_address
                uint64_t tid = 0;
                return pthread_threadid_np(nullptr, &tid) == 0 ? tid : uint64_t(-5);
            }
            case 98: { // __NR_futex
                if (!args) return uint64_t(-EFAULT);
                lock.unlock();
                const int64_t value = futex(args);
                lock.lock();
                return static_cast<uint64_t>(value);
            }
            case 99: // __NR_set_robust_list
                if (!args) return uint64_t(-EFAULT);
                return args[1] == 24 ? 0 : uint64_t(-EINVAL);
            case 101: { // __NR_nanosleep
                if (!args || !args[0]) return uint64_t(-EFAULT);
                const auto* req = reinterpret_cast<const timespec*>(args[0]);
                auto* rem = reinterpret_cast<timespec*>(args[1]);
                lock.unlock();
                const int rc = nanosleep(req, rem);
                const int err = rc < 0 ? darwin_to_linux_errno(errno) : 0;
                lock.lock();
                return rc < 0 ? uint64_t(-err) : 0;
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
                lock.unlock();
                const int rc = nanosleep(&rel, (flags & 1) ? nullptr : rem);
                const int err = rc < 0 ? darwin_to_linux_errno(errno) : 0;
                lock.lock();
                return rc < 0 ? uint64_t(-err) : 0;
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
            case 215: case 222: case 226: case 233: { // munmap / mmap / mprotect / madvise
                if (!args) return uint64_t(-EFAULT);
                // protect_data(PROT_READ|PROT_EXEC) calls owner.add_code() which takes mu.
                lock.unlock();
                const int64_t rc = vm_syscall(owner, nr, args);
                lock.lock();
                return static_cast<uint64_t>(rc);
            }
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
                ++counters.unsupported_syscalls;
                artlet::guest::compat::missing_syscall(nr);
                return uint64_t(-38); // Linux -ENOSYS. Never issue a Darwin syscall by number.
        }
    }

    void* resolve(Registers& regs, const Edge* edge, std::string& error) {
        // Copy all metadata before toggling JIT write protection.
        Edge metadata;
        std::memcpy(&metadata, edge, sizeof(metadata));
        const auto [pc, kind, op] = metadata;
        std::unique_lock lock(mu);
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
                regs.x[0] = syscall(regs.x[8], regs.x, lock);
                break;
            case Exit::ThreadPointer:
                if ((op & 31) != 31) {
                    const uintptr_t tp = Rewriter::thread_pointer();
                    if ((op & 31) == 18) inv.x18 = tp;
                    else regs.x[op & 31] = tp;
                }
                break;
        }
        const auto imp = imports.find(target);
        if (imp != imports.end()) {
            const Import& fn = imp->second;
            lock.unlock();
            Arm64Signals::current().poll();
            if (!fn(regs, error)) return nullptr;
            target = regs.x[30];
            lock.lock();
        }
        if (target == kReturn) return nullptr;
        auto* entry = lookup(target, error);
        if (!entry && !error.empty()) {
            char context[96];
            std::snprintf(context, sizeof(context), " (from %#llx, lr=%#llx, op=%#x)",
                          static_cast<unsigned long long>(pc),
                          static_cast<unsigned long long>(regs.x[30]), op);
            error += context;
        }
        if (entry && kind == Exit::Direct && pc == target && arena.link(edge, entry + 1))
            ++counters.linked;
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
    bool removed_blocks = false;
    for (auto bit = impl_->blocks.begin(); bit != impl_->blocks.end();) {
        const uintptr_t pc = bit->first;
        const size_t len = bit->second->guest_bytes;
        if (pc >= end || (pc < start && start - pc >= len)) {
            ++bit;
            continue;
        }
        auto* link = &impl_->bucket(pc);
        auto& node = bit->second;
        while (link->load() != node.get()) link = &link->load()->next;
        link->store(node->next.load(), std::memory_order_release);
        impl_->retired.push_back(std::move(node));
        bit = impl_->blocks.erase(bit);
        removed_blocks = true;
    }
    if (removed_blocks) {
        impl_->arena.unlink();
    }
    impl_->pending.store(!impl_->retired.empty());
    impl_->collect();
}

bool Rewriter::contains(uintptr_t pc) const {
    std::lock_guard lock(impl_->mu);
    return impl_->available(pc) >= 4;
}

bool Rewriter::is_import(uintptr_t pc) const {
    std::lock_guard lock(impl_->mu);
    return impl_->imports.contains(pc);
}

uintptr_t Rewriter::add_import(Import fn) {
    std::lock_guard lock(impl_->mu);
    const auto token = kReturn - 4 * (impl_->imports.size() + 1);
    impl_->imports.emplace(token, std::move(fn));
    return token;
}

bool Rewriter::invoke(uintptr_t pc, const Arguments& args, Result* result, std::string& error) {
    error.clear();
    // DEX method parameters occupy at most 255 words. Bound the dynamic
    // allocation in the entry gateway, including for non-JNI callers.
    if (args.slots > 255 || (args.slots && !args.stack)) {
        error = "invalid AArch64 argument frame";
        return false;
    }
    Impl::Running running(*impl_);
    uint32_t* entry;
    {
        std::unique_lock lock(impl_->mu);
        // A TLS destructor or other callback can itself be an imported
        // function pointer. Import tokens have no corresponding ELF code.
        if (auto it = impl_->imports.find(pc); it != impl_->imports.end()) {
            auto fn = it->second;
            lock.unlock();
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
            if (!fn(frame.regs, error)) return false;
            if (result) {
                result->x0 = frame.regs.x[0];
                std::memcpy(&result->d0,frame.regs.q[0],sizeof(uint64_t));
            }
            return true;
        }
        entry = impl_->lookup(pc, error);
    }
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
    Code code;
    constant(code, 16, reinterpret_cast<uintptr_t>(binding));
    constant(code, 15, reinterpret_cast<uintptr_t>(call));
    constant(code, 17, reinterpret_cast<uintptr_t>(&artlet_a64_native));
    code.push_back(0xd61f0220); // br x17
    return impl_->arena.publish(code, error);
}

int64_t Rewriter::linux_syscall(uint64_t nr, const uint64_t* args) {
    std::unique_lock lock(impl_->mu);
    return int64_t(impl_->syscall(nr, args, lock));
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
    return ret;
}
} // namespace artlet::guest::a64
