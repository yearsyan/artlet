#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/compatibility.hpp"
#include "platform/guest_session.hpp"
#include "platform/virtual_files.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#ifdef __APPLE__
#include "guest/rewriter/imports.hpp"
#endif

namespace artlet::guest::diagnostics {
namespace {
int checked(int rc) {
    if (rc < 0) set_host_error(errno);
    return rc;
}
int failure(int error) {
    set_host_error(error);
    return -1;
}
int no_child(unsigned options, int type = -1, int id = 0) {
    constexpr unsigned common = 0xe000000bu;
    if (type == -1) return options & ~common ? EINVAL : ECHILD;
    if (type < 0 || type > 3 || (type == 1 && id <= 0) || (type == 2 && id < 0) ||
        !(options & 14) || (options & ~(common | 0x01000004u)))
        return EINVAL;
    return ECHILD;
}
int advise_error(unsigned flags) {
    compat::degraded("process_madvise", "DENIED");
    return flags ? EINVAL : EPERM;
}
// Only signal zero is a pure existence check. Do not forward a numeric
// guest PID or process group to a host signal delivery function.
int signal_error(int pid, int sig, bool group) {
    if (unsigned(sig) > 64 || (group && pid < 0)) return EINVAL;
    if (group ? (pid != 0 && pid != session::get_group(0))
              : (pid != 0 && pid != ::getpid() && pid != -session::get_group(0)))
        return ESRCH;
    if (sig == 0) return 0;
    compat::degraded(group ? "killpg" : "kill", "DENIED");
    return EPERM;
}
int signal_check(int pid, int sig, bool group) {
    int err = signal_error(pid, sig, group);
    return err ? failure(err) : 0;
}
int open_master(int flags) {
    // Bionic O_RDWR, O_NOCTTY, O_NONBLOCK, O_CLOEXEC and O_LARGEFILE.
    if ((flags & 3) != 2 || (flags & ~(3 | 256 | 2048 | 32768 | 0x80000))) return failure(EINVAL);
    int host = O_RDWR | O_NOCTTY;
    if (flags & 2048) host |= O_NONBLOCK;
    if (flags & 0x80000) host |= O_CLOEXEC;
    return checked(vfs::open_at(AT_FDCWD, "/dev/ptmx", host, 0));
}
int unlock(int fd) {
    int zero = 0;
    return checked(session::control(fd, 0x40045431, &zero));
}
int pts_name(int fd, char* buf, size_t len) {
    if (!buf) return set_host_error(EINVAL);
    int id = session::master_id(fd);
    if (id < 0) return set_host_error(ENOTTY);
    auto path = "/dev/pts/" + std::to_string(id);
    if (len <= path.size()) return set_host_error(ERANGE);
    std::memcpy(buf, path.c_str(), path.size() + 1);
    return 0;
}

int open_pair(int* master, int* slave, char* name, void* attr, const winsize* size) {
    if (!master || !slave) return failure(EFAULT);
    int m = open_master(2 | 256);
    if (m < 0) return -1;
    int s = -1;
    auto discard = [&] {
        int saved = errno;
        if (s >= 0) ::close(s);
        ::close(m);
        errno = saved;
        return -1;
    };
    char path[32];
    if (unlock(m) < 0 || pts_name(m, path, sizeof path)) return discard();
    s = checked(vfs::open_at(AT_FDCWD, path, O_RDWR | O_NOCTTY, 0));
    if (s < 0 || (attr && terminal_ioctl(s, 0x5402, attr) < 0) ||
        (size && checked(::ioctl(s, TIOCSWINSZ, size)) < 0))
        return discard();
    if (name) std::memcpy(name, path, std::strlen(path) + 1);
    *master = m;
    *slave = s;
    return 0;
}
int terminal_value(int fd, unsigned request) {
    int value = 0;
    return checked(session::control(fd, request, &value)) < 0 ? -1 : value;
}
}  // namespace

void install_session(const Register& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("getppid", +[] { return session::snapshot().parent; });
    reg("getpgid", +[](int pid) { return checked(session::get_group(pid)); });
    reg("getpgrp", +[] { return session::get_group(0); });
    reg("getsid", +[](int pid) { return checked(session::get_session(pid)); });
    reg("setpgid", +[](int pid, int group) { return checked(session::set_group(pid, group)); });
    reg("setpgrp", +[] { return checked(session::set_group(0, 0)); });
    reg("setsid", +[] { return checked(session::create_session()); });
    reg("kill", +[](int pid, int sig) { return signal_check(pid, sig, false); });
    reg("killpg", +[](int group, int sig) { return signal_check(group, sig, true); });
    reg("wait", +[](int*) { return failure(no_child(0)); });
    reg("waitpid", +[](int, int*, int options) { return failure(no_child(options)); });
    reg("wait4", +[](int, int*, int options, void*) { return failure(no_child(options)); });
    reg(
        "waitid", +[](int type, int id, void*, int options) {
            return failure(type < 0 ? EINVAL : no_child(options, type, id));
        });
    reg(
        "initgroups", +[](const char*, unsigned) {
            compat::degraded("initgroups", "DENIED");
            return failure(EPERM);
        });
    reg(
        "process_madvise", +[](int, const void*, size_t, int, unsigned flags) -> ssize_t {
            return failure(advise_error(flags));
        });
    reg("posix_openpt", &open_master);
    reg("getpt", +[] { return open_master(2 | 256); });
    reg("grantpt", +[](int fd) { return session::master_id(fd) < 0 ? failure(ENOTTY) : 0; });
    reg("unlockpt", &unlock);
    reg("ptsname_r", &pts_name);
    reg(
        "ptsname", +[](int fd) -> char* {
            thread_local char path[32];
            return pts_name(fd, path, sizeof path) ? nullptr : path;
        });
    reg("openpty", &open_pair);
    reg(
        "login_tty", +[](int fd) {
            compat::degraded("login_tty", "PARTIAL");
            return checked(session::login(fd));
        });
    reg("tcgetpgrp", +[](int fd) { return terminal_value(fd, 0x540f); });
    reg("tcgetsid", +[](int fd) { return terminal_value(fd, 0x5429); });
    reg(
        "tcsetpgrp",
        +[](int fd, int group) { return checked(session::control(fd, 0x5410, &group)); });
}
}  // namespace artlet::guest::diagnostics

