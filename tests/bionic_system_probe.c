// Built by verify_app_component_factory.py for the actual Android guest ABI.
#define _GNU_SOURCE
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) return "system: " #expr; } while (0)

#ifdef __aarch64__
// Unlike libc syscall(), a direct SVC returns -errno without touching TLS.
static long svc(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return x0;
}
#endif

static const char* system_info(void) {
    struct sysinfo si, raw;
    long pages = sysconf(_SC_PHYS_PAGES);
    long available = sysconf(_SC_AVPHYS_PAGES);
    CHECK(pages > 1 && available >= 0 && available < pages);
    CHECK(sysinfo(&si) == 0 && si.mem_unit > 0);
    CHECK(si.totalram * si.mem_unit / sysconf(_SC_PAGESIZE) == (unsigned long)pages);
    available = get_avphys_pages();
    CHECK(get_phys_pages() == pages && available >= 0 && available < pages);
    CHECK(syscall(SYS_sysinfo, &raw) == 0 && raw.totalram == si.totalram);
    CHECK(sysconf(_SC_NPROCESSORS_ONLN) == get_nprocs());
    CHECK(sysconf(_SC_NPROCESSORS_CONF) == get_nprocs_conf());
    CHECK(sysconf(-1) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_sysinfo, NULL) == -1 && errno == EFAULT);
    CHECK(syscall(0x7fffffffL) == -1 && errno == ENOSYS);

    struct utsname uts, other;
    char host[65], domain[65];
    CHECK(uname(&uts) == 0 && syscall(SYS_uname, &other) == 0);
    CHECK(!memcmp(&uts, &other, sizeof(uts)) && !strcmp(uts.sysname, "Linux"));
    CHECK(gethostname(host, sizeof(host)) == 0 && !strcmp(host, uts.nodename));
    CHECK(gethostname(host, 1) == -1 && errno == ENAMETOOLONG);
    CHECK(getdomainname(domain, sizeof(domain)) == 0 && !strcmp(domain, uts.domainname));
    FILE* memory = fopen("/proc/meminfo", "r");
    CHECK(memory && fgets(host, sizeof(host), memory) && !fclose(memory));
    unsigned long total_kb = 0;
    CHECK(sscanf(host, "MemTotal: %lu kB", &total_kb) == 1 && total_kb * 1024 == si.totalram);
    CHECK(strstr(uts.release, "android") && !strcmp(uts.nodename, "localhost"));
#ifdef __aarch64__
    CHECK(!strcmp(uts.machine, "aarch64"));
    errno = EDOM;
    CHECK(svc(0x7fffffffL, 0, 0, 0) == -ENOSYS && errno == EDOM);
    CHECK(svc(SYS_sysinfo, (long)&raw, 0, 0) == 0 && raw.totalram == si.totalram);
    CHECK(svc(SYS_uname, (long)&other, 0, 0) == 0 && !memcmp(&uts, &other, sizeof(uts)));
#else
    CHECK(!strcmp(uts.machine, "x86_64"));
#endif
    return NULL;
}

static int proc_contains(const char* path, const char* expected) {
    FILE* file = fopen(path, "r");
    if (!file) return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), file)) {
        if (!strcmp(line, expected)) {
            found = 1;
            break;
        }
    }
    fclose(file);
    return found;
}

static const char* thread_name(void) {
    char saved[16], name[16];
    CHECK(!prctl(PR_GET_NAME, saved));
    CHECK(!prctl(PR_SET_NAME, "1234567890123456789"));
    CHECK(!syscall(SYS_prctl, PR_GET_NAME, name) && !strcmp(name, "123456789012345"));
    CHECK(pthread_setname_np(pthread_self(), "1234567890123456") == ERANGE);
    CHECK(pthread_getname_np(pthread_self(), name, 15) == ERANGE);
    CHECK(!pthread_setname_np(pthread_self(), "ndk-thread"));
    CHECK(!prctl(PR_GET_NAME, name) && !strcmp(name, "ndk-thread"));
    CHECK(proc_contains("/proc/thread-self/comm", "ndk-thread\n"));
    CHECK(!syscall(SYS_prctl, PR_SET_NAME, "guest"));
    CHECK(!pthread_getname_np(pthread_self(), name, sizeof(name)) && !strcmp(name, "guest"));
    CHECK(!prctl(PR_GET_NAME, name) && !strcmp(name, "guest"));
    CHECK(prctl(PR_GET_NAME, NULL) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_prctl, -1, 0) == -1 && errno == EINVAL);
