#pragma once

#include <atomic>
#include <climits>
#include <memory>
#include <vector>
#ifndef __APPLE__
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <time.h>
#include <unordered_map>
#include <mutex>

namespace artlet::guest {

// A guest's indefinite wait is implemented as short host waits so signals
// can run. A notifier can take the mutex, update the predicate and broadcast
// after a slice times out but before the waiter reacquires the mutex. Preserve
// that notification across the gap, just as a single unsliced wait would.
struct Arm64Condition {
    pthread_cond_t cv;
    std::atomic<uint64_t> generation{0};

    int notify(bool all) {
        generation.fetch_add(1, std::memory_order_release);
        return all ? pthread_cond_broadcast(&cv) : pthread_cond_signal(&cv);
    }
};

// Keep translated handler PCs out of the host signal chain (including ART
// faults). Dispositions are guest-visible, asynchronous delivery is separate.
struct Arm64Action {
    uint64_t flags, handler, mask, restorer;
};

// Guest stack_t is independent of the host signal stack used by ART.
// Store the guest registration per thread; native faults still belong to ART.
struct Arm64AltStack {
    uint64_t sp;
    uint32_t flags;
    uint64_t size;
};
static_assert(sizeof(Arm64AltStack) == 24);

inline int arm64_sigaltstack(const Arm64AltStack* set, Arm64AltStack* old) {
    constexpr uint32_t disabled = 2, autodisarm = 1u << 31;
    constexpr size_t min_stack = 5120;  // arm64 Linux MINSIGSTKSZ
    thread_local Arm64AltStack current{0, disabled, 0};
    const auto previous = current;
    if (set) {
        const auto flags = set->flags & ~autodisarm;
        if (flags != 0 && flags != disabled) return EINVAL;
        if (flags != disabled && set->size < min_stack) return ENOMEM;
        current = flags == disabled ? Arm64AltStack{0, disabled, 0} : *set;
    }
    if (old) *old = previous;
    return 0;
}

// Android LP64 ucontext_t, including the Linux sigcontext extension area.
// SA_SIGINFO users (including conservative collectors) scan the interrupted
// guest registers and stack. Do not pass them a host libc ucontext_t.
struct Arm64SignalContext {
    uint64_t flags, link;
    Arm64AltStack stack;
    uint64_t mask, mask_padding[15];
    alignas(16) uint64_t fault_address;
    uint64_t x[31], sp, pc, pstate;
    struct alignas(16) Fpsimd {
        uint32_t magic, size, fpsr, fpcr;
        uint8_t v[32][16];
    } fpsimd;
    uint8_t reserved[4096 - sizeof(Fpsimd)];

    void capture(uint64_t previous_mask, const uint64_t* regs, uint64_t guest_sp,
                 uint64_t guest_pc, uint64_t state, const void* vectors,
                 uint32_t fpsr, uint32_t fpcr) {
        arm64_sigaltstack(nullptr, &stack);
        mask = previous_mask;
        std::memcpy(x, regs, sizeof(x));
        sp = guest_sp;
        pc = guest_pc;
        pstate = state;
        fpsimd.magic = 0x46508001; // FPSIMD_MAGIC
        fpsimd.size = sizeof(Fpsimd);
        fpsimd.fpsr = fpsr;
        fpsimd.fpcr = fpcr;
        std::memcpy(fpsimd.v, vectors, sizeof(fpsimd.v));
    }
};
static_assert(offsetof(Arm64SignalContext, fault_address) == 176);
static_assert(offsetof(Arm64SignalContext, sp) == 432);
static_assert(offsetof(Arm64SignalContext, fpsimd) == 464);
static_assert(sizeof(Arm64SignalContext) == 4560);

inline int arm64_sigaction(unsigned sig, const Arm64Action* action, Arm64Action* old) {
    static std::mutex mu;
    static Arm64Action actions[65]{};
    if (!sig || sig > 64 || (action && (sig == 9 || sig == 19))) return -1;
    std::lock_guard guard(mu);
    const auto previous = actions[sig];
    if (action) actions[sig] = *action;
    if (old) *old = previous;
    return 0;
}

inline uint64_t arm64_signal(unsigned sig, uint64_t handler) {
    const Arm64Action action{0x10000000, handler, 0, 0}; // SA_RESTART
    Arm64Action old{};
    return arm64_sigaction(sig, &action, &old) ? UINT64_MAX : old.handler;
}

// Targeted signals are delivered by the receiving thread at a guest/host
// transition, including while it is in an interruptible wait. Never run the
// translator, allocator or app callbacks in a host POSIX signal handler.
// Linux LP64 siginfo_t prefix for SI_TIMER on both guest ABIs.
struct TimerSignalInfo {
    int32_t signo, error, code, pad, timer_id, overrun;
    uint64_t value;
    uint64_t reserved[12];
};
static_assert(sizeof(TimerSignalInfo) == 128);

class Arm64Signals {
    struct Notification {
        TimerSignalInfo info;
        std::shared_ptr<std::atomic<int>> last_overrun;
    };
    std::vector<Notification> timers;
    uint64_t ordinary = 0;
    // A recycled pthread_t must not inherit another thread's notifications.
    uint64_t generation = 0;
    int tid = 0;
    struct Registry {
        std::mutex mu;
        uint64_t next_generation = 0;
        std::unordered_map<uintptr_t, Arm64Signals*> threads;
    };
    static Registry& registry() {
        static auto* instance = new Registry;
        return *instance;
    }
    uintptr_t id = uintptr_t(pthread_self());
    std::atomic<uint64_t> pending{};
    std::condition_variable cv;
    uint64_t mask = 0;
    using Dispatch = void (*)(void*, uintptr_t, unsigned, const void*, uint64_t);
    Dispatch dispatch = nullptr;
    void* context = nullptr;

