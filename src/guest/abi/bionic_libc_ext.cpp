#include "guest/proc_maps.hpp"
#include "platform/virtual_files.hpp"
#include "platform/app_paths.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"
#include "guest/compatibility.hpp"
#include "guest/abi/bionic_libc_ext.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/abi/bionic_pipe.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_iconv.hpp"
#include "guest/abi/bionic_timer.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_walk.hpp"
#include "guest/abi/guest_process.hpp"
#include "guest/guest_abi.hpp"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <locale.h>
#include <malloc.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#include <algorithm>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>

#include "platform/pal.hpp"

extern "C" {
__float128 strtof128(const char* nptr, char** endptr);
__float128 strtof128_l(const char* nptr, char** endptr, locale_t loc);
__float128 wcstof128(const wchar_t* nptr, wchar_t** endptr);
__float128 wcstof128_l(const wchar_t* nptr, wchar_t** endptr, locale_t loc);
}

namespace artlet::guest {

namespace {

// ----------------------------------------------------------------------------
// Guest __sF (Bionic LP64 152-byte __sFILE[3]) & stdio wrappers
// ----------------------------------------------------------------------------

struct alignas(8) BionicFilePlaceholder {
    uint8_t opaque[152];
};

static_assert(sizeof(BionicFilePlaceholder) == 152);

BionicFilePlaceholder g_bionic_sF[3]{};
FILE* g_bionic_stdin = reinterpret_cast<FILE*>(&g_bionic_sF[0]);
FILE* g_bionic_stdout = reinterpret_cast<FILE*>(&g_bionic_sF[1]);
FILE* g_bionic_stderr = reinterpret_cast<FILE*>(&g_bionic_sF[2]);

std::mutex g_abort_msg_mu;
std::string g_abort_message;

std::mutex g_pack_paths_mu;
std::string g_pack_fonts_dir;
std::string g_pack_fonts_xml;
std::string g_pack_font_fallback_xml;

const char* remap_path(const char* path, std::string* storage) {
    if (!path || path[0] != '/') return path;
    std::string mapped = translate_bionic_guest_path(path);
    if (mapped.empty()) return path;
    *storage = std::move(mapped);
    return storage->c_str();
}

// ----------------------------------------------------------------------------
// Bionic _PC_* (pathconf) constant translation
// ----------------------------------------------------------------------------

int translate_bionic_pathconf_name(int name) {
    // Verified against Android NDK r28b <unistd.h>.
    switch (name) {
        case 1: return _PC_LINK_MAX;
        case 2: return _PC_MAX_CANON;
        case 3: return _PC_MAX_INPUT;
        case 4: return _PC_NAME_MAX;
        case 5: return _PC_PATH_MAX;
        case 6: return _PC_PIPE_BUF;
        case 7: return _PC_2_SYMLINKS;
        case 8: return _PC_ALLOC_SIZE_MIN;
        case 9: return _PC_REC_INCR_XFER_SIZE;
        case 10: return _PC_REC_MAX_XFER_SIZE;
        case 11: return _PC_REC_MIN_XFER_SIZE;
        case 12: return _PC_REC_XFER_ALIGN;
        case 13: return _PC_SYMLINK_MAX;
        case 14: return _PC_CHOWN_RESTRICTED;
        case 15: return _PC_NO_TRUNC;
        case 16: return _PC_VDISABLE;
        case 17: return _PC_ASYNC_IO;
        case 18: return _PC_PRIO_IO;
        case 19: return _PC_SYNC_IO;
        default: return -1;
    }
}

extern "C" long bionic_pathconf(const char* path, int name) {
    int host_name = translate_bionic_pathconf_name(name);
    if (host_name < 0) {
        errno = EINVAL;
        return -1;
    }
    auto file = vfs::paths::resolve(AT_FDCWD, path);
    return file.empty() ? -1 : ::pathconf(file.c_str(), host_name);
}

extern "C" long bionic_fpathconf(int fd, int name) {
    int host_name = translate_bionic_pathconf_name(name);
    if (host_name < 0) {
        errno = EINVAL;
        return -1;
    }
    return ::fpathconf(fd, host_name);
}

// ----------------------------------------------------------------------------
// Bionic syscall() & abort message
// ----------------------------------------------------------------------------

extern "C" long bionic_syscall(long number, ...) {
    va_list ap;
    va_start(ap, number);
    long result = -1;
    auto system_call = [&](uint64_t operation, unsigned count) -> long {
        uint64_t args[6]{};
        for (unsigned i = 0; i < count; ++i) args[i] = va_arg(ap, uint64_t);
        long rc = *bionic_system::dispatch(operation, args, false);
        if (rc < 0) {
            errno = static_cast<int>(-rc);
            return -1;
        }
        return rc;
    };
    switch (number) {
        case SYS_vmsplice: result = system_call(pipes::Vmsplice, 4); break;
        case SYS_splice: result = system_call(pipes::Splice, 6); break;
        case SYS_tee: result = system_call(pipes::Tee, 4); break;
        case SYS_timer_create: result = system_call(timers::Create, 3); break;
        case SYS_timer_gettime: result = system_call(timers::GetTime, 2); break;
        case SYS_timer_getoverrun: result = system_call(timers::GetOverrun, 1); break;
        case SYS_timer_settime: result = system_call(timers::SetTime, 4); break;
        case SYS_timer_delete: result = system_call(timers::Delete, 1); break;
        case SYS_setxattr: result = system_call(files::Set, 5); break;
        case SYS_lsetxattr: result = system_call(files::LSet, 5); break;
        case SYS_fsetxattr: result = system_call(files::FSet, 5); break;
        case SYS_getxattr: result = system_call(files::Get, 4); break;
        case SYS_lgetxattr: result = system_call(files::LGet, 4); break;
        case SYS_fgetxattr: result = system_call(files::FGet, 4); break;
        case SYS_listxattr: result = system_call(files::List, 3); break;
        case SYS_llistxattr: result = system_call(files::LList, 3); break;
        case SYS_flistxattr: result = system_call(files::FList, 3); break;
        case SYS_removexattr: result = system_call(files::Remove, 2); break;
        case SYS_lremovexattr: result = system_call(files::LRemove, 2); break;
        case SYS_fremovexattr: result = system_call(files::FRemove, 2); break;
        case SYS_getrlimit: result = system_call(bionic_system::GetLimit, 2); break;
        case SYS_setrlimit: result = system_call(bionic_system::SetLimit, 2); break;
        case SYS_prlimit64: result = system_call(bionic_system::ProcessLimit, 4); break;
        case SYS_symlinkat: result = system_call(files::SymlinkAt, 3); break;
        case SYS_symlink: {
            const auto* target = va_arg(ap, const char*);
            result = vfs::paths::symlink(target, va_arg(ap, const char*));
            break;
        }
        case SYS_mknodat: result = system_call(files::MakeNodeAt, 3); break;
        case SYS_mknod: {
            const auto* path = va_arg(ap, const char*);
            unsigned mode = va_arg(ap, unsigned);
            result = files::Api<false, [](int code) { errno = code; }>::make_node(-100, path, mode);
            break;
        }
        case SYS_statx: result = system_call(files::Statx, 5); break;
        case SYS_getgroups: result = system_call(files::Groups, 2); break;
        case SYS_sched_setparam: result = system_call(bionic_system::SetParam, 2); break;
        case SYS_sched_setscheduler: result = system_call(bionic_system::SetScheduler, 3); break;
        case SYS_sched_getscheduler: result = system_call(bionic_system::GetScheduler, 1); break;
        case SYS_sched_getparam: result = system_call(bionic_system::GetParam, 2); break;
        case SYS_sched_setaffinity: result = system_call(bionic_system::SetAffinity, 3); break;
        case SYS_sched_getaffinity: result = system_call(bionic_system::GetAffinity, 3); break;
        case SYS_sched_yield: result = system_call(bionic_system::Yield, 0); break;
        case SYS_sched_get_priority_max: result = system_call(bionic_system::PriorityMax, 1); break;
        case SYS_sched_get_priority_min: result = system_call(bionic_system::PriorityMin, 1); break;
        case SYS_sched_rr_get_interval: result = system_call(bionic_system::RoundRobinInterval, 2); break;
        case SYS_setpriority: result = system_call(bionic_system::SetPriority, 3); break;
        case SYS_getpriority: result = system_call(bionic_system::GetPriority, 2); break;
        case SYS_uname: result = system_call(bionic_system::Uname, 1); break;
        case SYS_prctl: result = system_call(bionic_system::Prctl, 5); break;
        case SYS_getcpu: result = system_call(bionic_system::GetCpu, 2); break;
        case SYS_sysinfo: result = system_call(bionic_system::Sysinfo, 1); break;
        case SYS_getuid:
        case SYS_geteuid:
        case SYS_getgid:
        case SYS_getegid:
            result = GuestAbi::instance().logical_uid();
            break;
        case SYS_clone:
            errno = process::clone_error(va_arg(ap, unsigned long));
            break;
        case SYS_fork:
        case SYS_vfork:
        case SYS_execve:
        case SYS_execveat:
            errno = EPERM;
            break;
        case SYS_open:
        case SYS_openat: {
            int dirfd = number == SYS_open ? AT_FDCWD : va_arg(ap, int);
            const char* path = va_arg(ap, const char*);
            int flags = va_arg(ap, int);
            mode_t mode = (flags & O_CREAT) || ((flags & O_TMPFILE) == O_TMPFILE)
                    ? va_arg(ap, mode_t) : 0;
            result = vfs::open_at(dirfd, path, flags, mode, vfs::Source::Syscall);
            break;
        }
        case SYS_access:
        case SYS_faccessat:
#ifdef SYS_faccessat2
        case SYS_faccessat2:
#endif
        {
            int base = number == SYS_access ? AT_FDCWD : va_arg(ap, int);
            auto path = va_arg(ap, const char*);
            int mode = va_arg(ap, int);
            int flags = 0;
#ifdef SYS_faccessat2
            if (number == SYS_faccessat2) flags = va_arg(ap, int);
#endif
            result = vfs::access_at(base, path, mode, flags, vfs::Source::Syscall);
            break;
        }
        case SYS_stat:
        case SYS_lstat:
        case SYS_newfstatat: {
            int base = number == SYS_newfstatat ? va_arg(ap, int) : AT_FDCWD;
            auto path = va_arg(ap, const char*);
            auto st = va_arg(ap, struct stat*);
            int flags = number == SYS_newfstatat ? va_arg(ap, int)
                        : number == SYS_lstat    ? AT_SYMLINK_NOFOLLOW
                                                 : 0;
            result = vfs::stat_at(base, path, st, flags, vfs::Source::Syscall);
            break;
        }
        case SYS_fstat: {
            int fd = va_arg(ap, int);
            result = vfs::stat_fd(fd, va_arg(ap, struct stat*));
            break;
        }
        case SYS_readlink:
        case SYS_readlinkat: {
            int base = number == SYS_readlink ? AT_FDCWD : va_arg(ap, int);
            auto path = va_arg(ap, const char*);
            auto buf = va_arg(ap, char*);
            result = vfs::readlink_at(base, path, buf, va_arg(ap, size_t), vfs::Source::Syscall);
            break;
        }
        case SYS_mkdir:
        case SYS_mkdirat: {
            int dir = number == SYS_mkdir ? AT_FDCWD : va_arg(ap, int);
            auto path = va_arg(ap, const char*);
            result = vfs::paths::mkdirat(dir, path, va_arg(ap, mode_t));
            break;
        }
        case SYS_unlink:
        case SYS_unlinkat:
        case SYS_rmdir: {
            int dir = number == SYS_unlinkat ? va_arg(ap, int) : AT_FDCWD;
            auto path = va_arg(ap, const char*);
            int flags = number == SYS_unlinkat ? va_arg(ap, int)
                        : number == SYS_rmdir  ? AT_REMOVEDIR
                                               : 0;
            result = vfs::paths::unlinkat(dir, path, flags);
            break;
        }
        case SYS_rename:
        case SYS_renameat: {
            int a = number == SYS_rename ? AT_FDCWD : va_arg(ap, int);
            auto old = va_arg(ap, const char*);
            int b = number == SYS_rename ? AT_FDCWD : va_arg(ap, int);
            result = vfs::paths::renameat(a, old, b, va_arg(ap, const char*));
            break;
        }
        case SYS_kill: result = system_call(129, 2); break;
        case SYS_setpgid: result = system_call(154, 2); break;
        case SYS_getpgid: result = system_call(155, 1); break;
        case SYS_getpgrp: result = session::get_group(0); break;
        case SYS_getsid: result = system_call(156, 1); break;
        case SYS_setsid: result = system_call(157, 0); break;
        case SYS_setgroups: result = system_call(159, 2); break;
        case SYS_getppid: result = system_call(173, 0); break;
        case SYS_wait4: result = system_call(260, 4); break;
        case SYS_waitid: result = system_call(95, 5); break;
#ifdef SYS_process_madvise
        case SYS_process_madvise: result = system_call(440, 5); break;
#endif
        case SYS_ioctl: {
            uint64_t args[3]{va_arg(ap, uint64_t), va_arg(ap, uint64_t), va_arg(ap, uint64_t)};
            if (auto dispatched = bionic_system::dispatch(29, args, false)) {
                if (*dispatched < 0) {
                    errno = static_cast<int>(-*dispatched);
                    result = -1;
                } else {
                    result = *dispatched;
                }
            } else {
                result = ::ioctl(session::descriptor(static_cast<int>(args[0])),
                                 static_cast<unsigned long>(args[1]),
                                 reinterpret_cast<void*>(args[2]));
            }
            break;
        }
        case SYS_gettid:
        case SYS_getpid:
            result = ::syscall(number);
            break;
        case SYS_getrandom: {
            long buf = va_arg(ap, long);
            long len = va_arg(ap, long);
            long flags = va_arg(ap, long);
            result = ::syscall(number, buf, len, flags);
            break;
        }
        case SYS_dup: result = resource_limits::duplicate(va_arg(ap, int)); break;
        case SYS_dup2:
        case SYS_dup3: {
            int fd = va_arg(ap, int);
            int target = va_arg(ap, int);
            if (number == SYS_dup2) result = resource_limits::duplicate_to(fd, target);
            else if (uint64_t(target) >= resource_limits::open_max()) errno = EBADF;
            else result = ::dup3(fd, target, va_arg(ap, int));
            break;
        }
        case SYS_fcntl: {
            int fd = va_arg(ap, int);
            int cmd = va_arg(ap, int);
            result = resource_limits::control(fd, cmd, va_arg(ap, long));
            break;
        }
        case SYS_write:
        case SYS_pwrite64:
        case SYS_writev: {
            int fd = va_arg(ap, int);
            auto* data = va_arg(ap, const void*);
            size_t count = va_arg(ap, size_t);
            if (number == SYS_write) result = session::write(fd, data, count);
            else if (number == SYS_writev)
                result = resource_limits::writev(fd, static_cast<const iovec*>(data), int(count));
            else result = resource_limits::pwrite(fd, data, count, va_arg(ap, off_t));
            break;
        }
        case SYS_ftruncate: {
            int fd = va_arg(ap, int);
            result = resource_limits::truncate_fd(fd, va_arg(ap, off_t));
            break;
        }
        // No unclassified pathname-taking syscall may reach the host.
        case SYS_poll: {
            auto* fds = va_arg(ap, pollfd*);
            auto count = va_arg(ap, unsigned);
            result = session::poll(fds, count, va_arg(ap, int));
            break;
        }
        case SYS_readv: {
            int fd = va_arg(ap, int);
            auto* vec = va_arg(ap, const iovec*);
            result = session::readv(fd, vec, va_arg(ap, int));
            break;
        }
        case SYS_close: result = session::close_fd(va_arg(ap, int)); break;
        case SYS_read: {
            int fd = va_arg(ap, int);
            void* out = va_arg(ap, void*);
            result = session::read(fd, out, va_arg(ap, size_t));
            break;
        }
        case SYS_lseek:
        case SYS_pread64:
        case SYS_fsync:
        case SYS_fdatasync:
        case SYS_getdents64:
        case SYS_mmap:
        case SYS_munmap:
        case SYS_mprotect:
        case SYS_madvise:
        case SYS_memfd_create:
        case SYS_futex:
        case SYS_clock_gettime:
        case SYS_nanosleep:
        case SYS_gettimeofday:
        case SYS_ppoll:
        case SYS_epoll_wait:
        case SYS_epoll_ctl: {
            long a1 = va_arg(ap, long);
            long a2 = va_arg(ap, long);
            long a3 = va_arg(ap, long);
            long a4 = va_arg(ap, long);
            long a5 = va_arg(ap, long);
            long a6 = va_arg(ap, long);
            result = ::syscall(number, a1, a2, a3, a4, a5, a6);
            break;
        }
        default:
            compat::missing_syscall(number, "x86_64");
            errno = ENOSYS;
            break;
    }
    va_end(ap);
    return result;
}

extern "C" void bionic_android_set_abort_message(const char* msg) {
    std::lock_guard<std::mutex> lock(g_abort_msg_mu);
    g_abort_message = msg ? msg : "";
    if (!g_abort_message.empty()) {
        std::fprintf(stderr, "[Artlet][GuestAbort] %s\n", g_abort_message.c_str());
    }
}

// ----------------------------------------------------------------------------
// Bionic locale_t & safe *_l wrappers (glibc crashes if locale_t is null/global)
// ----------------------------------------------------------------------------

locale_t classic_c_locale() {
    static locale_t c_loc = ::newlocale(LC_ALL_MASK, "C", nullptr);
    return c_loc;
}

locale_t safe_host_locale(locale_t loc) {
    if (!loc || loc == LC_GLOBAL_LOCALE) {
        return classic_c_locale();
    }
    return loc;
}

extern "C" locale_t bionic_newlocale(int mask, const char* locale, locale_t base) {
    if (!locale) {
        errno = EINVAL;
        return nullptr;
    }
    locale_t r = ::newlocale(mask, locale, base);
    if (!r) {
        // Android NDK / libc++ commonly requests "C.UTF-8" or "en_US.UTF-8"; fall back gracefully
        // to "C.UTF-8" or "C" if host container does not have a specific locale generated.
        if (std::strstr(locale, "UTF-8") || std::strstr(locale, "utf8") || locale[0] == '\0') {
            r = ::newlocale(mask, "C.UTF-8", base);
        }
        if (!r) {
            r = ::newlocale(mask, "C", base);
        }
    }
    return r;
}

extern "C" void bionic_freelocale(locale_t loc) {
    if (!loc || loc == LC_GLOBAL_LOCALE || loc == classic_c_locale()) {
        return;
    }
    ::freelocale(loc);
}

extern "C" locale_t bionic_uselocale(locale_t loc) {
    return ::uselocale(loc);
}

extern "C" char* bionic_setlocale(int category, const char* locale) {
    char* r = ::setlocale(category, locale);
    if (!r && locale) {
        if (std::strstr(locale, "UTF-8") || std::strstr(locale, "utf8") || locale[0] == '\0') {
            r = ::setlocale(category, "C.UTF-8");
        }
        if (!r) {
            r = ::setlocale(category, "C");
        }
    }
    return r;
}

extern "C" size_t bionic_ctype_get_mb_cur_max() {
    return MB_CUR_MAX;
}

extern "C" int bionic_iswalpha_l(wint_t wc, locale_t loc) { return ::iswalpha_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswblank_l(wint_t wc, locale_t loc) { return ::iswblank_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswcntrl_l(wint_t wc, locale_t loc) { return ::iswcntrl_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswdigit_l(wint_t wc, locale_t loc) { return ::iswdigit_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswlower_l(wint_t wc, locale_t loc) { return ::iswlower_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswprint_l(wint_t wc, locale_t loc) { return ::iswprint_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswpunct_l(wint_t wc, locale_t loc) { return ::iswpunct_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswspace_l(wint_t wc, locale_t loc) { return ::iswspace_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswupper_l(wint_t wc, locale_t loc) { return ::iswupper_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswxdigit_l(wint_t wc, locale_t loc) { return ::iswxdigit_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswalnum_l(wint_t wc, locale_t loc) { return ::iswalnum_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_iswgraph_l(wint_t wc, locale_t loc) { return ::iswgraph_l(wc, safe_host_locale(loc)); }
extern "C" wint_t bionic_towlower_l(wint_t wc, locale_t loc) { return ::towlower_l(wc, safe_host_locale(loc)); }
extern "C" wint_t bionic_towupper_l(wint_t wc, locale_t loc) { return ::towupper_l(wc, safe_host_locale(loc)); }
extern "C" int bionic_tolower_l(int c, locale_t loc) { return ::tolower_l(c, safe_host_locale(loc)); }
extern "C" int bionic_toupper_l(int c, locale_t loc) { return ::toupper_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isalnum_l(int c, locale_t loc) { return ::isalnum_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isalpha_l(int c, locale_t loc) { return ::isalpha_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isblank_l(int c, locale_t loc) { return ::isblank_l(c, safe_host_locale(loc)); }
extern "C" int bionic_iscntrl_l(int c, locale_t loc) { return ::iscntrl_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isdigit_l(int c, locale_t loc) { return ::isdigit_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isgraph_l(int c, locale_t loc) { return ::isgraph_l(c, safe_host_locale(loc)); }
extern "C" int bionic_islower_l(int c, locale_t loc) { return ::islower_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isprint_l(int c, locale_t loc) { return ::isprint_l(c, safe_host_locale(loc)); }
extern "C" int bionic_ispunct_l(int c, locale_t loc) { return ::ispunct_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isspace_l(int c, locale_t loc) { return ::isspace_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isupper_l(int c, locale_t loc) { return ::isupper_l(c, safe_host_locale(loc)); }
extern "C" int bionic_isxdigit_l(int c, locale_t loc) { return ::isxdigit_l(c, safe_host_locale(loc)); }

extern "C" int bionic_strcoll_l(const char* a, const char* b, locale_t loc) {
    return ::strcoll_l(a, b, safe_host_locale(loc));
}
extern "C" size_t bionic_strxfrm_l(char* dst, const char* src, size_t n, locale_t loc) {
    return ::strxfrm_l(dst, src, n, safe_host_locale(loc));
}
extern "C" size_t bionic_strftime_l(char* s, size_t max, const char* fmt, const struct tm* tm, locale_t loc) {
    return ::strftime_l(s, max, fmt, tm, safe_host_locale(loc));
}
extern "C" long bionic_strtol_l(const char* nptr, char** endptr, int base, locale_t loc) {
    return ::strtol_l(nptr, endptr, base, safe_host_locale(loc));
}
extern "C" unsigned long bionic_strtoul_l(const char* nptr, char** endptr, int base, locale_t loc) {
    return ::strtoul_l(nptr, endptr, base, safe_host_locale(loc));
}
extern "C" long long bionic_strtoll_l(const char* nptr, char** endptr, int base, locale_t loc) {
    return ::strtoll_l(nptr, endptr, base, safe_host_locale(loc));
}
extern "C" unsigned long long bionic_strtoull_l(const char* nptr, char** endptr, int base, locale_t loc) {
    return ::strtoull_l(nptr, endptr, base, safe_host_locale(loc));
}
extern "C" double bionic_strtod_l(const char* nptr, char** endptr, locale_t loc) {
    return ::strtod_l(nptr, endptr, safe_host_locale(loc));
}
extern "C" float bionic_strtof_l(const char* nptr, char** endptr, locale_t loc) {
    return ::strtof_l(nptr, endptr, safe_host_locale(loc));
}
extern "C" int bionic_wcscoll_l(const wchar_t* a, const wchar_t* b, locale_t loc) {
    return ::wcscoll_l(a, b, safe_host_locale(loc));
}
extern "C" size_t bionic_wcsxfrm_l(wchar_t* dst, const wchar_t* src, size_t n, locale_t loc) {
    return ::wcsxfrm_l(dst, src, n, safe_host_locale(loc));
}

// ----------------------------------------------------------------------------
// Bionic LP64 long double (IEEE 128-bit quad returned in %xmm0, NOT x87 %st(0))
// ----------------------------------------------------------------------------

extern "C" __float128 bionic_strtold(const char* nptr, char** endptr) {
    return ::strtof128(nptr, endptr);
}

extern "C" __float128 bionic_strtold_l(const char* nptr, char** endptr, locale_t loc) {
    return ::strtof128_l(nptr, endptr, safe_host_locale(loc));
}

extern "C" __float128 bionic_wcstold(const wchar_t* nptr, wchar_t** endptr) {
    return ::wcstof128(nptr, endptr);
}

extern "C" __float128 bionic_wcstold_l(const wchar_t* nptr, wchar_t** endptr, locale_t loc) {
    return ::wcstof128_l(nptr, endptr, safe_host_locale(loc));
}

// ----------------------------------------------------------------------------
// Extended stdio wrappers (all translating Bionic __sF[0..2])
// ----------------------------------------------------------------------------

extern "C" int bionic_getc(FILE* f) { return std::fgetc(bionic_to_host_file(f)); }
extern "C" int bionic_ungetc(int c, FILE* f) { return std::ungetc(c, bionic_to_host_file(f)); }
extern "C" char* bionic_fgets(char* s, int size, FILE* f) { return std::fgets(s, size, bionic_to_host_file(f)); }
extern "C" int bionic_fseeko(FILE* f, off_t offset, int whence) { return ::fseeko(bionic_to_host_file(f), offset, whence); }
extern "C" off_t bionic_ftello(FILE* f) { return ::ftello(bionic_to_host_file(f)); }
extern "C" int bionic_feof(FILE* f) { return std::feof(bionic_to_host_file(f)); }
extern "C" int bionic_ferror(FILE* f) { return std::ferror(bionic_to_host_file(f)); }
extern "C" void bionic_clearerr(FILE* f) { std::clearerr(bionic_to_host_file(f)); }
extern "C" int bionic_setvbuf(FILE* f, char* buf, int mode, size_t size) {
    return std::setvbuf(bionic_to_host_file(f), buf, mode, size);
}

extern "C" void bionic_setbuf(FILE* f, char* buf) {
    // Bionic BUFSIZ is 1024 (glibc BUFSIZ is 8192); never forward directly to glibc setbuf!
    std::setvbuf(bionic_to_host_file(f), buf, buf ? _IOFBF : _IONBF, buf ? 1024u : 0u);
}

extern "C" int bionic_open_2(const char* path, int flags) {
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        std::fprintf(stderr, "[Artlet][GuestABI] FORTIFY __open_2 called with O_CREAT/O_TMPFILE\n");
        std::abort();
    }
    std::string mapped;
    return procfs::open_at(AT_FDCWD, remap_path(path, &mapped), flags, 0);
}

extern "C" ssize_t bionic_read_chk(int fd, void* buf, size_t count, size_t buf_size) {
    if (count > static_cast<size_t>(std::numeric_limits<ssize_t>::max()) ||
        (buf_size != static_cast<size_t>(-1) && count > buf_size)) {
        std::fprintf(stderr, "[Artlet][GuestABI] FORTIFY __read_chk overflow\n");
        std::abort();
    }
    return session::read(fd, buf, count);
}

extern "C" char* bionic_strcat_chk(char* dst, const char* src, size_t dst_len) {
    if (dst_len != static_cast<size_t>(-1)) {
        size_t cur = ::strnlen(dst, dst_len);
        size_t add_len = std::strlen(src);
        if (cur >= dst_len || add_len >= dst_len - cur) {
            std::fprintf(stderr, "[Artlet][GuestABI] FORTIFY __strcat_chk overflow\n");
            std::abort();
        }
        std::memcpy(dst + cur, src, add_len + 1);
        return dst;
    }
    return std::strcat(dst, src);
}

extern "C" char* bionic_strchr_chk(const char* s, int c, size_t s_len) {
    if (s_len == static_cast<size_t>(-1)) {
        return const_cast<char*>(std::strchr(s, c));
    }
    const char target = static_cast<char>(c);
    for (size_t i = 0; i < s_len; ++i) {
        if (s[i] == target) {
            return const_cast<char*>(s + i);
        }
        if (s[i] == '\0') {
            return nullptr;
        }
    }
    std::fprintf(stderr, "[Artlet][GuestABI] FORTIFY __strchr_chk read past buffer\n");
    std::abort();
}

extern "C" unsigned long bionic_getauxval(unsigned long type) {
    if (type == AT_PAGESZ) {
        return static_cast<unsigned long>(pal::page_size());
    }
    return ::getauxval(type);
}

// ----------------------------------------------------------------------------
// Variadic POSIX / syslog / random helpers
// ----------------------------------------------------------------------------

extern "C" int bionic_openat(int dirfd, const char* path, int flags, ...) {
    std::string mapped;
    const char* p = remap_path(path, &mapped);
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
        return procfs::open_at(dirfd, p, flags, mode);
    }
    return procfs::open_at(dirfd, p, flags, 0);
}

extern "C" int bionic_ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    if (session::control_request(unsigned(request)))
        return session::control(fd, unsigned(request), reinterpret_cast<void*>(arg));
    return ::ioctl(session::descriptor(fd), request, arg);
}

extern "C" void bionic_syslog(int priority, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ::vsyslog(priority, fmt, ap);
    va_end(ap);
}

extern "C" void bionic_arc4random_buf(void* buf, size_t nbytes) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t done = 0;
    while (done < nbytes) {
        ssize_t n = ::getrandom(p + done, nbytes - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        done += static_cast<size_t>(n);
    }
}

extern "C" uint32_t bionic_arc4random() {
    uint32_t v = 0;
    bionic_arc4random_buf(&v, sizeof(v));
    return v;
}

extern "C" uint32_t bionic_arc4random_uniform(uint32_t upper_bound) {
    if (upper_bound < 2) return 0;
    uint32_t min = (-upper_bound) % upper_bound;
    for (;;) {
        uint32_t r = bionic_arc4random();
        if (r >= min) return r % upper_bound;
    }
}

// ----------------------------------------------------------------------------
// Flutter / Dart Bionic ABI wrappers (poll widening, fortify, stdio, prctl)
// ----------------------------------------------------------------------------

extern "C" int bionic_poll(struct pollfd* fds, uint32_t nfds, int timeout) {
    // Bionic nfds_t is 32-bit unsigned int; widen explicitly so upper 32 bits of %rsi are zeroed.
    return session::poll(fds, static_cast<nfds_t>(nfds), timeout);
}

extern "C" int bionic_poll_chk(struct pollfd* fds, uint32_t nfds, int timeout, size_t fdslen) {
    if (static_cast<size_t>(nfds) * sizeof(struct pollfd) > fdslen) {
        std::fprintf(stderr, "[Artlet][GuestABI] __poll_chk buffer overflow\n");
        std::abort();
    }
    return bionic_poll(fds, nfds, timeout);
}

extern "C" size_t bionic_fwrite_chk(const void* ptr,
                                    size_t size,
                                    size_t nmemb,
                                    FILE* f,
                                    size_t buflen) {
    if (size != 0 && nmemb > buflen / size) {
        std::fprintf(stderr, "[Artlet][GuestABI] __fwrite_chk buffer overflow\n");
        std::abort();
    }
    return std::fwrite(ptr, size, nmemb, bionic_to_host_file(f));
}

extern "C" int bionic_openat_2(int dirfd, const char* path, int flags) {
    std::string mapped;
    return procfs::open_at(dirfd, remap_path(path, &mapped), flags, 0);
}

extern "C" int bionic_stat(const char* path, struct stat* st) {
    std::string mapped;
    return vfs::stat_at(AT_FDCWD, remap_path(path, &mapped), st, 0);
}

extern "C" int bionic_lstat(const char* path, struct stat* st) {
    std::string mapped;
    return vfs::stat_at(AT_FDCWD, remap_path(path, &mapped), st, AT_SYMLINK_NOFOLLOW);
}

extern "C" int bionic_fstatat(int dirfd, const char* path, struct stat* st, int flags) {
    std::string mapped;
    return vfs::stat_at(dirfd, remap_path(path, &mapped), st, flags);
}

extern "C" int bionic_faccessat(int dirfd, const char* path, int mode, int flags) {
    std::string mapped;
    return vfs::access_at(dirfd, remap_path(path, &mapped), mode, flags);
}

extern "C" DIR* bionic_opendir(const char* path) {
    std::string mapped;
    return vfs::open_dir(remap_path(path, &mapped));
}

extern "C" ssize_t bionic_pread_chk(int fd,
                                    void* buf,
                                    size_t count,
                                    off_t offset,
                                    size_t buf_size) {
    if (count > buf_size) {
        std::fprintf(stderr, "[Artlet][GuestABI] __pread_chk buffer overflow\n");
        std::abort();
    }
    return ::pread(fd, buf, count, offset);
}

extern "C" ssize_t bionic_write_chk(int fd, const void* buf, size_t count, size_t buf_size) {
    if (count > buf_size) {
        std::fprintf(stderr, "[Artlet][GuestABI] __write_chk buffer overflow\n");
        std::abort();
    }
    return session::write(fd, buf, count);
}

extern "C" ssize_t bionic_readlink_chk(const char* path,
                                       char* buf,
                                       size_t len,
                                       size_t buf_size) {
    if (len > buf_size) {
        std::fprintf(stderr, "[Artlet][GuestABI] __readlink_chk buffer overflow\n");
        std::abort();
    }
    return vfs::readlink(path, buf, len);
}

extern "C" char* bionic_strncpy_chk2(char* dst,
                                     const char* src,
                                     size_t n,
                                     size_t dst_len,
                                     size_t /*src_len*/) {
    if (n > dst_len) {
        std::fprintf(stderr, "[Artlet][GuestABI] __strncpy_chk2 buffer overflow\n");
        std::abort();
    }
    return std::strncpy(dst, src, n);
}

}  // namespace

void configure_bionic_runtime_pack_paths(const std::string& runtime_pack_lib64) {
    std::lock_guard<std::mutex> lock(g_pack_paths_mu);
    g_pack_fonts_dir.clear();
    g_pack_fonts_xml.clear();
    g_pack_font_fallback_xml.clear();
    if (runtime_pack_lib64.empty()) return;
    std::filesystem::path pack_root = std::filesystem::path(runtime_pack_lib64).parent_path();
    std::filesystem::path fonts = pack_root / "fonts";
    if (std::filesystem::is_directory(fonts)) {
        g_pack_fonts_dir = fonts.string();
        if (std::filesystem::is_regular_file(fonts / "fonts.xml")) {
            g_pack_fonts_xml = (fonts / "fonts.xml").string();
        }
        if (std::filesystem::is_regular_file(fonts / "font_fallback.xml")) {
            g_pack_font_fallback_xml = (fonts / "font_fallback.xml").string();
            if (g_pack_fonts_xml.empty()) {
                g_pack_fonts_xml = g_pack_font_fallback_xml;
            }
        }
    }
}

std::string translate_bionic_guest_path(const char* path) {
    if (!path || path[0] != '/' || std::strncmp(path, "/system/", 8) != 0) {
        return {};
    }
    // Lexically normalize to eliminate ".." traversal (e.g. /system/fonts/../etc/fonts.xml
    // resolves cleanly to /system/etc/fonts.xml; /system/fonts/../../etc/passwd does not match).
    const std::string norm = std::filesystem::path(path).lexically_normal().generic_string();
    if (norm.rfind("/system/", 0) != 0) {
        return {};
    }
    std::lock_guard<std::mutex> lock(g_pack_paths_mu);
    if (g_pack_fonts_dir.empty()) {
        return {};
    }
    if (norm == "/system/etc/fonts.xml" && !g_pack_fonts_xml.empty()) {
        return g_pack_fonts_xml;
    }
    if (norm == "/system/etc/font_fallback.xml" && !g_pack_font_fallback_xml.empty()) {
        return g_pack_font_fallback_xml;
    }
    if (norm == "/system/fonts" || norm == "/system/fonts/") {
        return g_pack_fonts_dir;
    }
    if (norm.rfind("/system/fonts/", 0) == 0) {
        const std::string rel = norm.substr(14);
        if (!rel.empty() && rel.find("..") == std::string::npos &&
            rel.find('\\') == std::string::npos) {
            return g_pack_fonts_dir + "/" + rel;
        }
    }
    return {};
}

FILE* bionic_to_host_file(FILE* f) {
    if (f == reinterpret_cast<FILE*>(&g_bionic_sF[0])) return stdin;
    if (f == reinterpret_cast<FILE*>(&g_bionic_sF[1])) return stdout;
    if (f == reinterpret_cast<FILE*>(&g_bionic_sF[2])) return stderr;
    return f;
}

void* bionic_sF_table() {
    return &g_bionic_sF[0];
}

FILE** bionic_stdin_ptr() {
    return &g_bionic_stdin;
}

FILE** bionic_stdout_ptr() {
    return &g_bionic_stdout;
}

FILE** bionic_stderr_ptr() {
    return &g_bionic_stderr;
}

extern "C" [[noreturn]] void bionic_assert2(const char* file, int line, const char* func, const char* expr) {
    std::fprintf(stderr, "[Artlet][GuestAssert] %s:%d: %s: assertion \"%s\" failed\n",
                 file ? file : "?", line, func ? func : "?", expr ? expr : "?");
    std::abort();
}

void register_bionic_libc_ext_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };

    // sysconf / pathconf / syscall / abort message
    bionic_system::Api<false, [](int code) { errno = code; }>::install(add);
    files::Api<false, [](int code) { errno = code; }>::install(add);
    charset::install<[](int code) { errno = code; }>(add);
    timers::Api<[](int code) { errno = code; }>::install(add);
    walk::Api<[](int code) { errno = code; }>::install(add);
    callbacks::Api<[](int code) { errno = code; }>::install(add, add);
    diagnostics::install(add, add);
    pipes::install(add);
    dns::install_tables(add);
    reg("error", &diagnostics::native_error);
    reg("error_at_line", &diagnostics::native_error_at_line);
    reg("pathconf", &bionic_pathconf);
    reg("fpathconf", &bionic_fpathconf);
    reg("syscall", &bionic_syscall);
    reg("android_set_abort_message", &bionic_android_set_abort_message);

    // Bionic LP64 long double (__float128)
    reg("strtold", &bionic_strtold);
    reg("strtold_l", &bionic_strtold_l);
    reg("wcstold", &bionic_wcstold);
    reg("wcstold_l", &bionic_wcstold_l);

    // Locale & *_l family
    reg("__ctype_get_mb_cur_max", &bionic_ctype_get_mb_cur_max);
    reg("newlocale", &bionic_newlocale);
    reg("freelocale", &bionic_freelocale);
    reg("uselocale", &bionic_uselocale);
    reg("setlocale", &bionic_setlocale);
    reg("localeconv", &std::localeconv);

    reg("iswalpha_l", &bionic_iswalpha_l);
    reg("iswblank_l", &bionic_iswblank_l);
    reg("iswcntrl_l", &bionic_iswcntrl_l);
    reg("iswdigit_l", &bionic_iswdigit_l);
    reg("iswlower_l", &bionic_iswlower_l);
    reg("iswprint_l", &bionic_iswprint_l);
    reg("iswpunct_l", &bionic_iswpunct_l);
    reg("iswspace_l", &bionic_iswspace_l);
    reg("iswupper_l", &bionic_iswupper_l);
    reg("iswxdigit_l", &bionic_iswxdigit_l);
    reg("iswalnum_l", &bionic_iswalnum_l);
    reg("iswgraph_l", &bionic_iswgraph_l);
    reg("towlower_l", &bionic_towlower_l);
    reg("towupper_l", &bionic_towupper_l);
    reg("tolower_l", &bionic_tolower_l);
    reg("toupper_l", &bionic_toupper_l);
    reg("isalnum_l", &bionic_isalnum_l);
    reg("isalpha_l", &bionic_isalpha_l);
    reg("isblank_l", &bionic_isblank_l);
    reg("iscntrl_l", &bionic_iscntrl_l);
    reg("isdigit_l", &bionic_isdigit_l);
    reg("isgraph_l", &bionic_isgraph_l);
    reg("islower_l", &bionic_islower_l);
    reg("isprint_l", &bionic_isprint_l);
    reg("ispunct_l", &bionic_ispunct_l);
    reg("isspace_l", &bionic_isspace_l);
    reg("isupper_l", &bionic_isupper_l);
    reg("isxdigit_l", &bionic_isxdigit_l);
    reg("__assert", &bionic_legacy_assert);
    reg("__assert2", &bionic_assert2);
    reg("strcoll", &std::strcoll);
    reg("strcoll_l", &bionic_strcoll_l);
    reg("strxfrm", &std::strxfrm);
    reg("strxfrm_l", &bionic_strxfrm_l);
    reg("strftime", &std::strftime);
    reg("strftime_l", &bionic_strftime_l);
    reg("strtol_l", &bionic_strtol_l);
    reg("strtoul_l", &bionic_strtoul_l);
    reg("strtoll_l", &bionic_strtoll_l);
    reg("strtoull_l", &bionic_strtoull_l);
    reg("strtod_l", &bionic_strtod_l);
    reg("strtof_l", &bionic_strtof_l);
    reg("wcscoll", &std::wcscoll);
    reg("wcscoll_l", &bionic_wcscoll_l);
    reg("wcsxfrm", &std::wcsxfrm);
    reg("wcsxfrm_l", &bionic_wcsxfrm_l);

    // Wide-char & multibyte conversions
    reg("btowc", &std::btowc);
    reg("wctob", &std::wctob);
    reg("mbrlen", &std::mbrlen);
    reg("mbrtowc", &std::mbrtowc);
    reg("mbsnrtowcs", &::mbsnrtowcs);
    reg("mbsrtowcs", &std::mbsrtowcs);
    reg("mbtowc", &std::mbtowc);
    reg("wcrtomb", &std::wcrtomb);
    reg("wcsnrtombs", &::wcsnrtombs);
    reg("wcsrtombs", &std::wcsrtombs);
    reg("wcslen", &std::wcslen);
    reg("wcscmp", &std::wcscmp);
    reg("wcsncmp", &std::wcsncmp);
    reg("wcscpy", &std::wcscpy);
    reg("wcschr", static_cast<wchar_t* (*)(const wchar_t*, wchar_t)>(&::wcschr));
    reg("wcstod", &std::wcstod);
    reg("wcstof", &std::wcstof);
    reg("wcstol", &std::wcstol);
    reg("wcstoll", &std::wcstoll);
    reg("wcstoul", &std::wcstoul);
    reg("wcstoull", &std::wcstoull);
    reg("wmemchr", static_cast<wchar_t* (*)(const wchar_t*, wchar_t, size_t)>(&::wmemchr));
    reg("wmemcmp", &std::wmemcmp);
    reg("wmemcpy", &std::wmemcpy);
    reg("wmemmove", &std::wmemmove);
    reg("wmemset", &std::wmemset);

    // Extended stdio
    reg("getc", &bionic_getc);
    reg("fgetc", &bionic_getc);
    reg("ungetc", &bionic_ungetc);
    reg("fgets", &bionic_fgets);
    reg("fseeko", &bionic_fseeko);
    reg("fseeko64", &bionic_fseeko);
    reg("ftello", &bionic_ftello);
    reg("ftello64", &bionic_ftello);
    reg("feof", &bionic_feof);
    reg("ferror", &bionic_ferror);
    reg("clearerr", &bionic_clearerr);
    reg("setvbuf", &bionic_setvbuf);
    reg("setbuf", &bionic_setbuf);
    reg("fdopen", &::fdopen);
    reg("remove", static_cast<int (*)(const char*)>(&vfs::paths::remove));
    reg("vasprintf", &::vasprintf);
    reg("asprintf", &::asprintf);
    reg("vprintf", &std::vprintf);
    reg("getchar", &std::getchar);
    reg("putchar", &std::putchar);

    // Additional FORTIFY, strings, PRNG, locking, and auxval symbols (MMKV & NDK)
    reg("__open_2", &bionic_open_2);
    reg("__read_chk", &bionic_read_chk);
    reg("__strcat_chk", &bionic_strcat_chk);
    reg("__strchr_chk", &bionic_strchr_chk);
    reg("flock", &::flock);
    reg("mkstemp", &vfs::paths::temporary);
    reg("rand", &std::rand);
    reg("srand", &std::srand);
    reg("strcspn", &std::strcspn);
    reg("strspn", &std::strspn);
    reg("getauxval", &bionic_getauxval);

    // POSIX filesystem, stat, dirent, ioctl, syslog, random, time
    reg("stat", &bionic_stat);
    reg("stat64", &bionic_stat);
    reg("lstat", &bionic_lstat);
    reg("lstat64", &bionic_lstat);
    reg("fstat", &vfs::stat_fd);
    reg("fstat64", &vfs::stat_fd);
    reg("fstatat", &bionic_fstatat);
    reg("fstatat64", &bionic_fstatat);
    reg("statvfs", &vfs::paths::vfs_stat);
    reg("statvfs64", &vfs::paths::vfs_stat);
    reg("fstatvfs", &::fstatvfs);
    reg("fstatvfs64", &::fstatvfs);
    reg("opendir", &bionic_opendir);
    reg("alphasort", &::alphasort);
    reg("alphasort64", &::alphasort);
    reg("fdopendir", &::fdopendir);
    reg("readdir", &::readdir);
    reg("readdir64", &::readdir);
    reg("closedir", &::closedir);
    reg("rewinddir", &::rewinddir);
    reg("chdir", &vfs::paths::chdir);
    reg("fchdir", &vfs::paths::fchdir);
    reg("chmod", &vfs::paths::chmod);
    reg("fchmod", &::fchmod);
    reg("fchmodat", &vfs::paths::fchmodat);
    reg("openat", &bionic_openat);
    reg("openat64", &bionic_openat);
    reg("unlinkat", &vfs::paths::unlinkat);
    reg("mkdirat", &vfs::paths::mkdirat);
    reg("renameat", &vfs::paths::renameat);
    reg("symlink", &vfs::paths::symlink);
    reg("symlinkat", &vfs::paths::symlinkat);
    reg("link", &vfs::paths::link);
    reg("linkat", &vfs::paths::linkat);
    reg("readlink", &vfs::readlink);
    reg("readlinkat", &vfs::readlinkat);
    reg("truncate", &vfs::paths::truncate);
    reg("truncate64", &vfs::paths::truncate);
    reg("utimensat", &::utimensat);
    reg("sendfile", &::sendfile);
    reg("sendfile64", &::sendfile);
    reg("isatty", +[](int fd) { return ::isatty(session::descriptor(fd)); });
    reg("ioctl", &bionic_ioctl);
    reg("openlog", &::openlog);
    reg("syslog", &bionic_syslog);
    reg("closelog", &::closelog);
    reg("getrandom", &::getrandom);
    reg("arc4random", &bionic_arc4random);
    reg("arc4random_buf", &bionic_arc4random_buf);
    reg("arc4random_uniform", &bionic_arc4random_uniform);
    reg("setenv", &::setenv);
    reg("unsetenv", &::unsetenv);
    reg("clock_getres", &::clock_getres);
    reg("gmtime_r", &::gmtime_r);
    reg("timerfd_create", &::timerfd_create);
    reg("timerfd_settime", &::timerfd_settime);
    reg("timerfd_gettime", &::timerfd_gettime);

    // Flutter / Dart runtime libc extensions
    reg("poll", &bionic_poll);
    reg("__poll_chk", &bionic_poll_chk);
    reg("__fwrite_chk", &bionic_fwrite_chk);
    reg("perror", &std::perror);
    reg("__openat_2", &bionic_openat_2);
    reg("__pread_chk", &bionic_pread_chk);
    reg("__write_chk", &bionic_write_chk);
    reg("__readlink_chk", &bionic_readlink_chk);
    reg("__strncpy_chk2", &bionic_strncpy_chk2);

    // Sockets, epoll, inotify, network interface enumeration (Linux x86_64 UAPI-identical)
    reg("socket", &resource_limits::make_socket);
    reg("accept", &resource_limits::accept_connection);
    reg("accept4", &resource_limits::accept_flags);
    reg("bind", &::bind);
    reg("connect", &::connect);
    reg("listen", &::listen);
    reg("getsockname", &::getsockname);
    reg("getpeername", &::getpeername);
    reg("getsockopt", &::getsockopt);
    reg("setsockopt", &::setsockopt);
    reg("sendto", &::sendto);
    reg("recvfrom", &::recvfrom);
    reg("send", &::send);
    reg("recv", &::recv);
    reg("sendmsg", &::sendmsg);
    reg("recvmsg", &::recvmsg);
    reg("socketpair", &resource_limits::socket_pair);
    reg("shutdown", &::shutdown);
    reg("__cmsg_nxthdr", &::__cmsg_nxthdr);
    reg("in6addr_any", const_cast<in6_addr*>(&in6addr_any));
    reg("in6addr_loopback", const_cast<in6_addr*>(&in6addr_loopback));
    reg("inet_addr", &::inet_addr);
    reg("inet_aton", &::inet_aton);
    reg("inet_ntoa", &::inet_ntoa);
    reg("inet_network", &::inet_network);
    reg("inet_lnaof", &::inet_lnaof);
    reg("inet_netof", &::inet_netof);
    reg("inet_makeaddr", &::inet_makeaddr);
    reg("inet_ntop", &::inet_ntop);
    reg("inet_pton", &::inet_pton);
    reg("if_nametoindex", &::if_nametoindex);
    reg("if_indextoname", &::if_indextoname);
    reg("getifaddrs", &::getifaddrs);
    reg("freeifaddrs", &::freeifaddrs);

    reg("epoll_create", &::epoll_create);
    reg("epoll_create1", &::epoll_create1);
    reg("epoll_ctl", &::epoll_ctl);
    reg("epoll_wait", &::epoll_wait);
    reg("eventfd", &::eventfd);
    reg("readv", &session::readv);
    reg("writev", &resource_limits::writev);
    reg("inotify_init", &::inotify_init);
    reg("inotify_init1", &::inotify_init1);
    reg("inotify_add_watch", &vfs::paths::watch);
    reg("inotify_rm_watch", &::inotify_rm_watch);

    // Process, scheduling, memory, strings, env, timezone
    reg("faccessat", &bionic_faccessat);
    reg("futimens", &::futimens);
    reg("getrusage", &::getrusage);
    process::install<[](int error) { errno = error; }>(reg);
    reg("posix_madvise", &::posix_madvise);
    reg("malloc_usable_size", &::malloc_usable_size);
    reg("memalign", &::memalign);
    reg("strcasestr", static_cast<const char* (*)(const char*, const char*)>(&::strcasestr));
    reg("strtok_r", &::strtok_r);
    reg("gmtime", &std::gmtime);
    add("environ", static_cast<void*>(&::environ));
}

}  // namespace artlet::guest
