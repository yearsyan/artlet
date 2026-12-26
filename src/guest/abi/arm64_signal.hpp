#pragma once

#include "platform/guest_session.hpp"
#include "platform/pal.hpp"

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
#include <sys/select.h>
#include <time.h>
#include <unordered_map>
#include <mutex>

namespace artlet::guest {

// The host wait must be able to wake for signals even if the guest mutex
// owner is suspended. Hold the gate across guest unlock and registration
// with the host condition so a notifier cannot slip between them.
struct Arm64Condition {
    pthread_cond_t cv;
    clockid_t clock = CLOCK_REALTIME;
    std::mutex gate;
    // The host condition selects the waiter for a real signal. Only use
    // this sequence to filter inbox broadcasts. A new waiter must never
    // consume a notification already sent to an older waiter.
    uint64_t notifications = 0;

    int notify(bool all) {
        std::lock_guard lock(gate);
        const int rc = all ? pthread_cond_broadcast(&cv) : pthread_cond_signal(&cv);
        if (rc == 0) ++notifications;
        return rc;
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

inline constexpr uint64_t arm64_sa_restart = 0x10000000;

inline uint64_t arm64_signal(unsigned sig, uint64_t handler) {
    const Arm64Action action{arm64_sa_restart, handler, 0, 0};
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
    std::atomic<uint64_t>* dispatch_hint = nullptr;
    std::condition_variable cv;
    std::mutex wait_mu;
    std::mutex* wait_gate = nullptr;
    pthread_cond_t* wait_condition = nullptr;
    uint64_t wait_signals_mask = 0;
    uint64_t mask = 0;
    using Dispatch = void (*)(void*, uintptr_t, unsigned, const void*, uint64_t);
    Dispatch dispatch = nullptr;
    void* context = nullptr;
    inline static thread_local bool torn_down = false;
    inline static thread_local Arm64Signals* late_inbox = nullptr;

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

    // All queue mutations are serialized by Registry::mu. A backend may
    // share one hint among several threads. Only the inbox owns the signals.
    void publish_pending(uint64_t bits) {
        const auto previous = pending.exchange(bits, std::memory_order_release);
        if (dispatch_hint && (previous == 0) != (bits == 0)) {
            if (bits) dispatch_hint->fetch_add(1, std::memory_order_release);
            else dispatch_hint->fetch_sub(1, std::memory_order_release);
        }
    }

    // Called with the registry locked. Pin the wait site until the wake has
    // finished and synchronize with the last pending check before the wait.
    void wake() {
        cv.notify_one();
        std::lock_guard pin(wait_mu);
        if (!wait_gate || !(pending.load(std::memory_order_relaxed) & wait_signals_mask)) return;
        std::lock_guard guard(*wait_gate);
        pthread_cond_broadcast(wait_condition);
    }

    bool consume(unsigned sig, void* out) {
        std::lock_guard guard(registry().mu);
        const auto bit = uint64_t{1} << (sig - 1);
        auto bits = pending.load(std::memory_order_relaxed);
        if (!(bits & bit)) return false;
        bits &= ~bit;
        TimerSignalInfo info{};
        info.signo = int(sig);
        for (auto it = timers.begin(); it != timers.end(); ++it) {
            if (it->info.signo != int(sig)) continue;
            info = it->info;
            it->last_overrun->store(info.overrun);
            timers.erase(it);
            for (const auto& next : timers) {
                if (next.info.signo == int(sig)) bits |= bit;
            }
            break;
        }
        if (info.code == 0) ordinary &= ~bit;
        else if (ordinary & bit) bits |= bit;
        publish_pending(bits);
        if (out) std::memcpy(out, &info, sizeof(info));
        return true;
    }

public:
    ~Arm64Signals() {
        torn_down = true;
        auto& r = registry();
        std::lock_guard guard(r.mu);
        publish_pending(0);
        r.threads.erase(id);
    }
    static Arm64Signals& current() {
        if (late_inbox) return *late_inbox;
        thread_local Arm64Signals inbox;
        return inbox;
    }

    // A guest pthread key destructor can re-enter the translator after C++
    // TLS teardown. Keep an inbox for the outermost such call, including
    // nested signal handlers, and unregister it when the call unwinds.
    class GuestEntry {
        std::unique_ptr<Arm64Signals> temporary;
    public:
        GuestEntry() {
            if (torn_down && !late_inbox) {
                temporary.reset(new Arm64Signals);
                late_inbox = temporary.get();
            }
        }
        ~GuestEntry() {
            if (temporary) late_inbox = nullptr;
        }
    };

    // Register before taking the wait gate and unregister after dropping it.
    // No guest code (including nested signal handlers) runs in this scope.
    class ConditionWait {
        Arm64Signals& inbox = current();
    public:
        ConditionWait(std::mutex& gate, pthread_cond_t* condition) {
            std::lock_guard lock(inbox.wait_mu);
            inbox.wait_gate = &gate;
            inbox.wait_condition = condition;
            // The sender only reads the published wait state. The live
            // signal mask belongs to the thread running the handler.
            inbox.wait_signals_mask = inbox.dispatch ? ~inbox.mask : 0;
        }
        ConditionWait(const ConditionWait&) = delete;
        ~ConditionWait() {
            std::lock_guard lock(inbox.wait_mu);
            inbox.wait_gate = nullptr;
            inbox.wait_condition = nullptr;
        }
        bool interrupted() const {
            return inbox.pending.load(std::memory_order_acquire) & inbox.wait_signals_mask;
        }
    };
    void attach(void* ctx, Dispatch fn, std::atomic<uint64_t>* hint = nullptr) {
        context = ctx;
        dispatch = fn;
        if (hint && !dispatch_hint) {
            std::lock_guard guard(registry().mu);
            dispatch_hint = hint;
            if (pending.load(std::memory_order_relaxed)) hint->fetch_add(1, std::memory_order_release);
        }
    }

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
            inbox->publish_pending(inbox->pending.load(std::memory_order_relaxed) | (1ull << (info.signo - 1)));
            inbox->wake();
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
            inbox->publish_pending(bits);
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
        it->second->publish_pending(it->second->pending.load(std::memory_order_relaxed) | (1ull << (sig-1)));
        it->second->wake();
        if (std::getenv("ARTLET_TRACE_SIGNALS"))
            std::fprintf(stderr, "[signal] queue %x to %lx tid=%d end_ns=%lld\n", sig, thread,
                         it->second->tid, static_cast<long long>(pal::host_monotonic_ns()));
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

    // A mutex owner can be waiting for a guest signal handler on the
    // contender, including during pthread_cond_wait's final reacquire.
    static int lock_mutex(pthread_mutex_t* mutex) {
        int rc = pthread_mutex_trylock(mutex);
        if (rc != EBUSY) return rc;
        for (;;) {
#ifdef __APPLE__
            // Darwin has no pthread_mutex_clocklock.
            const timespec pause{0, 250000};
            nanosleep(&pause, nullptr);
            rc = pthread_mutex_trylock(mutex);
            if (rc != EBUSY) return rc;
#else
            timespec tick{};
            clock_gettime(CLOCK_MONOTONIC, &tick);
            tick.tv_nsec += 20000000L;
            if (tick.tv_nsec >= 1000000000L) { ++tick.tv_sec; tick.tv_nsec -= 1000000000L; }
            rc = pthread_mutex_clocklock(mutex, CLOCK_MONOTONIC, &tick);
            if (rc != ETIMEDOUT) return rc;
#endif
            if (current().poll() && std::getenv("ARTLET_TRACE_SIGNALS"))
                std::fprintf(stderr, "[signal] resumed guest mutex wait after dispatch\n");
        }
    }

    static int wait(Arm64Condition* condition, pthread_mutex_t* mutex) {
        return wait_condition_impl(condition, mutex, CLOCK_MONOTONIC, nullptr);
    }

    static int timed_wait(Arm64Condition* condition, pthread_mutex_t* mutex, clockid_t clock,
                          const timespec* timeout) {
        if (!timeout || (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME)) return EINVAL;
        const auto deadline = *timeout;
        if (deadline.tv_nsec < 0 || deadline.tv_nsec >= 1000000000L) return EINVAL;
        return wait_condition_impl(condition, mutex, clock, &deadline);
    }

private:
    // A signal may wake a pthread condition waiter spuriously. Leave the
    // mutex unlocked while executing guest code, then return with it held.
    static int wait_condition_impl(Arm64Condition* condition, pthread_mutex_t* mutex, clockid_t clock,
                                   const timespec* deadline) {
        int rc;
        {
            ConditionWait site(condition->gate, &condition->cv);
            std::unique_lock lock(condition->gate);
            if (int error = pthread_mutex_unlock(mutex)) return error;
            rc = wait_for_notification(condition, site, clock, deadline);
        }
        current().poll();
        const int acquired = lock_mutex(mutex);
        return acquired ? acquired : rc;
    }

    static int wait_for_notification(Arm64Condition* condition, const ConditionWait& site,
                                     clockid_t clock, const timespec* deadline) {
        auto gate = condition->gate.native_handle();
        while (!site.interrupted()) {
            int rc;
            const uint64_t start = condition->notifications;
            if (!deadline) {
                rc = pthread_cond_wait(&condition->cv, gate);
            } else {
#ifdef __APPLE__
                timespec now{}, relative{};
                clock_gettime(clock, &now);
                // Bound distant absolute deadlines, including realtime clock changes.
                const time_t limit = clock == CLOCK_REALTIME ? 1 : 3600;
                if (deadline->tv_sec > now.tv_sec + limit) {
                    relative.tv_sec = limit;
                } else if (deadline->tv_sec > now.tv_sec ||
                           (deadline->tv_sec == now.tv_sec && deadline->tv_nsec > now.tv_nsec)) {
                    relative = {deadline->tv_sec - now.tv_sec, deadline->tv_nsec - now.tv_nsec};
                    if (relative.tv_nsec < 0) { --relative.tv_sec; relative.tv_nsec += 1000000000L; }
                }
                rc = pthread_cond_timedwait_relative_np(&condition->cv, gate, &relative);
                if (rc == ETIMEDOUT && deadline->tv_sec > now.tv_sec + limit) {
                    // A notifier can take the gate between expiry of this
                    // internal slice and our reacquire. Do not sleep through it.
                    if (condition->notifications != start) return 0;
                    continue;
                }
#else
                rc = pthread_cond_clockwait(&condition->cv, gate, clock, deadline);
#endif
            }
            // A real timeout is not a notification, even if another
            // waiter was signalled while this thread was asleep.
            if (rc != 0 || condition->notifications != start) return rc;
        }
        return 0;
    }

    bool dispatch_one(bool restartable) {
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
            std::fprintf(stderr, "[signal] deliver %x on %lx tid=%d end_ns=%lld\n", sig, id,
                         tid, static_cast<long long>(pal::host_monotonic_ns()));
        const auto previous = mask;
        mask |= action.mask;
        if (!(action.flags & 0x40000000)) mask |= bit; // SA_NODEFER
        int saved = errno;
        dispatch(context, action.handler, sig, (action.flags & 4) ? &info : nullptr, previous);
        errno = saved;
        mask = previous;
        return !restartable || !(action.flags & arm64_sa_restart);
    }

public:
    bool poll() { return dispatch_one(false); }

    // Linux uses ERESTARTSYS for untimed futex waits. Timed waits use
    // ERESTART_RESTARTBLOCK and report EINTR after a caught signal.
    bool interrupt_futex(bool timed) { return dispatch_one(!timed); }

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

    // The sender publishes under the same mutex used to enter the wait. Run
    // guest handlers on this thread, outside the registry lock. A handler can
    // itself suspend until another guest signal arrives.
    int sleep(clockid_t clock, bool absolute, timespec request, timespec* remaining) {
        constexpr int64_t billion = 1'000'000'000;
        auto now = [clock]() -> __int128 {
            timespec ts{};
            clock_gettime(clock, &ts);
            return __int128(ts.tv_sec) * billion + ts.tv_nsec;
        };
        const auto end = __int128(request.tv_sec) * billion + request.tv_nsec +
                         (absolute ? 0 : now());
        // Recheck adjustable clocks and keep distant deadlines representable
        // in both chrono and the host's timed wait.
        const int64_t limit = clock == CLOCK_REALTIME ? billion : 3600 * billion;
        for (;;) {
            std::unique_lock lock(registry().mu);
            const auto left = end - now();
            if (left <= 0) return 0;
            const auto interval = std::chrono::nanoseconds(left > limit ? limit : int64_t(left));
            if (!cv.wait_for(lock, interval, [&] { return dispatch && (pending.load() & ~mask); }))
                continue;
            lock.unlock();
            const auto unslept = end - now();
            if (unslept <= 0) return 0;
            if (!poll()) continue;
            if (remaining && !absolute)
                *remaining = {time_t(unslept / billion), long(unslept % billion)};
            return EINTR;
        }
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

// Linux clock IDs and TIMER_ABSTIME differ from their Darwin equivalents.
// Keep the positive clock_nanosleep error convention until the ABI boundary.
inline int arm64_clock_nanosleep(int clock, int flags, const timespec* request, timespec* remaining) {
    clockid_t id;
    switch (clock) {
        case 0: id = (flags & 1) ? CLOCK_REALTIME : CLOCK_MONOTONIC; break;
        case 1: id = CLOCK_MONOTONIC; break;
#ifdef __APPLE__
        case 7: id = CLOCK_MONOTONIC; break;
        default: return EINVAL;
#else
        case 7: id = CLOCK_BOOTTIME; break;
        default: return ::clock_nanosleep(clock, flags, request, remaining);
#endif
    }
    if (flags & ~1) return EINVAL;
    timespec req{}, rem{};
    if (!request || !session::copy_from_guest(&req, request, sizeof(req))) return EFAULT;
    if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1'000'000'000) return EINVAL;
    const int rc = Arm64Signals::current().sleep(id, flags & 1, req, &rem);
    if (rc == EINTR && !(flags & 1) && remaining &&
        !session::copy_to_guest(remaining, &rem, sizeof(rem))) return EFAULT;
    return rc;
}

template<auto SetErrno>
struct Arm64Sleep {
    static int result(int rc) {
        if (!rc) return 0;
        SetErrno(rc);
        return -1;
    }
    static int nanosleep(const timespec* request, timespec* remaining) {
        return result(arm64_clock_nanosleep(1, 0, request, remaining));
    }
    static int usleep(unsigned usec) {
        timespec req{time_t(usec / 1'000'000), long(usec % 1'000'000) * 1000};
        return result(Arm64Signals::current().sleep(CLOCK_MONOTONIC, false, req, nullptr));
    }
    static unsigned sleep(unsigned seconds) {
        timespec rem{};
        const int rc = Arm64Signals::current().sleep(CLOCK_MONOTONIC, false, {seconds, 0}, &rem);
        if (rc) SetErrno(rc);
        return unsigned(rem.tv_sec);
    }
};

// Guest signals are queued in userspace and cannot interrupt a host poll.
// Bound the host wait, but only return EINTR for an actual guest handler.
inline int arm64_poll(pollfd* fds, nfds_t count, int timeout_ms) {
    using namespace std::chrono;
    constexpr int slice_ms = 20;
    if (timeout_ms == 0) return session::poll(fds, count, 0);
    const auto end = timeout_ms < 0 ? steady_clock::time_point::max()
                                    : steady_clock::now() + milliseconds(timeout_ms);
    auto& signals = Arm64Signals::current();
    for (;;) {
        if (signals.poll()) {
            errno = EINTR;
            return -1;
        }
        const int slice = timeout_ms < 0 || timeout_ms > slice_ms ? slice_ms : timeout_ms;
        int rc = session::poll(fds, count, slice);
        if (rc != 0 || slice == timeout_ms) return rc;
        if (timeout_ms > 0) {
            auto remaining = ceil<milliseconds>(end - steady_clock::now()).count();
            if (remaining <= 0) return 0;
            timeout_ms = static_cast<int>(remaining);
        }
    }
}

// Linux pselect6 passes a pointer/size pair as its sixth argument and updates
// the timeout. Bionic's pselect takes the signal set directly and preserves
// the timeout. Neither variant should change the host ART thread's mask.
inline int arm64_pselect(int nfds, fd_set* reads, fd_set* writes, fd_set* excepts,
                         const timespec* timeout, const void* mask_arg, bool raw) {
    auto fail = [](int error) { errno = error; return -1; };
    if (nfds < 0 || nfds > FD_SETSIZE) return fail(EINVAL);
    timespec limit{};
    if (timeout) {
        if (!session::copy_from_guest(&limit, timeout, sizeof(limit))) return fail(EFAULT);
        if (limit.tv_sec < 0 || limit.tv_nsec < 0 || limit.tv_nsec >= 1000000000L)
            return fail(EINVAL);
    }
    if (raw && mask_arg) {
        struct { const uint64_t* bits; size_t size; } pair{};
        if (!session::copy_from_guest(&pair, mask_arg, sizeof(pair))) return fail(EFAULT);
        if (pair.bits && pair.size != sizeof(uint64_t)) return fail(EINVAL);
        mask_arg = pair.bits;
    }
    uint64_t mask = 0, previous = 0;
    if (mask_arg && !session::copy_from_guest(&mask, mask_arg, sizeof(mask))) return fail(EFAULT);
    // The raw syscall only requires enough whole LP64 words for nfds bits.
    const size_t bytes = ((nfds + 63) / 64) * sizeof(uint64_t);
    fd_set* sets[] = {reads, writes, excepts};
    fd_set input[3]{}, ready[3]{};
    for (int i = 0; i < 3; ++i) {
        if (sets[i] && !session::copy_from_guest(&input[i], sets[i], bytes)) return fail(EFAULT);
    }
    auto& signals = Arm64Signals::current();
    if (mask_arg) signals.change_mask(2, &mask, &previous);
    auto start = std::chrono::steady_clock::now();
    auto remaining = [&] {
        using namespace std::chrono;
        auto elapsed = steady_clock::now() - start;
        auto secs = duration_cast<seconds>(elapsed);
        timespec left{limit.tv_sec - secs.count(),
                      limit.tv_nsec - duration_cast<nanoseconds>(elapsed - secs).count()};
        if (left.tv_nsec < 0) { --left.tv_sec; left.tv_nsec += 1000000000L; }
        return left.tv_sec < 0 ? timespec{} : left;
    };
    int rc;
    for (;;) {
        if (signals.poll()) { rc = fail(EINTR); break; }
        timespec slice{0, 20000000L};
        auto left = remaining();
        bool last = timeout && left.tv_sec == 0 && left.tv_nsec <= slice.tv_nsec;
        if (last) slice = left;
        std::memcpy(ready, input, sizeof(input));
        rc = ::pselect(nfds, reads ? ready : nullptr, writes ? ready + 1 : nullptr,
                       excepts ? ready + 2 : nullptr, &slice, nullptr);
        if (rc != 0 || last) break;
    }
    if (mask_arg) signals.change_mask(2, &previous, nullptr);
    if (raw && timeout && (rc >= 0 || errno == EINTR)) {
        const auto left = remaining();
        session::copy_to_guest(const_cast<timespec*>(timeout), &left, sizeof(left));
    }
    if (rc >= 0) {
        for (int i = 0; i < 3; ++i) {
            if (sets[i] && !session::copy_to_guest(sets[i], &ready[i], bytes)) return fail(EFAULT);
        }
    }
    return rc;
}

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
