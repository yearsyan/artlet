#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <semaphore.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            static char msg[200];                                                                  \
            snprintf(msg, sizeof msg, "transfer errno=%d %s", errno, #expr);                       \
            return msg;                                                                            \
        }                                                                                          \
    } while (0)

static void* post_thread(void* sem) {
    usleep(10000);
    return (void*)(intptr_t)sem_post(sem);
}

static const char* named_semaphore(void) {
    const char* name = "/artlet-probe";
    sem_unlink(name);
    CHECK(sem_open(name, 0) == SEM_FAILED && errno == ENOENT);
    CHECK(sem_open("/bad/sem", O_CREAT, 0600, 1) == SEM_FAILED && errno == EINVAL);
    CHECK(sem_open(name, O_CREAT | O_EXCL, 0600, UINT32_MAX) == SEM_FAILED && errno == EINVAL);
    sem_t* a = sem_open(name, O_CREAT | O_EXCL, 0600, 1);
    CHECK(a != SEM_FAILED);
    CHECK(sem_open(name, O_CREAT | O_EXCL, 0600, 2) == SEM_FAILED && errno == EEXIST);
    sem_t* b = sem_open(name, 0);
    CHECK(b == a && !sem_trywait(a));
    CHECK(sem_trywait(b) == -1 && errno == EAGAIN);
    struct timespec past = {1, 0};
    CHECK(sem_timedwait(b, &past) == -1 && errno == ETIMEDOUT);
    CHECK(!sem_close(a) && !sem_unlink(name));
    CHECK(sem_open(name, 0) == SEM_FAILED && errno == ENOENT);
    sem_t* c = sem_open(name, O_CREAT, 0600, 2);
    CHECK(c != SEM_FAILED && c != b);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, post_thread, b));
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    CHECK(!sem_timedwait(b, &until));
    void* result;
    CHECK(!pthread_join(thread, &result) && !result);
    int value = -1;
    CHECK(!sem_getvalue(c, &value) && value == 2);
    CHECK(!sem_close(b) && !sem_close(c));
    c = sem_open(name, 0);
    CHECK(c != SEM_FAILED && !sem_getvalue(c, &value) && value == 2);
    CHECK(!sem_unlink(name) && !sem_close(c));
    return NULL;
}

