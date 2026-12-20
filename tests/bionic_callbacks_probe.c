#include <dlfcn.h>
#include <fcntl.h>
#include <getopt.h>
#include <jni.h>
#include <pthread.h>
#include <search.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) return "callbacks: " #expr;                                                   \
    } while (0)

static const char* options_probe(void) {
    char* args[] = {"probe", "-abv", "-q", "-o", NULL};
    opterr = 0;
    optind = 0;
    CHECK(getopt(4, args, ":ab:o:") == 'a' && optind == 1);
    optreset = 1;
    CHECK(getopt(4, args, ":ab:o:") == 'a' && !optreset);
    CHECK(getopt(4, args, ":ab:o:") == 'b' && !strcmp(optarg, "v"));
    CHECK(getopt(4, args, ":ab:o:") == '?' && optopt == 'q' && !optarg);
    CHECK(getopt(4, args, ":ab:o:") == ':' && optopt == 'o');
    CHECK(getopt(4, args, ":ab:o:") == -1 && optind == 4);
    int flag = 0, index = -1;
    struct option table[] = {{"add", required_argument, NULL, 'a'},
                             {"append", no_argument, &flag, 42},
                             {"color", optional_argument, NULL, 'c'},
                             {"beta", no_argument, NULL, -2},
                             {0}};
    char* mixed[] = {"probe", "first",       "--add", "item", "second",
                     "--app", "--color=red", "--",    "-q",   NULL};
    optind = 1;
    optreset = 1;
    CHECK(getopt(9, mixed, "a:") == -1 && optind == 1);
    optreset = 1;
    CHECK(getopt_long(9, mixed, "", table, &index) == 'a' && index == 0 && !strcmp(optarg, "item"));
    CHECK(getopt_long(9, mixed, "", table, &index) == 0 && flag == 42 && index == 1);
    CHECK(getopt_long(9, mixed, "", table, &index) == 'c' && !strcmp(optarg, "red"));
    CHECK(getopt_long(9, mixed, "", table, &index) == -1 && optind == 6);
    CHECK(!strcmp(mixed[6], "first") && !strcmp(mixed[7], "second") && !strcmp(mixed[8], "-q"));
    char* single[] = {"probe", "-add=42", "-ba", "-beta", "--a", "-W", "color", NULL};
    optind = 0;
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == 'a' && !strcmp(optarg, "42"));
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == 'b');
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == 'a');
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == -2 && optind == 4);
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == '?' && optopt == 0);
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == 'c' && !optarg);
    CHECK(getopt_long_only(7, single, "baW;", table, NULL) == -1);
    struct option aliases[] = {
        {"colour", no_argument, NULL, 7}, {"color", no_argument, NULL, 7}, {0}};
    char* alias[] = {"probe", "--col", NULL};
    optind = 0;
    CHECK(getopt_long(2, alias, "", aliases, &index) == 7 && index == 0);
    optind = 0;
    CHECK(getopt_long_only(2, alias, "", aliases, NULL) == '?' && !optopt);
    opterr = optind = optreset = 1;
    return NULL;
}

static int compare(const void* a, const void* b) {
    return *(const int*)a - *(const int*)b;
}
static void* tree;
static unsigned order, visits, depth, destroyed;
static void visitor(const void* node, VISIT visit, int level) {
    int* key = *(int* const*)node;
    if (tfind(key, &tree, compare) != node) visits = 1000;
    ++visits;
    if ((unsigned)level > depth) depth = level;
    if (visit == postorder || visit == leaf) order = 10 * order + *key;
}
static void release(void* key) {
    destroyed += *(int*)key;
}
static const char* search_probe(void) {
    int keys[] = {4, 2, 6, 5, 7}, list[3] = {2, 4}, other = 5;
    size_t n = 2;
    CHECK(!lfind(&other, list, &n, sizeof(int), compare) && n == 2);
    CHECK(lsearch(&other, list, &n, sizeof(int), compare) == list + 2 && n == 3 && list[2] == 5);
    CHECK(lsearch(&other, list, &n, sizeof(int), compare) == list + 2 && n == 3);
    tree = NULL;
    order = visits = depth = destroyed = 0;
    for (int i = 0; i < 5; ++i) {
        int** found = tsearch(keys + i, &tree, compare);
        CHECK(found && *found == keys + i);
    }
    void* saved = tfind(&other, &tree, compare);
    CHECK(saved && tsearch(&other, &tree, compare) == saved && *(int**)saved == keys + 3);
    twalk(tree, visitor);
    CHECK(order == 24567 && visits == 9 && depth == 2);
    CHECK(tdelete(keys, &tree, compare) && !tfind(keys, &tree, compare));
    CHECK(tfind(&other, &tree, compare) == saved && !tdelete(keys, &tree, compare));
    tdestroy(tree, release);
    CHECK(destroyed == 20);
    tree = NULL;
    CHECK(tsearch(keys, &tree, compare));
    tdestroy(tree, NULL);
    tree = NULL;
    return NULL;
}

