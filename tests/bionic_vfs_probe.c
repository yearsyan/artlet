// Android LP64 ABI and behavioral checks for the VFS and resource limits.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <mntent.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) return "vfs: " #x;                                                               \
    } while (0)

#ifdef __aarch64__
static long svc(long nr, long a, long b, long c, long d) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    return x0;
}
#endif

static const char* limits(void) {
    struct rlimit original, prior, changed;
    struct rlimit64 wide;
    CHECK(!getrlimit(RLIMIT_NOFILE, &original) && original.rlim_cur > 64);
    CHECK(original.rlim_cur == sysconf(_SC_OPEN_MAX) && original.rlim_cur <= original.rlim_max);
    CHECK(!getrlimit64(RLIMIT_NOFILE, &wide) && wide.rlim_max == original.rlim_max);
    CHECK(!prlimit64(getpid(), RLIMIT_NOFILE, NULL, &wide));
    CHECK(prlimit(0, 999, NULL, &prior) == -1 && errno == EINVAL);
    CHECK(prlimit(getpid() + 1, RLIMIT_NOFILE, NULL, &prior) == -1 && errno == EPERM);
    changed = original;
    changed.rlim_cur = original.rlim_max + 1;
    CHECK(setrlimit(RLIMIT_NOFILE, &changed) == -1 && errno == EINVAL);
    changed.rlim_max = changed.rlim_cur;
    CHECK(setrlimit(RLIMIT_NOFILE, &changed) == -1 && errno == EPERM);
    changed = original;
    changed.rlim_cur = original.rlim_cur - 1;
    CHECK(!prlimit(0, RLIMIT_NOFILE, &changed, &prior));
    CHECK(!memcmp(&prior, &original, sizeof(prior)));
    CHECK(!syscall(SYS_prlimit64, 0, RLIMIT_NOFILE, NULL, &prior) &&
          prior.rlim_cur == changed.rlim_cur);
    CHECK(!syscall(SYS_getrlimit, RLIMIT_NOFILE, &prior) && prior.rlim_cur == changed.rlim_cur);
#ifdef __aarch64__
    errno = EDOM;
    CHECK(!svc(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, (long)&prior) &&
          prior.rlim_cur == changed.rlim_cur);
    CHECK(svc(SYS_getrlimit, -1, (long)&prior, 0, 0) == -EINVAL && errno == EDOM);
#endif
    FILE* fp = fopen("/proc/self/limits", "r");
    CHECK(fp);
    char line[256];
    int rows = 0, matched = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (!strncmp(line, "Max ", 4)) ++rows;
        if (!strncmp(line, "Max open files", 14)) {
            unsigned long long soft, hard;
            matched = sscanf(line + 14, "%llu %llu", &soft, &hard) == 2 &&
                      soft == changed.rlim_cur && hard == changed.rlim_max;
        }
    }
    fclose(fp);
    CHECK(rows == 16 && matched);
    CHECK(!setrlimit64(RLIMIT_NOFILE, &wide));
    CHECK(sysconf(_SC_OPEN_MAX) == original.rlim_cur);
    changed.rlim_cur = 0;
    CHECK(!syscall(SYS_setrlimit, RLIMIT_NOFILE, &changed));
    int fail = open("no-create-974", O_CREAT | O_RDWR, 0600);
    int why = errno;
    int pair[2] = {-1, -1};
    int dup_error = dup(STDOUT_FILENO) == -1 && errno == EMFILE;
    int pipe_error = pipe2(pair, O_NONBLOCK) == -1 && errno == EMFILE;
    int socket_error = socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == -1 && errno == EMFILE;
    CHECK(!setrlimit(RLIMIT_NOFILE, &original));
    CHECK(dup_error && pipe_error && socket_error && pair[0] == -1 && pair[1] == -1);
    CHECK(fail == -1 && why == EMFILE && access("no-create-974", F_OK) == -1);
    CHECK(!getrlimit(RLIMIT_NOFILE, &prior) && prior.rlim_cur == original.rlim_cur);
    CHECK(!getrlimit(RLIMIT_FSIZE, &original));
    int fd = open("size974", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    changed = original;
    changed.rlim_cur = 5;
    CHECK(!setrlimit(RLIMIT_FSIZE, &changed));
    ssize_t n = write(fd, "abcdef", 6);
    int full = write(fd, "x", 1) == -1 && errno == EFBIG;
    int grow = ftruncate(fd, 7) == -1 && errno == EFBIG;
    ssize_t partial = pwrite(fd, "abc", 3, 4);
    CHECK(lseek(fd, 1, SEEK_SET) == 1);
    struct iovec vec[] = {{"123", 3}, {"456", 3}};
    ssize_t vectored = writev(fd, vec, 2);
    CHECK(!setrlimit(RLIMIT_FSIZE, &original));
    CHECK(n == 5 && full && grow && partial == 1 && vectored == 4);
    CHECK(!ftruncate(fd, 7) && !close(fd) && !unlink("size974"));
    return NULL;
}

