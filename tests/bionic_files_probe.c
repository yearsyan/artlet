// Bionic file and directory checks using Android headers and real guest function pointers.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <glob.h>
#include <grp.h>
#include <iconv.h>
#include <pwd.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) return "libc: " #expr;                                                        \
    } while (0)

static const char* identities(void) {
    struct passwd pw, *user;
    struct group gr, *group;
    char buf[513];
    CHECK(getpwnam_r("u2_a15", &pw, buf, sizeof(buf), &user) == 0 && user == &pw);
    CHECK(pw.pw_uid == 210015 && !strcmp(pw.pw_dir, "/data"));
    user = getpwnam("shell");
    CHECK(user && user->pw_uid == 2000);
    CHECK(!getpwnam("u0_a3_cache") && errno == ENOENT);
    CHECK(getgrnam_r("inet", &gr, buf + 1, 512, &group) == 0 && group == &gr);
    CHECK(gr.gr_gid == 3003 && !strcmp(gr.gr_name, "inet"));
    CHECK(gr.gr_mem && !strcmp(gr.gr_mem[0], "inet") && !gr.gr_mem[1]);
    CHECK(getgrgid_r(1000, &gr, buf, 1, &group) == ERANGE && !group);
    CHECK(getgrnam_r("u1_a9_cache", &gr, buf, 512, &group) == 0 && gr.gr_gid == 120009);
    group = getgrnam("u2_a15_ext_cache");
    CHECK(group && group->gr_gid == 240015);
    group = getgrgid(50042);
    CHECK(group && !strcmp(group->gr_name, "all_a42"));
    group = getgrnam("u0_i42");
    CHECK(group && group->gr_gid == 90042);
    CHECK(!getgrnam("u1000000_a0") && errno == ENOENT);
    CHECK(getlogin_r(buf, sizeof(buf)) == 0 && !strcmp(getlogin(), buf));
    user = getpwnam(buf);
    CHECK(user && user->pw_uid == getuid());
    gid_t gid = 0;
    int n = 0;
    CHECK(getgrouplist("system", 1000, NULL, &n) == -1 && n == 1);
    CHECK(getgrouplist("system", 1000, &gid, &n) == 1 && gid == 1000);
    CHECK(getgroups(1, &gid) == 1 && gid == getgid());
    CHECK(syscall(SYS_getgroups, 1, &gid) == 1 && gid == getgid());
    setpwent();
    user = getpwent();
    CHECK(user && user->pw_uid == 0);
    endpwent();
    setgrent();
    group = getgrent();
    CHECK(group && group->gr_gid == 0);
    endgrent();
    return NULL;
}

static const char* encoding(void) {
    char src[] = "A\xe4\xb8\xad\xf0\x9f\x8c\x8d";
    char utf16[] = "\x00\x41\x4e\x2d\xd8\x3c\xdf\x0d";
    char buf[64], *in = src, *out = buf;
    size_t left = sizeof(src) - 1, space = 7;
    iconv_t cd = iconv_open("UTF-16BE", "utf_8");
    CHECK(cd != (iconv_t)-1);
    CHECK(iconv(cd, &in, &left, &out, &space) == (size_t)-1 && errno == E2BIG);
    CHECK(in == src + 4 && out == buf + 4 && left == 4 && space == 3);
    space = 4;
    CHECK(!iconv(cd, &in, &left, &out, &space) && !left && !space && !memcmp(buf, utf16, 8));
    CHECK(!iconv(cd, NULL, NULL, NULL, NULL));
    in = src + 1;
    left = 1;
    CHECK(iconv(cd, &in, &left, &out, &space) == (size_t)-1 && errno == EINVAL && left == 1);
    in = "\xff";
    left = 1;
    CHECK(iconv(cd, &in, &left, &out, &space) == (size_t)-1 && errno == EILSEQ && left == 1);
    CHECK(!iconv_close(cd));
    cd = iconv_open("UTF8", "UTF16BE");
    in = utf16;
    left = 8;
    out = buf;
    space = sizeof(buf);
    CHECK(!iconv(cd, &in, &left, &out, &space) && !memcmp(buf, src, 8));
    CHECK(!iconv_close(cd));
    cd = iconv_open("US-ASCII//TRANSLIT", "utf-8");
    in = src;
    left = 8;
    out = buf;
    space = sizeof(buf);
    CHECK(iconv(cd, &in, &left, &out, &space) == 2 && !memcmp(buf, "A??", 3));
    CHECK(!iconv_close(cd));
    cd = iconv_open("ASCII//IGNORE", "UTF8");
    in = src;
    left = 8;
    out = buf;
    space = sizeof(buf);
    CHECK(iconv(cd, &in, &left, &out, &space) == (size_t)-1 && errno == EILSEQ && !left &&
          out == buf + 1);
    CHECK(!iconv_close(cd));
    CHECK(iconv_open("invalid", "UTF8") == (iconv_t)-1 && errno == EINVAL);
    cd = iconv_open("UTF32BE", "UTF-8");
    in = src + 4;
    left = 4;
    out = buf + 1;
    space = 4;
    CHECK(!iconv(cd, &in, &left, &out, &space) && !memcmp(buf + 1, "\x00\x01\xf3\x0d", 4));
    CHECK(!iconv_close(cd));
    CHECK(iconv_close((iconv_t)-1) == -1 && errno == EBADF);
    return NULL;
}

