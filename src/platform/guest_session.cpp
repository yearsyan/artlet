#include "platform/guest_session.hpp"
#include "platform/process_metrics.hpp"
#include "platform/resource_limits.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>
#ifdef __APPLE__
#include "guest/proc_maps.hpp"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace artlet::session {
namespace {
std::mutex mutex;
State state;
// login_tty must not replace the runtime's console or the ART control channel.
std::atomic<int> standard[3] = {0, 1, 2};
constexpr std::string_view prefix = "/dev/pts/";
struct Terminal {
    int master;
    std::string slave;
    dev_t device;
    bool locked = true;
};
std::map<int, Terminal> terminals;
int controlling = -1;

int fail(int error) {
    errno = error;
    return -1;
}
void detach() {
    controlling = -1;
    state.tty = 0;
    state.foreground = -1;
}
int slave_number(int id) {
    // Linux UNIX98 PTY slaves have major numbers 136..143.
    return ((136 + ((id >> 8) & 7)) << 8) | (id & 255) | ((id >> 11) << 20);
}
void attach(int id) {
    controlling = id;
    state.tty = slave_number(id);
    state.foreground = state.group;
}
std::string path_for(int id) {
    return std::string(prefix) + std::to_string(id);
}

// Master descriptors can be duplicated by libc, the VM or raw syscalls.
// Never retain an extra master: that would prevent hangup on last close.
std::string slave_of(int fd) {
#ifdef __APPLE__
    char path[128]{};
    if (::ioctl(fd, TIOCPTYGNAME, path)) return {};
    return path;
#else
    unsigned id;
    if (::ioctl(fd, TIOCGPTN, &id)) return {};
    return "/dev/pts/" + std::to_string(id);
#endif
}

bool alive(Terminal& term) {
    if (slave_of(term.master) == term.slave) return true;
    for (int fd : metrics::open_descriptors()) {
        struct stat st {};
        if (!::fstat(fd, &st) && S_ISCHR(st.st_mode) && slave_of(fd) == term.slave) {
            term.master = fd;
            return true;
        }
    }
    return false;
}
void reap() {
    int saved = errno;
    for (auto it = terminals.begin(); it != terminals.end();) {
        if (alive(it->second)) {
            ++it;
            continue;
        }
        if (controlling == it->first) detach();
        it = terminals.erase(it);
    }
    errno = saved;
}

int identify(int fd, bool& master) {
    struct stat st {};
    if (::fstat(fd, &st)) return -1;
    if (!S_ISCHR(st.st_mode)) return fail(ENOTTY);
    auto path = slave_of(fd);
    master = !path.empty();
    for (auto& [id, t] : terminals) {
        if (master ? (path == t.slave) : (st.st_rdev == t.device)) return id;
    }
    return fail(ENOTTY);
}
int id_for(std::string_view path) {
    if (path == "/dev/tty") return controlling;
    if (!path.starts_with(prefix)) return -1;
    auto num = path.substr(prefix.size());
    int id = -1;
    auto [end, ec] = std::from_chars(num.data(), num.data() + num.size(), id);
    if (ec != std::errc{} || end != num.data() + num.size() || id < 0 || path_for(id) != path)
        return -1;
    return id;
}
int allocate(int flags) {
    reap();
    int fd = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0) return -1;
    auto discard = [&] {
        auto e = errno;
        ::close(fd);
        return fail(e);
    };
    if (::grantpt(fd) || ::unlockpt(fd)) return discard();
    auto path = slave_of(fd);
    struct stat st {};
    if (path.empty() || ::stat(path.c_str(), &st)) return discard();
    if (((flags & O_CLOEXEC) && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) ||
        ((flags & O_NONBLOCK) && ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0))
        return discard();
    // Access to the provisioned slave remains locked in the guest VFS
    // until the guest calls unlockpt/TIOCSPTLCK.
    int id = 0;
    while (terminals.contains(id))
        ++id;
    terminals.emplace(id, Terminal{fd, std::move(path), st.st_rdev});
    return fd;
}

bool visible(int pid) {
    return pid == 0 || pid == ::getpid();
}
}  // namespace

