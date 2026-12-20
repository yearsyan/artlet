#include "guest/abi/bionic_timer.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/libdl.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

namespace artlet::guest::timers {
namespace {
constexpr int64_t second = 1000000000;
constexpr int signal_event = 0, none = 1, thread_event = 2, thread_id = 4;

// LP64 Android sigevent and itimerspec. Darwin has neither POSIX timers
// nor Linux's clock IDs. Never pass guest pthread attributes to the host.
struct Event {
    uintptr_t value;
    int32_t signo, notify;
    uintptr_t function, attributes;
    uint64_t padding[4];
};
struct Spec {
    timespec interval, value;
};
static_assert(sizeof(Event) == 64 && offsetof(Event, function) == 16 && sizeof(Spec) == 32);

bool valid(timespec ts) {
    return ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < second;
}

int64_t ns(timespec ts) {
    if (ts.tv_sec > (INT64_MAX - ts.tv_nsec) / second) return INT64_MAX;
    return ts.tv_sec * second + ts.tv_nsec;
}

timespec split(int64_t n) {
    return {n / second, n % second};
}

struct Timer {
    int id;
    clockid_t clock;
    Event event{};
    Invoke invoke{};
    uint64_t target = 0;
    dl::Lease lease;
    std::shared_ptr<std::atomic<int>> overrun = std::make_shared<std::atomic<int>>(0);
    std::mutex mu;
    std::condition_variable cv;
    std::thread worker;
    bool stopped = false, in_callback = false;
    bool realtime = false, cpu = false;
    int64_t deadline = 0, interval = 0;
#ifdef __APPLE__
    thread_t creator = MACH_PORT_NULL;
    ~Timer() {
        if (creator != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), creator);
    }
#else
    int kernel_id = -1;
#endif

    int64_t now() const {
#ifdef __APPLE__
        if (creator != MACH_PORT_NULL) {
            thread_basic_info_data_t info{};
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            if (thread_info(creator, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info),
                            &count) != KERN_SUCCESS)
                return 0;
            return (int64_t(info.user_time.seconds) + info.system_time.seconds) * second +
                   (int64_t(info.user_time.microseconds) + info.system_time.microseconds) * 1000;
        }
#endif
        timespec ts{};
        clock_gettime(clock, &ts);
        return ns(ts);
    }

    // Advance by whole periods from the original deadline, not from the end
    // of a possibly slow callback. One notification per timer may be pending.
    int advance(int64_t time) {
        if (!interval) {
            deadline = 0;
            return 0;
        }
        const auto late = time - deadline;
        const auto delta = interval - late % interval;
        deadline = time > INT64_MAX - delta ? INT64_MAX : time + delta;
        return int(std::min<int64_t>(late / interval, INT_MAX));
    }

    Spec snapshot(int64_t time) {
        if (event.notify == none && deadline && deadline <= time) advance(time);
        // Do not consume a notification that the worker still owes the app.
        return {split(interval), split(deadline ? std::max<int64_t>(1, deadline - time) : 0)};
    }

    void loop() {
        std::unique_lock lock(mu);
        while (!stopped) {
            if (!deadline) {
                cv.wait(lock);
                continue;
            }
            const auto time = now();
            if (time < deadline) {
                // Recheck realtime jumps and suspend/resume. CPU clocks only
                // advance while the process is actually scheduled.
                const int64_t slice = cpu ? 10000000 : second;
                cv.wait_for(lock, std::chrono::nanoseconds(std::min(slice, deadline - time)));
                continue;
            }
            const int missed = advance(time);
            if (event.notify != thread_event) {
                Arm64Signals::notify_timer(
                    target, {event.signo, 0, -2, 0, id, missed, event.value, {}}, overrun);
                // An interval shorter than dispatch itself must not keep the
                // lock forever. Batch missed ticks instead of busy-spinning.
                if (interval && interval < 50000) cv.wait_for(lock, std::chrono::microseconds(50));
                continue;
            }
            overrun->store(missed);
            in_callback = true;
            lock.unlock();
            if (invoke)
                invoke(event.function, event.value);
            else
                reinterpret_cast<void (*)(uintptr_t)>(event.function)(event.value);
            lock.lock();
            in_callback = false;
        }
    }

    void stop() {
        std::unique_lock lock(mu);
        stopped = true;
        if (target) Arm64Signals::cancel_timer(target, overrun);
#ifndef __APPLE__
        if (kernel_id >= 0) ::syscall(SYS_timer_delete, kernel_id);
#endif
        if (!worker.joinable()) return;
        cv.notify_one();
        // The callback can delete its own timer, or be waiting for the
        // deleting thread. The worker owns a reference (including the DSO).
        if (in_callback)
            worker.detach();
        else {
            lock.unlock();
            worker.join();
        }
    }