// Private Bionic resolver layout, independent of the host SDK.
struct probe_state {
    uint32_t netid;
    int retrans, retry;
    unsigned long options;
    int count;
    struct sockaddr_in servers[4];
    uint16_t id;
    char* search[7];
    char domain[256];
    unsigned long flags;
    uint8_t ndots;
    unsigned char reserved[103];
    int error;
    unsigned char tail[512];
};
_Static_assert(offsetof(struct probe_state, error) == 520, "LP64 resolver layout");
typedef unsigned char byte;
static const char* resolver(void) {
    void* libc = dlopen("libc.so", RTLD_NOW);
    CHECK(libc);
    const char* helpers[] = {"__p_query", "__fp_query", "__p_cdname", "__p_fqname",
                             "__res_isourserver"};
    for (size_t i = 0; i < sizeof helpers / sizeof helpers[0]; ++i)
        CHECK(dlsym(libc, helpers[i]));
#define LOAD(symbol, result, ...)                                                                  \
    result (*symbol)(__VA_ARGS__) = dlsym(libc, "__" #symbol);                                     \
    CHECK(symbol)
    typedef struct probe_state* State;
    LOAD(res_ninit, int, State);
    LOAD(res_nclose, void, State);
    LOAD(res_nmkquery, int, State, int, const char*, int, int, const byte*, int, const byte*, byte*,
         int);
    LOAD(res_nquery, int, State, const char*, int, int, byte*, int);
    LOAD(res_nquerydomain, int, State, const char*, const char*, int, int, byte*, int);
    LOAD(res_nsearch, int, State, const char*, int, int, byte*, int);
    LOAD(res_nsend, int, State, const byte*, int, byte*, int);
    LOAD(sym_ston, int, const void*, const char*, int*);
    LOAD(sym_ntos, const char*, const void*, int, int*);
    LOAD(sym_ntop, const char*, const void*, int, int*);
    LOAD(p_secstodate, const char*, unsigned long);
    LOAD(p_fqnname, const byte*, const byte*, const byte*, int, char*, int);
    LOAD(p_option, const char*, unsigned long);
    LOAD(p_time, const char*, uint32_t);
    LOAD(p_rcode, const char*, int);
    LOAD(loc_aton, int, const char*, byte*);
    LOAD(loc_ntoa, const char*, const byte*, char*, size_t);
    LOAD(fp_nquery, void, const byte*, int, FILE*);
    LOAD(p_cdnname, const byte*, const byte*, const byte*, int, FILE*);
#undef LOAD
    int ok = 0;
    const void* types = dlsym(libc, "__p_type_syms");
    const void* classes = dlsym(libc, "__p_class_syms");
    CHECK(types && classes && sym_ston(types, "aaaa", &ok) == 28 && ok);
    CHECK(!strcmp(sym_ntos(classes, 1, &ok), "IN") && ok);
    CHECK(sym_ntop(types, 1, &ok) && ok);
    CHECK(!strcmp(p_secstodate(0), "19700101000000"));
    CHECK(!strcmp(p_option(0x40000000), "edns0") && p_time(60) && !strcmp(p_rcode(3), "NXDOMAIN"));
    byte packet[512], reply[512], loc[16];
    char text[256];
    CHECK(loc_aton("37 47 0 N 122 23 0 W 10m", loc) == 16);
    memset(text, 0x5a, sizeof text);
    CHECK(loc_ntoa(loc, text, 8) == text && !text[7] && text[8] == 0x5a);
    struct probe_state a = {0}, b = {0};
    CHECK(!res_ninit(&a) && !res_ninit(&b) && (a.options & 1));
    const char* port = getenv("ARTLET_PROBE_DNS");
    CHECK(port && atoi(port) > 0);
    a.count = 1;
    a.servers[0] = (struct sockaddr_in){
        .sin_family = AF_INET, .sin_port = htons(atoi(port)), .sin_addr = {htonl(INADDR_LOOPBACK)}};
    a.retry = a.retrans = 1;
    a.options = 0x2c1;
    a.search[0] = "test";
    a.search[1] = NULL;
    a.ndots = 1;
    int n = res_nmkquery(&a, 0, "unit.test.", 1, 1, NULL, 0, NULL, packet, sizeof packet);
    CHECK(n == 27 && (packet[2] & 1));
    CHECK(p_fqnname(packet + 12, packet, n, text, sizeof text) == packet + n - 4 &&
          !strcmp(text, "unit.test."));
    FILE* out = fopen("/data/local/tmp/res-debug", "w+");
    CHECK(out);
    CHECK(p_cdnname(packet + 12, packet, n, out) == packet + n - 4);
    fp_nquery(packet, n, out);
    CHECK(ftell(out) > 12 && !fclose(out));
    unlink("/data/local/tmp/res-debug");
    CHECK(res_nsend(&a, packet, n, reply, sizeof reply) == 43 && !memcmp(reply, packet, 2));
    CHECK(res_nquery(&a, "unit.test.", 1, 1, reply, sizeof reply) == 43 &&
          !memcmp(reply + 39, "\xc0\0\2\7", 4));
    CHECK(res_nquerydomain(&a, "unit", "test", 1, 1, reply, sizeof reply) == 43);
    CHECK(res_nsearch(&a, "unit", 1, 1, reply, sizeof reply) == 43);
    CHECK(res_nquery(&a, "none.test.", 1, 1, reply, sizeof reply) < 0 &&
          h_errno == HOST_NOT_FOUND && a.error == HOST_NOT_FOUND && !b.error);
    res_nclose(&a);
    CHECK(res_nmkquery(&b, 0, "unit.test.", 1, 1, NULL, 0, NULL, packet, sizeof packet) == 27);
    res_nclose(&b);
    CHECK(!dlclose(libc));
    return NULL;
}

const char* probe_bionic_transfer(void) {
    const char* issue = named_semaphore();
    if (issue) return issue;
    int a[2], b[2];
    CHECK(!pipe2(a, O_CLOEXEC | O_NONBLOCK) && !pipe(b));
    struct stat st;
    CHECK(!fstat(a[0], &st) && S_ISFIFO(st.st_mode));
    struct stat other;
    CHECK(!fstat(a[1], &other) && st.st_ino == other.st_ino && S_ISFIFO(other.st_mode));
    CHECK((fcntl(a[1], F_GETFL) & (O_NONBLOCK | O_ACCMODE)) == (O_NONBLOCK | O_WRONLY));
    CHECK(fcntl(a[0], F_GETFD) & FD_CLOEXEC);
    CHECK(tee(a[0], b[1], 5, SPLICE_F_NONBLOCK) == -1 && errno == EAGAIN);
    CHECK(tee(a[0], a[1], 1, 0) == -1 && errno == EINVAL);
    int reader = dup(a[0]);
    CHECK(reader >= 0 && !close(a[0]));
    char data[32] = {};
    CHECK(read(a[1], data, 1) == -1 && errno == EBADF);
    char payload[] = "abcde";
    struct iovec v[2] = {{payload, 2}, {payload + 2, 3}};
    CHECK(vmsplice(a[1], v, 2, 0) == 5);
    CHECK(tee(reader, b[1], 4, 0) == 4);
    CHECK(read(b[0], data, 4) == 4 && !memcmp(data, "abcd", 4));
    CHECK(syscall(SYS_tee, reader, b[1], 2, 0) == 2);
    CHECK(read(b[0], data, 2) == 2 && !memcmp(data, "ab", 2));
    const char* path = "/data/local/tmp/artlet-splice";
    int file = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(file >= 0 && !unlink(path));
    off64_t pos = 2;
    CHECK(splice(reader, &pos, file, NULL, 2, 0) == -1 && errno == ESPIPE);
    struct rlimit original;
    CHECK(!getrlimit(RLIMIT_FSIZE, &original));
    struct rlimit limited = original;
    limited.rlim_cur = 5;
    CHECK(!setrlimit(RLIMIT_FSIZE, &limited));
    int partial = splice(reader, NULL, file, &pos, 5, 0) == 3 && pos == 5;
    int capped = splice(reader, NULL, file, &pos, 1, 0) == -1 && errno == EFBIG && pos == 5;
    CHECK(!setrlimit(RLIMIT_FSIZE, &original));
    CHECK(partial && capped);
    CHECK(lseek(file, 0, SEEK_CUR) == 0);
    CHECK(splice(reader, NULL, b[1], NULL, 4, SPLICE_F_NONBLOCK) == 2);
    struct iovec dst = {data, 2};
    CHECK(vmsplice(b[0], &dst, 1, 0) == 2 && !memcmp(data, "de", 2));
    pos = 2;
    CHECK(syscall(SYS_splice, file, &pos, b[1], NULL, 8, 0) == 3 && pos == 5);
    CHECK(lseek(file, 0, SEEK_CUR) == 0 && read(b[0], data, 3) == 3 && !memcmp(data, "abc", 3));
    CHECK(syscall(SYS_vmsplice, b[1], v, 1, 0) == 2);
    CHECK(read(b[0], data, 2) == 2 && !memcmp(data, "ab", 2));
    CHECK(!fcntl(b[1], F_SETFL, O_NONBLOCK));
    char fill[4096] = {0};
    while (write(b[1], fill, sizeof fill) > 0) {}
    CHECK(errno == EAGAIN);
    while (write(b[1], fill, 1) > 0) {}
    CHECK(errno == EAGAIN);
    CHECK(write(a[1], "x", 1) == 1);
    CHECK(splice(reader, NULL, b[1], NULL, 1, SPLICE_F_NONBLOCK) == -1 && errno == EAGAIN);
    CHECK(readv(reader, &dst, 1) == 1 && data[0] == 'x');
    CHECK(writev(reader, &dst, 1) == -1 && errno == EBADF);
    CHECK(!close(a[1]) && read(reader, data, 1) == 0);
    CHECK(!close(reader) && !close(b[0]) && !close(b[1]) && !close(file));
    return resolver();
}
