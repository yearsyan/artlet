#include "guest/proc_maps.hpp"
#include "guest/abi/arm64_libc.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/arm64_stat.hpp"
#include "platform/darwin_allocate.hpp"
#include "platform/virtual_files.hpp"
#include "platform/app_paths.hpp"
#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_pipe.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"
#include "platform/pal.hpp"
#include "guest/rewriter/platform.hpp"
#include "guest/shell_hooks.hpp"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>
#include <utime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace artlet::guest::a64 {
namespace {
std::string fonts;
std::string path(uint64_t raw) {
    if (!raw) return {};
    std::string s = reinterpret_cast<const char*>(raw);
    if (!fonts.empty() && (s.starts_with("/system/fonts/") || s == "/system/etc/fonts.xml" ||
        s == "/system/etc/font_fallback.xml")) return fonts + "/" + s.substr(s.rfind('/') + 1);
    if (!fonts.empty() && s == "/system/fonts") return fonts;
    return s;
}

int linux_errno(int e) {
    return darwin_to_linux_errno(e);
}

bool result(Registers& r, int64_t rc) {
    if (rc < 0) guest_errno = linux_errno(errno);
    r.x[0] = rc;
    return true;
}
int dirfd_host(uint64_t fd) { return int(fd) == -100 ? AT_FDCWD : int(fd); }

using darwin::allocate_file;

int open_flags(int flags) {
    int host = flags & 3;
    if (flags & 64) host |= O_CREAT;
    if (flags & 128) host |= O_EXCL;
    if (flags & 256) host |= O_NOCTTY;
    if (flags & 512) host |= O_TRUNC;
    if (flags & 1024) host |= O_APPEND;
    if (flags & 2048) host |= O_NONBLOCK;
    if (flags & 0x4000) host |= O_DIRECTORY;
    if (flags & 0x8000) host |= O_NOFOLLOW;
    if (flags & 0x80000) host |= O_CLOEXEC;
    return host;
}

// Darwin has different field widths and order from the LP64 bionic structs.
struct AndroidStatFs {
    uint64_t type, block_size, blocks, free, available, files, files_free;
    uint64_t id, name_length, fragment_size, flags, spare[4];
};
struct AndroidStatVfs {
    uint64_t block_size, fragment_size, blocks, free, available, files, files_free;
    uint64_t files_available, id, flags, name_length;
    uint32_t reserved[6];
};
static_assert(sizeof(AndroidStatFs) == 120 && sizeof(AndroidStatVfs) == 112);

struct AndroidDirent {
    uint64_t inode;
    int64_t offset;
    uint16_t size;
    uint8_t type;
    char name[256];
};

// A readable pipe integrates with both the Android main Looper and kqueue.
// The dispatch source owns its write end through cancellation.
struct Timer {
    dispatch_source_t source;
    int fd, writer;
    clockid_t clock;
    int64_t deadline_ns = 0;  // 0 = disarmed
    int64_t interval_ns = 0;
    static void fire(void* ctx) {
        auto* t = static_cast<Timer*>(ctx);
        uint64_t one = 1;
        (void)write(t->writer, &one, sizeof(one));
    }
    static void release(void* ctx) {
        auto* t = static_cast<Timer*>(ctx);
        close(t->writer);
        delete t;
    }
};
std::mutex timers_mu;
std::unordered_map<int, Timer*> timers;
std::atomic<uint32_t> active_timers{0};

bool valid_timespec(const timespec& ts) {
    return ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L;
}

int64_t saturating_ns(const timespec& ts) {
    constexpr int64_t kMaxSec = (INT64_MAX - 999999999LL) / 1000000000LL;
    if (ts.tv_sec >= kMaxSec) return INT64_MAX;
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

void write_timer_remaining(const Timer* t, timespec out[2]) {
    out[0] = {0, 0};
    out[1] = {0, 0};
    if (t->deadline_ns <= 0) return;
    timespec now{};
    clock_gettime(t->clock, &now);
    const int64_t now_ns = saturating_ns(now);
    int64_t rem = 0;
    if (t->deadline_ns > now_ns) {
        rem = t->deadline_ns - now_ns;
    } else if (t->interval_ns > 0) {
        const int64_t elapsed = now_ns - t->deadline_ns;
        rem = t->interval_ns - (elapsed % t->interval_ns);
    } else {
        return;
    }
    out[0] = {static_cast<time_t>(t->interval_ns / 1000000000LL),
              static_cast<long>(t->interval_ns % 1000000000LL)};
    out[1] = {static_cast<time_t>(rem / 1000000000LL),
              static_cast<long>(rem % 1000000000LL)};
}

bool timer_create(Registers& r, std::string&) {
    constexpr uint64_t kTfdNonblock = 0x800;
    constexpr uint64_t kTfdCloexec = 0x80000;
    clockid_t clock = CLOCK_MONOTONIC;
    switch (static_cast<int>(r.x[0])) {
        case 0: case 8: clock = CLOCK_REALTIME; break;   // CLOCK_REALTIME / CLOCK_REALTIME_ALARM
        case 1: case 7: case 9: clock = CLOCK_MONOTONIC; break;  // MONOTONIC / BOOTTIME / BOOTTIME_ALARM
        default: errno = EINVAL; return result(r, -1);
    }
    if (r.x[1] & ~(kTfdNonblock | kTfdCloexec)) {
        errno = EINVAL;
        return result(r, -1);
    }
    int fds[2];
    if (::pipe(fds)) return result(r, -1);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    if (r.x[1] & kTfdCloexec) fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    if (r.x[1] & kTfdNonblock) fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETNOSIGPIPE, 1);
    auto source = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT,
                                          dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    auto* t = new Timer{source, fds[0], fds[1], clock, 0, 0};
    dispatch_set_context(source, t);
    dispatch_source_set_event_handler_f(source, Timer::fire);
    dispatch_source_set_cancel_handler_f(source, Timer::release);
    dispatch_source_set_timer(source, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    dispatch_resume(source);
    std::lock_guard lock(timers_mu);
    timers[t->fd] = t;
    active_timers.fetch_add(1, std::memory_order_release);
    return result(r, t->fd);
}

bool timer_set(Registers& r, std::string&) {
    if (r.x[1] & ~3ULL) { errno = EINVAL; return result(r, -1); }
    auto* spec = reinterpret_cast<const timespec*>(r.x[2]);
    if (!spec) { errno = EFAULT; return result(r, -1); }
    if (!valid_timespec(spec[0]) || !valid_timespec(spec[1])) {
        errno = EINVAL;
        return result(r, -1);
    }
    std::lock_guard lock(timers_mu);
    auto it = timers.find(int(r.x[0]));
    if (it == timers.end()) { errno = EINVAL; return result(r, -1); }
    auto* t = it->second;
    if (auto* old_out = reinterpret_cast<timespec*>(r.x[3])) {
        write_timer_remaining(t, old_out);
    }
    // Disarm first and drain any stale expiration bytes before re-arming (Linux semantics).
    dispatch_source_set_timer(t->source, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    const int prev_fl = fcntl(t->fd, F_GETFL);
    if (prev_fl >= 0) {
        if (!(prev_fl & O_NONBLOCK)) fcntl(t->fd, F_SETFL, prev_fl | O_NONBLOCK);
        uint64_t sink[8];
        while (::read(t->fd, sink, sizeof(sink)) > 0) {}
        if (!(prev_fl & O_NONBLOCK)) fcntl(t->fd, F_SETFL, prev_fl);
    }
    const int64_t interval = saturating_ns(spec[0]);
    const int64_t val = saturating_ns(spec[1]);
    dispatch_time_t next = DISPATCH_TIME_FOREVER;
    if (val > 0) {
        timespec now{};
        clock_gettime(t->clock, &now);
        const int64_t now_ns = saturating_ns(now);
        int64_t delay = val;
        if (r.x[1] & 1) {  // TFD_TIMER_ABSTIME
            delay = val > now_ns ? (val - now_ns) : 0;
            t->deadline_ns = val;
        } else {
            t->deadline_ns = (val >= INT64_MAX - now_ns) ? INT64_MAX : (now_ns + val);
        }
        t->interval_ns = interval;
        next = dispatch_time(DISPATCH_TIME_NOW, delay);
    } else {
        t->deadline_ns = 0;
        t->interval_ns = 0;
    }
    dispatch_source_set_timer(t->source, next, interval > 0 ? uint64_t(interval) : DISPATCH_TIME_FOREVER, 0);
    return result(r, 0);
}

bool timer_get(Registers& r, std::string&) {
    auto* out = reinterpret_cast<timespec*>(r.x[1]);
    if (!out) { errno = EFAULT; return result(r, -1); }
    std::lock_guard lock(timers_mu);
    auto it = timers.find(int(r.x[0]));
    if (it == timers.end()) { errno = EINVAL; return result(r, -1); }
    write_timer_remaining(it->second, out);
    return result(r, 0);
}

struct DirStream {
    DIR* dir = nullptr;
    bool has_pending = false;
    uint64_t ino = 0;
    int64_t off = 0;
    uint8_t type = 0;
    std::string name;
};
std::mutex dir_streams_mu;
std::unordered_map<int, DirStream> dir_streams;
std::atomic<uint32_t> active_dir_streams{0};

void forget_dir_stream(int fd) {
    if (active_dir_streams.load(std::memory_order_acquire) == 0) return;
    DIR* dir_to_close = nullptr;
    {
        std::lock_guard lock(dir_streams_mu);
        if (auto it = dir_streams.find(fd); it != dir_streams.end()) {
            dir_to_close = it->second.dir;
            dir_streams.erase(it);
            active_dir_streams.fetch_sub(1, std::memory_order_release);
        }
    }
    if (dir_to_close) ::closedir(dir_to_close);
}

int64_t do_getdents64(int fd, void* buf, size_t count) {
    if (!buf) { errno = EFAULT; return -1; }
    if (count < 24) { errno = EINVAL; return -1; }
    struct stat st{};
    if (::fstat(fd, &st) < 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }

    active_dir_streams.fetch_add(1, std::memory_order_acq_rel);
    bool created_stream = false;
    std::lock_guard lock(dir_streams_mu);
    auto it = dir_streams.find(fd);
    if (it == dir_streams.end()) {
        const int dup_fd = ::dup(fd);
        if (dup_fd < 0) {
            active_dir_streams.fetch_sub(1, std::memory_order_release);
            return -1;
        }
        ::fcntl(dup_fd, F_SETFD, FD_CLOEXEC);
        DIR* dir = ::fdopendir(dup_fd);
        if (!dir) {
            const int saved = errno;
            ::close(dup_fd);
            active_dir_streams.fetch_sub(1, std::memory_order_release);
            errno = saved;
            return -1;
        }
        it = dir_streams.emplace(fd, DirStream{dir, false, 0, 0, 0, {}}).first;
        created_stream = true;
    }
    if (!created_stream) active_dir_streams.fetch_sub(1, std::memory_order_release);
    DirStream& stream = it->second;
    auto* out = static_cast<uint8_t*>(buf);
    size_t written = 0;
    auto emit_entry = [&](uint64_t ino, int64_t off, uint8_t type, const char* name, size_t name_len) -> bool {
        const size_t reclen = (19 + name_len + 1 + 7) & ~size_t{7};
        if (written + reclen > count) return false;
        uint8_t* p = out + written;
        std::memset(p, 0, reclen);
        std::memcpy(p, &ino, 8);
        std::memcpy(p + 8, &off, 8);
        const uint16_t rec16 = static_cast<uint16_t>(reclen);
        std::memcpy(p + 16, &rec16, 2);
        p[18] = type;
        std::memcpy(p + 19, name, name_len + 1);
        written += reclen;
        return true;
    };
    if (stream.has_pending) {
        if (!emit_entry(stream.ino, stream.off, stream.type, stream.name.c_str(), stream.name.size())) {
            errno = EINVAL;
            return -1;
        }
        stream.has_pending = false;
    }
    for (;;) {
        errno = 0;
        struct dirent* ent = ::readdir(stream.dir);
        if (!ent) {
            if (errno && written == 0) return -1;
            break;
        }
        const size_t nlen = std::strlen(ent->d_name);
        if (!emit_entry(ent->d_ino, static_cast<int64_t>(ent->d_seekoff), ent->d_type, ent->d_name, nlen)) {
            if (written == 0) {
                errno = EINVAL;
                return -1;
            }
            stream.has_pending = true;
            stream.ino = ent->d_ino;
            stream.off = static_cast<int64_t>(ent->d_seekoff);
            stream.type = ent->d_type;
            stream.name.assign(ent->d_name, nlen);
            break;
        }
    }
    return static_cast<int64_t>(written);
}

// Keep the 64-bit counter in userspace and a single readiness token in a
// socketpair. poll/kqueue can watch the public fd without draining the count.
struct EventCounter {
    std::mutex mu;
    uint64_t count = 0;
    int peer = -1;
    bool semaphore = false;
    bool closed = false;
    std::condition_variable wake;
    ~EventCounter() { if (peer >= 0) close(peer); }
};
constexpr int kCounterBitLimit = 8192;
std::array<std::atomic<uint64_t>, kCounterBitLimit / 64> counter_fd_bits{};
std::atomic<uint32_t> counter_high_count{0};
std::mutex counters_mu;
std::unordered_map<int, std::shared_ptr<EventCounter>> counters;

bool maybe_event_fd(int fd) noexcept {
    if (fd < 0) return false;
    if (fd < kCounterBitLimit) {
        return (counter_fd_bits[fd >> 6].load(std::memory_order_acquire) &
                (uint64_t{1} << (fd & 63))) != 0;
    }
    return counter_high_count.load(std::memory_order_acquire) != 0;
}

void mark_event_fd(int fd, bool present) noexcept {
    if (fd < 0) return;
    if (fd < kCounterBitLimit) {
        const uint64_t bit = uint64_t{1} << (fd & 63);
        if (present) {
            counter_fd_bits[fd >> 6].fetch_or(bit, std::memory_order_release);
        } else {
            counter_fd_bits[fd >> 6].fetch_and(~bit, std::memory_order_release);
        }
    } else if (present) {
        counter_high_count.fetch_add(1, std::memory_order_release);
    } else {
        counter_high_count.fetch_sub(1, std::memory_order_release);
    }
}

bool event_create(Registers& r, std::string&) {
    constexpr unsigned semaphore = 1, nonblock = 2048, cloexec = 0x80000;
    const unsigned flags = r.x[1];
    if (flags & ~(semaphore | nonblock | cloexec)) { errno = EINVAL; return result(r, -1); }
    auto counter = std::make_shared<EventCounter>();
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return result(r, -1);
    counter->peer = pair[1];
    counter->count = unsigned(r.x[0]);
    counter->semaphore = flags & semaphore;
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    if (flags & nonblock) fcntl(pair[0], F_SETFL, O_NONBLOCK);
    if (flags & cloexec) fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    if (counter->count && write(pair[1], "!", 1) != 1) {
        int error = errno;
        close(pair[0]);
        errno = error;
        return result(r, -1);
    }
    {
        std::lock_guard lock(counters_mu);
        counters.emplace(pair[0], counter);
        mark_event_fd(pair[0], true);
    }
    return result(r, pair[0]);
}

bool transfer(Registers& r, bool writing) {
    const int fd = int(r.x[0]);
    void* data = reinterpret_cast<void*>(r.x[1]);
    std::shared_ptr<EventCounter> counter;
    if (maybe_event_fd(fd)) {
        std::lock_guard lock(counters_mu);
        auto it = counters.find(fd);
        if (it != counters.end()) counter = it->second;
    }
    if (!counter) {
        return result(r, writing ? pipes::write(session::descriptor(fd), data, r.x[2])
                                 : pipes::read(session::descriptor(fd), data, r.x[2]));
    }
    if (r.x[2] < 8 || !data) { errno = data ? EINVAL : EFAULT; return result(r, -1); }
    uint64_t value = 0;
    if (writing) std::memcpy(&value, data, sizeof(value));
    if (value == UINT64_MAX) { errno = EINVAL; return result(r, -1); }
    std::unique_lock lock(counter->mu);
    if (counter->closed) { errno = EBADF; return result(r, -1); }
    while (!counter->closed && (writing ? counter->count > UINT64_MAX - 1 - value : !counter->count)) {
        if (fcntl(fd, F_GETFL) & O_NONBLOCK) { errno = EAGAIN; return result(r, -1); }
        counter->wake.wait(lock);
    }
    if (counter->closed) { errno = EBADF; return result(r, -1); }
    if (writing) {
        if (value && !counter->count && write(counter->peer, "!", 1) < 0) return result(r, -1);
        counter->count += value;
    } else {
        value = counter->semaphore ? 1 : counter->count;
        char token;
        if (counter->count == value && read(fd, &token, 1) < 0) return result(r, -1);
        counter->count -= value;
        std::memcpy(data, &value, sizeof(value));
    }
    counter->wake.notify_all();
    return result(r, sizeof(value));
}

// The public socket only carries a readiness token. Route bionic's helpers
// through the same counter as read/write and the raw guest syscalls.
bool event_transfer(Registers& r, bool writing) {
    uint64_t value = r.x[1];
    Registers io{};
    io.x[0] = r.x[0];
    io.x[1] = writing ? reinterpret_cast<uintptr_t>(&value) : r.x[1];
    io.x[2] = sizeof(value);
    transfer(io, writing);
    if (io.x[0] == sizeof(value)) {
        r.x[0] = 0;
    } else {
        if (io.x[0] != UINT64_MAX) guest_errno = EINVAL;
        r.x[0] = UINT64_MAX;
    }
    return true;
}

bool open_fd(Registers& r, bool at, vfs::Source source = vfs::Source::Native) {
    const auto name = path(r.x[at]);
    return result(r, vfs::open_at(at ? dirfd_host(r.x[0]) : AT_FDCWD, name.c_str(),
                                  open_flags(int(r.x[at + 1])), int(r.x[at + 2]) & 0777, source));
}

int alias_fd(int source, int target) {
    update_local_socket_alias(source, target);
    return pipes::alias(source, target);
}

bool close_fd(Registers& r, std::string&) {
    int fd = int(r.x[0]);
    if (fd >= 0 && fd <= STDERR_FILENO && session::descriptor(fd) != fd)
        return result(r, session::close_fd(fd));
    if (fd <= STDERR_FILENO) { errno = EBADF; return result(r,-1); }
    if (maybe_event_fd(fd)) {
        // Mark closed and notify waiters under counters_mu -> counter->mu before
        // removing the registry entry and closing the fd so concurrent transfers
        // never miss closure or fall through to raw readiness-socket I/O.
        std::lock_guard lock(counters_mu);
        if (auto it = counters.find(fd); it != counters.end()) {
            auto closing = std::move(it->second);
            {
                std::lock_guard clock(closing->mu);
                closing->closed = true;
                closing->wake.notify_all();
            }
            counters.erase(it);
            mark_event_fd(fd, false);
        }
    }
    if (active_timers.load(std::memory_order_acquire) != 0) {
        dispatch_source_t source = nullptr;
        {
            std::lock_guard lock(timers_mu);
            if (auto it = timers.find(fd); it != timers.end()) {
                source = it->second->source;
                timers.erase(it);
                active_timers.fetch_sub(1, std::memory_order_release);
            }
        }
        if (source) {
            dispatch_source_cancel(source);
            dispatch_release(source);
        }
    }
    forget_dir_stream(fd);
    pipes::forget(fd);
    update_local_socket_alias(-1, fd);
    return result(r, close(fd));
}

struct EpollEvent {
    uint32_t events, pad;
    uint64_t data;
};

bool do_epoll_ctl(Registers& r) {
    const int queue = int(r.x[0]), op = int(r.x[1]), fd = int(r.x[2]);
    if (op < 1 || op > 3) { errno = EINVAL; return result(r,-1); }
    const auto e = op == 2 ? EpollEvent{} : *reinterpret_cast<EpollEvent*>(r.x[3]);
    int flags = EV_ADD | EV_ENABLE;
    if (e.events & 0x80000000) flags |= EV_CLEAR;
    if (e.events & 0x40000000) flags |= EV_DISPATCH;
    for (int filter : {EVFILT_READ, EVFILT_WRITE}) {
        bool enable = (e.events & (filter == EVFILT_READ ? 0x2001 : 4));
        if (!enable && op == 1) continue;
        struct kevent change;
        EV_SET(&change, fd, filter, enable ? flags : EV_DELETE, 0, 0, reinterpret_cast<void*>(e.data));
        if (kevent(queue, &change, 1, nullptr, 0, nullptr) == -1 &&
            (enable || (errno != ENOENT && errno != EBADF))) return result(r,-1);
    }
    return result(r,0);
}

bool do_epoll_wait(Registers& r) {
    struct kevent events[64];
    int ms = int(r.x[3]), max = std::min(64,int(r.x[2]));
    if (max <= 0) { errno = EINVAL; return result(r,-1); }
    timespec timeout{ms/1000, ms%1000 * 1000000L};
    int n = kevent(int(r.x[0]),nullptr,0,events,max,ms < 0 ? nullptr : &timeout);
    if (n <= 0) return result(r,n);
    auto* out = reinterpret_cast<EpollEvent*>(r.x[1]);
    uintptr_t descriptors[64];
    int count = 0;
    for (int i = 0; i < n; ++i) {
        auto& e = events[i];
        uint32_t flags = e.filter == EVFILT_READ ? 1 : 4;
        if (e.flags & EV_EOF) flags |= 16 | 8192;
        if (e.flags & EV_ERROR) flags |= 8;
        int j = 0;
        while (j < count && descriptors[j] != e.ident) ++j;
        if (j < count) {
            out[j].events |= flags;
        } else {
            descriptors[count] = e.ident;
            out[count++] = {flags, 0, uintptr_t(e.udata)};
        }
    }
    return result(r,count);
}

bool do_statfs(Registers& r, bool fd, bool vfs) {
    if (!r.x[1] || (!fd && !r.x[0])) { errno = EFAULT; return result(r, -1); }
    struct statfs s{};
    auto file = fd ? std::string{} : artlet::vfs::paths::resolve(AT_FDCWD, path(r.x[0]).c_str());
    int rc = fd ? fstatfs(int(r.x[0]), &s) : file.empty() ? -1 : statfs(file.c_str(), &s);
    if (rc) return result(r, rc);
    uint64_t id;
    static_assert(sizeof(id) == sizeof(s.f_fsid));
    std::memcpy(&id, &s.f_fsid, sizeof(id));
    uint64_t flags = (s.f_flags & MNT_RDONLY ? 1 : 0) | (s.f_flags & MNT_NOSUID ? 2 : 0)
            | (s.f_flags & MNT_NODEV ? 4 : 0) | (s.f_flags & MNT_NOEXEC ? 8 : 0)
            | (s.f_flags & MNT_SYNCHRONOUS ? 16 : 0);
    if (vfs) {
        *reinterpret_cast<AndroidStatVfs*>(r.x[1]) =
            {s.f_bsize, s.f_bsize, s.f_blocks, s.f_bfree, s.f_bavail, s.f_files, s.f_ffree,
             s.f_ffree, id, flags, NAME_MAX, {}};
    } else {
        *reinterpret_cast<AndroidStatFs*>(r.x[1]) =
            {s.f_type, s.f_bsize, s.f_blocks, s.f_bfree, s.f_bavail, s.f_files, s.f_ffree,
             id, NAME_MAX, s.f_bsize, flags, {}};
    }
    return result(r, 0);
}

bool do_stat_common(Registers& r,
                    bool is_fstat,
                    bool is_lstat,
                    bool is_at,
                    vfs::Source source = vfs::Source::Native) {
    struct stat s{};
    int rc = 0;
    if (is_fstat) {
        rc = vfs::stat_fd(int(r.x[0]), &s);
        if (!rc) pipes::describe(int(r.x[0]), s);
    } else {
        auto name = path(r.x[is_at]);
        rc = vfs::stat_at(is_at ? dirfd_host(r.x[0]) : AT_FDCWD, name.c_str(), &s,
                          is_lstat || (is_at && (r.x[3] & 256)) ? AT_SYMLINK_NOFOLLOW : 0, source);
    }
    if (!rc) *reinterpret_cast<AArch64Stat*>(r.x[is_at + 1]) = arm64_stat(s);
    return result(r, rc);
}

bool do_faccessat(Registers& r,
                  bool at,
                  bool with_flags,
                  vfs::Source source = vfs::Source::Native) {
    const auto name = path(r.x[at]);
    const int flags = (at && with_flags && (r.x[3] & 256)) ? AT_SYMLINK_NOFOLLOW : 0;
    return result(r, vfs::access_at(at ? dirfd_host(r.x[0]) : AT_FDCWD, name.c_str(),
                                    int(r.x[at + 1]), flags, source));
}

bool do_pipe2(Registers& r) {
    return result(r, pipes::create(reinterpret_cast<int*>(r.x[0]), int(r.x[1])));
}
}  // namespace

int darwin_to_linux_errno(int e) {
    switch (e) {
        case EDEADLK: return 35;
        case EAGAIN: return 11;
        case EINPROGRESS: return 115;
        case EALREADY: return 114;
        case ENOTSOCK: return 88;
        case EDESTADDRREQ: return 89;
        case EMSGSIZE: return 90;
        case EPROTOTYPE: return 91;
        case ENOPROTOOPT: return 92;
        case EPROTONOSUPPORT: return 93;
        case ESOCKTNOSUPPORT: return 94;
        case ENOTSUP: return 95;
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
        case EOPNOTSUPP: return 95;
#endif
        case EAFNOSUPPORT: return 97;
        case EADDRINUSE: return 98;
        case EADDRNOTAVAIL: return 99;
        case ENETDOWN: return 100;
        case ENETUNREACH: return 101;
        case ENETRESET: return 102;
        case ECONNABORTED: return 103;
        case ECONNRESET: return 104;
        case ENOBUFS: return 105;
        case EISCONN: return 106;
        case ENOTCONN: return 107;
        case ESHUTDOWN: return 108;
        case ETIMEDOUT: return 110;
        case ECONNREFUSED: return 111;
        case ELOOP: return 40;
        case ENAMETOOLONG: return 36;
        case EHOSTDOWN: return 112;
        case EHOSTUNREACH: return 113;
        case ENOTEMPTY: return 39;
        case ENOSYS: return 38;
        case EOVERFLOW: return 75;
        case ECANCELED: return 125;
        default: return e;
    }
}

bool do_epoll_pwait2(Registers& r) {
    const auto* tmo = reinterpret_cast<const timespec*>(r.x[3]);
    int timeout_ms = -1;
    if (tmo) {
        if (!valid_timespec(*tmo)) { errno = EINVAL; return result(r, -1); }
        const int64_t ms = static_cast<int64_t>(tmo->tv_sec) * 1000 + (tmo->tv_nsec + 999999) / 1000000;
        timeout_ms = ms > INT32_MAX ? INT32_MAX : static_cast<int>(ms);
    }
    Registers tmp = r;
    tmp.x[3] = static_cast<uint64_t>(static_cast<int64_t>(timeout_ms));
    const bool ok = do_epoll_wait(tmp);
    r.x[0] = tmp.x[0];
    return ok;
}

bool do_ioctl(Registers& r) {
    const int fd = int(r.x[0]);
    const unsigned long req = r.x[1];
    void* arg = reinterpret_cast<void*>(r.x[2]);
    if (req == 0x5421) return result(r, ioctl(fd, FIONBIO, arg));
    if (req == 0x541b) return result(r, ioctl(fd, FIONREAD, arg));
    if (req == 0x5451) return result(r, fcntl(fd, F_SETFD, FD_CLOEXEC));
    if (req == 0x5450) return result(r, fcntl(fd, F_SETFD, 0));
    if ((req >= 0x5401 && req <= 0x5404) || session::control_request(unsigned(req))) {
        r.x[0] = diagnostics::terminal_ioctl(fd, unsigned(req), arg);
        return true;
    }
    if (req == 0x5413) return result(r, ioctl(session::descriptor(fd), TIOCGWINSZ, arg));
    if (req == 0x5414) return result(r, ioctl(session::descriptor(fd), TIOCSWINSZ, arg));
    errno = ENOTTY;
    return result(r, -1);
}

bool do_memfd_create(Registers& r) {
    if (!r.x[0]) { errno = EFAULT; return result(r, -1); }
    if (r.x[1] & ~(1u | 2u | 8u | 16u)) { errno = EINVAL; return result(r, -1); }
    char tmpl[] = "/tmp/artlet-memfd-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    if (fd >= 0) {
        ::unlink(tmpl);
        if (r.x[1] & 1u) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return result(r, fd);
}

bool do_fcntl(Registers& r) {
    int fd = session::descriptor(int(r.x[0])), arg = int(r.x[2]);
    switch (int(r.x[1])) {
        case 0: return result(r, alias_fd(fd, resource_limits::control(fd, F_DUPFD, arg)));
        case 1: return result(r, fcntl(fd, F_GETFD));
        case 2: return result(r, fcntl(fd, F_SETFD, arg));
        case 3: {
            int flags = fcntl(fd, F_GETFL);
            int mode = pipes::access_mode(fd);
            if (flags >= 0 && mode >= 0) flags = (flags & ~O_ACCMODE) | mode;
            return result(r, flags < 0 ? -1 : (flags & 3) | ((flags & O_NONBLOCK) ? 2048 : 0));
        }
        case 4: return result(r, fcntl(fd, F_SETFL, open_flags(arg)));
        case 5: case 6: case 7: { // F_GETLK / F_SETLK / F_SETLKW
            // Android arm64 uses the Linux LP64 struct flock. Both the
            // field order and the lock type numbers differ on Darwin.
            struct GuestLock {
                int16_t type, whence;
                int64_t start, length;
                int32_t pid;
            };
            static_assert(sizeof(GuestLock) == 32);
            auto* lock = reinterpret_cast<GuestLock*>(r.x[2]);
            if (!lock) { errno = EFAULT; return result(r, -1); }
            struct flock native{};
            switch (lock->type) {
                case 0: native.l_type = F_RDLCK; break;
                case 1: native.l_type = F_WRLCK; break;
                case 2: native.l_type = F_UNLCK; break;
                default: errno = EINVAL; return result(r, -1);
            }
            native.l_whence = lock->whence;
            native.l_start = lock->start;
            native.l_len = lock->length;
            const int cmd = r.x[1] == 5 ? F_GETLK : r.x[1] == 6 ? F_SETLK : F_SETLKW;
            int rc = fcntl(fd, cmd, &native);
            if (rc == 0 && cmd == F_GETLK) {
                lock->type = native.l_type == F_UNLCK ? 2 : native.l_type == F_WRLCK ? 1 : 0;
                if (native.l_type != F_UNLCK) {
                    lock->whence = native.l_whence;
                    lock->start = native.l_start;
                    lock->length = native.l_len;
                    lock->pid = native.l_pid;
                }
            }
            return result(r, rc);
        }
        case 1030: return result(r, alias_fd(fd, resource_limits::control(fd, F_DUPFD_CLOEXEC, arg)));
        case 1033: return result(r, 0);  // F_ADD_SEALS (memfd sealing no-op)
        case 1034: return result(r, 0);  // F_GET_SEALS
        default: errno = EINVAL; return result(r, -1);
    }
}

bool do_utimensat(Registers& r) {
    const auto* in = reinterpret_cast<const timespec*>(r.x[2]);
    timespec ts[2]{};
    if (in) {
        for (int i = 0; i < 2; ++i) {
            ts[i] = in[i];
            if (in[i].tv_nsec == 0x3fffffffL) ts[i].tv_nsec = UTIME_NOW;
            else if (in[i].tv_nsec == 0x3ffffffeL) ts[i].tv_nsec = UTIME_OMIT;
        }
    }
    if (!r.x[1]) {
        return result(r, ::futimens(int(r.x[0]), in ? ts : nullptr));
    }
    const int flags = (r.x[3] & 256) ? AT_SYMLINK_NOFOLLOW : 0;
    auto resolved = vfs::paths::resolve(dirfd_host(r.x[0]), path(r.x[1]).c_str(),
                                        vfs::paths::Intent::Mutate);
    if (resolved.empty()) return result(r, -1);
    return result(r, ::utimensat(AT_FDCWD, resolved.c_str(), in ? ts : nullptr, flags));
}

bool do_ppoll(Registers& r) {
    int timeout_ms = -1;
    if (const auto* tmo = reinterpret_cast<const timespec*>(r.x[2])) {
        if (!valid_timespec(*tmo)) { errno = EINVAL; return result(r, -1); }
        const auto ms = std::min<time_t>(tmo->tv_sec, INT_MAX / 1000 + 1) * 1000
                        + (tmo->tv_nsec + 999999) / 1000000;
        timeout_ms = static_cast<int>(std::min<time_t>(INT_MAX, ms));
    }
    // Temporarily apply the guest mask while leaving the host ART thread alone.
    const auto* mask = reinterpret_cast<const uint64_t*>(r.x[3]);
    auto& signals = Arm64Signals::current();
    uint64_t previous{};
    if (mask) signals.change_mask(2, mask, &previous);
    const int rc = arm64_poll(reinterpret_cast<pollfd*>(r.x[0]), static_cast<nfds_t>(r.x[1]), timeout_ms);
    if (mask) signals.change_mask(2, &previous, nullptr);
    return result(r, rc);
}

// Share path translation, descriptor state and errno mapping with libc.
// Linux raw syscalls return negative errno without changing bionic TLS.
std::optional<int64_t> io_syscall(uint64_t number, const uint64_t* args) {
    if (number >= pipes::Vmsplice && number <= pipes::Tee) return pipes::dispatch(number, args, true);
    Registers r{};
    const int saved = guest_errno;
    std::string error;
    switch (number) {
        case 17: { // getcwd (Linux syscall returns length including NUL, not pointer)
            auto* buf = reinterpret_cast<char*>(args[0]);
            if (!buf) { errno = EFAULT; result(r, -1); break; }
            if (!vfs::paths::getcwd(buf, static_cast<size_t>(args[1]))) {
                result(r, -1);
            } else {
                result(r, static_cast<int64_t>(std::strlen(buf) + 1));
            }
            break;
        }
        case 19: // eventfd2
            std::copy_n(args, 2, r.x);
            event_create(r, error);
            break;
        case 20: { // epoll_create1
            int fd = kqueue();
            if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
            result(r, fd);
            break;
        }
        case 21: // epoll_ctl
            std::copy_n(args, 4, r.x);
            do_epoll_ctl(r);
            break;
        case 22: // epoll_pwait
            std::copy_n(args, 4, r.x);
            do_epoll_wait(r);
            break;
        case 23: // dup
            result(r, alias_fd(int(args[0]), resource_limits::duplicate(int(args[0]))));
            break;
        case 24: { // dup3
            if (args[0] == args[1]) { errno = EINVAL; result(r, -1); break; }
            int fd = alias_fd(int(args[0]), resource_limits::duplicate_to(int(args[0]), int(args[1])));
            if (fd >= 0 && (args[2] & 0x80000)) fcntl(fd, F_SETFD, FD_CLOEXEC);
            result(r, fd);
            break;
        }
        case 25: // fcntl
            std::copy_n(args, 3, r.x);
            do_fcntl(r);
            break;
        case 29: // ioctl
            std::copy_n(args, 3, r.x);
            do_ioctl(r);
            break;
        case 34: // mkdirat
            result(r, vfs::paths::mkdirat(dirfd_host(args[0]), path(args[1]).c_str(),
                                          mode_t(args[2])));
            break;
        case 35: // unlinkat
            result(r, vfs::paths::unlinkat(dirfd_host(args[0]), path(args[1]).c_str(),
                                           args[2] & 0x200 ? AT_REMOVEDIR : 0));
            break;
        case 37: // linkat
            result(r, vfs::paths::linkat(dirfd_host(args[0]), path(args[1]).c_str(),
                                         dirfd_host(args[2]), path(args[3]).c_str(),
                                         (args[4] & 0x400) ? AT_SYMLINK_FOLLOW : 0));
            break;
        case 38: // renameat
            result(r, vfs::paths::renameat(dirfd_host(args[0]), path(args[1]).c_str(),
                                           dirfd_host(args[2]), path(args[3]).c_str()));
            break;
        case 43: // statfs
            std::copy_n(args, 2, r.x);
            do_statfs(r, false, false);
            break;
        case 44: // fstatfs
            std::copy_n(args, 2, r.x);
            do_statfs(r, true, false);
            break;
        case 45: // truncate
            if (!args[0]) {
                errno = EFAULT;
                result(r, -1);
            } else {
                result(r, vfs::paths::truncate(path(args[0]).c_str(), off_t(args[1])));
            }
            break;
        case 46: // ftruncate
            result(r, resource_limits::truncate_fd(int(args[0]), off_t(args[1])));
            break;
        case 47: // fallocate
            result(r, allocate_file(int(args[0]), int(args[1]), off_t(args[2]), off_t(args[3])));
            break;
        case 48: // faccessat (3-arg Linux kernel ABI)
            std::copy_n(args, 3, r.x);
            do_faccessat(r, true, false, vfs::Source::Syscall);
            break;
        case 49: // chdir
            if (!args[0]) { errno = EFAULT; result(r, -1); }
            else result(r, vfs::paths::chdir(path(args[0]).c_str()));
            break;
        case 50: // fchdir
            result(r, vfs::paths::fchdir(int(args[0])));
            break;
        case 52: // fchmod
            result(r, fchmod(int(args[0]), mode_t(args[1])));
            break;
        case 53: { // fchmodat
            auto resolved = vfs::paths::resolve(dirfd_host(args[0]), path(args[1]).c_str(),
                                                vfs::paths::Intent::Mutate);
            result(r, resolved.empty() ? -1 : ::fchmodat(AT_FDCWD, resolved.c_str(), mode_t(args[2]), 0));
            break;
        }
        case 54: { // fchownat
            const int flags = (args[4] & 0x100) ? AT_SYMLINK_NOFOLLOW : 0;
            auto resolved = vfs::paths::resolve(dirfd_host(args[0]), path(args[1]).c_str(),
                                                vfs::paths::Intent::Mutate);
            result(r, resolved.empty()
                          ? -1
                          : ::fchownat(AT_FDCWD, resolved.c_str(), uid_t(args[2]), gid_t(args[3]), flags));
            break;
        }
        case 55: // fchown
            result(r, fchown(int(args[0]), uid_t(args[1]), gid_t(args[2])));
            break;
        case 56: // openat
            std::copy_n(args, 4, r.x);
            open_fd(r, true, vfs::Source::Syscall);
            break;
        case 57: // close
            r.x[0] = args[0];
            close_fd(r, error);
            break;
        case 59: // pipe2
            std::copy_n(args, 2, r.x);
            do_pipe2(r);
            break;
        case 61: // getdents64
            result(r, do_getdents64(int(args[0]), reinterpret_cast<void*>(args[1]),
                                    static_cast<size_t>(args[2])));
            break;
        case 62: // lseek
            if (args[1] == 0 && int(args[2]) == SEEK_SET) forget_dir_stream(int(args[0]));
            result(r, lseek(int(args[0]), off_t(args[1]), int(args[2])));
            break;
        case 63: case 64: // read, write
            std::copy_n(args, 3, r.x);
            transfer(r, number == 64);
            break;
        case 65: // readv
        case 66: // writev
            result(r, (number == 65 ? pipes::readv : pipes::writev)(
                          int(args[0]), reinterpret_cast<const iovec*>(args[1]), int(args[2])));
            break;
        case 67: // pread64
            result(r, pread(int(args[0]), reinterpret_cast<void*>(args[1]), args[2], off_t(args[3])));
            break;
        case 68: // pwrite64
            result(r, resource_limits::pwrite(int(args[0]), reinterpret_cast<const void*>(args[1]), args[2], off_t(args[3])));
            break;
        case 73: // ppoll
            if (args[3] && args[4] != sizeof(uint64_t)) return -EINVAL;
            std::copy_n(args, 4, r.x);
            do_ppoll(r);
            break;
        case 78: // readlinkat
            result(r, vfs::readlink_at(dirfd_host(args[0]), path(args[1]).c_str(),
                                       reinterpret_cast<char*>(args[2]), args[3],
                                       vfs::Source::Syscall));
            break;
        case 79: // newfstatat
            std::copy_n(args, 4, r.x);
            do_stat_common(r, false, false, true, vfs::Source::Syscall);
            break;
        case 80: // fstat
            std::copy_n(args, 2, r.x);
            do_stat_common(r, true, false, false);
            break;
        case 82: case 83: // fsync, fdatasync
            result(r, fsync(int(args[0])));
            break;
        case 85: // timerfd_create
            std::copy_n(args, 2, r.x);
            timer_create(r, error);
            break;
        case 86: // timerfd_settime
            std::copy_n(args, 4, r.x);
            timer_set(r, error);
            break;
        case 87: // timerfd_gettime
            std::copy_n(args, 2, r.x);
            timer_get(r, error);
            break;
        case 88: // utimensat
            std::copy_n(args, 4, r.x);
            do_utimensat(r);
            break;
        case 276: { // renameat2
            const unsigned flags = static_cast<unsigned>(args[4]);
            if (flags & ~1u) { errno = EINVAL; result(r, -1); break; }
            if (flags & 1u) {  // RENAME_NOREPLACE
                struct stat st{};
                if (vfs::stat_at(dirfd_host(args[2]), path(args[3]).c_str(), &st,
                                 AT_SYMLINK_NOFOLLOW, vfs::Source::Syscall) == 0) {
                    errno = EEXIST;
                    result(r, -1);
                    break;
                }
            }
            result(r, vfs::paths::renameat(dirfd_host(args[0]), path(args[1]).c_str(),
                                           dirfd_host(args[2]), path(args[3]).c_str()));
            break;
        }
        case 270: // process_vm_readv
            result(r, session::read_selfv(static_cast<pid_t>(args[0]),
                reinterpret_cast<const iovec*>(args[1]), args[2],
                reinterpret_cast<const iovec*>(args[3]), args[4], args[5]));
            break;
        case 279: // memfd_create
            std::copy_n(args, 2, r.x);
            do_memfd_create(r);
            break;
        case 439: // faccessat2
            std::copy_n(args, 4, r.x);
            do_faccessat(r, true, true, vfs::Source::Syscall);
            break;
        case 441: // epoll_pwait2
            std::copy_n(args, 4, r.x);
            do_epoll_pwait2(r);
            break;
        default:
            guest_errno = saved;
            return std::nullopt;
    }
    const int64_t rc = int64_t(r.x[0]) < 0 ? -guest_errno : int64_t(r.x[0]);
    guest_errno = saved;
    return rc;
}

void set_io_root(const std::string& lib64) {
    fonts = lib64.empty() ? "" : (std::filesystem::path(lib64).parent_path() / "fonts").string();
}

void install_io(Rewriter& engine, Imports& imports) {
    const char* trace = std::getenv("ARTLET_TRACE_IO");
    const bool timing = trace && std::string_view(trace) == "1";
    auto bind = [&](const char* name, Import fn) {
        // Time only the selected calls. The normal dispatch has no extra
        // branches, and diagnostics never include paths or buffer contents.
        const std::string_view op(name);
        if (timing && (op == "read" || op == "__read_chk" || op == "pread" ||
                       op == "open" || op == "openat" || op == "write" || op == "pwrite" ||
                       op == "fsync")) {
            fn = [call = std::move(fn), label = std::string(name)](Registers& r, std::string& error) {
                const auto start = pal::host_monotonic_ns();
                const bool ok = call(r, error);
                const auto end = pal::host_monotonic_ns();
                if (end - start >= 50'000'000) {
                    std::fprintf(stderr, "[Artlet][IO] %s gap_us=%lld end_ns=%lld\n", label.c_str(),
                                 static_cast<long long>((end - start) / 1000), static_cast<long long>(end));
                }
                return ok;
            };
        }
        imports[name] = engine.add_import(std::move(fn));
    };
    bind("epoll_create1", [](Registers& r, std::string&) {
        int fd = kqueue();
        if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
        return result(r,fd);
    });
    imports["epoll_create"] = imports.at("epoll_create1");
    bind("epoll_ctl", [](Registers& r, std::string&) { return do_epoll_ctl(r); });
    bind("epoll_wait", [](Registers& r, std::string&) { return do_epoll_wait(r); });
    imports["epoll_pwait"] = imports.at("epoll_wait");
    imports["epoll_pwait64"] = imports.at("epoll_wait");
    auto epoll_pwait2_fn = [](Registers& r, std::string&) { return do_epoll_pwait2(r); };
    bind("epoll_pwait2", epoll_pwait2_fn);
    bind("epoll_pwait2_64", epoll_pwait2_fn);
    // Route guest popen/pclose/system into Artlet's sandboxed VirtualShellHost (never host shell).
    bind("popen", [](Registers& r, std::string&) {
        errno = 0;
        FILE* f = artlet::guest::invoke_guest_popen(
            reinterpret_cast<const char*>(r.x[0]),
            reinterpret_cast<const char*>(r.x[1]));
        if (!f) {
            guest_errno = darwin_to_linux_errno(errno ? errno : ENOSYS);
        }
        r.x[0] = reinterpret_cast<uintptr_t>(f);
        return true;
    });
    bind("pclose", [](Registers& r, std::string&) {
        errno = 0;
        int rc = artlet::guest::invoke_guest_pclose(reinterpret_cast<FILE*>(r.x[0]));
        return result(r, rc);
    });
    bind("system", [](Registers& r, std::string&) {
        errno = 0;
        int rc = artlet::guest::invoke_guest_system(reinterpret_cast<const char*>(r.x[0]));
        return result(r, rc);
    });
    auto poll_fn = [](Registers& r, std::string&) {
        return result(r, arm64_poll(reinterpret_cast<pollfd*>(r.x[0]), r.x[1], int(r.x[2])));
    };
    bind("poll", poll_fn);
    bind("__poll_chk", [poll_fn](Registers& r, std::string& error) {
        if (r.x[1] > r.x[3] / sizeof(pollfd)) fortify_fail();
        return poll_fn(r, error);
    });
    auto ppoll_fn = [](Registers& r, std::string&) { return do_ppoll(r); };
    bind("ppoll", ppoll_fn);
    bind("ppoll64", ppoll_fn);
    auto ppoll_chk_fn = [](Registers& r, std::string&) {
        if (r.x[1] > r.x[4] / sizeof(pollfd)) fortify_fail();
        return do_ppoll(r);
    };
    bind("__ppoll_chk", ppoll_chk_fn);
    bind("__ppoll64_chk", ppoll_chk_fn);
    bind("ioctl", [](Registers& r, std::string&) { return do_ioctl(r); });
    bind("eventfd", event_create);
    bind("eventfd_read", [](Registers& r, std::string&) { return event_transfer(r, false); });
    bind("eventfd_write", [](Registers& r, std::string&) { return event_transfer(r, true); });
    bind("timerfd_create", timer_create);
    bind("timerfd_settime", timer_set);
    bind("timerfd_gettime", timer_get);
    bind("memfd_create", [](Registers& r, std::string&) { return do_memfd_create(r); });
    bind("close", close_fd);
    bind("read", [](Registers& r, std::string&) {
        return transfer(r, false);
    });
    bind("__read_chk", [](Registers& r, std::string& error) {
        if (r.x[2] > r.x[3]) { error = "read exceeds buffer"; return false; }
        return transfer(r, false);
    });
    bind("write", [](Registers& r, std::string&) {
        return transfer(r, true);
    });
    bind("pread", [](Registers& r, std::string&) {
        return result(r,pread(int(r.x[0]), reinterpret_cast<void*>(r.x[1]), r.x[2], off_t(r.x[3])));
    });
    imports["pread64"] = imports.at("pread");
    bind("pwrite", [](Registers& r, std::string&) {
        return result(r,resource_limits::pwrite(int(r.x[0]), reinterpret_cast<const void*>(r.x[1]), r.x[2], off_t(r.x[3])));
    });
    imports["pwrite64"] = imports.at("pwrite");
    bind("lseek", [](Registers& r, std::string&) {
        return result(r,lseek(int(r.x[0]), off_t(r.x[1]), int(r.x[2])));
    });
    imports["lseek64"] = imports.at("lseek");
    imports["ftruncate64"] = imports.at("ftruncate");
    bind("fallocate", [](Registers& r, std::string&) {
        return result(r, allocate_file(int(r.x[0]), int(r.x[1]), off_t(r.x[2]), off_t(r.x[3])));
    });
    imports["fallocate64"] = imports.at("fallocate");
    bind("fsync", [](Registers& r, std::string&) { return result(r,fsync(int(r.x[0]))); });
    imports["fdatasync"] = imports.at("fsync");
    bind("dup", [](Registers& r, std::string&) { return result(r,alias_fd(int(r.x[0]), resource_limits::duplicate(int(r.x[0])))); });
    bind("isatty", [](Registers& r, std::string&) { return result(r,isatty(session::descriptor(int(r.x[0])))); });
    bind("pipe", [](Registers& r, std::string&) { return result(r,pipes::create(reinterpret_cast<int*>(r.x[0]), 0)); });
    bind("pipe2", [](Registers& r, std::string&) { return do_pipe2(r); });
    bind("fcntl", [](Registers& r, std::string&) { return do_fcntl(r); });
    bind("rename", [](Registers& r, std::string&) {
        return result(r, vfs::paths::rename(path(r.x[0]).c_str(), path(r.x[1]).c_str()));
    });
    bind("remove", [](Registers& r, std::string&) {
        return result(r, vfs::paths::remove(path(r.x[0]).c_str()));
    });
    bind("rmdir", [](Registers& r, std::string&) {
        return result(r, vfs::paths::rmdir(path(r.x[0]).c_str()));
    });
    bind("truncate", [](Registers& r, std::string&) {
        return result(r, vfs::paths::truncate(path(r.x[0]).c_str(), off_t(r.x[1])));
    });
    imports["truncate64"] = imports.at("truncate");
    bind("chmod", [](Registers& r, std::string&) {
        return result(r, vfs::paths::chmod(path(r.x[0]).c_str(), mode_t(r.x[1])));
    });
    bind("realpath", [](Registers& r, std::string&) {
        r.x[0] =
            uintptr_t(vfs::paths::realpath(path(r.x[0]).c_str(), reinterpret_cast<char*>(r.x[1])));
        if (!r.x[0]) guest_errno = linux_errno(errno);
        return true;
    });
    bind("getcwd", [](Registers& r, std::string&) {
        r.x[0] = uintptr_t(vfs::paths::getcwd(reinterpret_cast<char*>(r.x[0]), r.x[1]));
        if (!r.x[0]) guest_errno = linux_errno(errno);
        return true;
    });
    bind("__getcwd_chk", [](Registers& r, std::string& error) {
        if (r.x[1] > r.x[2]) { error = "getcwd exceeds buffer"; return false; }
        r.x[0] = uintptr_t(vfs::paths::getcwd(reinterpret_cast<char*>(r.x[0]), r.x[1]));
        if (!r.x[0]) guest_errno = linux_errno(errno);
        return true;
    });
    bind("renameat", [](Registers& r, std::string&) {
        return result(r, vfs::paths::renameat(dirfd_host(r.x[0]), path(r.x[1]).c_str(),
                                              dirfd_host(r.x[2]), path(r.x[3]).c_str()));
    });
    imports["renameat2"] = imports.at("renameat");
    bind("unlinkat", [](Registers& r, std::string&) {
        return result(r, vfs::paths::unlinkat(dirfd_host(r.x[0]), path(r.x[1]).c_str(),
                                              r.x[2] & 0x200 ? AT_REMOVEDIR : 0));
    });
    bind("unlink", [](Registers& r, std::string&) {
        return result(r, vfs::paths::unlink(path(r.x[0]).c_str()));
    });
    bind("fopen", [](Registers& r, std::string&) {
        FILE* fp = procfs::open_file(path(r.x[0]).c_str(), reinterpret_cast<const char*>(r.x[1]));
        if (!fp) guest_errno = linux_errno(errno);
        r.x[0] = uintptr_t(fp);
        return true;
    });
    imports["fopen64"] = imports.at("fopen");
    bind("opendir", [](Registers& r, std::string&) {
        DIR* d = vfs::open_dir(path(r.x[0]).c_str());
        if (!d) guest_errno = linux_errno(errno);
        r.x[0] = uintptr_t(d);
        return true;
    });
    bind("fdopendir", [](Registers& r, std::string&) {
        DIR* d = fdopendir(int(r.x[0]));
        if (!d) guest_errno = linux_errno(errno);
        r.x[0] = uintptr_t(d);
        return true;
    });
    bind("dirfd", [](Registers& r, std::string&) {
        return result(r, dirfd(reinterpret_cast<DIR*>(r.x[0])));
    });
    bind("chdir", [](Registers& r, std::string&) {
        return result(r, vfs::paths::chdir(path(r.x[0]).c_str()));
    });
    bind("fchdir", [](Registers& r, std::string&) {
        return result(r, vfs::paths::fchdir(int(r.x[0])));
    });
    bind("fchownat", [](Registers& r, std::string&) {
        const int flags = (r.x[4] & 0x100) ? AT_SYMLINK_NOFOLLOW : 0;
        auto resolved = vfs::paths::resolve(dirfd_host(r.x[0]), path(r.x[1]).c_str(),
                                            vfs::paths::Intent::Mutate);
        if (resolved.empty()) return result(r, -1);
        return result(r, ::fchownat(AT_FDCWD, resolved.c_str(), uid_t(r.x[2]), gid_t(r.x[3]), flags));
    });
    bind("link", [](Registers& r, std::string&) {
        return result(r, vfs::paths::link(path(r.x[0]).c_str(), path(r.x[1]).c_str()));
    });
    bind("linkat", [](Registers& r, std::string&) {
        const int flags = (r.x[4] & 0x400) ? AT_SYMLINK_FOLLOW : 0;
        return result(r, vfs::paths::linkat(dirfd_host(r.x[0]), path(r.x[1]).c_str(),
                                            dirfd_host(r.x[2]), path(r.x[3]).c_str(), flags));
    });
    bind("symlink", [](Registers& r, std::string&) {
        return result(r, vfs::paths::symlink(path(r.x[0]).c_str(), path(r.x[1]).c_str()));
    });
    bind("symlinkat", [](Registers& r, std::string&) {
        return result(r, vfs::paths::symlinkat(path(r.x[0]).c_str(), dirfd_host(r.x[1]),
                                               path(r.x[2]).c_str()));
    });
    bind("mkstemp", [](Registers& r, std::string&) {
        return result(r, mkstemp(reinterpret_cast<char*>(r.x[0])));
    });
    bind("utimensat", [](Registers& r, std::string&) { return do_utimensat(r); });
    bind("futimens", [](Registers& r, std::string&) {
        const auto* in = reinterpret_cast<const timespec*>(r.x[1]);
        timespec ts[2]{};
        if (in) {
            for (int i = 0; i < 2; ++i) {
                ts[i] = in[i];
                if (in[i].tv_nsec == 0x3fffffffL) ts[i].tv_nsec = UTIME_NOW;
                else if (in[i].tv_nsec == 0x3ffffffeL) ts[i].tv_nsec = UTIME_OMIT;
            }
        }
        return result(r, ::futimens(int(r.x[0]), in ? ts : nullptr));
    });
    bind("utime", [](Registers& r, std::string&) {
        const auto* in = reinterpret_cast<const int64_t*>(r.x[1]);
        utimbuf ub{};
        if (in) { ub.actime = static_cast<time_t>(in[0]); ub.modtime = static_cast<time_t>(in[1]); }
        auto resolved = vfs::paths::resolve(AT_FDCWD, path(r.x[0]).c_str(), vfs::paths::Intent::Mutate);
        return result(r, resolved.empty() ? -1 : ::utime(resolved.c_str(), in ? &ub : nullptr));
    });
    bind("alphasort", [](Registers& r, std::string&) {
        const auto* a = *reinterpret_cast<const AndroidDirent* const*>(r.x[0]);
        const auto* b = *reinterpret_cast<const AndroidDirent* const*>(r.x[1]);
        r.x[0] = static_cast<int64_t>(std::strcmp(a->name, b->name));
        return true;
    });
    imports["alphasort64"] = imports.at("alphasort");
    imports["versionsort"] = imports.at("alphasort");
    imports["versionsort64"] = imports.at("alphasort");
    bind("closedir", [](Registers& r, std::string&) {
        // bionic accepts a failed opendir result. Darwin dereferences it.
        if (!r.x[0]) {
            errno = EINVAL;
            return result(r, -1);
        }
        return result(r, closedir(reinterpret_cast<DIR*>(r.x[0])));
    });
    bind("readdir", [](Registers& r, std::string&) {
        thread_local AndroidDirent entry;
        errno = 0;
        auto* d = readdir(reinterpret_cast<DIR*>(r.x[0]));
        if (!d) {
            if (errno) guest_errno = linux_errno(errno);
            return result(r,0);
        }
        entry = {d->d_ino, int64_t(d->d_seekoff), sizeof(entry), d->d_type, {}};
        strlcpy(entry.name, d->d_name, sizeof(entry.name));
        return result(r,uintptr_t(&entry));
    });
    imports["readdir64"] = imports.at("readdir");
    for (bool at : {false,true}) {
        std::string key = at ? "openat" : "open";
        bind(key.c_str(), [at](Registers& r, std::string&) {
            return open_fd(r, at);
        });
        imports["__"+key+"_2"] = imports.at(key);
        imports[key+"64"] = imports.at(key);
        bind(at ? "mkdirat" : "mkdir", [at](Registers& r, std::string&) {
            return result(r, vfs::paths::mkdirat(at ? dirfd_host(r.x[0]) : AT_FDCWD,
                                                 path(r.x[at]).c_str(), r.x[at + 1]));
        });
        bind(at ? "readlinkat" : "readlink", [at](Registers& r, std::string&) {
            return result(r,
                          vfs::readlinkat(at ? dirfd_host(r.x[0]) : AT_FDCWD, path(r.x[at]).c_str(),
                                          reinterpret_cast<char*>(r.x[at + 1]), r.x[at + 2]));
        });
        bind(at ? "__readlinkat_chk" : "__readlink_chk", [at](Registers& r, std::string& error) {
            if (r.x[at + 2] > r.x[at + 3]) { error = "readlink exceeds buffer"; return false; }
            return result(r,
                          vfs::readlinkat(at ? dirfd_host(r.x[0]) : AT_FDCWD, path(r.x[at]).c_str(),
                                          reinterpret_cast<char*>(r.x[at + 1]), r.x[at + 2]));
        });
        bind(at ? "faccessat" : "access", [at](Registers& r, std::string&) {
            return do_faccessat(r, at, true);
        });
    }
    bind("fchown", [](Registers& r, std::string&) {
        return result(r, fchown(int(r.x[0]), uid_t(r.x[1]), gid_t(r.x[2])));
    });
    bind("chown", [](Registers& r, std::string&) {
        auto resolved = vfs::paths::resolve(AT_FDCWD, path(r.x[0]).c_str(), vfs::paths::Intent::Mutate);
        return result(r, resolved.empty() ? -1 : ::chown(resolved.c_str(), uid_t(r.x[1]), gid_t(r.x[2])));
    });
    bind("lchown", [](Registers& r, std::string&) {
        auto resolved = vfs::paths::resolve(AT_FDCWD, path(r.x[0]).c_str(), vfs::paths::Intent::Mutate);
        return result(r, resolved.empty() ? -1 : ::lchown(resolved.c_str(), uid_t(r.x[1]), gid_t(r.x[2])));
    });
    bind("fchmod", [](Registers& r, std::string&) {
        return result(r, fchmod(int(r.x[0]), mode_t(r.x[1])));
    });
    bind("utimes", [](Registers& r, std::string&) {
        const auto* in = reinterpret_cast<const int64_t*>(r.x[1]);
        timeval times[2]{};
        if (in) for (int i = 0; i < 2; ++i) {
            if (in[2*i+1] < 0 || in[2*i+1] >= 1000000) {
                guest_errno = EINVAL;
                r.x[0] = -1;
                return true;
            }
            times[i] = {time_t(in[2*i]), suseconds_t(in[2*i+1])};
        }
        return result(r, utimes(path(r.x[0]).c_str(), in ? times : nullptr));
    });
    auto decode_tv2 = [](const int64_t* in, timeval out[2]) -> bool {
        if (!in) return true;
        for (int i = 0; i < 2; ++i) {
            if (in[2 * i + 1] < 0 || in[2 * i + 1] >= 1000000) return false;
            out[i] = {time_t(in[2 * i]), suseconds_t(in[2 * i + 1])};
        }
        return true;
    };
    bind("futimes", [decode_tv2](Registers& r, std::string&) {
        const auto* in = reinterpret_cast<const int64_t*>(r.x[1]);
        timeval times[2]{};
        if (!decode_tv2(in, times)) { guest_errno = EINVAL; r.x[0] = UINT64_MAX; return true; }
        return result(r, ::futimes(int(r.x[0]), in ? times : nullptr));
    });
    bind("lutimes", [decode_tv2](Registers& r, std::string&) {
        const auto* in = reinterpret_cast<const int64_t*>(r.x[1]);
        timeval times[2]{};
        if (!decode_tv2(in, times)) { guest_errno = EINVAL; r.x[0] = UINT64_MAX; return true; }
        auto resolved = vfs::paths::resolve(AT_FDCWD, path(r.x[0]).c_str(), vfs::paths::Intent::Mutate);
        return result(r, resolved.empty() ? -1 : ::lutimes(resolved.c_str(), in ? times : nullptr));
    });
    bind("futimesat", [decode_tv2](Registers& r, std::string&) {
        const auto* in = reinterpret_cast<const int64_t*>(r.x[2]);
        timeval times[2]{};
        if (!decode_tv2(in, times)) { guest_errno = EINVAL; r.x[0] = UINT64_MAX; return true; }
        if (!r.x[1]) return result(r, ::futimes(int(r.x[0]), in ? times : nullptr));
        auto resolved = vfs::paths::resolve(dirfd_host(r.x[0]), path(r.x[1]).c_str(),
                                            vfs::paths::Intent::Mutate);
        return result(r, resolved.empty() ? -1 : ::utimes(resolved.c_str(), in ? times : nullptr));
    });
    for (std::string key : {"statfs", "fstatfs", "statvfs", "fstatvfs"}) {
        bind(key.c_str(), [fd = key[0] == 'f', vfs = key.ends_with("vfs")](Registers& r, std::string&) {
            return do_statfs(r, fd, vfs);
        });
        imports[key + "64"] = imports.at(key);
    }
    for (std::string key : {"fstat","stat","lstat","fstatat"}) {
        bind(key.c_str(), [key](Registers& r, std::string&) {
            return do_stat_common(r, key == "fstat", key == "lstat", key == "fstatat");
        });
        imports[key+"64"] = imports.at(key);
    }
}
}  // namespace artlet::guest::a64