    long operate(uint64_t op, const uint64_t* a) {
        std::lock_guard lock(mu);
        if (stopped) return -EINVAL;
#ifndef __APPLE__
        if (kernel_id >= 0) {
            long rc;
            if (op == GetTime)
                rc = ::syscall(SYS_timer_gettime, kernel_id, a[1]);
            else if (op == SetTime)
                rc = ::syscall(SYS_timer_settime, kernel_id, a[1], a[2], a[3]);
            else
                rc = ::syscall(SYS_timer_getoverrun, kernel_id);
            return rc < 0 ? -errno : rc;
        }
#endif
        if (op == GetOverrun) return overrun->load();
        if (op == GetTime) {
            if (!a[1]) return -EFAULT;
            *reinterpret_cast<Spec*>(a[1]) = snapshot(now());
            return 0;
        }
        if (!a[2]) return -EFAULT;
        const auto spec = *reinterpret_cast<const Spec*>(a[2]);
        if ((int(a[1]) & ~1) || !valid(spec.value) || !valid(spec.interval)) return -EINVAL;
        auto time = now();
        auto next = ns(spec.value);
        // A relative realtime timer must be independent of wall clock changes.
        if (a[3]) *reinterpret_cast<Spec*>(a[3]) = snapshot(time);
        if (realtime) {
            clock = (a[1] & 1) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
            time = now();
        }
        if (next && !(a[1] & 1)) next = next > INT64_MAX - time ? INT64_MAX : time + next;
        deadline = next;
        interval = ns(spec.interval);
        overrun->store(0);
        cv.notify_one();
        return 0;
    }
};

struct Registry {
    std::mutex mu;
    std::unordered_map<int, std::shared_ptr<Timer>> timers;
    unsigned next = 0;
    ~Registry() {
        decltype(timers) pending;
        {
            std::lock_guard lock(mu);
            pending.swap(timers);
        }
        for (auto& [_, timer] : pending)
            timer->stop();
    }

    long create(const uint64_t* a, bool arm64, bool raw, Invoke invoke) {
        if (!a[2]) return -EFAULT;
        auto timer = std::make_shared<Timer>();
        switch (int(a[0])) {
            case 0:
                timer->clock = CLOCK_REALTIME;
                timer->realtime = true;
                break;
            case 1: timer->clock = CLOCK_MONOTONIC; break;
            case 2:
                timer->clock = CLOCK_PROCESS_CPUTIME_ID;
                timer->cpu = true;
                break;
            case 3:
                // Read the CPU time of the creating thread, never that of the dispatcher.
                timer->cpu = true;
#ifdef __APPLE__
                timer->creator = mach_thread_self();
#else
                if (int rc = pthread_getcpuclockid(pthread_self(), &timer->clock)) return -rc;
#endif
                break;
            case 7:
#ifdef __APPLE__
                timer->clock = CLOCK_MONOTONIC;
#else
                timer->clock = CLOCK_BOOTTIME;
#endif
                break;
            default: return -EINVAL;
        }
        auto& event = timer->event;
        if (a[1])
            event = *reinterpret_cast<const Event*>(a[1]);
        else
            event.signo = 14;  // SIGALRM
        timer->invoke = invoke;
        if (event.notify == thread_event) {
            if (raw || !event.function) return -EINVAL;
            if (event.attributes) return -95;
            timer->lease = dl::retain(event.function);
        } else if (event.notify != none) {
            if ((event.notify != signal_event && event.notify != thread_id) || event.signo <= 0 ||
                event.signo > 64)
                return -EINVAL;
            int tid = event.notify == thread_id ? int(event.function) : 0;
            if (event.notify == thread_id && tid <= 0) return -EINVAL;
            if (arm64) {
                timer->target = Arm64Signals::timer_target(tid);
                if (!timer->target) return -EINVAL;
            }
        }
        std::lock_guard lock(mu);
        do {
            next = next % INT_MAX + 1;
        } while (timers.contains(int(next)));
        timer->id = int(next);
        if (!a[1]) event.value = next;

        bool start_worker = event.notify != none;
#ifndef __APPLE__
        // Native x86_64 uses the Linux signal chain. Restrict notifications
        // to a single thread in this process instead of signaling ART.
        if (!arm64 && (event.notify == signal_event || event.notify == thread_id)) {
            if (event.notify == signal_event) event.function = ::syscall(SYS_gettid);
            event.notify = thread_id;
            if (::syscall(SYS_timer_create, timer->clock, &event, &timer->kernel_id) < 0)
                return -errno;
            start_worker = false;
        }
#endif
        if (start_worker) {
            try {
                timer->worker = std::thread([timer] { timer->loop(); });
            } catch (const std::system_error&) {
                return -11;  // EAGAIN
            }
        }
        timers.emplace(timer->id, timer);
        if (raw)
            *reinterpret_cast<int32_t*>(a[2]) = timer->id;
        else
            *reinterpret_cast<uintptr_t*>(a[2]) = next;
        return 0;
    }
};
}  // namespace

long dispatch(uint64_t op, const uint64_t* args, bool arm64, bool raw, Invoke invoke) {
    if (!args) return -EFAULT;
    struct SaveErrno {
        int value = errno;
        ~SaveErrno() { errno = value; }
    } save;
    auto ptr = [&](unsigned i) {
        return bionic_system::data_address(args[i], arm64);
    };
    uint64_t a[4]{args[0]};
    if (op == Create || op == GetTime) a[1] = ptr(1);
    if (op == Create || op == SetTime) a[2] = ptr(2);
    if (op == SetTime) {
        a[1] = args[1];
        a[3] = ptr(3);
    }
    static Registry registry;
    if (op == Create) return registry.create(a, arm64, raw, invoke);
    if (!raw && a[0] > INT_MAX) return -EINVAL;
    std::shared_ptr<Timer> timer;
    {
        std::lock_guard lock(registry.mu);
        auto it = registry.timers.find(int(a[0]));
        if (it == registry.timers.end()) return -EINVAL;
        timer = it->second;
        if (op == Delete) registry.timers.erase(it);
    }
    if (op != Delete) return timer->operate(op, a);
    timer->stop();
    return 0;
}
}  // namespace artlet::guest::timers