#ifdef __aarch64__
    errno = EDOM;
    CHECK(svc(SYS_prctl, PR_GET_NAME, 0, 0) == -EFAULT && errno == EDOM);
    CHECK(svc(SYS_prctl, PR_SET_NAME, (long)"svc", 0) == 0);
    CHECK(!prctl(PR_GET_NAME, name) && !strcmp(name, "svc"));
#endif
    CHECK(!prctl(PR_SET_NAME, saved));
    return NULL;
}

static const char* scheduling(JNIEnv* env) {
    jclass process = (*env)->FindClass(env, "android/os/Process");
    CHECK(process);
    jmethodID get = (*env)->GetStaticMethodID(env, process, "getThreadPriority", "(I)I");
    jmethodID set = (*env)->GetStaticMethodID(env, process, "setThreadPriority", "(I)V");
    CHECK(get && set);
    int original = getpriority(PRIO_PROCESS, 0);
    (*env)->CallStaticVoidMethod(env, process, set, 7);
    CHECK(!(*env)->ExceptionCheck(env) && getpriority(PRIO_PROCESS, gettid()) == 7);
    CHECK(syscall(SYS_getpriority, PRIO_PROCESS, 0) == 13);
    CHECK(proc_contains("/proc/thread-self/sched", "prio : 127\n"));
    CHECK(!syscall(SYS_setpriority, PRIO_PROCESS, gettid(), -1));
    CHECK((*env)->CallStaticIntMethod(env, process, get, 0) == -1);
    errno = 0;
    CHECK(getpriority(PRIO_PROCESS, 0) == -1 && errno == 0);
#ifdef __aarch64__
    CHECK(svc(SYS_getpriority, PRIO_PROCESS, 0, 0) == 21);
    CHECK(svc(SYS_setpriority, PRIO_PROCESS, 0, 3) == 0);
    CHECK(getpriority(PRIO_PROCESS, 0) == 3);
#endif
    CHECK(!setpriority(PRIO_PROCESS, 0, -20) && getpriority(PRIO_PROCESS, 0) == -20);
    CHECK(!setpriority(PRIO_PROCESS, 0, original));
    CHECK(getpriority(99, 0) == -1 && errno == EINVAL);

    cpu_set_t initial, one, mask;
    memset(&initial, 0xff, sizeof(initial));
    CHECK(!sched_getaffinity(0, sizeof(initial), &initial));
    CHECK(CPU_COUNT(&initial) == get_nprocs());
    CPU_ZERO(&one);
    CHECK(sched_setaffinity(0, sizeof(one), &one) == -1 && errno == EINVAL);
    int target = get_nprocs() - 1;
    CPU_SET(target, &one);
    CHECK(!sched_setaffinity(gettid(), sizeof(one), &one));
    CHECK(sched_getcpu() == target);
    char list[64];
    snprintf(list, sizeof(list), "Cpus_allowed_list:\t%d\n", target);
    CHECK(proc_contains("/proc/thread-self/status", list));
    jmethodID affinity = (*env)->GetStaticMethodID(env, process, "getSchedAffinity", "(I)[J");
    CHECK(affinity);
    jlongArray java_mask = (*env)->CallStaticObjectMethod(env, process, affinity, gettid());
    CHECK(java_mask && (*env)->GetArrayLength(env, java_mask) > target / 64);
    jlong word = 0;
    (*env)->GetLongArrayRegion(env, java_mask, target / 64, 1, &word);
    CHECK((uint64_t)word == (UINT64_C(1) << (target % 64)));
    CPU_ZERO(&mask);
    long bytes = syscall(SYS_sched_getaffinity, 0, sizeof(mask), &mask);
    CHECK(bytes > 0 && bytes <= sizeof(mask) && CPU_EQUAL(&mask, &one));
    CHECK(sched_getaffinity(0, 1, &mask) == -1 && errno == EINVAL);
    unsigned cpu = 0, node = 1;
    CHECK(!syscall(SYS_getcpu, &cpu, &node, NULL) && cpu == (unsigned)target && !node);
#ifdef __aarch64__
    CHECK(svc(SYS_sched_getaffinity, 0, sizeof(mask), (long)&mask) == bytes);
    CHECK(svc(SYS_sched_setaffinity, 0, sizeof(initial), (long)&initial) == 0);
#else
    CHECK(!syscall(SYS_sched_setaffinity, 0, sizeof(initial), &initial));
#endif
    CHECK(!sched_getaffinity(0, sizeof(mask), &mask) && CPU_EQUAL(&initial, &mask));
    cpu_set_t* allocated = CPU_ALLOC(CPU_SETSIZE);
    CHECK(allocated);
    CPU_ZERO(allocated);
    CPU_SET(target, allocated);
    CHECK(CPU_COUNT(allocated) == 1);
    CPU_FREE(allocated);

    struct sched_param param = {0};
    struct timespec interval = {1, 1};
    CHECK(sched_getscheduler(0) == SCHED_OTHER);
    jmethodID scheduler = (*env)->GetStaticMethodID(env, process, "setThreadScheduler", "(III)V");
    CHECK(scheduler);
    (*env)->CallStaticVoidMethod(env, process, scheduler, gettid(), SCHED_OTHER, 0);
    CHECK(!(*env)->ExceptionCheck(env));
    (*env)->CallStaticVoidMethod(env, process, scheduler, gettid(), SCHED_FIFO, 1);
    jthrowable denied = (*env)->ExceptionOccurred(env);
    (*env)->ExceptionClear(env);
    CHECK(denied && (*env)->IsInstanceOf(env, denied, (*env)->FindClass(env, "java/lang/SecurityException")));
    CHECK(!sched_getparam(0, &param) && param.sched_priority == 0);
    CHECK(!sched_setparam(0, &param) && !sched_setscheduler(0, SCHED_OTHER, &param));
    int policy = -1;
    CHECK(!pthread_getschedparam(pthread_self(), &policy, &param));
    CHECK(policy == SCHED_OTHER && param.sched_priority == 0);
    CHECK(!pthread_setschedparam(pthread_self(), policy, &param));
    CHECK(!sched_rr_get_interval(0, &interval) && !interval.tv_sec && !interval.tv_nsec);
    CHECK(sched_get_priority_min(SCHED_FIFO) == 1 && sched_get_priority_max(SCHED_RR) == 99);
    param.sched_priority = 1;
    CHECK(pthread_setschedparam(pthread_self(), SCHED_FIFO, &param) == EPERM);
    CHECK(pthread_setschedprio(pthread_self(), 1) == EINVAL);
    CHECK(sched_setscheduler(0, SCHED_FIFO, &param) == -1 && errno == EPERM);
    CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &param) == -1 && errno == EPERM);
    return NULL;
}

