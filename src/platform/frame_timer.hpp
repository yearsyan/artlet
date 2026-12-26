#pragma once

#include "platform/pal.hpp"

#include <algorithm>
#include <cerrno>
#include <unistd.h>
#if defined(__linux__)
#include <sys/timerfd.h>
#else
#include <fcntl.h>
#include <sys/event.h>
#endif

namespace artlet::pal {

// One independent, pollable one-shot per Looper. Never drain another
// consumer's wakeup descriptor, even when sharing a display clock.
inline int create_frame_timer() {
    int fd;
#if defined(__linux__)
    fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
#else
    // A kqueue is itself readable while a timer event is pending. Give the
    // Looper the descriptor directly, just as we do with timerfd on Linux.
    fd = ::kqueue();
    if (fd >= 0 && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        ::close(fd);
        fd = -1;
    }
#endif
    return fd;
}

inline bool arm_frame_timer(int fd, int64_t target_ns) {
    if (target_ns <= 0 || fd < 0) return false;
    int result;
#if defined(__linux__)
    constexpr int64_t kNanosPerSec = 1'000'000'000LL;
    struct itimerspec its {};
    its.it_value.tv_sec = static_cast<time_t>(target_ns / kNanosPerSec);
    its.it_value.tv_nsec = static_cast<long>(target_ns % kNanosPerSec);
    do {
        result = ::timerfd_settime(fd, TFD_TIMER_ABSTIME, &its, nullptr);
    } while (result < 0 && errno == EINTR);
#else
    // Replacing this single one-shot also cancels a previous target. Keep the
    // timeline in CLOCK_MONOTONIC, independent of the Mach uptime epoch.
    const int64_t delay = std::max<int64_t>(1, target_ns - pal::host_monotonic_ns());
    struct kevent event {};
    EV_SET(&event, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, delay,
           nullptr);
    do {
        result = ::kevent(fd, &event, 1, nullptr, 0, nullptr);
    } while (result < 0 && errno == EINTR);
#endif
    return result == 0;
}

inline void drain_frame_timer(int fd) {
    if (fd < 0) return;
#if defined(__linux__)
    uint64_t exp = 0;
    while (true) {
        ssize_t n = ::read(fd, &exp, sizeof(exp));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
    }
#else
    struct kevent event {};
    const struct timespec poll {};
    while (::kevent(fd, nullptr, 0, &event, 1, &poll) < 0 && errno == EINTR) {}
#endif
}

}  // namespace artlet::pal