    Arm64Signals() {
        auto& r = registry();
        std::lock_guard guard(r.mu);
        generation = ++r.next_generation;
#ifdef __APPLE__
        uint64_t thread_id = 0;
        pthread_threadid_np(nullptr, &thread_id);
        tid = int(thread_id);
#else
        tid = int(::syscall(SYS_gettid));
#endif
        r.threads[id] = this;
    }

    bool consume(unsigned sig, void* out) {
        std::lock_guard guard(registry().mu);
        const auto bit = uint64_t{1} << (sig - 1);
        if (!(pending.fetch_and(~bit) & bit)) return false;
        TimerSignalInfo info{};
        info.signo = int(sig);
        for (auto it = timers.begin(); it != timers.end(); ++it) {
            if (it->info.signo != int(sig)) continue;
            info = it->info;
            it->last_overrun->store(info.overrun);
            timers.erase(it);
            for (const auto& next : timers) {
                if (next.info.signo == int(sig)) pending.fetch_or(bit);
            }
            break;
        }
        if (info.code == 0) ordinary &= ~bit;
        else if (ordinary & bit) pending.fetch_or(bit);
        if (out) std::memcpy(out, &info, sizeof(info));
        return true;
    }

public:
    ~Arm64Signals() {
        auto& r = registry();
        std::lock_guard guard(r.mu);
        r.threads.erase(id);
    }
    static Arm64Signals& current() {
        thread_local Arm64Signals inbox;
        return inbox;
    }
    void attach(void* ctx, Dispatch fn) { context = ctx; dispatch = fn; }

    static uint64_t timer_target(int tid) {
        if (!tid) return current().generation;
        auto& r = registry();
        std::lock_guard guard(r.mu);
        for (const auto& [_, inbox] : r.threads) {
            if (inbox->tid == tid) return inbox->generation;
        }
        return 0;
    }

    static void notify_timer(uint64_t target, const TimerSignalInfo& info,
                             const std::shared_ptr<std::atomic<int>>& last_overrun) {
        Arm64Action action{};
        if (arm64_sigaction(info.signo, nullptr, &action) || action.handler == 1) return;
        auto& r = registry();
        std::lock_guard guard(r.mu);
        for (const auto& [_, inbox] : r.threads) {
            if (inbox->generation != target) continue;
            for (auto& queued : inbox->timers) {
                if (queued.last_overrun != last_overrun) continue;
                const int64_t total = int64_t(queued.info.overrun) + 1 + info.overrun;
                queued.info.overrun = total > INT_MAX ? INT_MAX : int(total);
                return;
            }
            inbox->timers.push_back({info, last_overrun});
            inbox->pending.fetch_or(1ull << (info.signo - 1));
            inbox->cv.notify_one();
            return;
        }
    }

    static void cancel_timer(uint64_t target, const std::shared_ptr<std::atomic<int>>& overrun) {
        auto& r = registry();
        std::lock_guard guard(r.mu);
        for (const auto& [_, inbox] : r.threads) {
            if (inbox->generation != target) continue;
            uint64_t bits = inbox->ordinary;
            std::erase_if(inbox->timers, [&](const Notification& item) {
                if (item.last_overrun == overrun) return true;
                bits |= 1ull << (item.info.signo - 1);
                return false;
            });
            inbox->pending.store(bits);
            return;
        }
    }