namespace artlet::guest::bionic_system {
std::optional<long> dispatch_session(uint64_t nr, const uint64_t* a, bool arm64) {
    if (nr == 173) return session::snapshot().parent;
    if (!a && nr != 157) return std::nullopt;
    int saved = errno;
    int rc;
    switch (nr) {
        case 129: return -diagnostics::signal_error(int(a[0]), int(a[1]), false);
        case 154: rc = session::set_group(int(a[0]), int(a[1])); break;
        case 155: rc = session::get_group(int(a[0])); break;
        case 156: rc = session::get_session(int(a[0])); break;
        case 157: rc = session::create_session(); break;
        case 159: return -EPERM;  // setgroups
        case 260: return -diagnostics::no_child(unsigned(a[2]));
        case 95:
            return int(a[0]) < 0 ? -EINVAL
                                 : -diagnostics::no_child(unsigned(a[3]), int(a[0]), int(a[1]));
        case 440: return -diagnostics::advise_error(unsigned(a[4]));
        case 29: {  // ioctl. Keep raw Linux errors independent of the libc TLS slot.
            auto req = unsigned(a[1]);
            void* arg = reinterpret_cast<void*>(data_address(a[2], arm64));
            if (session::control_request(req))
                rc = session::control(int(a[0]), req, arg);
            else if ((req >= 0x5401 && req <= 0x5404) || req == 0x5413 || req == 0x5414) {
#ifdef __APPLE__
                int previous = a64::guest_errno;
#endif
                rc = diagnostics::terminal_ioctl(int(a[0]), req, arg);
#ifdef __APPLE__
                int error = a64::guest_errno;
                a64::guest_errno = previous;
#else
                int error = errno;
#endif
                errno = saved;
                return rc < 0 ? -error : rc;
            } else
                return std::nullopt;
            break;
        }
        default: return std::nullopt;
    }
    long result = rc < 0 ? -files::linux_error(errno) : rc;
    errno = saved;
    return result;
}
}  // namespace artlet::guest::bionic_system
