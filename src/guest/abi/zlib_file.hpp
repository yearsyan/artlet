#pragma once

#include "platform/virtual_files.hpp"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace artlet::guest {

// gzdopen takes ownership only on success. Keep path lookup and creation in
// the same VFS as open(2), but let the backend's own zlib manage the stream.
template<class OpenFd>
auto open_guest_gzip(const char* path, const char* mode, OpenFd open_fd)
    -> decltype(open_fd(0, mode)) {
    char access = 0;
    int flags = 0;
    bool exclusive = false, transparent = false;
    for (const char* p = mode; p && *p; ++p) {
        switch (*p) {
            case 'r': case 'w': case 'a': access = *p; break;
            case '+': errno = EINVAL; return nullptr;
            case 'e': flags |= O_CLOEXEC; break;
            case 'x': exclusive = true; break;
            case 'T': transparent = true; break;
        }
    }
    if (!path || !access || (access == 'r' && transparent)) {
        errno = EINVAL;
        return nullptr;
    }
    if (access == 'r') {
        flags |= O_RDONLY;
    } else {
        flags |= O_WRONLY | O_CREAT | (access == 'a' ? O_APPEND : O_TRUNC);
        if (exclusive) flags |= O_EXCL;
    }

    int fd = vfs::open_at(AT_FDCWD, path, flags, 0666);
    if (fd < 0) return nullptr;
    auto file = open_fd(fd, mode);
    if (!file) {
        int saved = errno;
        ::close(fd);
        errno = saved;
    }
    return file;
}

}  // namespace artlet::guest
