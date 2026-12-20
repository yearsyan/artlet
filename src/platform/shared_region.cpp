#include "platform/shared_region.hpp"
#include "platform/process_metrics.hpp"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

namespace artlet::shared {
namespace {
constexpr int all_prot = PROT_READ | PROT_WRITE | PROT_EXEC;

struct Region {
    size_t size;
    int prot = all_prot;
};

// The Java cleaner closes a different FileDescriptor object. Track the underlying
// object across dup/Parcel, never a numeric fd, and do not keep a writer alive.
std::mutex regions_mu;
std::unordered_map<std::string, Region> regions;

std::string identity(int fd) {
    if (fd < 0) return {};
    struct stat st {};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink) return {};
    return std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino);
}

// Caller holds regions_mu.
Region* find_region(int fd) {
    if (regions.empty()) return nullptr;
    auto it = regions.find(identity(fd));
    if (it == regions.end()) return nullptr;
#ifdef __linux__
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0) return nullptr;
    if (seals & (F_SEAL_FUTURE_WRITE | F_SEAL_WRITE)) it->second.prot &= ~PROT_WRITE;
#endif
    return &it->second;
}
}  // namespace

int create(const char* name, size_t size) {
    if (!size || size > INT64_MAX) { errno = EINVAL; return -1; }
#ifdef __APPLE__
    // POSIX shm rounds st_size to a host page and cannot pass the rewriter's
    // regular-file check. Unlink immediately, keeping a single shared inode.
    (void)name;
    char path[] = "/tmp/artlet-ashmem-XXXXXX";
    int fd = mkstemp(path);
#else
    int fd = memfd_create(name && *name ? name : "artlet-ashmem", MFD_CLOEXEC | MFD_ALLOW_SEALING);
#endif
    if (fd < 0) return -1;
    auto fail = [&] {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    };
#ifdef __APPLE__
    if (unlink(path) || fcntl(fd, F_SETFD, FD_CLOEXEC)) return fail();
#endif
    if (ftruncate(fd, size)) return fail();
#ifdef __linux__
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK)) return fail();
#endif
    auto key = identity(fd);
    if (key.empty()) {
        errno = EIO;
        return fail();
    }
    {
        std::lock_guard lock(regions_mu);
        // Reclaim metadata in batches. Mappings survive the last close without
        // needing a descriptor or any state here.
        static size_t sweep_at = 64;
        if (regions.size() >= sweep_at) {
            std::unordered_set<std::string> live;
            for (int open : metrics::open_descriptors())
                live.insert(identity(open));
            if (live.contains(key)) {
                std::erase_if(regions,
                              [&](const auto& item) { return !live.contains(item.first); });
                sweep_at = regions.size() + 64;
            }
        }
        regions[key] = Region{size};
    }
    return fd;
}

int64_t size(int fd) {
    std::lock_guard lock(regions_mu);
    auto region = find_region(fd);
    return region ? int64_t(region->size) : -1;
}

int protect(int fd, int prot) {
    std::lock_guard lock(regions_mu);
    auto region = find_region(fd);
    if (!region) return EBADF;
    if (prot & ~region->prot) return EINVAL;
#ifdef __linux__
    if ((region->prot & PROT_WRITE) && !(prot & PROT_WRITE) &&
        fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE))
        return errno;
#endif
    region->prot = prot;
    return 0;
}

int check(int fd, int prot, int64_t offset, int64_t count) {
    std::lock_guard lock(regions_mu);
    if (auto region = find_region(fd)) {
        if (prot & ~region->prot) return EPERM;
        if (offset < 0 || count <= 0 || uint64_t(offset) > region->size ||
            uint64_t(count) > region->size - offset) return EINVAL;
    }
    return 0;
}

int seals(int fd) {
    std::lock_guard lock(regions_mu);
    auto region = find_region(fd);
    return region ? 6 | (region->prot & PROT_WRITE ? 0 : 16) : -1;
}
}  // namespace artlet::shared
