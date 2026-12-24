#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <limits.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace artlet::resource_limits {
namespace {
// getrlimit is also used to check whether a page is writable. Have the kernel
// perform the copy so inaccessible guest buffers report EFAULT without taking
// down the hosting process or temporarily changing any page permissions.
bool copy_limit(void* to, const void* from, bool output) {
#if defined(__APPLE__)
    (void)output;
    mach_vm_size_t copied = 0;
    return mach_vm_read_overwrite(mach_task_self(), reinterpret_cast<mach_vm_address_t>(from),
                                  sizeof(Limit), reinterpret_cast<mach_vm_address_t>(to),
                                  &copied) == KERN_SUCCESS && copied == sizeof(Limit);
#else
    iovec src{const_cast<void*>(from), sizeof(Limit)}, dst{to, sizeof(Limit)};
    const auto copied = output ? ::process_vm_writev(getpid(), &src, 1, &dst, 1, 0)
                               : ::process_vm_readv(getpid(), &dst, 1, &src, 1, 0);
    return copied == sizeof(Limit);
#endif
}

constexpr auto inf = UINT64_MAX;
constexpr unsigned nofile = 7;
constexpr unsigned rlimit_nice = 13;
struct Resource {
    const char* name;
    const char* unit;
    Limit initial;
};
// Guest policy. Never apply a guest setrlimit to the process hosting ART.
// Keep the order of asm-generic/resource.h on both hosts.
constexpr Resource resources[] = {
    {"Max cpu time", "seconds", {inf, inf}},
    {"Max file size", "bytes", {inf, inf}},
    {"Max data size", "bytes", {inf, inf}},
    {"Max stack size", "bytes", {8u << 20, inf}},
    {"Max core file size", "bytes", {0, 0}},
    {"Max resident set", "bytes", {inf, inf}},
    {"Max processes", "processes", {32768, 32768}},
    {"Max open files", "files", {32768, 32768}},
    {"Max locked memory", "bytes", {64u << 10, 64u << 10}},
    {"Max address space", "bytes", {inf, inf}},
    {"Max file locks", "locks", {inf, inf}},
    {"Max pending signals", "signals", {32768, 32768}},
    {"Max msgqueue size", "bytes", {819200, 819200}},
    // Android init sets RLIMIT_NICE to 40, allowing nice values down to -20.
    {"Max nice priority", "", {40, 40}},
    {"Max realtime priority", "", {0, 0}},
    {"Max realtime timeout", "us", {inf, inf}},
};
constexpr auto defaults = [] {
    std::array<Limit, std::size(resources)> values{};
    for (size_t i = 0; i < values.size(); ++i)
        values[i] = resources[i].initial;
    return values;
}();
std::mutex mu;
auto values = defaults;
std::atomic<uint64_t> descriptors{defaults[nofile].soft};
std::atomic<uint64_t> max_file{inf};
std::atomic<uint64_t> nice_limit{defaults[rlimit_nice].soft};

std::string number(uint64_t n) {
    return n == inf ? "unlimited" : std::to_string(n);
}
}  // namespace

void reset() {
    std::lock_guard guard(mu);
    values = defaults;
    max_file.store(inf);
    descriptors.store(values[nofile].soft);
    nice_limit.store(values[rlimit_nice].soft);
}

long update(int pid, int key, const Limit* next, Limit* prior) {
    if (pid < 0 || unsigned(key) >= values.size()) return -EINVAL;
    if (pid && pid != getpid()) return -EPERM;
    std::lock_guard guard(mu);
    const auto old = values[key];
    if (next) {
        Limit request;
        if (!copy_limit(&request, next, false)) return -EFAULT;
        if (request.soft > request.hard) return -EINVAL;
        if (request.hard > old.hard) return -EPERM;
        values[key] = request;
        if (key == nofile) descriptors.store(request.soft);
        if (key == 1) max_file.store(request.soft);
        if (key == rlimit_nice) nice_limit.store(request.soft);
    }
    if (prior && !copy_limit(prior, &old, true)) return -EFAULT;
    return 0;
}

std::string describe() {
    std::lock_guard guard(mu);
    std::string result =
        "Limit                     Soft Limit           Hard Limit           Units\n";
    for (size_t i = 0; i < values.size(); ++i) {
        char line[128];
        std::snprintf(line, sizeof(line), "%-25s %-20s %-20s %s\n", resources[i].name,
                      number(values[i].soft).c_str(), number(values[i].hard).c_str(),
                      resources[i].unit);
        result += line;
    }
    return result;
}

uint64_t open_max() {
    return descriptors.load(std::memory_order_relaxed);
}

int minimum_nice() {
    // Linux encodes the highest permitted priority as 20 - RLIMIT_NICE.
    return 20 - static_cast<int>(nice_limit.load(std::memory_order_relaxed));
}

// Preflight destructive opens and blocking FIFO opens when a guest lowered
// NOFILE. Check the lowest available descriptor, not the number of open files.
bool can_open() {
    auto limit = open_max();
    if (limit >= defaults[nofile].soft) return true;
    if (limit) {
        int probe = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (probe < 0) return false;
        ::close(probe);
        if (uint64_t(probe) < limit) return true;
    }
    errno = EMFILE;
    return false;
}

