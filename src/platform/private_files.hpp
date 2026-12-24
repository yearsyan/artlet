#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::platform {

inline int open_private_subdir(int parent_fd, const char* name, bool create, bool require_0700) {
    if (create && ::mkdirat(parent_fd, name, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    int fd = ::openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ::close(fd);
        errno = ENOTDIR;
        return -1;
    }
    if (require_0700 && (st.st_mode & 0777) != 0700) {
        ::close(fd);
        errno = EACCES;
        return -1;
    }
    return fd;
}

inline bool write_atomic_0600(int dir_fd, const char* target_name, const char* tmp_prefix,
                              const uint8_t* data, size_t len, bool do_fsync) {
    static std::atomic<uint64_t> seq{0};
    const long pid = static_cast<long>(::getpid());
    char tmp_name[128];
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::snprintf(tmp_name, sizeof(tmp_name), "%s%ld-%llu.tmp", tmp_prefix, pid,
                      static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));
        fd = ::openat(dir_fd, tmp_name, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return false;
    bool ok = (::fchmod(fd, 0600) == 0);
    size_t written = 0;
    while (ok && written < len) {
        ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && do_fsync) {
        ok = (::fsync(fd) == 0);
    }
    int saved_err = errno;
    if (::close(fd) != 0 && ok) {
        ok = false;
        saved_err = errno;
    }
    if (!ok) {
        ::unlinkat(dir_fd, tmp_name, 0);
        errno = saved_err;
        return false;
    }
    if (::renameat(dir_fd, tmp_name, dir_fd, target_name) != 0) {
        saved_err = errno;
        ::unlinkat(dir_fd, tmp_name, 0);
        errno = saved_err;
        return false;
    }
    return true;
}

}  // namespace artlet::platform
