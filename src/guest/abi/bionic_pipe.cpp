#include "guest/abi/bionic_pipe.hpp"
#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_system.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef __APPLE__
#include <memory>
#include <mutex>
#include <unordered_map>
#endif

namespace artlet::guest::pipes {
namespace {
ssize_t fail(int e) {
    errno = e;
    return -1;
}

#ifdef __APPLE__
// Darwin pipes have no nondestructive peek. A one-way stream lets tee
// leave the source in the kernel, visible to ordinary read/poll/dup.
struct End {
    ino_t inode, pipe_id;
    int mode;
    std::shared_ptr<std::mutex> reader;
};
std::mutex table_mutex;
std::unordered_map<int, End> ends;

End lookup(int fd) {
    std::lock_guard lock(table_mutex);
    auto it = ends.find(fd);
    if (it != ends.end()) {
        struct stat st {};
        if (!::fstat(fd, &st) && S_ISSOCK(st.st_mode) && st.st_ino == it->second.inode)
            return it->second;
        ends.erase(it);  // A host library may have closed and reused this fd.
    }
    return {0, 0, -1, {}};
}

constexpr unsigned nonblock = 2;
int message_flags(unsigned flags) {
    return (flags & nonblock) ? MSG_DONTWAIT : 0;
}

bool acquire(std::unique_lock<std::mutex>& lock, int fd, unsigned flags) {
    if ((flags & nonblock) || (::fcntl(fd, F_GETFL) & O_NONBLOCK)) return lock.try_lock();
    lock.lock();
    return true;
}

ssize_t
transfer(int input, off_t* from, int output, off_t* to, size_t count, unsigned flags, bool copy) {
    if (flags & ~15u) return fail(EINVAL);
    if (!count) return 0;
    const int in_flags = ::fcntl(input, F_GETFL), out_flags = ::fcntl(output, F_GETFL);
    if (in_flags < 0 || out_flags < 0) return -1;
    auto in = lookup(input), out = lookup(output);
    if (in.mode == O_WRONLY || out.mode == O_RDONLY || (in_flags & O_ACCMODE) == O_WRONLY ||
        (out_flags & O_ACCMODE) == O_RDONLY)
        return fail(EBADF);
    if ((in.reader && from) || (out.reader && to)) return fail(ESPIPE);
    // Equal endpoints also reject two ordinary files (both readers null).
    if ((copy && !(in.reader && out.reader)) || (in.reader == out.reader) || (out_flags & O_APPEND))
        return fail(EINVAL);
    if ((from && *from < 0) || (to && *to < 0)) return fail(EINVAL);

    // Keep unaccepted bytes in the source even on EAGAIN, short writes
    // and file-size limits. Never hold the descriptor table during I/O.
    char buf[16384];
    count = std::min(count, sizeof buf);
    std::unique_lock<std::mutex> guard;
    if (in.reader) {
        guard = std::unique_lock(*in.reader, std::defer_lock);
        if (!acquire(guard, input, flags)) return fail(EAGAIN);
    }
    const int options = message_flags(flags);
    bool peek = bool(in.reader);
    off_t pos = 0;
    if (!peek) {
        struct stat st {};
        if (::fstat(input, &st)) return -1;
        peek = S_ISSOCK(st.st_mode);
        if (peek && from) return fail(ESPIPE);
        if (!peek) {
            pos = from ? *from : ::lseek(input, 0, SEEK_CUR);
            if (pos < 0) return -1;
        }
    }
    ssize_t n =
        peek ? ::recv(input, buf, count, MSG_PEEK | options) : ::pread(input, buf, count, pos);
    if (n <= 0) return n;
    ssize_t done;
    if (out.reader)
        done = ::send(output, buf, n, options);
    else if (to)
        done = resource_limits::pwrite(output, buf, n, *to);
    else
        done = resource_limits::write(output, buf, n);
    if (done <= 0 || copy) return done;
    if (to) *to += done;
    if (peek) {
        ssize_t used = 0;
        while (used < done) {
            auto k = ::recv(input, buf, done - used, MSG_DONTWAIT);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            used += k;
        }
    } else if (from)
        *from += done;
    else
        (void)::lseek(input, pos + done, SEEK_SET);
    return done;
}
#endif

ssize_t move_bytes(int input, off_t* from, int output, off_t* to, size_t count, unsigned flags) {
#ifdef __APPLE__
    return transfer(input, from, output, to, count, flags, false);
#else
    auto room = resource_limits::splice_room(output, to);
    if (!room && count) return fail(EFBIG);
    return ::splice(input, from, output, to, std::min<uint64_t>(count, room), flags);
#endif
}

ssize_t copy_bytes(int input, int output, size_t count, unsigned flags) {
#ifdef __APPLE__
    return transfer(input, nullptr, output, nullptr, count, flags, true);
#else
    return ::tee(input, output, count, flags);
#endif
}

ssize_t vector_bytes(int fd, const iovec* vec, size_t n, unsigned flags) {
#ifdef __APPLE__
    if ((flags & ~15u) || n > 1024) return fail(EINVAL);
    if (!n) return 0;
    if (!vec) return fail(EFAULT);
    auto end = lookup(fd);
    if (!end.reader) return fail(EBADF);
    msghdr msg{};
    msg.msg_iov = const_cast<iovec*>(vec);
    msg.msg_iovlen = int(n);
    if (end.mode == O_WRONLY) return ::sendmsg(fd, &msg, message_flags(flags));
    std::unique_lock guard(*end.reader, std::defer_lock);
    if (!acquire(guard, fd, flags)) return fail(EAGAIN);
    return ::recvmsg(fd, &msg, message_flags(flags));
#else
    return ::vmsplice(fd, vec, n, flags);
#endif
}

template <auto Fn>
struct Api;
template <class Result, class... Args, Result (*Fn)(Args...)>
struct Api<Fn> {
    static Result call(Args... args) {
        auto n = Fn(args...);
        if (n < 0) diagnostics::set_host_error(errno);
        return n;
    }
};
}  // namespace

#ifdef __APPLE__
int create(int* fds, int flags) {
    if (!fds) return fail(EFAULT);
    if (flags & ~(2048 | 0x80000)) return fail(EINVAL);
    int pair[2];
    if (resource_limits::socket_pair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
    auto cleanup = [&] {
        int e = errno;
        ::close(pair[0]);
        ::close(pair[1]);
        return int(fail(e));
    };
    if (::shutdown(pair[0], SHUT_WR)) return cleanup();
    struct stat st[2]{};
    for (int i : {0, 1}) {
        int fd = pair[i];
        if (((flags & 2048) && ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0) ||
            ((flags & 0x80000) && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) || ::fstat(fd, &st[i]))
            return cleanup();
    }
    auto reader = std::make_shared<std::mutex>();
    std::lock_guard lock(table_mutex);
    for (int i : {0, 1}) {
        fds[i] = pair[i];
        ends[pair[i]] = {st[i].st_ino, st[0].st_ino, i ? O_WRONLY : O_RDONLY, reader};
    }
    return 0;
}

static int duplicate_to(int fd, int target) {
    return alias(fd, resource_limits::duplicate_to(fd, target));
}
int alias(int source, int target) {
    if (target >= 0 && source != target) {
        std::lock_guard lock(table_mutex);
        if (auto it = ends.find(source); it != ends.end()) {
            auto value = it->second;
            ends[target] = value;
        } else
            ends.erase(target);
    }
    return target;
}
void forget(int fd) {
    std::lock_guard lock(table_mutex);
    ends.erase(fd);
}
int access_mode(int fd) {
    return lookup(fd).mode;
}
void describe(int fd, struct stat& info) {
    auto end = lookup(fd);
    if (!end.reader) return;
    info.st_mode = S_IFIFO | 0600;
    info.st_ino = end.pipe_id;
    info.st_nlink = 1;
    info.st_size = 0;
}
template <class Fn>
static ssize_t receive(int fd, bool empty, Fn fn) {
    auto end = lookup(fd);
    if (!end.reader) return fn();
    if (end.mode != O_RDONLY) return fail(EBADF);
    if (empty) return 0;
    std::unique_lock guard(*end.reader, std::defer_lock);
    if (!acquire(guard, fd, 0)) return fail(EAGAIN);
    return fn();
}
ssize_t read(int fd, void* data, size_t len) {
    return receive(fd, len == 0, [&] { return ::read(fd, data, len); });
}
ssize_t readv(int fd, const iovec* vec, int count) {
    return receive(fd, count == 0, [&] { return session::readv(fd, vec, count); });
}
ssize_t writev(int fd, const iovec* vec, int count) {
    if (access_mode(fd) == O_RDONLY) return fail(EBADF);
    return resource_limits::writev(fd, vec, count);
}
ssize_t write(int fd, const void* data, size_t len) {
    if (access_mode(fd) == O_RDONLY) return fail(EBADF);
    return resource_limits::write(fd, data, len);
}
#endif

long dispatch(uint64_t nr, const uint64_t* a, bool arm64) {
    if (!a) return -EFAULT;
    auto ptr = [&](int i) {
        return bionic_system::data_address(a[i], arm64);
    };
    const int saved = errno;
    ssize_t n;
    switch (nr) {
        case Splice:
            n = move_bytes(int(a[0]), reinterpret_cast<off_t*>(ptr(1)), int(a[2]),
                           reinterpret_cast<off_t*>(ptr(3)), a[4], a[5]);
            break;
        case Tee: n = copy_bytes(int(a[0]), int(a[1]), a[2], a[3]); break;
        case Vmsplice:
            n = vector_bytes(int(a[0]), reinterpret_cast<const iovec*>(ptr(1)), a[2], a[3]);
            break;
        default: return -38;
    }
    long result = n < 0 ? -files::linux_error(errno) : n;
    errno = saved;
    return result;
}
void install(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
#ifdef __APPLE__
    reg("dup2", &Api<duplicate_to>::call);
    reg("readv", &Api<readv>::call);
    reg("writev", &Api<writev>::call);
#endif
    reg("splice", &Api<move_bytes>::call);
    reg("tee", &Api<copy_bytes>::call);
    reg("vmsplice", &Api<vector_bytes>::call);
}
}  // namespace artlet::guest::pipes
