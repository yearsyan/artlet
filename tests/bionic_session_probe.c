#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utmp.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            static char msg[160];                                                                  \
            snprintf(msg, sizeof msg, "session line=%d errno=%d %s", __LINE__, errno, #x);         \
            return msg;                                                                            \
        }                                                                                          \
    } while (0)
static int proc_matches(int tty) {
    FILE* f = fopen("/proc/self/stat", "r");
    if (!f) return 0;
    char line[1024] = {};
    fgets(line, sizeof line, f);
    fclose(f);
    char* tail = strrchr(line, ')');
    int parent, group, sid, dev, fg;
    return tail && sscanf(tail + 1, " %*c %d %d %d %d %d", &parent, &group, &sid, &dev, &fg) == 5 &&
           parent == getppid() && group == getpgrp() && sid == getsid(0) &&
           (tty ? dev != 0 && fg == group : dev == 0 && fg == -1);
}
static int listed(const char* path) {
    DIR* dir = opendir("/dev/pts");
    if (!dir) return 0;
    int found = 0;
    struct dirent* ent;
    while ((ent = readdir(dir)))
        if (!strcmp(ent->d_name, path + 9)) found = 1;
    closedir(dir);
    return found;
}
const char* probe_bionic_session(void) {
    pid_t self = getpid();
    CHECK(self == syscall(SYS_getpid) && getppid() == 1 && syscall(SYS_getppid) == 1);
    CHECK(getpgrp() == 1 && getpgid(self) == 1 && getsid(0) == 1 && proc_matches(0));
    CHECK(getpgid(0x7fffffff) == -1 && errno == ESRCH);
    CHECK(!setpgid(0, 1) && syscall(SYS_setpgid, 0, 1) == 0);
    CHECK(setpgid(0, -1) == -1 && errno == EINVAL);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    CHECK(syscall(SYS_wait4, -1, NULL, WNOHANG, NULL) == -1 && errno == ECHILD);
    CHECK(initgroups("guest", 10000) == -1 && errno == EPERM);
    CHECK(syscall(SYS_process_madvise, -1, NULL, 0, 0, 0) == -1 && errno == EPERM);
    void* libc = dlopen("libc.so", RTLD_NOW);
    CHECK(libc);
    ssize_t (*advice)(int, const void*, size_t, int, unsigned) = dlsym(libc, "process_madvise");
    CHECK(advice && advice(-1, NULL, 0, 0, 1) == -1 && errno == EINVAL);
    CHECK(!dlsym(libc, "artlet_missing_session_probe"));
    CHECK(!dlsym(libc, "/not-for-logs/private-field"));
    int (*fork_pty)(int*, char*, void*, void*) = dlsym(libc, "forkpty");
    CHECK(fork_pty && fork_pty(NULL, NULL, NULL, NULL) == -1 && errno == ENOSYS);
    CHECK(!kill(self, 0) && !killpg(getpgrp(), 0) && syscall(SYS_kill, self, 0) == 0);
    CHECK(kill(0x7fffffff, 0) == -1 && errno == ESRCH);
    CHECK(!dlclose(libc));
    CHECK(syscall(9999L, 0, 0, 0, 0, 0, 0) == -1 && errno == ENOSYS);

    int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    CHECK(m >= 0 && (fcntl(m, F_GETFD) & FD_CLOEXEC));
    CHECK(!grantpt(m));
    char path[64], actual[64];
    CHECK(ptsname_r(m, path, 3) == ERANGE);
    CHECK(!ptsname_r(m, path, sizeof path) && !strncmp(path, "/dev/pts/", 9));
    CHECK(!strcmp(ptsname(m), path) && listed(path));
    int id = -1;
    CHECK(!ioctl(m, TIOCGPTN, &id) && id == atoi(path + 9));
    CHECK(open(path, O_RDWR | O_NOCTTY) < 0 && errno == EIO);
    CHECK(ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY) == -1 && errno == EIO);
    int alias = dup(m);
    CHECK(alias >= 0 && !close(m) && !unlockpt(alias));
    int locked = -1;
    CHECK(!syscall(SYS_ioctl, alias, TIOCGPTLCK, &locked) && locked == 0);
    int peer = ioctl(alias, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
    CHECK(peer >= 0 && (fcntl(peer, F_GETFD) & FD_CLOEXEC) && !strcmp(ttyname(peer), path));
    CHECK(!close(peer));
    int s = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    CHECK(s >= 0 && isatty(s) && !ttyname_r(s, actual, sizeof actual) && !strcmp(actual, path));
    struct stat st;
    CHECK(!stat(path, &st) && S_ISCHR(st.st_mode) && !access(path, R_OK | W_OK));
    dev_t device = st.st_rdev;
    CHECK(device && !fstat(s, &st) && S_ISCHR(st.st_mode) && device == st.st_rdev);
    CHECK(tcgetsid(s) == -1 && errno == ENOTTY);
    CHECK(!close(s) && !close(alias));
    CHECK(access(path, F_OK) == -1 && errno == ENOENT);
    m = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    CHECK(m >= 0 && !unlockpt(m) && !close(m));
    m = getpt();
    CHECK(m >= 0 && !close(m));
    struct winsize size = {.ws_row = 24, .ws_col = 80}, out = {};
    CHECK(!openpty(&m, &s, path, NULL, &size));
    CHECK(!ioctl(s, TIOCGWINSZ, &out) && out.ws_row == 24 && out.ws_col == 80);
    struct termios attr;
    CHECK(!tcgetattr(s, &attr));
    cfmakeraw(&attr);
    CHECK(!tcsetattr(s, TCSANOW, &attr));
    CHECK(setsid() == self && getsid(self) == self && getpgrp() == self);
    CHECK(setsid() == -1 && errno == EPERM);
    CHECK(setpgrp() == -1 && errno == EPERM);
    CHECK(syscall(SYS_getsid, 0) == self && syscall(SYS_getpgid, 0) == self);
    CHECK(!ioctl(s, TIOCSCTTY, 0) && tcgetsid(s) == self && tcgetpgrp(m) == self);
    CHECK(!tcsetpgrp(s, self) && tcgetpgrp(s) == self && proc_matches(1));
    CHECK(tcsetpgrp(s, self + 1) == -1 && errno == EPERM);
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY);
    CHECK(tty >= 0 && !close(tty));
    CHECK(!ioctl(s, TIOCNOTTY, 0) && proc_matches(0));
    CHECK(!fcntl(m, F_SETFL, O_NONBLOCK) && !fcntl(s, F_SETFL, O_NONBLOCK));
    CHECK(!login_tty(s) && tcgetsid(0) == self && tcgetpgrp(1) == self);
    CHECK(isatty(0) && isatty(1) && !strcmp(ttyname(2), path));
    CHECK(!fstat(0, &st) && S_ISCHR(st.st_mode));
    int extra = dup(1);
    CHECK(extra >= 0 && tcgetsid(extra) == self && !close(extra));
    char ch;
    struct pollfd pending = {0, POLLIN, 0};
    CHECK(write(m, "m", 1) == 1 && poll(&pending, 1, 1000) == 1 && (pending.revents & POLLIN));
    CHECK(read(0, &ch, 1) == 1 && ch == 'm');
    CHECK(write(1, "s", 1) == 1 && read(m, &ch, 1) == 1 && ch == 's');
    struct iovec v = {.iov_base = &ch, .iov_len = 1};
    CHECK(write(m, "v", 1) == 1 && poll(&pending, 1, 1000) == 1);
    CHECK(readv(0, &v, 1) == 1 && ch == 'v');
    CHECK(writev(2, &v, 1) == 1 && read(m, &ch, 1) == 1 && ch == 'v');
    CHECK(!close(m) && proc_matches(0));
    return NULL;
}