#ifdef __aarch64__
static long raw(long nr, long a, long b, long c, long d, long e) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
                     : "memory", "cc");
    return x0;
}
#endif

static const char* metadata(void) {
    struct statx x, other;
    struct stat st;
    const char* path = "/proc/meminfo";
    const char* key = "security.selinux";
    char value[128], names[256];
    CHECK(!stat(path, &st) && !statx(AT_FDCWD, path, 0, STATX_BASIC_STATS, &x));
    CHECK(S_ISREG(x.stx_mode) && x.stx_ino == st.st_ino && (x.stx_mask & STATX_INO));
    CHECK(!syscall(SYS_statx, AT_FDCWD, path, 0, STATX_BASIC_STATS, &other));
    CHECK(!memcmp(&x, &other, sizeof(x)));
    CHECK(statx(AT_FDCWD, path, 0x6000, 0, &x) == -1 && errno == EINVAL);
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && !statx(fd, "", AT_EMPTY_PATH, STATX_TYPE, &other) &&
          x.stx_ino == other.stx_ino);
    ssize_t n = getxattr(path, key, NULL, 0);
    CHECK(n == sizeof("u:object_r:proc_meminfo:s0"));
    CHECK(lgetxattr(path, key, value, n - 1) == -1 && errno == ERANGE);
    CHECK(fgetxattr(fd, key, value, n) == n && !strcmp(value, "u:object_r:proc_meminfo:s0"));
    CHECK(syscall(SYS_getxattr, path, key, value, n) == n);
    CHECK(listxattr(path, names, sizeof(names)) == (ssize_t)strlen(key) + 1 && !strcmp(key, names));
    CHECK(flistxattr(fd, names, sizeof(names)) == llistxattr(path, NULL, 0));
    CHECK(fsetxattr(fd, key, "bad", 3, 0) == -1 && errno == EPERM);
    CHECK(getxattr(path, "user.missing", NULL, 0) == -1 && errno == ENODATA);
    CHECK(getxattr("/proc/self/nonexistent972", key, value, n) == -1 && errno == ENOENT);
#ifdef __aarch64__
    errno = EDOM;
    CHECK(raw(SYS_statx, AT_FDCWD, (long)path, 0, STATX_BASIC_STATS, (long)&other) == 0);
    CHECK(raw(SYS_getxattr, (long)path, (long)key, (long)value, n, 0) == n);
    CHECK(raw(SYS_listxattr, (long)path, (long)names, 1, 0, 0) == -ERANGE && errno == EDOM);
#endif
    close(fd);
    return NULL;
}

static int select_text(const struct dirent* entry) {
    return strstr(entry->d_name, ".txt") != NULL;
}
static int reverse(const struct dirent** a, const struct dirent** b) {
    return strcmp((*b)->d_name, (*a)->d_name);
}

static int seen, dirs, errors;
static int visit(const char* path, const struct stat* st, int kind, struct FTW* location) {
    if (!location || !path[location->base]) return 7;
    if (kind == FTW_F && S_ISREG(st->st_mode) && st->st_size == 3)
        ++seen;
    else if (kind == FTW_DP && S_ISDIR(st->st_mode)) {
        if (location->level == 0 && (seen != 3 || dirs != 1)) return 8;
        ++dirs;
    } else
        return 9;
    return 0;
}

static int stop(const char* path, const struct stat* st, int kind) {
    return kind == FTW_D && S_ISDIR(st->st_mode) ? 42 : 0;
}
static int stop64(const char* path, const struct stat64* st, int kind) {
    return kind == FTW_D && S_ISDIR(st->st_mode) ? 43 : 0;
}
static int stop_n64(const char* path, const struct stat64* st, int kind, struct FTW* location) {
    return location->level == 0 ? stop64(path, st, kind) : 0;
}
static int on_error(const char* path, int code) {
    if (path && code == ENOENT) ++errors;
    return 1;
}