int accept_fd(int fd) {
    if (fd < 0 || uint64_t(fd) < open_max()) return fd;
    // Walking through parent FDs can temporarily occupy a lower number.
    int flags = fcntl(fd, F_GETFD);
    int low = flags == -1 ? -1 : fcntl(fd, (flags & FD_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    ::close(fd);
    if (low >= 0 && uint64_t(low) < open_max()) return low;
    if (low >= 0) ::close(low);
    errno = EMFILE;
    return -1;
}

int duplicate(int fd) {
    return accept_fd(::dup(session::descriptor(fd)));
}

int duplicate_to(int fd, int target) {
    if (fd != target && uint64_t(target) >= open_max()) {
        errno = EBADF;
        return -1;
    }
    if (unsigned(target) < 3 && session::descriptor(target) != target)
        return session::replace_standard(fd, target);
    return ::dup2(session::descriptor(fd), target);
}

int control(int fd, int cmd, long arg) {
    fd = session::descriptor(fd);
    if (cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC) return ::fcntl(fd, cmd, arg);
    if (uint64_t(arg) >= open_max()) {
        errno = EINVAL;
        return -1;
    }
    int copy = ::fcntl(fd, cmd, arg);
    if (copy < 0 || uint64_t(copy) < open_max()) return copy;
    ::close(copy);
    errno = EMFILE;
    return -1;
}

namespace {
int publish_pair(int* out, const int (&fds)[2]) {
    auto limit = open_max();
    if (uint64_t(fds[0]) >= limit || uint64_t(fds[1]) >= limit) {
        ::close(fds[0]);
        ::close(fds[1]);
        errno = EMFILE;
        return -1;
    }
    out[0] = fds[0];
    out[1] = fds[1];
    return 0;
}
}  // namespace

int make_pipe(int* out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    int fds[2];
    if (::pipe(fds)) return -1;
    return publish_pair(out, fds);
}

int make_pipe2(int* out, int flags) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    int fds[2];
#ifdef __linux__
    if (::pipe2(fds, flags)) return -1;
#else
    // Linux guest O_NONBLOCK and O_CLOEXEC.
    if (flags & ~(2048 | 0x80000)) {
        errno = EINVAL;
        return -1;
    }
    if (::pipe(fds)) return -1;
    for (int fd : fds) {
        if (((flags & 2048) && ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0) ||
            ((flags & 0x80000) && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)) {
            int error = errno;
            ::close(fds[0]);
            ::close(fds[1]);
            errno = error;
            return -1;
        }
    }
#endif
    return publish_pair(out, fds);
}

int make_socket(int domain, int type, int protocol) {
    return accept_fd(::socket(domain, type, protocol));
}

int socket_pair(int domain, int type, int protocol, int* out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    int fds[2];
    if (::socketpair(domain, type, protocol, fds)) return -1;
    return publish_pair(out, fds);
}

int accept_connection(int listener, sockaddr* address, socklen_t* size) {
    if (!can_open()) return -1;
    return accept_fd(::accept(listener, address, size));
}

#ifdef __linux__
int accept_flags(int listener, sockaddr* address, socklen_t* size, int flags) {
    if (!can_open()) return -1;
    return accept_fd(::accept4(listener, address, size, flags));
}
#endif

namespace {
// FSIZE constrains regular files, not pipes, terminals or sockets. Avoid
// extra host calls on the default unlimited path.
uint64_t room(int fd, off_t offset) {
    auto limit = max_file.load(std::memory_order_relaxed);
    if (limit == inf) return inf;
    struct stat st {};
    if (::fstat(fd, &st) || !S_ISREG(st.st_mode)) return inf;
    int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY) return inf;
    if (flags & O_APPEND)
        offset = st.st_size;
    else if (offset < 0)
        offset = ::lseek(fd, 0, SEEK_CUR);
    if (offset < 0) return inf;
    return limit > uint64_t(offset) ? limit - offset : 0;
}
int too_large() {
    errno = EFBIG;
    return -1;
}
}  // namespace

uint64_t splice_room(int fd, const off_t* offset) {
    if (max_file.load(std::memory_order_relaxed) == inf) return inf;
    return room(fd, offset ? *offset : -1);
}

ssize_t write(int fd, const void* data, size_t length) {
    auto available = room(fd, -1);
    if (!available && length) return too_large();
    return ::write(fd, data, std::min<uint64_t>(length, available));
}

ssize_t pwrite(int fd, const void* data, size_t length, off_t offset) {
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    auto available = room(fd, offset);
    if (!available && length) return too_large();
    return ::pwrite(fd, data, std::min<uint64_t>(length, available), offset);
}

ssize_t writev(int fd, const iovec* data, int count) {
    fd = session::descriptor(fd);
    auto available = room(fd, -1);
    if (available == inf || !data || count <= 0 || count > IOV_MAX)
        return ::writev(fd, data, count);
    for (int i = 0; i < count; ++i) {
        if (data[i].iov_len > available) {
            if (!available) {
                for (int j = 0; j < i; ++j)
                    if (data[j].iov_len) return ::writev(fd, data, i);
                return too_large();
            }
            std::vector<iovec> head(data, data + i + 1);
            head.back().iov_len = available;
            return ::writev(fd, head.data(), i + 1);
        }
        available -= data[i].iov_len;
    }
    return ::writev(fd, data, count);
}

int truncate_fd(int fd, off_t length) {
    auto limit = max_file.load(std::memory_order_relaxed);
    if (length >= 0 && uint64_t(length) > limit) {
        struct stat st {};
        if (!::fstat(fd, &st) && S_ISREG(st.st_mode) && length > st.st_size) return too_large();
    }
    return ::ftruncate(fd, length);
}
}  // namespace artlet::resource_limits