static const char* mounts(void) {
    FILE* fp = setmntent(MOUNTED, "r");
    CHECK(fp);
    struct mntent* row;
    int proc = 0, data = 0;
    while ((row = getmntent(fp))) {
        if (!strcmp(row->mnt_dir, "/proc"))
            proc = hasmntopt(row, "nosuid") != NULL && !hasmntopt(row, "nos");
        if (!strcmp(row->mnt_dir, "/data")) data = hasmntopt(row, "rw") != NULL;
    }
    CHECK(proc && data && endmntent(fp) == 1 && endmntent(NULL) == 1);
    CHECK(!setmntent("/proc/self/mounts", "w"));
    const char* path = "mounts974";
    fp = fopen(path, "w");
    CHECK(fp && fputs("# test\nbogus\ntmp /space\\040dir tmpfs rw,nodev,size=10 1 2\nlast /last "
                      "tmpfs ro 0 0\n",
                      fp) >= 0);
    CHECK(!fclose(fp));
    fp = setmntent(path, "r");
    char buf[256];
    struct mntent out;
    CHECK(fp && getmntent_r(fp, &out, buf, sizeof(buf)) == &out);
    CHECK(!strcmp(out.mnt_dir, "/space\\040dir") && out.mnt_passno == 2 && out.mnt_freq == 1);
    CHECK(out.mnt_opts >= buf && out.mnt_opts < buf + sizeof(buf));
    CHECK(hasmntopt(&out, "size") == strstr(out.mnt_opts, "size=10") && !hasmntopt(&out, "dev"));
    CHECK(!getmntent_r(fp, &out, buf, 6) && errno == ERANGE);
    CHECK(!getmntent_r(fp, &out, buf, sizeof(buf)));
    CHECK(endmntent(fp) == 1 && !unlink(path));
    return NULL;
}

