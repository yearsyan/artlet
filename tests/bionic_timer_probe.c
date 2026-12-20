// Exercise Android's pointer-sized libc handle and the 32-bit Linux timer ID.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) return "timer: " #expr;                                                       \
    } while (0)

static timer_t callback_timer;
static atomic_int callbacks;
static atomic_int status;
static volatile sig_atomic_t delivered;
static void on_timer(int signo, siginfo_t* info, void* context) {
    if (signo == SIGUSR2 && info && info->si_code == SI_TIMER) delivered = info->si_value.sival_int;
}
static const struct itimerspec once = {.it_value = {0, 2000000}};

static void expired(union sigval arg) {
    int count = atomic_fetch_add(&callbacks, 1);
    if (arg.sival_int != 123 || timer_getoverrun(callback_timer) < 0) {
        atomic_store(&status, -1);
    } else if (count == 0) {
        if (timer_settime(callback_timer, 0, &once, NULL)) atomic_store(&status, -2);
    } else {
        atomic_store(&status, timer_delete(callback_timer) ? -3 : 1);
    }
}

#ifdef __aarch64__
static long svc_gettime(int id, struct itimerspec* out) {
    register long x8 __asm__("x8") = SYS_timer_gettime;
    register long x0 __asm__("x0") = id;
    register long x1 __asm__("x1") = (long)out;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory", "cc");
    return x0;
}
#endif

const char* probe_bionic_timer(void) {
    timer_t t;
    struct sigevent event = {.sigev_notify = SIGEV_NONE};
    struct itimerspec previous, current;
    CHECK(timer_create(-123, &event, &t) == -1 && errno == EINVAL);
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &t) == 0);
    CHECK(!timer_gettime(t, &current) && !current.it_value.tv_sec && !current.it_value.tv_nsec);
    struct itimerspec spec = {.it_interval = {1, 2}, .it_value = {60, 0}};
    CHECK(!timer_settime(t, 0, &spec, &previous) && !previous.it_value.tv_sec);
    CHECK(!timer_gettime(t, &current) && current.it_value.tv_sec > 0 &&
          current.it_interval.tv_nsec == 2);
    spec.it_value.tv_nsec = 1000000000;
    CHECK(timer_settime(t, 0, &spec, NULL) == -1 && errno == EINVAL);
    spec = (struct itimerspec){0};
    CHECK(!timer_settime(t, 0, &spec, &spec) && spec.it_value.tv_sec > 0 &&
          spec.it_interval.tv_sec == 1);
    CHECK(!timer_gettime(t, &current) && !current.it_value.tv_sec && !current.it_value.tv_nsec);
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &spec.it_value));
    spec.it_interval = (struct timespec){0};
    CHECK(!timer_settime(t, TIMER_ABSTIME, &spec, NULL));
    CHECK(!timer_gettime(t, &current) && !current.it_value.tv_sec && !current.it_value.tv_nsec);
    CHECK(timer_getoverrun(t) == 0 && !timer_delete(t));
    CHECK(timer_delete(t) == -1 && errno == EINVAL);

    struct {
        int32_t id;
        int32_t guard;
    } raw = {-1, 1234};
    CHECK(!syscall(SYS_timer_create, CLOCK_BOOTTIME, &event, &raw.id) && raw.guard == 1234);
    CHECK(!syscall(SYS_timer_settime, raw.id, 0, &once, NULL));
    CHECK(!syscall(SYS_timer_gettime, raw.id, &current) && !syscall(SYS_timer_getoverrun, raw.id));
#ifdef __aarch64__
    CHECK(!svc_gettime(raw.id, &current));
#endif
    CHECK(!syscall(SYS_timer_delete, raw.id));
#ifdef __aarch64__
    CHECK(svc_gettime(raw.id, &current) == -EINVAL);
#endif

    for (int clock = CLOCK_PROCESS_CPUTIME_ID; clock <= CLOCK_THREAD_CPUTIME_ID; ++clock) {
        CHECK(!timer_create(clock, &event, &t));
        spec = (struct itimerspec){.it_value = {60, 0}};
        CHECK(!timer_settime(t, 0, &spec, NULL));
        CHECK(!timer_gettime(t, &current) && current.it_value.tv_sec > 0);
        CHECK(!timer_delete(t));
    }

    event.sigev_notify = SIGEV_THREAD;
    event.sigev_value.sival_int = 123;
    event.sigev_notify_function = expired;
    atomic_store(&callbacks, 0);
    atomic_store(&status, 0);
    CHECK(!timer_create(CLOCK_REALTIME, &event, &callback_timer));
    CHECK(!timer_settime(callback_timer, 0, &once, NULL));
    for (int i = 0; i < 1000 && !atomic_load(&status); ++i)
        usleep(2000);
    CHECK(atomic_load(&status) == 1 && atomic_load(&callbacks) == 2);

    // ART reserves SIGUSR1 for its signal catcher. Use an app signal and
    // restore the original calling thread mask after testing both paths.
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    CHECK(!pthread_sigmask(SIG_BLOCK, &set, &old));
    event = (struct sigevent){
        .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR2, .sigev_value.sival_int = 456};
    CHECK(!timer_create(CLOCK_MONOTONIC, &event, &t));
    spec = once;
    spec.it_interval.tv_nsec = 1000;
    CHECK(!timer_settime(t, 0, &spec, NULL));
    usleep(25000);
    siginfo_t info;
    struct timespec timeout = {2, 0};
    CHECK(sigtimedwait(&set, &info, &timeout) == SIGUSR2);
    CHECK(info.si_signo == SIGUSR2 && info.si_code == SI_TIMER && info.si_value.sival_int == 456);
    CHECK(info.si_overrun > 0 && timer_getoverrun(t) == info.si_overrun);
    CHECK(!timer_delete(t));
    struct sigaction action = {.sa_sigaction = on_timer, .sa_flags = SA_SIGINFO}, previous_action;
    CHECK(!sigaction(SIGUSR2, &action, &previous_action));
    CHECK(!pthread_sigmask(SIG_UNBLOCK, &set, NULL));
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_notify_thread_id = gettid();
    event.sigev_value.sival_int = 789;
    delivered = 0;
    CHECK(!timer_create(CLOCK_MONOTONIC, &event, &t));
    CHECK(!timer_settime(t, 0, &once, NULL));
    for (int i = 0; i < 500 && !delivered; ++i)
        usleep(2000);
    CHECK(!timer_delete(t));
    CHECK(!sigaction(SIGUSR2, &previous_action, NULL));
    CHECK(!pthread_sigmask(SIG_SETMASK, &old, NULL));
    CHECK(delivered == 789);
    return NULL;
}
