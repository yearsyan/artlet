#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <nl_types.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define CHECK(test)                                                                                \
    do {                                                                                           \
        if (!(test)) return "native: " #test;                                                      \
    } while (0)
#define LOOKUP(name)                                                                               \
    do {                                                                                           \
        name = dlsym(libc, #name);                                                                 \
        CHECK(name);                                                                               \
    } while (0)
extern int artlet_trace_leaf(int (*trace)(void**, int), void**, int);

static int (*backtrace)(void**, int);
static char** (*backtrace_symbols)(void* const*, int);
static void (*backtrace_symbols_fd)(void* const*, int, int);
static void* (*tzalloc)(const char*);
static void (*tzfree)(void*);
static struct tm* (*localtime_rz)(void*, const time_t*, struct tm*);
static time_t (*mktime_z)(void*, struct tm*);

__attribute__((noinline, disable_tail_calls, visibility("default"))) const char*
artlet_trace_caller(void) {
    void* frames[16] = {0};
    CHECK(backtrace(frames, 0) == 0 && !backtrace_symbols(frames, -1));
    CHECK(artlet_trace_leaf(backtrace, frames, 1) == 1 && frames[0] && !frames[1]);
    int n = artlet_trace_leaf(backtrace, frames, 16);
    CHECK(n >= 2 && n <= 16);
    char** labels = backtrace_symbols(frames, n);
    CHECK(labels && strstr(labels[0], "libtrace_leaf.so") &&
          strstr(labels[0], "artlet_trace_leaf+"));
    CHECK(strstr(labels[1], "libabi_family_probe.so") && strstr(labels[1], "artlet_trace_caller+"));
    for (int i = 0; i < n; ++i) {
        Dl_info info = {0};
        CHECK(dladdr(frames[i], &info) && info.dli_fname);
        CHECK(!strstr(labels[i], "libartlet_nb"));
    }
    int fds[2];
    CHECK(!pipe(fds));
    backtrace_symbols_fd(frames, 2, fds[1]);
    close(fds[1]);
    char text[1024] = {0};
    ssize_t length = read(fds[0], text, sizeof(text) - 1);
    close(fds[0]);
    CHECK(length > 0 && strstr(text, labels[0]) && strstr(text, labels[1]) &&
          text[length - 1] == '\n');
    free(labels);
    return NULL;
}

typedef struct {
    void* ny;
    void* ktm;
} Zones;
static const char* zone_roundtrip(Zones* zones) {
    struct tm a, b;
    time_t t = 1704067200;  // 2024-01-01 00:00:00 UTC
    CHECK(localtime_rz(zones->ny, &t, &a) == &a && a.tm_hour == 19 && a.tm_isdst == 0 &&
          a.tm_gmtoff == -18000 && a.tm_zone && *a.tm_zone);
    CHECK(localtime_rz(zones->ktm, &t, &b) == &b && b.tm_hour == 5 && b.tm_min == 45 &&
          b.tm_gmtoff == 20700);
    CHECK(mktime_z(zones->ny, &a) == t && mktime_z(zones->ktm, &b) == t);
    // Both occurrences of 01:30 at the November 2024 DST transition.
    for (int i = 0; i < 2; ++i) {
        t = 1730611800 + i * 3600;
        CHECK(localtime_rz(zones->ny, &t, &a) && a.tm_isdst == 1 - i && a.tm_hour == 1 &&
              a.tm_min == 30);
        CHECK(mktime_z(zones->ny, &a) == t);
    }
    return NULL;
}

static void* worker(void* arg) {
    const char* failure = artlet_trace_caller();
    for (int i = 0; i < 10 && !failure; ++i)
        failure = zone_roundtrip(arg);
    return (void*)failure;
}

static const char* clocks(void) {
    void* utc = tzalloc(NULL);
    CHECK(utc);
    struct tm zero;
    time_t epoch = 0;
    CHECK(localtime_rz(utc, &epoch, &zero) && !zero.tm_gmtoff && zero.tm_year == 70);
    zero.tm_mon = 12;
    CHECK(mktime_z(utc, &zero) == 31536000 && zero.tm_mon == 0 && zero.tm_year == 71);
    tzfree(utc);
    errno = 0;
    CHECK(!tzalloc("Invalid/Zone") && errno != 0);
    Zones zones = {tzalloc("America/New_York"), tzalloc("Asia/Kathmandu")};
    CHECK(zones.ny && zones.ktm);
    struct tm future;
    time_t july = 4907001600LL;
    CHECK(localtime_rz(zones.ny, &july, &future) && future.tm_isdst == 1 &&
          future.tm_gmtoff == -14400 && mktime_z(zones.ny, &future) == july);
    struct tm gap = {
        .tm_year = 124, .tm_mon = 2, .tm_mday = 10, .tm_hour = 2, .tm_min = 30, .tm_isdst = -1};
    CHECK(mktime_z(zones.ny, &gap) == -1);
    gap.tm_isdst = 0;
    CHECK(mktime_z(zones.ny, &gap) == 1710055800 && gap.tm_hour == 3 && gap.tm_isdst == 1);
    CHECK(!tzalloc("../../etc/localtime"));
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, worker, &zones));
    const char* failure = NULL;
    for (int i = 0; i < 10 && !failure; ++i)
        failure = zone_roundtrip(&zones);
    void* other = NULL;
    CHECK(!pthread_join(thread, &other));
    tzfree(zones.ktm);
    tzfree(zones.ny);
    return failure ? failure : (const char*)other;
}