    static int send(uintptr_t thread, unsigned sig) {
        if (sig > 64) return EINVAL;
        Arm64Action action{};
        if (sig && arm64_sigaction(sig,nullptr,&action)) return EINVAL;
        auto& r = registry();
        std::lock_guard guard(r.mu);
        auto it = r.threads.find(thread);
        if (it == r.threads.end()) return ESRCH;
        if (!sig || action.handler == 1) return 0;
        if (!action.handler) return ENOTSUP;
        it->second->ordinary |= 1ull << (sig - 1);
        it->second->pending.fetch_or(1ull << (sig-1));
        it->second->cv.notify_one();
        if (std::getenv("ARTLET_TRACE_SIGNALS"))
            std::fprintf(stderr, "[signal] queue %x to %lx\n",sig,thread);
        return 0;
    }

    int change_mask(int how, const uint64_t* set, uint64_t* old) {
        const auto prev = mask;
        if (set) {
            if (how == 0) mask |= *set;
            else if (how == 1) mask &= ~*set;
            else if (how == 2) mask = *set;
            else return EINVAL;
            mask &= ~((1ull << 8) | (1ull << 18)); // SIGKILL, SIGSTOP
        }
        if (old) *old = prev;
        return 0;
    }

    // A signal may wake a pthread condition waiter spuriously. Leave the
    // mutex unlocked while executing guest code, then return with it held.
    static int wait(Arm64Condition* condition, pthread_mutex_t* mutex) {
        const auto observed = condition->generation.load(std::memory_order_acquire);
        auto* cond = &condition->cv;
        for (;;) {
#ifdef __APPLE__
            const timespec tick{0, 20000000};
            int rc = pthread_cond_timedwait_relative_np(cond, mutex, &tick);
#else
            timespec tick{};
            clock_gettime(CLOCK_MONOTONIC, &tick);
            tick.tv_nsec += 20000000;
            if (tick.tv_nsec >= 1000000000) { ++tick.tv_sec; tick.tv_nsec -= 1000000000; }
            int rc = pthread_cond_clockwait(cond, mutex, CLOCK_MONOTONIC, &tick);
#endif
            if (rc != ETIMEDOUT) return rc;
            if (condition->generation.load(std::memory_order_acquire) != observed) return 0;
            auto& signals = current();
            if (signals.pending.load() & ~signals.mask) {
                pthread_mutex_unlock(mutex);
                signals.poll();
                return pthread_mutex_lock(mutex);
            }
        }
    }

    bool poll() {
        auto ready = pending.load(std::memory_order_acquire) & ~mask;
        if (!ready || !dispatch) return false;
        unsigned sig = std::countr_zero(ready) + 1;
        const auto bit = 1ull << (sig-1);
        TimerSignalInfo info{};
        if (!consume(sig, &info)) return false;
        Arm64Action action{};
        arm64_sigaction(sig,nullptr,&action);
        if (action.handler <= 1) return false;
        if (std::getenv("ARTLET_TRACE_SIGNALS"))
            std::fprintf(stderr, "[signal] deliver %x on %lx\n",sig,id);
        const auto previous = mask;
        mask |= action.mask;
        if (!(action.flags & 0x40000000)) mask |= bit; // SA_NODEFER
        int saved = errno;
        dispatch(context, action.handler, sig, (action.flags & 4) ? &info : nullptr, previous);
        errno = saved;
        mask = previous;
        return true;
    }

    void suspend(uint64_t temporary) {
        auto previous = mask;
        mask = temporary;
        while (!poll()) {
            std::unique_lock lock(registry().mu);
            cv.wait(lock, [&] { return (pending.load() & ~mask) != 0; });
        }
        mask = previous;
    }

    uint64_t pending_signals() const {
        return pending.load(std::memory_order_acquire);
    }

