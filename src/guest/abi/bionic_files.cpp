#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_pipe.hpp"
#include "guest/abi/bionic_accounts.hpp"
#include "guest/abi/bionic_system.hpp"
#include "platform/app_paths.hpp"
#include "platform/file_policy.hpp"

#include <cerrno>
#include <cstring>
#include <string>
#include <sys/xattr.h>
#include <unistd.h>
#ifdef __APPLE__
#include "guest/rewriter/platform.hpp"
#else
#include <sys/sysmacros.h>
#endif

namespace artlet::guest::files {
int linux_error(int e) {
#ifdef __APPLE__
    if (e == ENOATTR || e == ENODATA) return 61;
    if (e == EOVERFLOW) return 75;
    return a64::darwin_to_linux_errno(e);
#else
    return e;
#endif
}

namespace {
struct Stamp {
    int64_t seconds;
    uint32_t nanos, pad;
};
struct StatxData {
    uint32_t mask, block_size;
    uint64_t attributes;
    uint32_t links, uid, gid;
    uint16_t mode, pad;
    uint64_t ino, size, blocks, attributes_mask;
    Stamp access, birth, change, modify;
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t reserved[14];
};
static_assert(sizeof(StatxData) == 256 && offsetof(StatxData, access) == 64);

long statx_at(int fd, const char* path, int flags, unsigned mask, void* out, vfs::Source source) {
    constexpr int nofollow = 0x100, empty = 0x1000, sync = 0x6000;
    if ((flags & ~(nofollow | 0x800 | empty | sync)) || (flags & sync) == sync ||
        (mask & 0x80000000u))
        return -EINVAL;
    if (!out || (!path && !(flags & empty))) return -EFAULT;
    if (fd == -100) fd = AT_FDCWD;
    struct stat st {};
    if ((flags & empty) && (!path || !*path) && fd != AT_FDCWD) {
        if (vfs::stat_fd(fd, &st)) return -linux_error(errno);
#ifdef __APPLE__
        pipes::describe(fd, st);
#endif
    } else {
        if ((flags & empty) && (!path || !*path)) path = ".";
        if (vfs::stat_at(fd, path, &st, flags & nofollow ? AT_SYMLINK_NOFOLLOW : 0, source))
            return -linux_error(errno);
    }
    StatxData data{};
    data.mask = 0x7ff;  // STATX_BASIC_STATS, no synthetic birth time or mount ID.
    data.block_size = st.st_blksize;
    data.links = st.st_nlink;
    data.uid = st.st_uid;
    data.gid = st.st_gid;
    data.mode = st.st_mode;
    data.ino = st.st_ino;
    data.size = st.st_size;
    data.blocks = st.st_blocks;
    auto stamp = [](timespec t) {
        return Stamp{t.tv_sec, uint32_t(t.tv_nsec), 0};
    };
#ifdef __APPLE__
    data.access = stamp(st.st_atimespec);
    data.change = stamp(st.st_ctimespec);
    data.modify = stamp(st.st_mtimespec);
#else
    data.access = stamp(st.st_atim);
    data.change = stamp(st.st_ctim);
    data.modify = stamp(st.st_mtim);
#endif
    data.rdev_major = major(st.st_rdev);
    data.rdev_minor = minor(st.st_rdev);
    data.dev_major = major(st.st_dev);
    data.dev_minor = minor(st.st_dev);
    std::memcpy(out, &data, sizeof(data));
    return 0;
}

// Attribute names outside this namespace belong to the host. Only expose the
// virtual policy label and private user.* values on writable guest files.
constexpr std::string_view prefix = "user.artlet.";
constexpr std::string_view selinux = "security.selinux";
constexpr int no_data = 61;
struct OwnedFd {
    int fd = -1;
    ~OwnedFd() {
        if (fd >= 0) ::close(fd);
    }
};

long emit(std::string_view value, void* out, size_t n) {
    if (!n) return value.size();
    if (n < value.size()) return -ERANGE;
    if (!out && !value.empty()) return -EFAULT;
    if (!value.empty()) std::memcpy(out, value.data(), value.size());
    return value.size();
}

long attributes(uint64_t nr,
                int fd,
                const char* path,
                const char* name,
                void* data,
                size_t size,
                int flags,
                vfs::Source source) {
    bool by_fd = (nr - Set) % 3 == 2, nofollow = (nr - Set) % 3 == 1;
    auto op = nr - (nr - Set) % 3;
    if (!by_fd && !path) return -EFAULT;
    if (op != List && !name) return -EFAULT;
    if (op == Set && (flags & ~3)) return -EINVAL;
    struct stat st {};
    int rc = by_fd ? vfs::stat_fd(fd, &st)
                   : vfs::stat_at(AT_FDCWD, path, &st, nofollow ? AT_SYMLINK_NOFOLLOW : 0, source);
    if (rc) return -linux_error(errno);
    auto location = by_fd ? vfs::detail::descriptor_name(fd) : vfs::guest_name(path);
    std::string_view key = name ? name : "";
    if (op != List && key == selinux) {
        if (op != Get) return -EPERM;
        auto label = vfs::policy::label(location);
        if (label.empty()) return -no_data;
        return emit(std::string(label) + '\0', data, size);
    }
    if (op != List && (!key.starts_with("user.") || key.size() == 5))
        return op == Get ? -no_data : -EPERM;
    if (key.size() > 255) return -ERANGE;

    std::string names;
    if (op == List && !vfs::policy::label(location).empty()) {
        names += selinux;
        names += '\0';
    }
    // Recheck the descriptor identity and write mount even for reads. Files
    // from a runtime pack, VFS temporary backing files and devices have no
    // guest-writable attributes.
    OwnedFd opened;
    if (!by_fd && S_ISREG(st.st_mode) && !vfs::managed(path)) {
        opened.fd = vfs::open_at(AT_FDCWD, path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW, 0, source);
        fd = opened.fd;
    }
    if (!S_ISREG(st.st_mode) || fd < 0 || !vfs::paths::installed() ||
        vfs::paths::readable_file_path(fd, true).empty()) {
        if (op == List) return emit(names, data, size);
        return op == Get ? -no_data : -EPERM;
    }
    if (op == List) {
        std::vector<char> raw(65536);
#ifdef __APPLE__
        auto count = flistxattr(fd, raw.data(), raw.size(), 0);
#else
        auto count = flistxattr(fd, raw.data(), raw.size());
#endif
        if (count < 0 && linux_error(errno) != 95) return -linux_error(errno);
        for (ssize_t pos = 0; pos < count;) {
            std::string_view item(raw.data() + pos);
            if (item.starts_with(prefix)) {
                names += "user.";
                names += item.substr(prefix.size());
                names += '\0';
            }
            pos += item.size() + 1;
        }
        return emit(names, data, size);
    }
    if (size && !data) return -EFAULT;
    std::string storage = std::string(prefix) + std::string(key.substr(5));
    if (storage.size() > 255) return -ERANGE;
    auto* attr = storage.c_str();
    long value;
#ifdef __APPLE__
    int options = (flags & 1 ? XATTR_CREATE : 0) | (flags & 2 ? XATTR_REPLACE : 0);
    if (op == Get)
        value = fgetxattr(fd, attr, size ? data : nullptr, size, 0, 0);
    else if (op == Set)
        value = fsetxattr(fd, attr, data, size, 0, options);
    else
        value = fremovexattr(fd, attr, 0);
#else
    if (op == Get)
        value = fgetxattr(fd, attr, data, size);
    else if (op == Set)
        value = fsetxattr(fd, attr, data, size, flags);
    else
        value = fremovexattr(fd, attr);
#endif
    return value < 0 ? -linux_error(errno) : value;
}
}  // namespace

long dispatch(uint64_t nr, const uint64_t* args, bool arm64, vfs::Source source) {
    struct Restore {
        int saved = errno;
        ~Restore() { errno = saved; }
    } restore;
    if (!args) return -EFAULT;
    auto ptr = [&](int i) {
        return reinterpret_cast<char*>(bionic_system::data_address(args[i], arm64));
    };
    if (nr == SymlinkAt) {
        int fd = int(args[1]) == -100 ? AT_FDCWD : int(args[1]);
        return vfs::paths::symlinkat(ptr(0), fd, ptr(2)) ? -linux_error(errno) : 0;
    }
    if (nr == MakeNodeAt) {
        unsigned mode = unsigned(args[2]);
        if ((mode & 0170000) != 0010000) return -EPERM;  // Only Linux S_IFIFO.
        int fd = int(args[0]) == -100 ? AT_FDCWD : int(args[0]);
        return vfs::paths::mkfifoat(fd, ptr(1), mode) ? -linux_error(errno) : 0;
    }
    if (nr == Statx) return statx_at(int(args[0]), ptr(1), int(args[2]), args[3], ptr(4), source);
    if (nr == Groups) return process::supplementary_groups(int(args[0]), ptr(1));
    if (nr < Set || nr > FRemove) return -38;
    if (nr >= List && nr <= FList)
        return attributes(nr, int(args[0]), ptr(0), nullptr, ptr(1), args[2], 0, source);
    return attributes(nr, int(args[0]), ptr(0), ptr(1), nr < Remove ? ptr(2) : nullptr,
                      nr < Remove ? args[3] : 0, nr <= FSet ? int(args[4]) : 0, source);
}
}  // namespace artlet::guest::files
