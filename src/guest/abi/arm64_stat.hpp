#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/stat.h>

namespace artlet::guest {
// Exact Bionic LP64 AArch64 struct stat layout (verified against Android NDK r28b).
struct AArch64Stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t __pad2;
    int64_t st_blocks;
    int64_t st_atim_sec;
    int64_t st_atim_nsec;
    int64_t st_mtim_sec;
    int64_t st_mtim_nsec;
    int64_t st_ctim_sec;
    int64_t st_ctim_nsec;
    uint32_t __unused4;
    uint32_t __unused5;
};

static_assert(sizeof(AArch64Stat) == 128);
static_assert(offsetof(AArch64Stat, st_mode) == 16);
static_assert(offsetof(AArch64Stat, st_size) == 48);
static_assert(offsetof(AArch64Stat, st_atim_sec) == 72);

inline AArch64Stat arm64_stat(const struct stat& s) {
    AArch64Stat out{};
    out.st_dev = uint64_t(s.st_dev);
    out.st_ino = s.st_ino;
    out.st_mode = s.st_mode;
    out.st_nlink = s.st_nlink;
    out.st_uid = s.st_uid;
    out.st_gid = s.st_gid;
    out.st_rdev = uint64_t(s.st_rdev);
    out.st_size = s.st_size;
    out.st_blksize = s.st_blksize;
    out.st_blocks = s.st_blocks;
#ifdef __APPLE__
    const auto at = s.st_atimespec, mt = s.st_mtimespec, ct = s.st_ctimespec;
#else
    const auto at = s.st_atim, mt = s.st_mtim, ct = s.st_ctim;
#endif
    out.st_atim_sec = at.tv_sec;
    out.st_atim_nsec = at.tv_nsec;
    out.st_mtim_sec = mt.tv_sec;
    out.st_mtim_nsec = mt.tv_nsec;
    out.st_ctim_sec = ct.tv_sec;
    out.st_ctim_nsec = ct.tv_nsec;
    return out;
}
}  // namespace artlet::guest