struct peer {
    pthread_barrier_t barrier;
    int tid, nice, cpu;
    char name[16];
    cpu_set_t mask;
};

static void* worker(void* data) {
    struct peer* p = data;
    p->tid = gettid();
    pthread_barrier_wait(&p->barrier);
    pthread_barrier_wait(&p->barrier);
    p->nice = getpriority(PRIO_PROCESS, 0);
    p->cpu = sched_getcpu();
    prctl(PR_GET_NAME, p->name);
    sched_getaffinity(0, sizeof(p->mask), &p->mask);
    return NULL;
}

static const char* thread_isolation(void) {
    struct peer p = {0};
    pthread_t thread;
    cpu_set_t initial, one, after;
    CPU_ZERO(&one);
    CPU_SET(0, &one);
    int original = getpriority(PRIO_PROCESS, 0);
    CHECK(!sched_getaffinity(0, sizeof(initial), &initial));
    CHECK(!pthread_barrier_init(&p.barrier, NULL, 2));
    CHECK(!pthread_create(&thread, NULL, worker, &p));
    pthread_barrier_wait(&p.barrier);
    int priority_rc = setpriority(PRIO_PROCESS, p.tid, 9);
    int name_rc = pthread_setname_np(thread, "ndk-worker");
    int affinity_rc = sched_setaffinity(p.tid, sizeof(one), &one);
    pthread_barrier_wait(&p.barrier);
    CHECK(!pthread_join(thread, NULL));
    CHECK(!pthread_barrier_destroy(&p.barrier));
    CHECK(!priority_rc && p.nice == 9 && getpriority(PRIO_PROCESS, 0) == original);
    CHECK(!name_rc && !strcmp(p.name, "ndk-worker"));
    CHECK(!affinity_rc && p.cpu == 0 && CPU_EQUAL(&one, &p.mask));
    CHECK(!sched_getaffinity(0, sizeof(after), &after) && CPU_EQUAL(&initial, &after));
    return NULL;
}

const char* probe_bionic_system(JNIEnv* env) {
    const char* failure = system_info();
    if (!failure) failure = thread_name();
    if (!failure) failure = scheduling(env);
    if (!failure) failure = thread_isolation();
    return failure;
}