State snapshot() {
    std::lock_guard guard(mutex);
    if (controlling >= 0) reap();
    return state;
}
void reset() {
    std::lock_guard guard(mutex);
    state = {};
    terminals.clear();
    controlling = -1;
    for (int i = 0; i < 3; ++i) {
        int fd = standard[i].exchange(i);
        if (fd > 2) ::close(fd);
    }
}
int get_group(int pid) {
    return visible(pid) ? snapshot().group : fail(ESRCH);
}
int get_session(int pid) {
    return visible(pid) ? snapshot().sid : fail(ESRCH);
}
int set_group(int pid, int group) {
    if (!visible(pid)) return fail(ESRCH);
    if (group < 0) return fail(EINVAL);
    std::lock_guard guard(mutex);
    int self = ::getpid();
    if (state.sid == self) return fail(EPERM);
    if (!group) group = self;
    if (group != self && group != state.group) return fail(EPERM);
    state.group = group;
    return 0;
}
int create_session() {
    std::lock_guard guard(mutex);
    if (state.group == ::getpid()) return fail(EPERM);
    detach();
    return state.sid = state.group = ::getpid();
}
bool managed(std::string_view path) {
    return path == "/dev/ptmx" || path == "/dev/tty" || path == "/dev/pts" ||
           path.starts_with(prefix);
}
int device_number(std::string_view path) {
    if (path == "/dev/ptmx") return 0x502;
    if (path == "/dev/tty") return 0x500;
    int id = id_for(path);
    return id < 0 ? 0 : slave_number(id);
}
int node(std::string_view path, vfs::Node& out) {
    std::lock_guard guard(mutex);
    reap();
    if (path == "/dev/pts") {
        out.mode = S_IFDIR | 0755;
        for (auto& [id, t] : terminals)
            out.children.push_back({std::to_string(id), S_IFCHR | 0620});
    } else if (path == "/dev/ptmx" || path == "/dev/tty")
        out.mode = S_IFCHR | 0666;
    else if (terminals.contains(id_for(path)))
        out.mode = S_IFCHR | 0620;
    else
        return ENOENT;
    return 0;
}
int open_device(std::string_view path, int flags) {
    std::lock_guard guard(mutex);
    if (flags & O_DIRECTORY) return fail(ENOTDIR);
    if ((flags & O_CREAT) && (flags & O_EXCL)) return fail(EEXIST);
    if (path == "/dev/ptmx") return allocate(flags);
    reap();
    int id = id_for(path);
    auto it = terminals.find(id);
    if (it == terminals.end()) return fail(path == "/dev/tty" ? ENXIO : ENOENT);
    if (it->second.locked) return fail(EIO);
    int fd = ::open(it->second.slave.c_str(),
                    (flags & (O_ACCMODE | O_NONBLOCK | O_CLOEXEC)) | O_NOCTTY | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st {};
    if (::fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != it->second.device) {
        ::close(fd);
        return fail(ENXIO);
    }
    if (!(flags & O_NOCTTY) && state.sid == ::getpid() && controlling < 0) attach(id);
    return fd;
}
std::string terminal_name(int fd) {
    std::lock_guard guard(mutex);
    if (terminals.empty()) return {};
    int saved = errno;
    bool master = false;
    int id = identify(descriptor(fd), master);
    errno = saved;
    if (id < 0) return {};
    return master ? "/dev/ptmx" : path_for(id);
}
int master_id(int fd) {
    std::lock_guard guard(mutex);
    bool master = false;
    int id = identify(descriptor(fd), master);
    if (id < 0) return -1;
    return master ? id : fail(ENOTTY);
}

bool control_request(unsigned req) {
    switch (req) {
        case 0x540e:
        case 0x540f:
        case 0x5410:
        case 0x5422:
        case 0x5429:
        case 0x80045430:
        case 0x40045431:
        case 0x5441:  // TIOCGPTPEER
        case 0x80045439: return true;
        default: return false;
    }
}
int control(int fd, unsigned req, void* arg) {
    if (req == 0x5441) {
        // Reopen through the guest namespace, including the virtual lock
        // and descriptor limits. This ioctl takes flags by value.
        int id = master_id(fd);
        if (id < 0) return -1;
        int flags = int(reinterpret_cast<uintptr_t>(arg));
        if ((flags & 3) == 3 || (flags & ~(3 | 256 | 2048 | 0x80000))) return fail(EINVAL);
        int host = flags & 3;
        if (flags & 256) host |= O_NOCTTY;
        if (flags & 2048) host |= O_NONBLOCK;
        if (flags & 0x80000) host |= O_CLOEXEC;
        return vfs::open_at(AT_FDCWD, path_for(id).c_str(), host, 0);
    }
    std::lock_guard guard(mutex);
    bool master = false;
    int id = identify(descriptor(fd), master);
    if (id < 0) return -1;
    auto word = static_cast<int*>(arg);
    if (req != 0x540e && req != 0x5422 && !word) return fail(EFAULT);
    switch (req) {
        case 0x80045430:  // TIOCGPTN
        case 0x40045431:  // TIOCSPTLCK
        case 0x80045439:  // TIOCGPTLCK
            if (!master) return fail(ENOTTY);
            if (req == 0x80045430)
                *word = id;
            else if (req == 0x40045431)
                terminals.at(id).locked = (*word != 0);
            else
                *word = terminals.at(id).locked;
            return 0;
        case 0x540e:  // TIOCSCTTY
            if (state.sid != ::getpid() || (controlling >= 0 && controlling != id))
                return fail(EPERM);
            attach(id);
            return 0;
        case 0x5422:  // TIOCNOTTY
            if (id != controlling) return fail(ENOTTY);
            detach();
            return 0;
    }
    if (id != controlling) {
        if (master && req == 0x540f) {
            *word = 0;
            return 0;
        }
        return fail(ENOTTY);
    }
    switch (req) {
        case 0x540f: *word = state.foreground; return 0;
        case 0x5410:
            if (*word < 0) return fail(EINVAL);
            if (*word != state.group) return fail(EPERM);
            state.foreground = *word;
            return 0;
        case 0x5429: *word = state.sid; return 0;
        default: return fail(ENOTTY);
    }
}
int login(int fd) {
    std::lock_guard guard(mutex);
    bool master = false;
    int id = identify(descriptor(fd), master);
    if (id < 0) return -1;
    if (master) return fail(ENOTTY);
    int self = ::getpid();
    if ((state.sid != self && state.group == self) || (controlling >= 0 && controlling != id))
        return fail(EPERM);
    int copy[3];
    for (int i = 0; i < 3; ++i) {
        copy[i] = resource_limits::accept_fd(::fcntl(descriptor(fd), F_DUPFD_CLOEXEC, 3));
        if (copy[i] < 0) {
            int error = errno;
            while (i-- > 0)
                ::close(copy[i]);
            return fail(error);
        }
    }
    state.sid = state.group = self;
    attach(id);
    for (int i = 0; i < 3; ++i) {
        int old = standard[i].exchange(copy[i]);
        if (old > 2) ::close(old);
    }
    if (fd > 2) ::close(fd);
    return 0;
}
int descriptor(int fd) {
    return unsigned(fd) < 3 ? standard[fd].load() : fd;
}
int replace_standard(int fd, int target) {
    std::lock_guard guard(mutex);
    if (fd == target) return descriptor(fd) < 0 ? fail(EBADF) : fd;
    int copy = resource_limits::accept_fd(::fcntl(descriptor(fd), F_DUPFD_CLOEXEC, 3));
    if (copy < 0) return -1;
    int old = standard[target].exchange(copy);
    if (old > 2) ::close(old);
    return target;
}

int poll(pollfd* fds, nfds_t count, int timeout) {
    if (!fds || !count || (descriptor(0) == 0 && descriptor(1) == 1 && descriptor(2) == 2))
        return ::poll(fds, count, timeout);
    if (count > resource_limits::open_max() || count > 1048576) return fail(EINVAL);
    std::vector<pollfd> native(fds, fds + count);
    int invalid = 0;
    for (auto& item : native) {
        int fd = descriptor(item.fd);
        if (item.fd >= 0 && fd < 0) ++invalid;
        item.fd = fd;
    }
    int rc = ::poll(native.data(), count, invalid ? 0 : timeout);
    if (rc < 0) return rc;
    for (nfds_t i = 0; i < count; ++i)
        fds[i].revents = fds[i].fd >= 0 && native[i].fd < 0 ? POLLNVAL : native[i].revents;
    return rc + invalid;
}
#ifdef __APPLE__
namespace {
bool mach_copy_checked(void* out, const void* in, size_t bytes, bool check_in, bool check_out) {
    if (!bytes) return true;
    // Hold mapping_mutex across both the logical 4 KiB permission check and the
    // Mach copy so a concurrent guest mprotect/munmap cannot race on a widened
    // 16 KiB host page.
    std::lock_guard vm_lock(guest::procfs::mapping_mutex());
    if (check_in && !guest::procfs::allows_access(in, bytes, /*write=*/false)) return false;
    if (check_out && !guest::procfs::allows_access(out, bytes, /*write=*/true)) return false;
    mach_vm_size_t copied = 0;
    return mach_vm_read_overwrite(mach_task_self(), reinterpret_cast<mach_vm_address_t>(in),
                                  bytes, reinterpret_cast<mach_vm_address_t>(out), &copied)
               == KERN_SUCCESS && copied == bytes;
}
}  // namespace
#endif

bool copy_from_guest(void* out, const void* in, size_t bytes) {
    if (!bytes) return true;
#ifdef __APPLE__
    return mach_copy_checked(out, in, bytes, /*check_in=*/true, /*check_out=*/false);
#else
    iovec src{const_cast<void*>(in), bytes}, dst{out, bytes};
    return ::process_vm_readv(getpid(), &dst, 1, &src, 1, 0) == static_cast<ssize_t>(bytes);
#endif
}

bool copy_to_guest(void* out, const void* in, size_t bytes) {
    if (!bytes) return true;
#ifdef __APPLE__
    return mach_copy_checked(out, in, bytes, /*check_in=*/false, /*check_out=*/true);
#else
    iovec src{const_cast<void*>(in), bytes}, dst{out, bytes};
    return ::process_vm_writev(getpid(), &src, 1, &dst, 1, 0) == static_cast<ssize_t>(bytes);
#endif
}

ssize_t read_selfv(pid_t pid, const iovec* local, size_t local_count, const iovec* remote,
                   size_t remote_count, unsigned long flags) {
    // The guest has no authority over other host processes, even under the same UID.
    if (pid != getpid()) return fail(EPERM);
#ifdef __APPLE__
    if (flags || local_count > IOV_MAX || remote_count > IOV_MAX) return fail(EINVAL);
    if (!local_count || !remote_count) return 0;
    // Snapshot both lists before writing. A destination may overlap the descriptors.
    std::vector<iovec> dst(local_count), src(remote_count);
    if (!copy_from_guest(dst.data(), local, local_count * sizeof(iovec)) ||
        !copy_from_guest(src.data(), remote, remote_count * sizeof(iovec))) return fail(EFAULT);
    auto valid = [](const std::vector<iovec>& list) {
        size_t total = 0;
        for (const auto& v : list) {
            if (v.iov_len > SSIZE_MAX - total) return false;
            total += v.iov_len;
        }
        return true;
    };
    if (!valid(dst) || !valid(src)) return fail(EINVAL);
    size_t i = 0, j = 0, in = 0, out = 0;
    ssize_t copied = 0;
    while (i < local_count && j < remote_count) {
        if (out == dst[i].iov_len) { ++i; out = 0; continue; }
        if (in == src[j].iov_len) { ++j; in = 0; continue; }
        const auto count = std::min(dst[i].iov_len - out, src[j].iov_len - in);
        const auto from = reinterpret_cast<uintptr_t>(src[j].iov_base);
        const auto to = reinterpret_cast<uintptr_t>(dst[i].iov_base);
        if (from > UINTPTR_MAX - src[j].iov_len || to > UINTPTR_MAX - dst[i].iov_len ||
            !mach_copy_checked(reinterpret_cast<void*>(to + out),
                               reinterpret_cast<const void*>(from + in), count,
                               /*check_in=*/true, /*check_out=*/true))
            return copied ? copied : fail(EFAULT);
        copied += count;
        in += count;
        out += count;
    }
    return copied;
#else
    return ::process_vm_readv(getpid(), local, local_count, remote, remote_count, flags);
#endif
}

ssize_t readv(int fd, const iovec* data, int count) {
    return ::readv(descriptor(fd), data, count);
}
int close_fd(int fd) {
    if (unsigned(fd) < 3 && descriptor(fd) != fd) fd = standard[fd].exchange(-1);
    return ::close(fd);
}
ssize_t read(int fd, void* out, size_t size) {
    return ::read(descriptor(fd), out, size);
}
ssize_t write(int fd, const void* in, size_t size) {
    return resource_limits::write(descriptor(fd), in, size);
}
}  // namespace artlet::session