static const char* traversal(void) {
    const char* root = "walk972";
    const char* files[] = {"walk972/b.txt", "walk972/a.txt", "walk972/sub/z.txt"};
    CHECK(!mkdir(root, 0700) && !mkdir("walk972/sub", 0700));
    for (size_t i = 0; i < 3; ++i) {
        int fd = open(files[i], O_CREAT | O_RDWR | O_TRUNC, 0600);
        CHECK(fd >= 0 && write(fd, "abc", 3) == 3);
        if (!i) {
            char value[128], other[128];
            ssize_t n = getxattr(files[i], "security.selinux", value, sizeof(value));
            CHECK(n > 0 && !strcmp(value, "u:object_r:app_data_file:s0"));
            CHECK(fgetxattr(fd, "security.selinux", other, sizeof(other)) == n &&
                  !memcmp(value, other, n));
            CHECK(!setxattr(files[i], "user.note", "hello", 5, XATTR_CREATE));
            CHECK(setxattr(files[i], "user.note", "no", 2, XATTR_CREATE) == -1 && errno == EEXIST);
            n = flistxattr(fd, value, sizeof(value));
            CHECK(n == sizeof("security.selinux") + sizeof("user.note"));
            CHECK(!strcmp(value, "security.selinux") &&
                  !strcmp(value + sizeof("security.selinux"), "user.note"));
            CHECK(fgetxattr(fd, "user.note", value, sizeof(value)) == 5 &&
                  !memcmp(value, "hello", 5));
            CHECK(!fsetxattr(fd, "user.note", "ok", 2, XATTR_REPLACE));
            CHECK(getxattr(files[i], "user.note", value, sizeof(value)) == 2 &&
                  !memcmp(value, "ok", 2));
            CHECK(!removexattr(files[i], "user.note"));
            CHECK(fgetxattr(fd, "user.note", value, sizeof(value)) == -1 && errno == ENODATA);
            CHECK(!lsetxattr(files[i], "user.note", "abc", 3, XATTR_CREATE));
            CHECK(!fremovexattr(fd, "user.note"));
            CHECK(!syscall(SYS_setxattr, files[i], "user.note", "abc", 3, XATTR_CREATE));
            CHECK(!lremovexattr(files[i], "user.note"));
        }
        close(fd);
    }
    int fd = open(root, O_DIRECTORY | O_RDONLY);
    struct statx info;
    CHECK(fd >= 0 && !statx(fd, "sub/z.txt", 0, STATX_SIZE, &info) && info.stx_size == 3);
    struct dirent** names = NULL;
    int n = scandirat(fd, ".", &names, select_text, reverse);
    CHECK(n == 2 && !strcmp(names[0]->d_name, "b.txt") && !strcmp(names[1]->d_name, "a.txt"));
    for (int i = 0; i < n; ++i)
        free(names[i]);
    free(names);
    struct dirent64** large = NULL;
    n = scandirat64(fd, "sub", &large, NULL, NULL);
    CHECK(n == 3);
    for (int i = 0; i < n; ++i)
        free(large[i]);
    free(large);
    close(fd);
    n = scandir("/proc", &names, NULL, alphasort);
    CHECK(n > 0);
    int found = 0;
    for (int i = 0; i < n; ++i) {
        if (!strcmp(names[i]->d_name, "meminfo")) found = 1;
        free(names[i]);
    }
    free(names);
    CHECK(found);
    glob_t g = {0};
    g.gl_offs = 1;
    CHECK(!glob("walk972/*.txt", GLOB_DOOFFS, NULL, &g) && g.gl_pathc == 2);
    CHECK(!g.gl_pathv[0] && !strcmp(g.gl_pathv[1], files[1]) && !g.gl_pathv[3]);
    CHECK(!glob("walk972/*/?.txt", GLOB_DOOFFS | GLOB_APPEND, NULL, &g));
    CHECK(g.gl_pathc == 3 && !strcmp(g.gl_pathv[3], files[2]) && !g.gl_pathv[4]);
    globfree(&g);
    CHECK(!glob("/proc/meminf?", 0, NULL, &g) && g.gl_pathc == 1);
    globfree(&g);
    CHECK(glob("walk972/missing/*", 0, on_error, &g) == GLOB_ABORTED && errors == 1);
    CHECK(glob("walk972/*.none", 0, NULL, &g) == GLOB_NOMATCH);
    CHECK(!glob("walk972/s*", GLOB_MARK, NULL, &g) && !strcmp(g.gl_pathv[0], "walk972/sub/"));
    globfree(&g);
    CHECK(!glob("walk972/absent", GLOB_NOCHECK, NULL, &g) &&
          !strcmp(g.gl_pathv[0], "walk972/absent"));
    globfree(&g);
    CHECK(!nftw(root, visit, 1, FTW_DEPTH | FTW_PHYS) && seen == 3 && dirs == 2);
    CHECK(ftw(root, stop, 1) == 42);
    CHECK(ftw64(root, stop64, 1) == 43);
    CHECK(nftw64(root, stop_n64, 1, FTW_PHYS) == 43);
    CHECK(nftw(root, visit, 1, FTW_CHDIR) == -1 && errno == ENOTSUP);
    for (size_t i = 0; i < 3; ++i)
        CHECK(!unlink(files[i]));
    CHECK(!rmdir("walk972/sub") && !rmdir(root));
    return NULL;
}

const char* probe_bionic_files(void) {
    const char* error = identities();
    if (!error) error = encoding();
    if (!error) error = metadata();
    if (!error) error = traversal();
    return error;
}
