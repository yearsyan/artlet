#include "guest/compatibility.hpp"
#include "guest/proc_maps.hpp"
#include "platform/virtual_files.hpp"
#include "platform/app_paths.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"
#include "guest/translate/raw_syscall_aarch64.hpp"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/guest_process.hpp"
#include "guest/abi/bionic_system.hpp"
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "guest/translate/aapcs64.hpp"
#include "guest/translate/dynarmic_engine.hpp"

namespace artlet::guest::translate {

void host_stat_to_aarch64(const struct stat& src, AArch64Stat* dst) {
    if (dst) *dst = arm64_stat(src);
}

namespace {

// AArch64 UAPI <asm-arm64/asm/fcntl.h> values for the 4 arch-specific bits (octal).
// All other O_* bits including __O_TMPFILE (020000000) match x86_64 Linux identically,
// so translating these 4 bits also translates composite O_TMPFILE = (__O_TMPFILE | O_DIRECTORY).
constexpr int kArm64ODirectory = 00040000;
constexpr int kArm64ONofollow = 00100000;
constexpr int kArm64ODirect = 00200000;
constexpr int kArm64OLargefile = 00400000;
constexpr int kArchSpecificMask =
    kArm64ODirectory | kArm64ONofollow | kArm64ODirect | kArm64OLargefile;

constexpr int kHostODirect = 00040000;
constexpr int kHostOLargefile = 00100000;
constexpr int kHostODirectory = 00200000;
constexpr int kHostONofollow = 00400000;
static_assert((kHostODirect | kHostOLargefile | kHostODirectory | kHostONofollow) ==
              kArchSpecificMask);

}  // namespace

int aarch64_open_flags_to_host(int guest_flags) {
    int out = guest_flags & ~kArchSpecificMask;
    if (guest_flags & kArm64ODirectory) out |= kHostODirectory;
    if (guest_flags & kArm64ONofollow) out |= kHostONofollow;
    if (guest_flags & kArm64ODirect) out |= kHostODirect;
    if (guest_flags & kArm64OLargefile) out |= kHostOLargefile;
    return out;
}

int host_open_flags_to_aarch64(int host_flags) {
    int out = host_flags & ~kArchSpecificMask;
    if (host_flags & kHostODirectory) out |= kArm64ODirectory;
    if (host_flags & kHostONofollow) out |= kArm64ONofollow;
    if (host_flags & kHostODirect) out |= kArm64ODirect;
    if (host_flags & kHostOLargefile) out |= kArm64OLargefile;
    return out;
}

int aarch64_apply_sigprocmask(int how, const uint64_t* guest_set, uint64_t* guest_oldset) {
    return Arm64Signals::current().change_mask(how, guest_set, guest_oldset);
}

int aarch64_epoll_ctl(int epfd, int op, int fd, const AArch64EpollEvent* event) {
    struct epoll_event hev{};
    if (event) {
        hev.events = event->events;
        hev.data.u64 = event->data;
    }
    return ::epoll_ctl(epfd, op, fd, event ? &hev : nullptr);
}

int aarch64_epoll_wait(int epfd, AArch64EpollEvent* events, int maxevents, int timeout,
                       const uint64_t* sigmask) {
    if (maxevents <= 0) {
        errno = EINVAL;
        return -1;
    }
    if (!events) {
        errno = EFAULT;
        return -1;
    }
    constexpr int kStackCap = 64;
    struct epoll_event stack_buf[kStackCap];
    std::vector<struct epoll_event> heap_buf;
    struct epoll_event* hev = stack_buf;
    if (maxevents > kStackCap) {
        heap_buf.resize(static_cast<size_t>(maxevents));
        hev = heap_buf.data();
    }
    int n = -1;
    if (sigmask) {
        sigset_t hset;
        ::sigemptyset(&hset);
        const uint64_t mask = *sigmask;
        for (int s = 1; s <= 64; ++s) {
            if (mask & (uint64_t{1} << (s - 1))) {
                ::sigaddset(&hset, s);
            }
        }
        n = ::epoll_pwait(epfd, hev, maxevents, timeout, &hset);
    } else {
        n = ::epoll_wait(epfd, hev, maxevents, timeout);
    }
    for (int i = 0; i < n; ++i) {
        events[i].events = hev[i].events;
        events[i].pad = 0;
        events[i].data = hev[i].data.u64;
    }
    return n;
}

namespace {

int64_t linux_ret(long rc) {
    return rc < 0 ? -static_cast<int64_t>(errno) : static_cast<int64_t>(rc);
}

// AArch64 Linux asm-generic syscall numbers
constexpr uint64_t kNrGetcwd = 17;
constexpr uint64_t kNrEventfd2 = 19;
constexpr uint64_t kNrEpollCreate1 = 20;
constexpr uint64_t kNrEpollCtl = 21;
constexpr uint64_t kNrEpollPwait = 22;
constexpr uint64_t kNrFcntl = 25;
constexpr uint64_t kNrIoctl = 29;
constexpr uint64_t kNrLinkat = 37;
constexpr uint64_t kNrRenameat = 38;
constexpr uint64_t kNrStatfs = 43;
constexpr uint64_t kNrFstatfs = 44;
constexpr uint64_t kNrFallocate = 47;
constexpr uint64_t kNrFaccessat = 48;
constexpr uint64_t kNrChdir = 49;
constexpr uint64_t kNrFchdir = 50;
constexpr uint64_t kNrFchmod = 52;
constexpr uint64_t kNrFchmodat = 53;
constexpr uint64_t kNrFchownat = 54;
constexpr uint64_t kNrFchown = 55;
constexpr uint64_t kNrOpenat = 56;
constexpr uint64_t kNrClose = 57;
constexpr uint64_t kNrGetdents64 = 61;
constexpr uint64_t kNrLseek = 62;
constexpr uint64_t kNrRead = 63;
constexpr uint64_t kNrWrite = 64;
constexpr uint64_t kNrReadv = 65;
constexpr uint64_t kNrWritev = 66;
constexpr uint64_t kNrPread64 = 67;
constexpr uint64_t kNrPselect6 = 72;
constexpr uint64_t kNrPpoll = 73;
constexpr uint64_t kNrReadlinkat = 78;
constexpr uint64_t kNrNewfstatat = 79;
constexpr uint64_t kNrFstat = 80;
constexpr uint64_t kNrFsync = 82;
constexpr uint64_t kNrFdatasync = 83;
constexpr uint64_t kNrTimerfdCreate = 85;
constexpr uint64_t kNrTimerfdSettime = 86;
constexpr uint64_t kNrTimerfdGettime = 87;
constexpr uint64_t kNrUtimensat = 88;
constexpr uint64_t kNrExit = 93;
constexpr uint64_t kNrExitGroup = 94;
constexpr uint64_t kNrSetTidAddress = 96;
constexpr uint64_t kNrFutex = 98;
constexpr uint64_t kNrSetRobustList = 99;
constexpr uint64_t kNrNanosleep = 101;
constexpr uint64_t kNrClockGettime = 113;
constexpr uint64_t kNrClockGetres = 114;
constexpr uint64_t kNrClockNanosleep = 115;
constexpr uint64_t kNrTkill = 130;
constexpr uint64_t kNrTgkill = 131;
constexpr uint64_t kNrSigaltstack = 132;
constexpr uint64_t kNrRtSigaction = 134;
constexpr uint64_t kNrRtSigprocmask = 135;
constexpr uint64_t kNrRtSigpending = 136;
constexpr uint64_t kNrUmask = 166;
constexpr uint64_t kNrGettimeofday = 169;
constexpr uint64_t kNrGetpid = 172;
constexpr uint64_t kNrGetuid = 174;
constexpr uint64_t kNrGeteuid = 175;
constexpr uint64_t kNrGetgid = 176;
constexpr uint64_t kNrGetegid = 177;
constexpr uint64_t kNrGettid = 178;
constexpr uint64_t kNrSocket = 198;
constexpr uint64_t kNrSocketpair = 199;
constexpr uint64_t kNrBind = 200;
constexpr uint64_t kNrListen = 201;
constexpr uint64_t kNrAccept = 202;
constexpr uint64_t kNrConnect = 203;
constexpr uint64_t kNrGetsockname = 204;
constexpr uint64_t kNrGetpeername = 205;
constexpr uint64_t kNrSendto = 206;
constexpr uint64_t kNrRecvfrom = 207;
constexpr uint64_t kNrSetsockopt = 208;
constexpr uint64_t kNrGetsockopt = 209;
constexpr uint64_t kNrShutdown = 210;
constexpr uint64_t kNrSendmsg = 211;
constexpr uint64_t kNrRecvmsg = 212;
constexpr uint64_t kNrBrk = 214;
constexpr uint64_t kNrMunmap = 215;
constexpr uint64_t kNrMremap = 216;
constexpr uint64_t kNrMmap = 222;
constexpr uint64_t kNrMprotect = 226;
constexpr uint64_t kNrMincore = 232;
constexpr uint64_t kNrMadvise = 233;
constexpr uint64_t kNrAccept4 = 242;
constexpr uint64_t kNrRecvmmsg = 243;
constexpr uint64_t kNrSendmmsg = 269;
constexpr uint64_t kNrProcessVmReadv = 270;
constexpr uint64_t kNrRenameat2 = 276;
constexpr uint64_t kNrGetrandom = 278;
constexpr uint64_t kNrMemfdCreate = 279;
constexpr uint64_t kNrFaccessat2 = 439;
constexpr uint64_t kNrEpollPwait2 = 441;

}  // namespace

void handle_aarch64_raw_syscall(GuestThreadContext& ctx) {
    const int saved_errno = errno;
    const uint64_t nr = ctx.reg(8);
    const uint64_t a0 = ctx.reg(0);
    const uint64_t a1 = ctx.reg(1);
    const uint64_t a2 = ctx.reg(2);
    const uint64_t a3 = ctx.reg(3);
    const uint64_t a4 = ctx.reg(4);
    const uint64_t a5 = ctx.reg(5);

    const uint64_t args[] = {a0, a1, a2, a3, a4, a5};
    if (auto value = bionic_system::dispatch(nr, args, true)) {
        ctx.set_reg(0, static_cast<uint64_t>(*value));
        errno = saved_errno;
        return;
    }
    int64_t ret = -ENOSYS;
    switch (nr) {
        case 220:  // __NR_clone
            ret = -process::clone_error(a0);
            break;
        case 221:  // __NR_execve
        case 281:  // __NR_execveat
            ret = -EPERM;
            break;
        case 435:  // __NR_clone3
            ret = -ENOSYS;
            break;
        case kNrGettid:
            ret = static_cast<int64_t>(::syscall(SYS_gettid));
            break;
        case kNrGetpid:
            ret = static_cast<int64_t>(::getpid());
            break;
        case kNrGetuid:
        case kNrGeteuid:
        case kNrGetgid:
        case kNrGetegid:
            ret = static_cast<int64_t>(Arm64Engine::instance().logical_uid());
            break;
        case kNrRead:
            ret = linux_ret(session::read(static_cast<int>(a0),
                                   reinterpret_cast<void*>(strip_a64_tbi(a1)),
                                   static_cast<size_t>(a2)));
            break;
        case kNrReadv:
            ret = linux_ret(::readv(static_cast<int>(a0),
                                    reinterpret_cast<const struct iovec*>(strip_a64_tbi(a1)),
                                    static_cast<int>(a2)));
            break;
        case kNrPread64:
            ret = linux_ret(::pread(static_cast<int>(a0),
                                    reinterpret_cast<void*>(strip_a64_tbi(a1)),
                                    static_cast<size_t>(a2), static_cast<off_t>(a3)));
            break;
        case kNrFcntl: {
            const int fd = static_cast<int>(a0);
            const int cmd = static_cast<int>(a1);
            if (cmd == F_GETFL) {
                int fl = ::fcntl(fd, F_GETFL);
                ret = fl < 0 ? -static_cast<int64_t>(errno) : host_open_flags_to_aarch64(fl);
            } else if (cmd == F_SETFL) {
                ret = linux_ret(::fcntl(fd, F_SETFL, aarch64_open_flags_to_host(static_cast<int>(a2))));
            } else if (cmd == F_GETFD || cmd == F_SETFD) {
                ret = linux_ret(::fcntl(fd, cmd, static_cast<int>(a2)));
            } else if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
                ret = linux_ret(::fcntl(fd, cmd, static_cast<int>(a2)));
            } else {
                ret = -EINVAL;
            }
            break;
        }
        case kNrEventfd2:
            ret = linux_ret(::eventfd(static_cast<unsigned int>(a0), static_cast<int>(a1)));
            break;
        case kNrTimerfdCreate:
            ret = linux_ret(::timerfd_create(static_cast<int>(a0), static_cast<int>(a1)));
            break;
        case kNrTimerfdSettime:
            ret = linux_ret(::timerfd_settime(
                static_cast<int>(a0), static_cast<int>(a1),
                reinterpret_cast<const struct itimerspec*>(strip_a64_tbi(a2)),
                reinterpret_cast<struct itimerspec*>(strip_a64_tbi(a3))));
            break;
        case kNrTimerfdGettime:
            ret = linux_ret(::timerfd_gettime(
                static_cast<int>(a0),
                reinterpret_cast<struct itimerspec*>(strip_a64_tbi(a1))));
            break;
        case kNrPselect6:
            ret = linux_ret(arm64_pselect(int(a0), reinterpret_cast<fd_set*>(strip_a64_tbi(a1)),
                reinterpret_cast<fd_set*>(strip_a64_tbi(a2)), reinterpret_cast<fd_set*>(strip_a64_tbi(a3)),
                reinterpret_cast<const timespec*>(strip_a64_tbi(a4)),
                reinterpret_cast<const void*>(strip_a64_tbi(a5)), true));
            break;
        case kNrPpoll: {
            const auto* sm = reinterpret_cast<const uint64_t*>(strip_a64_tbi(a3));
            if (sm && static_cast<size_t>(a4) != sizeof(uint64_t)) {
                ret = -EINVAL;
                break;
            }
            sigset_t hset;
            sigset_t* hset_ptr = nullptr;
            if (sm) {
                ::sigemptyset(&hset);
                const uint64_t mask = *sm;
                for (int s = 1; s <= 64; ++s) {
                    if (mask & (uint64_t{1} << (s - 1))) ::sigaddset(&hset, s);
                }
                hset_ptr = &hset;
            }
            ret = linux_ret(::ppoll(
                reinterpret_cast<struct pollfd*>(strip_a64_tbi(a0)),
                static_cast<nfds_t>(a1),
                reinterpret_cast<const struct timespec*>(strip_a64_tbi(a2)),
                hset_ptr));
            break;
        }
        case 23:  // dup
            ret = linux_ret(resource_limits::duplicate(int(a0)));
            break;
        case 24:  // dup3
            ret = a1 >= resource_limits::open_max() ? -EBADF :
                  linux_ret(::dup3(int(a0), int(a1), int(a2)));
            break;
        case kNrStatfs:
            ret = linux_ret(vfs::paths::fs_stat(
                reinterpret_cast<const char*>(strip_a64_tbi(a0)),
                reinterpret_cast<struct statfs*>(strip_a64_tbi(a1))));
            break;
        case kNrFstatfs:
            ret = linux_ret(::fstatfs(
                static_cast<int>(a0),
                reinterpret_cast<struct statfs*>(strip_a64_tbi(a1))));
            break;
        case 45: {  // truncate
            const auto* path = reinterpret_cast<const char*>(strip_a64_tbi(a0));
            ret = path ? linux_ret(vfs::paths::truncate(path, off_t(a1))) : -EFAULT;
            break;
        }
        case 46:  // ftruncate
            ret = linux_ret(resource_limits::truncate_fd(int(a0), off_t(a1)));
            break;
        case 59:  // pipe2
            ret = linux_ret(resource_limits::make_pipe2(
                reinterpret_cast<int*>(strip_a64_tbi(a0)), int(a1)));
            break;
        case 68:  // pwrite64
            ret = linux_ret(resource_limits::pwrite(int(a0),
                reinterpret_cast<const void*>(strip_a64_tbi(a1)), a2, off_t(a3)));
            break;
        case kNrWrite:
            ret = linux_ret(session::write(static_cast<int>(a0),
                                    reinterpret_cast<const void*>(strip_a64_tbi(a1)),
                                    static_cast<size_t>(a2)));
            break;
        case kNrWritev:
            ret = linux_ret(resource_limits::writev(static_cast<int>(a0),
                                     reinterpret_cast<const struct iovec*>(strip_a64_tbi(a1)),
                                     static_cast<int>(a2)));
            break;
        case kNrClose:
            ret = linux_ret(session::close_fd(static_cast<int>(a0)));
            break;
        case kNrLseek:
            ret = linux_ret(::lseek(static_cast<int>(a0), static_cast<off_t>(a1), static_cast<int>(a2)));
            break;
        case kNrOpenat: {
            const int host_flags = aarch64_open_flags_to_host(static_cast<int>(a2));
            ret = linux_ret(
                vfs::open_at(static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                             host_flags, static_cast<mode_t>(a3), vfs::Source::Syscall));
            break;
        }
        case 34:  // mkdirat
            ret = linux_ret(vfs::paths::mkdirat(
                int(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)), mode_t(a2)));
            break;
        case 35:  // unlinkat
            ret = linux_ret(vfs::paths::unlinkat(
                int(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)), int(a2)));
            break;
        case kNrFaccessat:
            // Linux kernel __NR_faccessat (48) takes 3 args (dirfd, pathname, mode); a3 is unused.
            ret = linux_ret(vfs::access_at(static_cast<int>(a0),
                                           reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                                           static_cast<int>(a2), 0, vfs::Source::Syscall));
            break;
        case kNrFaccessat2:
            ret = linux_ret(vfs::access_at(
                static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                static_cast<int>(a2), static_cast<int>(a3), vfs::Source::Syscall));
            break;
        case kNrGetdents64:
            ret = linux_ret(::syscall(SYS_getdents64, static_cast<unsigned int>(a0),
                                      reinterpret_cast<void*>(strip_a64_tbi(a1)),
                                      static_cast<unsigned int>(a2)));
            break;
        case kNrReadlinkat:
            ret = linux_ret(vfs::readlink_at(static_cast<int>(a0),
                                             reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                                             reinterpret_cast<char*>(strip_a64_tbi(a2)),
                                             static_cast<size_t>(a3), vfs::Source::Syscall));
            break;
        case kNrProcessVmReadv: {
            ret = linux_ret(session::read_selfv(
                static_cast<pid_t>(a0),
                reinterpret_cast<const struct iovec*>(strip_a64_tbi(a1)),
                static_cast<unsigned long>(a2),
                reinterpret_cast<const struct iovec*>(strip_a64_tbi(a3)),
                static_cast<unsigned long>(a4),
                static_cast<unsigned long>(a5)));
            break;
        }
        case kNrEpollCreate1:
            ret = linux_ret(::epoll_create1(static_cast<int>(a0)));
            break;
        case kNrEpollCtl:
            ret = linux_ret(aarch64_epoll_ctl(
                static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
                reinterpret_cast<const AArch64EpollEvent*>(strip_a64_tbi(a3))));
            break;
        case kNrEpollPwait: {
            const auto* sm = reinterpret_cast<const uint64_t*>(strip_a64_tbi(a4));
            if (sm && static_cast<size_t>(a5) != sizeof(uint64_t)) {
                ret = -EINVAL;
                break;
            }
            ret = linux_ret(aarch64_epoll_wait(
                static_cast<int>(a0),
                reinterpret_cast<AArch64EpollEvent*>(strip_a64_tbi(a1)),
                static_cast<int>(a2), static_cast<int>(a3), sm));
            break;
        }
        case kNrFstat: {
            struct stat hst{};
            int rc = vfs::stat_fd(static_cast<int>(a0), &hst);
            if (rc == 0) {
                host_stat_to_aarch64(hst, reinterpret_cast<AArch64Stat*>(strip_a64_tbi(a1)));
                ret = 0;
            } else {
                ret = -errno;
            }
            break;
        }
        case kNrNewfstatat: {
            struct stat hst{};
            int rc =
                vfs::stat_at(static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                             &hst, static_cast<int>(a3), vfs::Source::Syscall);
            if (rc == 0) {
                host_stat_to_aarch64(hst, reinterpret_cast<AArch64Stat*>(strip_a64_tbi(a2)));
                ret = 0;
            } else {
                ret = -errno;
            }
            break;
        }
        case kNrFutex: {
            // Use absolute WAIT_BITSET slices to service guest signals even in
            // long timed waits. Convert a relative WAIT deadline exactly once.
            const int cmd = int(a1) & FUTEX_CMD_MASK;
            const bool realtime = a1 & FUTEX_CLOCK_REALTIME;
            if ((cmd == FUTEX_WAIT && !realtime) || cmd == FUTEX_WAIT_BITSET) {
                const auto clock = realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC;
                const int flags = (int(a1) & ~FUTEX_CMD_MASK) | FUTEX_WAIT_BITSET;
                const uint32_t bits = cmd == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : uint32_t(a5);
                const auto now = [clock]() {
                    timespec ts{};
                    clock_gettime(clock, &ts);
                    return __int128(ts.tv_sec) * 1000000000 + ts.tv_nsec;
                };
                auto start = now();
                __int128 deadline = 0;
                if (a3) {
                    const auto ts = *reinterpret_cast<const timespec*>(strip_a64_tbi(a3));
                    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
                        ret = -EINVAL;
                        break;
                    }
                    deadline = __int128(ts.tv_sec) * 1000000000 + ts.tv_nsec;
                    if (cmd == FUTEX_WAIT) deadline += start;
                }
                for (;;) {
                    const auto end = start + 20000000;
                    const bool last = a3 && end >= deadline;
                    const auto ns = last ? deadline : end;
                    timespec tick{time_t(ns / 1000000000), long(ns % 1000000000)};
                    ret = linux_ret(::syscall(SYS_futex, reinterpret_cast<void*>(strip_a64_tbi(a0)),
                                              flags, uint32_t(a2), &tick, nullptr, bits));
                    if (ret != -ETIMEDOUT || last) break;
                    if (Arm64Signals::current().interrupt_futex(a3 != 0)) {
                        ret = -EINTR;
                        break;
                    }
                    start = now();
                }
                break;
            }
            ret = linux_ret(::syscall(SYS_futex,
                                      reinterpret_cast<void*>(strip_a64_tbi(a0)),
                                      static_cast<int>(a1), static_cast<uint32_t>(a2),
                                      reinterpret_cast<const void*>(strip_a64_tbi(a3)),
                                      reinterpret_cast<void*>(strip_a64_tbi(a4)),
                                      static_cast<uint32_t>(a5)));
            break;
        }
        case kNrClockGettime:
            ret = linux_ret(::clock_gettime(static_cast<clockid_t>(a0),
                                            reinterpret_cast<struct timespec*>(strip_a64_tbi(a1))));
            break;
        case kNrClockGetres:
            ret = linux_ret(::clock_getres(static_cast<clockid_t>(a0),
                                           reinterpret_cast<struct timespec*>(strip_a64_tbi(a1))));
            break;
        case kNrGettimeofday:
            ret = linux_ret(::gettimeofday(reinterpret_cast<struct timeval*>(strip_a64_tbi(a0)),
                                           reinterpret_cast<struct timezone*>(strip_a64_tbi(a1))));
            break;
        case kNrNanosleep:
            ret = -arm64_clock_nanosleep(1, 0, reinterpret_cast<const timespec*>(strip_a64_tbi(a0)),
                                         reinterpret_cast<timespec*>(strip_a64_tbi(a1)));
            break;
        case kNrMmap: {
            void* p = Arm64Engine::instance().guest_mmap(
                reinterpret_cast<void*>(strip_a64_tbi(a0)),
                static_cast<size_t>(a1), static_cast<int>(a2), static_cast<int>(a3),
                static_cast<int>(a4), static_cast<off_t>(a5));
            if (p == MAP_FAILED) {
                ret = -errno;
            } else {
                ret = static_cast<int64_t>(reinterpret_cast<uintptr_t>(p));
            }
            break;
        }
        case kNrMunmap: {
            ret = linux_ret(Arm64Engine::instance().guest_munmap(
                reinterpret_cast<void*>(strip_a64_tbi(a0)), static_cast<size_t>(a1)));
            break;
        }
        case kNrMremap: {
            void* p = Arm64Engine::instance().guest_mremap(
                reinterpret_cast<void*>(strip_a64_tbi(a0)), static_cast<size_t>(a1),
                static_cast<size_t>(a2), static_cast<int>(a3),
                reinterpret_cast<void*>(strip_a64_tbi(a4)));
            if (p == MAP_FAILED) {
                ret = -errno;
            } else {
                ret = static_cast<int64_t>(reinterpret_cast<uintptr_t>(p));
            }
            break;
        }
        case kNrMprotect: {
            ret = linux_ret(Arm64Engine::instance().guest_mprotect(
                reinterpret_cast<void*>(strip_a64_tbi(a0)), static_cast<size_t>(a1),
                static_cast<int>(a2)));
            break;
        }
        case kNrMincore:
            ret = linux_ret(::mincore(reinterpret_cast<void*>(strip_a64_tbi(a0)),
                                      static_cast<size_t>(a1),
                                      reinterpret_cast<unsigned char*>(strip_a64_tbi(a2))));
            break;
        case kNrMadvise:
            ret = linux_ret(::madvise(reinterpret_cast<void*>(strip_a64_tbi(a0)),
                                      static_cast<size_t>(a1), static_cast<int>(a2)));
            break;
        case kNrBrk:
            // Never disturb host glibc's program break.
            ret = -ENOMEM;
            break;
        case kNrGetrandom:
            ret = linux_ret(::getrandom(reinterpret_cast<void*>(strip_a64_tbi(a0)),
                                        static_cast<size_t>(a1), static_cast<unsigned int>(a2)));
            break;
        case kNrSocket:
            ret = linux_ret(resource_limits::make_socket(
                static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2)));
            break;
        case kNrSocketpair:
            ret = linux_ret(resource_limits::socket_pair(
                static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
                reinterpret_cast<int*>(strip_a64_tbi(a3))));
            break;
        case kNrBind:
            ret = linux_ret(::bind(
                static_cast<int>(a0),
                reinterpret_cast<const struct sockaddr*>(strip_a64_tbi(a1)),
                static_cast<socklen_t>(a2)));
            break;
        case kNrListen:
            ret = linux_ret(::listen(static_cast<int>(a0), static_cast<int>(a1)));
            break;
        case kNrAccept:
            ret = linux_ret(resource_limits::accept_connection(
                static_cast<int>(a0),
                reinterpret_cast<struct sockaddr*>(strip_a64_tbi(a1)),
                reinterpret_cast<socklen_t*>(strip_a64_tbi(a2))));
            break;
        case kNrAccept4:
            ret = linux_ret(resource_limits::accept_flags(
                static_cast<int>(a0),
                reinterpret_cast<struct sockaddr*>(strip_a64_tbi(a1)),
                reinterpret_cast<socklen_t*>(strip_a64_tbi(a2)),
                static_cast<int>(a3)));
            break;
        case kNrConnect:
            ret = linux_ret(::connect(
                static_cast<int>(a0),
                reinterpret_cast<const struct sockaddr*>(strip_a64_tbi(a1)),
                static_cast<socklen_t>(a2)));
            break;
        case kNrGetsockname:
            ret = linux_ret(::getsockname(
                static_cast<int>(a0),
                reinterpret_cast<struct sockaddr*>(strip_a64_tbi(a1)),
                reinterpret_cast<socklen_t*>(strip_a64_tbi(a2))));
            break;
        case kNrGetpeername:
            ret = linux_ret(::getpeername(
                static_cast<int>(a0),
                reinterpret_cast<struct sockaddr*>(strip_a64_tbi(a1)),
                reinterpret_cast<socklen_t*>(strip_a64_tbi(a2))));
            break;
        case kNrSendto:
            ret = linux_ret(::sendto(
                static_cast<int>(a0),
                reinterpret_cast<const void*>(strip_a64_tbi(a1)),
                static_cast<size_t>(a2), static_cast<int>(a3),
                reinterpret_cast<const struct sockaddr*>(strip_a64_tbi(a4)),
                static_cast<socklen_t>(a5)));
            break;
        case kNrRecvfrom:
            ret = linux_ret(::recvfrom(
                static_cast<int>(a0),
                reinterpret_cast<void*>(strip_a64_tbi(a1)),
                static_cast<size_t>(a2), static_cast<int>(a3),
                reinterpret_cast<struct sockaddr*>(strip_a64_tbi(a4)),
                reinterpret_cast<socklen_t*>(strip_a64_tbi(a5))));
            break;
        case kNrSetsockopt:
            ret = linux_ret(::setsockopt(
                static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
                reinterpret_cast<const void*>(strip_a64_tbi(a3)),
                static_cast<socklen_t>(a4)));
            break;
        case kNrGetsockopt:
            ret = linux_ret(::getsockopt(
                static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
                reinterpret_cast<void*>(strip_a64_tbi(a3)),
                reinterpret_cast<socklen_t*>(strip_a64_tbi(a4))));
            break;
        case kNrShutdown:
            ret = linux_ret(::shutdown(static_cast<int>(a0), static_cast<int>(a1)));
            break;
        case kNrSendmsg:
            ret = linux_ret(::sendmsg(
                static_cast<int>(a0),
                reinterpret_cast<const struct msghdr*>(strip_a64_tbi(a1)),
                static_cast<int>(a2)));
            break;
        case kNrRecvmsg:
            ret = linux_ret(::recvmsg(
                static_cast<int>(a0),
                reinterpret_cast<struct msghdr*>(strip_a64_tbi(a1)),
                static_cast<int>(a2)));
            break;
        case kNrGetcwd: {
            auto* buf = reinterpret_cast<char*>(strip_a64_tbi(a0));
            if (!buf) {
                ret = -EFAULT;
            } else if (!vfs::paths::getcwd(buf, static_cast<size_t>(a1))) {
                ret = -static_cast<int64_t>(errno);
            } else {
                ret = static_cast<int64_t>(std::strlen(buf) + 1);
            }
            break;
        }
        case kNrIoctl:
            ret = linux_ret(::ioctl(session::descriptor(static_cast<int>(a0)),
                                    static_cast<unsigned long>(a1),
                                    reinterpret_cast<void*>(strip_a64_tbi(a2))));
            break;
        case kNrLinkat:
            ret = linux_ret(vfs::paths::linkat(
                static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                static_cast<int>(a2), reinterpret_cast<const char*>(strip_a64_tbi(a3)),
                static_cast<int>(a4)));
            break;
        case kNrRenameat:
            ret = linux_ret(vfs::paths::renameat(
                static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                static_cast<int>(a2), reinterpret_cast<const char*>(strip_a64_tbi(a3))));
            break;
        case kNrRenameat2: {
            const unsigned flags = static_cast<unsigned>(a4);
            if (flags == 0) {
                ret = linux_ret(vfs::paths::renameat(
                    static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                    static_cast<int>(a2), reinterpret_cast<const char*>(strip_a64_tbi(a3))));
            } else if (flags == 1u) {  // RENAME_NOREPLACE
                struct stat st{};
                if (vfs::stat_at(static_cast<int>(a2),
                                 reinterpret_cast<const char*>(strip_a64_tbi(a3)),
                                 &st, AT_SYMLINK_NOFOLLOW, vfs::Source::Syscall) == 0) {
                    ret = -EEXIST;
                } else {
                    ret = linux_ret(vfs::paths::renameat(
                        static_cast<int>(a0), reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                        static_cast<int>(a2), reinterpret_cast<const char*>(strip_a64_tbi(a3))));
                }
            } else {
                ret = -EINVAL;
            }
            break;
        }
        case kNrFallocate:
            ret = linux_ret(::fallocate(static_cast<int>(a0), static_cast<int>(a1),
                                        static_cast<off_t>(a2), static_cast<off_t>(a3)));
            break;
        case kNrChdir:
            ret = a0 ? linux_ret(vfs::paths::chdir(reinterpret_cast<const char*>(strip_a64_tbi(a0))))
                     : -EFAULT;
            break;
        case kNrFchdir:
            ret = linux_ret(vfs::paths::fchdir(static_cast<int>(a0)));
            break;
        case kNrFchmod:
            ret = linux_ret(::fchmod(static_cast<int>(a0), static_cast<mode_t>(a1)));
            break;
        case kNrFchmodat: {
            auto resolved = vfs::paths::resolve(static_cast<int>(a0),
                                                reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                                                vfs::paths::Intent::Mutate);
            ret = resolved.empty()
                      ? -static_cast<int64_t>(errno)
                      : linux_ret(::fchmodat(AT_FDCWD, resolved.c_str(), static_cast<mode_t>(a2), 0));
            break;
        }
        case kNrFchownat: {
            auto resolved = vfs::paths::resolve(static_cast<int>(a0),
                                                reinterpret_cast<const char*>(strip_a64_tbi(a1)),
                                                vfs::paths::Intent::Mutate);
            ret = resolved.empty()
                      ? -static_cast<int64_t>(errno)
                      : linux_ret(::fchownat(AT_FDCWD, resolved.c_str(), static_cast<uid_t>(a2),
                                             static_cast<gid_t>(a3), static_cast<int>(a4)));
            break;
        }
        case kNrFchown:
            ret = linux_ret(::fchown(static_cast<int>(a0), static_cast<uid_t>(a1),
                                     static_cast<gid_t>(a2)));
            break;
        case kNrFsync:
            ret = linux_ret(::fsync(static_cast<int>(a0)));
            break;
        case kNrFdatasync:
            ret = linux_ret(::fdatasync(static_cast<int>(a0)));
            break;
        case kNrUtimensat: {
            const auto* p = reinterpret_cast<const char*>(strip_a64_tbi(a1));
            const auto* ts = reinterpret_cast<const struct timespec*>(strip_a64_tbi(a2));
            if (!p) {
                ret = linux_ret(::futimens(static_cast<int>(a0), ts));
            } else {
                auto resolved = vfs::paths::resolve(static_cast<int>(a0), p, vfs::paths::Intent::Mutate);
                ret = resolved.empty()
                          ? -static_cast<int64_t>(errno)
                          : linux_ret(::utimensat(AT_FDCWD, resolved.c_str(), ts, static_cast<int>(a3)));
            }
            break;
        }
        case kNrSetTidAddress:
            ret = static_cast<int64_t>(::syscall(SYS_gettid));
            break;
        case kNrSetRobustList:
            ret = a1 == 24 ? 0 : -EINVAL;
            break;
        case kNrClockNanosleep: {
            const int rc = arm64_clock_nanosleep(
                static_cast<clockid_t>(a0), static_cast<int>(a1),
                reinterpret_cast<const struct timespec*>(strip_a64_tbi(a2)),
                reinterpret_cast<struct timespec*>(strip_a64_tbi(a3)));
            ret = rc == 0 ? 0 : -static_cast<int64_t>(rc);
            break;
        }
        case kNrSigaltstack: {
            const int rc = arm64_sigaltstack(
                reinterpret_cast<const Arm64AltStack*>(strip_a64_tbi(a0)),
                reinterpret_cast<Arm64AltStack*>(strip_a64_tbi(a1)));
            ret = rc == 0 ? 0 : -static_cast<int64_t>(rc);
            break;
        }
        case kNrRtSigaction: {
            if (static_cast<size_t>(a3) != sizeof(uint64_t)) {
                ret = -EINVAL;
                break;
            }
            struct KernelSigaction {
                uint64_t handler, flags, restorer, mask;
            };
            Arm64Action in{}, out{};
            const Arm64Action* in_ptr = nullptr;
            if (auto* k_in = reinterpret_cast<const KernelSigaction*>(strip_a64_tbi(a1))) {
                in = {k_in->flags, k_in->handler, k_in->mask, k_in->restorer};
                in_ptr = &in;
            }
            auto* k_out = reinterpret_cast<KernelSigaction*>(strip_a64_tbi(a2));
            const int rc = arm64_sigaction(static_cast<unsigned>(a0), in_ptr, k_out ? &out : nullptr);
            if (rc != 0) {
                ret = -static_cast<int64_t>(rc);
            } else {
                if (k_out) *k_out = {out.handler, out.flags, out.restorer, out.mask};
                ret = 0;
            }
            break;
        }
        case kNrRtSigpending: {
            if (static_cast<size_t>(a1) != sizeof(uint64_t)) {
                ret = -EINVAL;
                break;
            }
            auto* out = reinterpret_cast<uint64_t*>(strip_a64_tbi(a0));
            if (!out) {
                ret = -EFAULT;
                break;
            }
            *out = Arm64Signals::current().pending_signals();
            ret = 0;
            break;
        }
        case kNrUmask:
            ret = static_cast<int64_t>(::umask(static_cast<mode_t>(a0)));
            break;
        case kNrRecvmmsg:
            ret = linux_ret(::recvmmsg(
                static_cast<int>(a0),
                reinterpret_cast<struct mmsghdr*>(strip_a64_tbi(a1)),
                static_cast<unsigned int>(a2), static_cast<int>(a3),
                reinterpret_cast<struct timespec*>(strip_a64_tbi(a4))));
            break;
        case kNrSendmmsg:
            ret = linux_ret(::sendmmsg(
                static_cast<int>(a0),
                reinterpret_cast<struct mmsghdr*>(strip_a64_tbi(a1)),
                static_cast<unsigned int>(a2), static_cast<int>(a3)));
            break;
        case kNrMemfdCreate:
            ret = linux_ret(::syscall(SYS_memfd_create,
                                      reinterpret_cast<const char*>(strip_a64_tbi(a0)),
                                      static_cast<unsigned int>(a1)));
            break;
        case kNrEpollPwait2: {
            const auto* tmo = reinterpret_cast<const struct timespec*>(strip_a64_tbi(a3));
            const auto* sm = reinterpret_cast<const uint64_t*>(strip_a64_tbi(a4));
            if (sm && static_cast<size_t>(a5) != sizeof(uint64_t)) {
                ret = -EINVAL;
                break;
            }
            int timeout_ms = -1;
            if (tmo) {
                if (tmo->tv_sec < 0 || tmo->tv_nsec < 0 || tmo->tv_nsec >= 1000000000L) {
                    ret = -EINVAL;
                    break;
                }
                const int64_t ms = static_cast<int64_t>(tmo->tv_sec) * 1000 + (tmo->tv_nsec + 999999) / 1000000;
                timeout_ms = ms > INT32_MAX ? INT32_MAX : static_cast<int>(ms);
            }
            ret = linux_ret(aarch64_epoll_wait(
                static_cast<int>(a0),
                reinterpret_cast<AArch64EpollEvent*>(strip_a64_tbi(a1)),
                static_cast<int>(a2), timeout_ms, sm));
            break;
        }
        case kNrRtSigprocmask: {
            if (static_cast<size_t>(a3) != sizeof(uint64_t)) {
                ret = -EINVAL;
                break;
            }
            const auto* in_mask = reinterpret_cast<const uint64_t*>(strip_a64_tbi(a1));
            auto* out_mask = reinterpret_cast<uint64_t*>(strip_a64_tbi(a2));
            int rc = aarch64_apply_sigprocmask(static_cast<int>(a0), in_mask, out_mask);
            ret = rc == 0 ? 0 : -static_cast<int64_t>(rc);
            break;
        }
        case kNrTkill:
            ret = linux_ret(::syscall(SYS_tkill, static_cast<int>(a0), static_cast<int>(a1)));
            break;
        case kNrTgkill:
            ret = linux_ret(::syscall(SYS_tgkill, static_cast<int>(a0), static_cast<int>(a1),
                                      static_cast<int>(a2)));
            break;
        case kNrExit:
            ::pthread_exit(reinterpret_cast<void*>(static_cast<uintptr_t>(a0)));
            break;
        case kNrExitGroup:
            ::_exit(static_cast<int>(a0));
            break;
        default:
            artlet::guest::compat::missing_syscall(nr);
            std::fprintf(stderr, "[Artlet][ARM64] Unsupported AArch64 raw syscall nr=%llu\n",
                         static_cast<unsigned long long>(nr));
            ret = -ENOSYS;
            break;
    }
    errno = saved_errno;
    ctx.set_reg(0, static_cast<uint64_t>(ret));
}

}  // namespace artlet::guest::translate
