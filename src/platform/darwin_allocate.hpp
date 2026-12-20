#pragma once

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::darwin {

// Darwin allocates from physical EOF. Never shrink a file or change its
// current seek offset when reserving space for an Android caller.
inline int allocate_file(int fd, int mode, off_t offset, off_t length) {
    constexpr int keep_size = 1;  // Linux FALLOC_FL_KEEP_SIZE
    auto fail = [](int e) {
        errno = e;
        return -1;
    };
    if (offset < 0 || length <= 0) return fail(EINVAL);
    if (offset > INT64_MAX - length) return fail(EFBIG);
    if (mode & ~keep_size) return fail(EOPNOTSUPP);
    struct stat st {};
    if (fd <= STDERR_FILENO || fstat(fd, &st) || !S_ISREG(st.st_mode)) return fail(EBADF);
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY) return fail(EBADF);
    const off_t end = offset + length;
    const off_t allocated = st.st_blocks * 512;
    if (end > allocated) {
        fstore_t store{};
        store.fst_flags = F_ALLOCATEALL;
#ifdef F_ALLOCATEPERSIST
        if (mode & keep_size) store.fst_flags |= F_ALLOCATEPERSIST;
#endif
        store.fst_posmode = F_PEOFPOSMODE;
        store.fst_length = end - allocated;
        if (fcntl(fd, F_PREALLOCATE, &store) < 0) return -1;
    }
    if (mode & keep_size) return 0;
    if (fstat(fd, &st) < 0) return -1;
    return st.st_size < end ? ftruncate(fd, end) : 0;
}

}  // namespace artlet::darwin