    int wait_signals(uint64_t wanted, int* sig_out, const struct timespec* rel_timeout = nullptr,
                     void* info = nullptr) {
        if (!sig_out) return EINVAL;
        using namespace std::chrono;
        const bool timed = rel_timeout != nullptr;
        steady_clock::time_point deadline{};
        if (timed) {
            if (rel_timeout->tv_sec < 0 || rel_timeout->tv_nsec < 0 || rel_timeout->tv_nsec >= 1000000000L) {
                return EINVAL;
            }
            deadline = steady_clock::now() +
                       duration_cast<steady_clock::duration>(
                           seconds(rel_timeout->tv_sec) + nanoseconds(rel_timeout->tv_nsec));
        }
        for (;;) {
            const uint64_t ready = pending.load(std::memory_order_acquire) & wanted;
            if (ready) {
                const unsigned sig = std::countr_zero(ready) + 1;
                if (!consume(sig, info)) continue;
                *sig_out = static_cast<int>(sig);
                return 0;
            }
            std::unique_lock lock(registry().mu);
            if (!timed) {
                cv.wait(lock, [&] { return (pending.load(std::memory_order_acquire) & wanted) != 0; });
            } else if (!cv.wait_until(lock, deadline, [&] {
                           return (pending.load(std::memory_order_acquire) & wanted) != 0;
                       })) {
                return EAGAIN;
            }
        }
    }
};

// Complete POSIX sigsetops(3) + sigpending/sigwait + Android Bionic 64-bit sigset_t (8-byte bitmask
// on AArch64) family. Shared by Linux ARM64 Dynarmic and macOS ARM64 Rewriter so no sigset symbol drifts.
template<auto SetErrno, class Add>
void register_arm64_sigset_ops(Add add) {
    auto reg = [&](const char* name, const char* name64, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
        add(name64, reinterpret_cast<void*>(fn));
    };
    reg("sigemptyset", "sigemptyset64", +[](uint64_t* set) -> int {
        if (!set) { SetErrno(EINVAL); return -1; }
        *set = 0;
        return 0;
    });
    reg("sigfillset", "sigfillset64", +[](uint64_t* set) -> int {
        if (!set) { SetErrno(EINVAL); return -1; }
        *set = UINT64_MAX;
        return 0;
    });
    reg("sigaddset", "sigaddset64", +[](uint64_t* set, int sig) -> int {
        if (!set || sig < 1 || sig > 64) { SetErrno(EINVAL); return -1; }
        *set |= uint64_t{1} << static_cast<unsigned>(sig - 1);
        return 0;
    });
    reg("sigdelset", "sigdelset64", +[](uint64_t* set, int sig) -> int {
        if (!set || sig < 1 || sig > 64) { SetErrno(EINVAL); return -1; }
        *set &= ~(uint64_t{1} << static_cast<unsigned>(sig - 1));
        return 0;
    });
    reg("sigismember", "sigismember64", +[](const uint64_t* set, int sig) -> int {
        if (!set || sig < 1 || sig > 64) { SetErrno(EINVAL); return -1; }
        return ((*set >> static_cast<unsigned>(sig - 1)) & 1ull) ? 1 : 0;
    });
    reg("sigisemptyset", "sigisemptyset64", +[](const uint64_t* set) -> int {
        if (!set) { SetErrno(EINVAL); return -1; }
        return *set == 0 ? 1 : 0;
    });
    reg("sigandset", "sigandset64", +[](uint64_t* dst, const uint64_t* left, const uint64_t* right) -> int {
        if (!dst || !left || !right) { SetErrno(EINVAL); return -1; }
        *dst = *left & *right;
        return 0;
    });
    reg("sigorset", "sigorset64", +[](uint64_t* dst, const uint64_t* left, const uint64_t* right) -> int {
        if (!dst || !left || !right) { SetErrno(EINVAL); return -1; }
        *dst = *left | *right;
        return 0;
    });
    reg("sigpending", "sigpending64", +[](uint64_t* set) -> int {
        if (!set) { SetErrno(EINVAL); return -1; }
        *set = Arm64Signals::current().pending_signals();
        return 0;
    });
    reg("sigwait", "sigwait64", +[](const uint64_t* set, int* sig) -> int {
        if (!set || !sig) return EINVAL;
        return Arm64Signals::current().wait_signals(*set, sig);
    });
    reg("sigwaitinfo", "sigwaitinfo64", +[](const uint64_t* set, void* info) -> int {
        if (!set) { SetErrno(EINVAL); return -1; }
        int sig = 0;
        int rc = Arm64Signals::current().wait_signals(*set, &sig, nullptr, info);
        if (rc != 0) { SetErrno(rc); return -1; }
        return sig;
    });
    reg("sigtimedwait", "sigtimedwait64",
        +[](const uint64_t* set, void* info, const struct timespec* timeout) -> int {
            if (!set) { SetErrno(EINVAL); return -1; }
            int sig = 0;
            int rc = Arm64Signals::current().wait_signals(*set, &sig, timeout, info);
            if (rc != 0) { SetErrno(rc == EAGAIN ? 11 : rc); return -1; }
            return sig;
        });
}

} // namespace artlet::guest
