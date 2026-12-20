#include <dlfcn.h>
#include <errno.h>
#include <error.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(test)                                                                                \
    do {                                                                                           \
        if (!(test)) return "diagnostics: " #test;                                                 \
    } while (0)

static unsigned prefixes;
static void prefix(void) {
    ++prefixes;
    fprintf(stderr, "guest-%u:", error_message_count);
}

static const char* check_time(void) {
    const time_t january = 1704067200;  // 2024-01-01 00:00 UTC
    const time_t july = 1719792000;
    struct tm value;
    CHECK(!setenv("TZ", "UTC0", 1));
    tzset();
    CHECK(!daylight && timezone == 0 && !strcmp(tzname[0], "UTC"));
    CHECK(localtime_r(&january, &value) && value.tm_hour == 0 && value.tm_isdst == 0);
    CHECK(!setenv("TZ", "EST5EDT,M3.2.0/2,M11.1.0/2", 1));
    tzset();
    CHECK(daylight && timezone == 18000 && !strcmp(tzname[0], "EST") && !strcmp(tzname[1], "EDT"));
    CHECK(localtime_r(&january, &value) && value.tm_hour == 19 && value.tm_isdst == 0);
    CHECK(localtime_r(&july, &value) && value.tm_hour == 20 && value.tm_isdst > 0);
    CHECK(mktime(&value) == july);
    CHECK(!setenv("TZ", "GMT-8", 1));
    CHECK(localtime(&january)->tm_hour == 8 && !daylight && timezone == -28800);
    return NULL;
}

const char* probe_bionic_diagnostics(void) {
    void* libc = dlopen("libc.so", RTLD_NOW);
    CHECK(libc);
    CHECK(dlsym(libc, "sys_signame") == sys_signame);
    CHECK(dlsym(libc, "sys_siglist") == sys_siglist);
    CHECK(dlsym(libc, "daylight") == &daylight);
    CHECK(dlsym(libc, "error_message_count") == &error_message_count);
    CHECK(dlsym(libc, "error_print_progname") == &error_print_progname);
    CHECK(dlsym(libc, "error_one_per_line") == &error_one_per_line);
    dlclose(libc);
    CHECK(!strcmp(sys_signame[SIGUSR1], "USR1") && !strcmp(sys_signame[SIGBUS], "BUS"));
    CHECK(!strcmp(sys_siglist[SIGUSR2], "User signal 2"));
    CHECK(!sys_siglist[0] && !sys_signame[32] && !sys_siglist[64]);
    CHECK(!strcmp(strsignal(SIGSEGV), "Segmentation fault"));
    CHECK(!strcmp(strsignal(SIGUSR1), "User signal 1"));
    CHECK(!strcmp(strsignal(SIGRTMIN), "Real-time signal 0"));
    CHECK(!strcmp(strsignal(-1), "Unknown signal -1"));
    psignal(SIGBUS, "probe976");

    char small[4] = {0};
    CHECK(!strcmp(strerror(EAGAIN), "Try again"));
    CHECK(!strcmp(strerror(ETIMEDOUT), "Connection timed out"));
    CHECK(strerror_r(EAGAIN, small, sizeof(small)) == ERANGE && !strcmp(small, "Try"));
    const char* old_name = getprogname();
    setprogname("/guest/bin/probe976");
    CHECK(!strcmp(getprogname(), "probe976"));
    error_message_count = 0;
    error(0, ETIMEDOUT, "errno %d", ETIMEDOUT);
    CHECK(error_message_count == 1);
    error_print_progname = prefix;
    error_one_per_line = 1;
    char copy[] = "unit.c";
    error_at_line(0, 0, copy, 19, "line %s %d", "test", 123);
    copy[0] = 'x';
    error_at_line(37, 0, "unit.c", 19, "suppressed976");
    CHECK(error_message_count == 2 && prefixes == 1);
    error_at_line(0, 0, "unit.c", 20, "different line");
    error_at_line(0, 0, "other.c", 20, "different file");
    error_one_per_line = 0;
    error_at_line(0, 0, "other.c", 20, "no filter");
    error(0, 0, "hook %d", 976);
    CHECK(error_message_count == 6 && prefixes == 5);
    error_print_progname = NULL;
    error_message_count = 0;
    setprogname(old_name);
    const char* current = getenv("TZ");
    char* saved = current ? strdup(current) : NULL;
    const char* failure = check_time();
    if (saved)
        setenv("TZ", saved, 1);
    else
        unsetenv("TZ");
    free(saved);
    tzset();
    return failure;
}