static const char* terminals(void* libc) {
    int (*tcgetwinsize)(int, struct winsize*);
    int (*tcsetwinsize)(int, const struct winsize*);
    LOOKUP(tcgetwinsize);
    LOOKUP(tcsetwinsize);
    struct termios state = {0}, readback = {0};
    errno = 0;
    CHECK(tcgetattr(0, &state) == -1 && errno == ENOTTY);
    char name[64];
    CHECK(ttyname_r(0, name, sizeof(name)) == ENOTTY);
    CHECK(ttyname_r(-1, name, sizeof(name)) == EBADF);
    const char* env = getenv("ARTLET_PROBE_PTY");
    CHECK(env);
    int fd = atoi(env);
    CHECK(fd >= 3 && isatty(fd));
    CHECK(ttyname(fd) && !strcmp(ttyname(fd), "/dev/tty"));
    CHECK(!ttyname_r(fd, name, sizeof(name)) && !strcmp(name, "/dev/tty"));
    CHECK(ttyname_r(fd, name, 3) == ERANGE);
    CHECK(tcgetattr(fd, &state) == 0);
    CHECK(tcsetattr(fd, 99, &state) == -1 && errno == EINVAL);
    CHECK(cfsetispeed(&state, B9600) == 0 && cfgetospeed(&state) == B9600);
    CHECK(cfsetospeed(&state, B38400) == 0 && cfgetispeed(&state) == B38400);
    CHECK(cfsetspeed(&state, 0x2000) == -1 && errno == EINVAL && cfgetospeed(&state) == B38400);
    CHECK(!cfsetspeed(&state, B9600));
    cfmakeraw(&state);
    CHECK((state.c_cflag & CSIZE) == CS8 && !(state.c_lflag & (ICANON | ECHO | ISIG | IEXTEN)));
    CHECK(state.c_cc[VMIN] == 1 && !state.c_cc[VTIME]);
    state.c_cc[VMIN] = 2;
    state.c_cc[VTIME] = 3;
    CHECK(!tcsetattr(fd, TCSANOW, &state) && !tcgetattr(fd, &readback));
    CHECK(!(readback.c_lflag & (ECHO | ICANON)) && readback.c_cc[VMIN] == 2 &&
          readback.c_cc[VTIME] == 3);
    CHECK(cfgetospeed(&readback) == B9600);
    CHECK(!ioctl(fd, TCGETS, &readback) && readback.c_cc[VMIN] == 2);
    CHECK(!tcflow(fd, TCOOFF) && !tcflow(fd, TCOON) && !tcdrain(fd));
    CHECK(!tcflush(fd, TCIOFLUSH));
    CHECK(tcflow(fd, 69) == -1 && errno == EINVAL);
    CHECK(tcsendbreak(0, 0) == -1 && errno == ENOTTY);
    struct winsize size = {33, 99, 100, 101}, check = {0};
    CHECK(!tcsetwinsize(fd, &size) && !tcgetwinsize(fd, &check));
    CHECK(!memcmp(&size, &check, sizeof(size)));
    CHECK(tcgetwinsize(0, &check) == -1 && errno == ENOTTY);
    return NULL;
}

const char* probe_bionic_native(void) {
    void* libc = dlopen("libc.so", RTLD_NOW);
    CHECK(libc);
    LOOKUP(backtrace);
    LOOKUP(backtrace_symbols);
    LOOKUP(backtrace_symbols_fd);
    LOOKUP(tzalloc);
    LOOKUP(tzfree);
    LOOKUP(localtime_rz);
    LOOKUP(mktime_z);
    uint16_t (*_getshort)(const unsigned char*);
    uint32_t (*_getlong)(const unsigned char*);
    void (*__putshort)(uint16_t, unsigned char*);
    void (*__putlong)(uint32_t, unsigned char*);
    LOOKUP(_getshort);
    LOOKUP(_getlong);
    LOOKUP(__putshort);
    LOOKUP(__putlong);
    unsigned char bytes[7] = {0};
    __putshort(0x89ab, bytes + 1);
    __putlong(0xcdef1234, bytes + 3);
    CHECK(!memcmp(bytes + 1, "\x89\xab\xcd\xef\x12\x34", 6));
    CHECK(_getshort(bytes + 1) == 0x89ab && _getlong(bytes + 3) == 0xcdef1234);
    nl_catd catalog = catopen("test", 0);
    CHECK(catalog == (nl_catd)-1);
    const char* fallback = "fallback";
    CHECK(catgets(catalog, 1, 2, fallback) == fallback);
    CHECK(catclose(catalog) == -1 && errno == EBADF);
    const char* failure = artlet_trace_caller();
    if (!failure) failure = terminals(libc);
    if (!failure) failure = clocks();
    dlclose(libc);
    return failure;
}
