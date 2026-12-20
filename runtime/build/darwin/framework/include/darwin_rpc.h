// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>

namespace android::darwin {

inline int configure(int fd) {
    if (fd >= 0 && (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
                    fcntl(fd, F_SETFL, O_NONBLOCK) < 0)) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

inline int socketPair(int* fds) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) return -1;
    if (configure(fds[0]) < 0) {
        close(fds[1]);
        return -1;
    }
    if (configure(fds[1]) < 0) {
        close(fds[0]);
        return -1;
    }
    return 0;
}

}  // namespace android::darwin