// The parent pops while the child's more recent push is still outstanding.
static pthread_barrier_t barrier;
static void remember_thread(void* arg) {
    *(pthread_t*)arg = pthread_self();
}
static void* concurrent(void* arg) {
    pthread_cleanup_push(remember_thread, arg);
    pthread_barrier_wait(&barrier);
    pthread_barrier_wait(&barrier);
    pthread_cleanup_pop(1);
    return NULL;
}

static pthread_key_t key;
static _Atomic(pthread_t) tracked;
static unsigned events;
static int (*thread_atexit)(void (*)(void*), void*, void*);

static void record(void* arg) {
    events = events * 10 + (uintptr_t)arg;
}
static void first(void) {
    if (pthread_self() == atomic_load(&tracked)) record((void*)5);
}
static void second(void) {
    if (pthread_self() == atomic_load(&tracked)) record((void*)4);
}
static void nested(void* arg) {
    pthread_cleanup_push(record, arg);
    pthread_cleanup_pop(1);
}
static void tls_destructor(void* arg) {
    record(arg);
    thread_atexit(record, (void*)8, NULL);
}
static void* worker(void* arg) {
    atomic_store(&tracked, pthread_self());
    if (pthread_setspecific(key, (void*)3)) return NULL;
    if (thread_atexit(tls_destructor, (void*)7, NULL)) return NULL;
    pthread_cleanup_push(record, (void*)2);
    pthread_cleanup_push(nested, (void*)1);
    if (arg) pthread_exit(arg);
    pthread_cleanup_pop(1);
    pthread_cleanup_pop(0);
    return (void*)11;
}
static int c11_worker(void* arg) {
    atomic_store(&tracked, pthread_self());
    pthread_cleanup_push(record, arg);
    thrd_exit(17);
    pthread_cleanup_pop(0);
    return 0;
}

const char* probe_bionic_callbacks(void) {
    const char* failure = options_probe();
    if (failure) return failure;
    failure = search_probe();
    if (failure) return failure;

    void* libc = dlopen("libc.so", RTLD_NOW);
    CHECK(libc && dlsym(libc, "__assert"));
    thread_atexit = dlsym(libc, "__cxa_thread_atexit_impl");
    CHECK(thread_atexit);
    void (*add_listener)(void (*)(void)) = dlsym(libc, "__libc_register_thread_exit_callback");
    CHECK(add_listener);
    add_listener(first);
    add_listener(second);
    dlclose(libc);

    CHECK(!pthread_key_create(&key, record));
    pthread_t thread;
    void* result = NULL;
    for (int early = 0; early <= 1; ++early) {
        events = 0;
        CHECK(!pthread_create(&thread, NULL, worker, early ? (void*)9 : NULL));
        CHECK(!pthread_join(thread, &result));
        atomic_store(&tracked, 0);
        CHECK(result == (early ? (void*)9 : (void*)11));
        // Explicit exit runs C++ destructors first. Normal pop(1) executes inline.
        if (events != (early ? 7812345 : 178345)) {
            static char msg[96];
            snprintf(msg, sizeof(msg), "pthread early=%d events=%u", early, events);
            return msg;
        }
    }
    CHECK(!pthread_key_delete(key));
    thrd_t t;
    int rc;
    events = 0;
    CHECK(thrd_create(&t, c11_worker, (void*)6) == thrd_success);
    CHECK(thrd_join(t, &rc) == thrd_success);
    atomic_store(&tracked, 0);
    CHECK(rc == 17 && events == 645);
    pthread_t parent = 0, child = 0;
    CHECK(!pthread_barrier_init(&barrier, NULL, 2));
    int create_rc;
    pthread_cleanup_push(remember_thread, &parent);
    create_rc = pthread_create(&thread, NULL, concurrent, &child);
    if (!create_rc) pthread_barrier_wait(&barrier);
    pthread_cleanup_pop(1);
    CHECK(!create_rc);
    pthread_barrier_wait(&barrier);
    CHECK(!pthread_join(thread, NULL));
    CHECK(!pthread_barrier_destroy(&barrier));
    CHECK(parent == pthread_self() && child == thread);
    return NULL;
}

// Run in a separate process. Each write must be visible even after _Exit.
static int marker;
static void mark(char c) {
    if (write(marker, &c, 1) != 1) _Exit(41);
}
static void normal_exit(void) {
    mark('N');
}
static void quick_first(void) {
    mark('1');
}
static void quick_new(void) {
    mark('3');
}
static void quick_second(void) {
    mark('2');
    if (at_quick_exit(quick_new)) _Exit(42);
}
JNIEXPORT void JNICALL Java_dev_artlet_factorytest_MainActivity_nativeQuickExitProbe(JNIEnv* env,
                                                                                     jclass cls,
                                                                                     jstring path) {
    (void)cls;
    const char* name = (*env)->GetStringUTFChars(env, path, NULL);
    marker = open(name, O_WRONLY | O_TRUNC);
    (*env)->ReleaseStringUTFChars(env, path, name);
    if (marker < 0 || atexit(normal_exit) || at_quick_exit(quick_first) ||
        at_quick_exit(quick_second))
        _Exit(43);
    quick_exit(37);
}
