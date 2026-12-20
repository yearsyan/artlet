// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private to libutils::Looper. Preserve AOSP's sequence numbers across descriptor reuse.
#include <sys/event.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdint>
#include <cerrno>
#include <algorithm>

namespace android {

enum {
    EPOLLIN = 1, EPOLLOUT = 2, EPOLLERR = 4, EPOLLHUP = 8,
    EPOLL_CTL_ADD = 1, EPOLL_CTL_MOD = 2, EPOLL_CTL_DEL = 3,
    EPOLL_CLOEXEC = 1,
};
struct epoll_event {
    uint32_t events;
    struct { uint64_t u64; } data;
};

inline int epoll_create1(int) {
    int fd = kqueue();
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

inline int epoll_ctl(int queue, int op, int fd, const epoll_event* event) {
    const auto mask = op == EPOLL_CTL_DEL ? 0u : event->events;
    for (auto filter : {EVFILT_READ, EVFILT_WRITE}) {
        const bool add = (mask & (filter == EVFILT_READ ? EPOLLIN : EPOLLOUT)) != 0;
        if (!add && op == EPOLL_CTL_ADD) continue;
        struct kevent change;
        EV_SET(&change, fd, filter, add ? EV_ADD | EV_ENABLE : EV_DELETE, 0, 0,
               add ? reinterpret_cast<void*>(event->data.u64) : nullptr);
        if (kevent(queue, &change, 1, nullptr, 0, nullptr) < 0 && (add || errno != ENOENT))
            return -1;
    }
    return 0;
}

inline int epoll_wait(int queue, epoll_event* output, int capacity, int ms) {
    struct kevent events[32];
    timespec timeout{ms / 1000, (ms % 1000) * 1000000L};
    const int n = kevent(queue, nullptr, 0, events, std::min(capacity, 32),
                         ms < 0 ? nullptr : &timeout);
    if (n <= 0) return n;
    int count = 0;
    for (int i = 0; i < n; ++i) {
        auto seq = reinterpret_cast<uintptr_t>(events[i].udata);
        int slot = 0;
        while (slot < count && output[slot].data.u64 != seq) ++slot;
        if (slot == count) output[count++] = {0, {seq}};
        auto& mask = output[slot].events;
        mask |= events[i].filter == EVFILT_READ ? EPOLLIN : EPOLLOUT;
        if (events[i].flags & EV_EOF) mask |= EPOLLHUP;
        if (events[i].flags & EV_ERROR) mask |= EPOLLERR;
    }
    return count;
}

}  // namespace android