static const char* fifo(void) {
    CHECK(mkfifo("/proc/self/forbidden-pipe", 0600) == -1);
    CHECK(mkfifo("/etc/forbidden-pipe", 0600) == -1);
    CHECK(!mkdir("fifo974", 0700));
    int dir = open("fifo974", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    CHECK(!mkfifoat(dir, "pipe", 0600));
    CHECK(mkfifoat(dir, "pipe", 0600) == -1 && errno == EEXIST);
    struct stat st;
    CHECK(!stat("fifo974/pipe", &st) && S_ISFIFO(st.st_mode));
    int reader = openat(dir, "pipe", O_RDONLY | O_NONBLOCK);
    CHECK(reader >= 0);
    int writer = open("fifo974/pipe", O_WRONLY | O_NONBLOCK);
    CHECK(writer >= 0);
    CHECK(!unlink("fifo974/pipe"));
    char buf[3];
    CHECK(write(writer, "abc", 3) == 3 && read(reader, buf, 3) == 3 && !memcmp(buf, "abc", 3));
    close(writer);
    close(reader);
    CHECK(!mkfifo("fifo974/pipe", 0600) && !unlink("fifo974/pipe"));
    CHECK(!syscall(SYS_mknodat, dir, "other", S_IFIFO | 0600, 0));
    CHECK(!unlink("fifo974/other"));
    CHECK(syscall(SYS_mknodat, dir, "blocked", S_IFCHR | 0600, 0) == -1 && errno == EPERM);
#ifdef __aarch64__
    CHECK(!svc(SYS_mknodat, dir, (long)"a64", S_IFIFO | 0600, 0));
    CHECK(!unlink("fifo974/a64"));
#endif
    close(dir);
    CHECK(!rmdir("fifo974"));
    return NULL;
}

static int compare(const FTSENT** a, const FTSENT** b) {
    return strcmp((*a)->fts_name, (*b)->fts_name);
}

static const char* trees(void) {
    _Static_assert(offsetof(FTSENT, fts_name) == 120 && sizeof(FTS) == 80, "LP64");
    CHECK(!mkdir("fts974", 0700) && !mkdir("fts974/sub", 0700));
    const char* files[] = {"fts974/b", "fts974/a", "fts974/sub/c"};
    for (int i = 0; i < 3; ++i) {
        int fd = open(files[i], O_CREAT | O_WRONLY, 0600);
        CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
        close(fd);
    }
    char* roots[] = {"fts974", NULL};
    FTS* t = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, compare);
    CHECK(t && fts_children(t, 0) && !strcmp(fts_children(t, 0)->fts_name, roots[0]));
    FTSENT* top = fts_read(t);
    CHECK(top && top->fts_info == FTS_D && top->fts_level == 0 && top->fts_parent->fts_level == -1);
    CHECK(top->fts_statp && S_ISDIR(top->fts_statp->st_mode) && t->fts_cur == top);
    top->fts_number = 17;
    FTSENT* a = fts_children(t, FTS_NAMEONLY);
    CHECK(a && !strcmp(a->fts_name, "a") && a->fts_link && !strcmp(a->fts_link->fts_name, "b"));
    a = fts_children(t, 0);
    CHECK(a && a->fts_link && a->fts_parent == top && a->fts_namelen == 1);
    CHECK(!fts_set(t, a->fts_link, FTS_SKIP));
    CHECK(fts_read(t) == a && a->fts_info == FTS_F && !strcmp(a->fts_accpath, "fts974/a"));
    CHECK(a->fts_statp && a->fts_statp->st_size == 2 && a->fts_pathlen == strlen(a->fts_path));
    CHECK(fts_set(t, a, 999) == -1 && errno == EINVAL);
    CHECK(!fts_set(t, a, FTS_AGAIN) && fts_read(t) == a);
    FTSENT* sub = fts_read(t);
    CHECK(sub && sub->fts_info == FTS_D && !strcmp(sub->fts_name, "sub"));
    CHECK(!fts_set(t, sub, FTS_SKIP) && fts_read(t) == sub && sub->fts_info == FTS_DP);
    CHECK(fts_read(t) == top && top->fts_info == FTS_DP && top->fts_number == 17);
    errno = EDOM;
    CHECK(!fts_read(t) && !errno && !fts_close(t));
    char* logical[] = {"fts974", "absent974", NULL};
    t = fts_open(logical, FTS_LOGICAL | FTS_NOSTAT, NULL);
    CHECK(t);
    int pre = 0, post = 0, count = 0, missing = 0;
    FTSENT* e;
    while ((e = fts_read(t))) {
        CHECK(!e->fts_statp);
        if (e->fts_info == FTS_D)
            ++pre;
        else if (e->fts_info == FTS_DP)
            ++post;
        else if (e->fts_info == FTS_NSOK)
            ++count;
        else if (e->fts_info == FTS_NS && e->fts_errno == ENOENT)
            ++missing;
    }
    CHECK(!errno && pre == 2 && post == 2 && count == 3 && missing == 1 && !fts_close(t));
    char* links[] = {"/proc/mounts", NULL};
    t = fts_open(links, FTS_PHYSICAL, NULL);
    CHECK(t && (e = fts_read(t)) && e->fts_info == FTS_SL);
    CHECK(!fts_set(t, e, FTS_FOLLOW) && fts_read(t) == e && e->fts_info == FTS_F);
    CHECK(!fts_close(t));
    for (int i = 0; i < 3; ++i)
        CHECK(!unlink(files[i]));
    CHECK(!rmdir("fts974/sub") && !rmdir("fts974"));
    return NULL;
}

const char* probe_bionic_vfs(void) {
    const char* err = limits();
    if (!err) err = mounts();
    if (!err) err = fifo();
    if (!err) err = trees();
    return err;
}
