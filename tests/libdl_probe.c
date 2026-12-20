// Guest-side libdl integration test. See verify_libdl.py for the test DSOs.
#define _GNU_SOURCE
#include <android/api-level.h>
#include <android/dlext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <string.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) return #expr; } while (0)
#define DATA "/data/user/0/dev.artlet.factorytest/"

typedef int (*Unary)(int);
typedef int (*Call)(Unary, int);

static int visit(struct dl_phdr_info* info, size_t size, void* arg) {
    if (info->dlpi_addr != (uintptr_t)arg) return 0;
    if (size < sizeof(*info) || !info->dlpi_name || !info->dlpi_phnum || !info->dlpi_phdr) return -1;
    return 73;
}

typedef struct android_namespace_t* Namespace;
typedef Namespace (*CreateNs)(const char*, const char*, const char*, uint64_t, const char*, Namespace);
typedef int (*NoArg)(void);

static int file_page(const void* addr, const char* name, const char* mode) {
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return -1;
    char line[1024];
    int found = 0;
    while (fgets(line, sizeof line, maps)) {
        if (!strstr(line, name)) continue;
        char* end;
        uintptr_t start = strtoull(line, &end, 16);
        if (*end != '-') continue;
        uintptr_t stop = strtoull(end + 1, &end, 16);
        if (start <= (uintptr_t)addr && (uintptr_t)addr < stop && strstr(end, mode)) {
            found = 1;
            break;
        }
    }
    fclose(maps);
    return found;
}

static const char* placement(CreateNs create) {
    const size_t page = getpagesize(), size = 4 * 1024 * 1024;
    void* region = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(region != MAP_FAILED);
    android_dlextinfo ext = { .flags = ANDROID_DLEXT_RESERVED_ADDRESS |
                                       ANDROID_DLEXT_RESERVED_ADDRESS_RECURSIVE,
                             .reserved_addr = region, .reserved_size = page };
    CHECK(!android_dlopen_ext(DATA "libslot.so", RTLD_NOW, &ext) && dlerror());
    ext.reserved_size = size;
    ext.reserved_addr = (char*)region + 1;
    CHECK(!android_dlopen_ext(DATA "libslot.so", RTLD_NOW, &ext) && dlerror());
    ext.reserved_addr = region;
    CHECK(mprotect(region, page, PROT_READ | PROT_WRITE) == 0);
    *(int*)region = 71;
    CHECK(!android_dlopen_ext(DATA "libslot.so", RTLD_NOW, &ext) && dlerror());
    CHECK(*(int*)region == 71 && mprotect(region, page, PROT_NONE) == 0);
    ext.flags |= ANDROID_DLEXT_WRITE_RELRO;
    ext.relro_fd = -1;
    CHECK(!android_dlopen_ext(DATA "libslot.so", RTLD_NOW, &ext) && dlerror());
    // The second process must load the first process's file without writing.
    int fd = open(DATA "slot.relro", O_RDONLY);
    if (fd >= 0) {
        ext.flags &= ~ANDROID_DLEXT_WRITE_RELRO;
        ext.flags |= ANDROID_DLEXT_USE_RELRO;
    } else {
        fd = open(DATA "slot.relro", O_RDWR | O_CREAT | O_EXCL, 0600);
    }
    CHECK(fd >= 0);
    ext.relro_fd = fd;
    void* slot = android_dlopen_ext(DATA "libslot.so", RTLD_NOW, &ext);
    CHECK(slot);
    NoArg value = dlsym(slot, "slot_value");
    CHECK(value && value() == 33);
    Dl_info root, dep;
    CHECK(dladdr(value, &root) && root.dli_fbase == region);
    const unsigned char* (*payload)(void) = dlsym(slot, "slot_payload");
    CHECK(payload && dladdr(payload(), &dep));
    CHECK(dep.dli_fbase > region && (uintptr_t)dep.dli_fbase < (uintptr_t)region + size);
    const void* relro = payload();
    CHECK(file_page(relro, "/slot.relro", "r--p") == 1);
    CHECK(lseek(fd, 0, SEEK_END) >= 32768);
    CHECK(mprotect(region, page, PROT_WRITE) != 0);
    CHECK(munmap(region, page) != 0);
    CHECK(value() == 33);

    // Force a failure after the root was mapped. The same address must
    // remain available for a subsequent retry with enough room for both.
    const size_t first = (uintptr_t)dep.dli_fbase - (uintptr_t)region;
    void* other = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(other != MAP_FAILED);
    ext.flags &= ~ANDROID_DLEXT_WRITE_RELRO;
    ext.flags |= ANDROID_DLEXT_USE_RELRO | ANDROID_DLEXT_USE_NAMESPACE;
    ext.library_namespace = create("copy", DATA, NULL, 1, NULL, NULL);
    ext.reserved_addr = other;
    ext.reserved_size = first;
    CHECK(ext.library_namespace && !android_dlopen_ext("libslot.so", RTLD_NOW, &ext) && dlerror());
    ext.reserved_size = size;
    void* again = android_dlopen_ext("libslot.so", RTLD_NOW, &ext);
    CHECK(again && again != slot);
    NoArg other_value = dlsym(again, "slot_value");
    CHECK(other_value && other_value() == 33 && dladdr(other_value, &root) && root.dli_fbase == other);
    const unsigned char* (*copy)(void) = dlsym(again, "slot_payload");
    CHECK(copy && copy() != payload() && file_page(copy(), "/slot.relro", "r--p") == 1);
    CHECK(lseek(fd, 0, SEEK_CUR) >= 32768);
    CHECK(close(fd) == 0 && dlclose(again) == 0 && dlclose(slot) == 0);
    CHECK(file_page(relro, "/slot.relro", "r--p") == 0);
    CHECK(!dladdr(value, &root) && !dladdr(dep.dli_fbase, &root));
    CHECK(!dlopen(DATA "libslotdep.so", RTLD_NOW | RTLD_NOLOAD) && dlerror());

    ext.flags = ANDROID_DLEXT_RESERVED_ADDRESS_HINT | ANDROID_DLEXT_FORCE_LOAD;
    ext.reserved_size = page;
    void* fallback = android_dlopen_ext(DATA "libslot.so", RTLD_NOW, &ext);
    CHECK(fallback && dladdr(dlsym(fallback, "slot_value"), &root) && root.dli_fbase != other);
    CHECK(dlclose(fallback) == 0);
    CHECK(munmap(region, size) == 0 && munmap(other, size) == 0);
    return NULL;
}

static const char* namespaces(void) {
    void* api = dlopen("libdl_android.so", RTLD_NOW);
    CHECK(api);
    CreateNs create = dlsym(api, "android_create_namespace");
    _Bool (*link)(Namespace, Namespace, const char*) = dlsym(api, "android_link_namespaces");
    Namespace (*get_ns)(const char*) = dlsym(api, "android_get_exported_namespace");
    CHECK(create && link && get_ns && get_ns("default") && !get_ns("not-exported"));
    _Bool (*init_anon)(const char*, const char*) = dlsym(api, "android_init_anonymous_namespace");
    CHECK(init_anon && !init_anon("../invalid", DATA));
    CHECK(init_anon("libc.so:libdl.so", DATA) && !init_anon("libc.so", DATA));
    Namespace red = create("red", DATA "red", NULL, 1, NULL, NULL);
    Namespace blue = create("blue", NULL, DATA "blue", 1, NULL, NULL);
    Namespace client = create("consumer", DATA "consumer", NULL, 1, NULL, NULL);
    CHECK(red && blue && client && red != blue);
    android_dlextinfo ext = { .flags = ANDROID_DLEXT_USE_NAMESPACE };
    ext.library_namespace = (Namespace)(uintptr_t)0x123;
    CHECK(!android_dlopen_ext("libcolor.so", RTLD_NOW, &ext) && dlerror());
    ext.library_namespace = red;
    CHECK(!android_dlopen_ext(DATA "blue/libcolor.so", RTLD_NOW, &ext) && dlerror());
    int fd = open(DATA "blue/libcolor.so", O_RDONLY);
    CHECK(fd >= 0);
    ext.flags |= ANDROID_DLEXT_USE_LIBRARY_FD;
    ext.library_fd = fd;
    CHECK(!android_dlopen_ext("libcolor.so", RTLD_NOW, &ext) && dlerror());
    CHECK(close(fd) == 0);
    ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
    void* a = android_dlopen_ext("libcolor.so", RTLD_NOW | RTLD_GLOBAL, &ext);
    CHECK(a);
    ext.library_namespace = blue;
    CHECK(!android_dlopen_ext("libcolor.so", RTLD_NOW | RTLD_NOLOAD, &ext) && dlerror());
    void* b = android_dlopen_ext("libcolor.so", RTLD_NOW | RTLD_GLOBAL, &ext);
    CHECK(b && b != a);
    CHECK(!dlsym(RTLD_DEFAULT, "color") && dlerror());
    const char* names[] = {"color", "color_default", "color_reopen"};
    for (unsigned i = 0; i < 3; ++i) {
        NoArg ra = dlsym(a, names[i]), rb = dlsym(b, names[i]);
        CHECK(ra && rb && ra() == 11 && rb() == 22);
    }
    ext.library_namespace = client;
    CHECK(!android_dlopen_ext("libpaint.so", RTLD_NOW, &ext) && dlerror());
    CHECK(link(client, blue, "libother.so"));
    CHECK(!android_dlopen_ext("libcolor.so", RTLD_NOW, &ext) && dlerror());
    CHECK(link(client, red, "libcolor.so"));
    void* shared = android_dlopen_ext("libcolor.so", RTLD_NOW | RTLD_NOLOAD, &ext);
    CHECK(shared == a && dlclose(shared) == 0);
    void* paint = android_dlopen_ext("libpaint.so", RTLD_NOW, &ext);
    CHECK(paint);
    NoArg fn = dlsym(paint, "paint");
    CHECK(fn && fn() == 12 && dlclose(paint) == 0);
    ext.library_namespace = create("child", NULL, NULL, 3, NULL, blue);
    shared = android_dlopen_ext("libcolor.so", RTLD_NOW | RTLD_NOLOAD, &ext);
    CHECK(shared == b && dlclose(shared) == 0);
    ext.library_namespace = create("permitted", NULL, NULL, 1, DATA "red", NULL);
    CHECK(ext.library_namespace);
    CHECK(!android_dlopen_ext("libcolor.so", RTLD_NOW, &ext) && dlerror());
    void* allowed = android_dlopen_ext(DATA "red/libcolor.so", RTLD_NOW, &ext);
    CHECK(allowed && allowed != a && dlclose(allowed) == 0);
    CHECK(dlclose(a) == 0 && dlclose(b) == 0);
    const char* error = placement(create);
    CHECK(dlclose(api) == 0);
    return error;
}

struct ThreadTest { NoArg arm; int ready, stop; };

static void* tls_worker(void* raw) {
    struct ThreadTest* t = raw;
    int result = t->arm();
    __atomic_store_n(&t->ready, result ? -1 : 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) usleep(1000);
    return NULL;
}

typedef int (*Touch)(int*);

struct CloseTest { void* base; void* handle; int events; };

static int close_visitor(struct dl_phdr_info* info, size_t size, void* data) {
    struct CloseTest* test = data;
    if (info->dlpi_addr != (uintptr_t)test->base) return 0;
    if (dlclose(test->handle) || test->events || !info->dlpi_phdr) return -1;
    return msync(test->base, getpagesize(), MS_ASYNC) ? -1 : 73;
}

static const char* unload(void) {
    int events = 0;
    void* h = dlopen(DATA "libcycle.so", RTLD_NOW);
    CHECK(h);
    Touch touch = dlsym(h, "touch");
    Dl_info info;
    CHECK(touch && dladdr(touch, &info) && touch(&events) == 18);
    void* base = info.dli_fbase;
    // Exercise the actual host VM. Darwin mincore can succeed even in a hole.
    CHECK(msync(base, getpagesize(), MS_ASYNC) == 0);
    CHECK(file_page(touch, "/libcycle.so", "r-xp") == 1);
    void* again = dlopen(DATA "libcycle.so", RTLD_NOW);
    CHECK(again == h && dlclose(again) == 0 && !events && touch(&events) == 20);
    CHECK(dlclose(h) == 0 && events == 321);
    CHECK(msync(base, getpagesize(), MS_ASYNC) == -1);
    CHECK(file_page(touch, "/libcycle.so", "r-xp") == 0);
    CHECK(!dladdr(touch, &info) && dl_iterate_phdr(visit, base) == 0);

    // A pending C++ TLS destructor is a live reference even when the
    // worker itself runs entirely outside the library.
    events = 0;
    h = dlopen(DATA "libcycle.so", RTLD_NOW);
    CHECK(h && h != again);
    touch = dlsym(h, "touch");
    CHECK(touch && touch(&events) == 18);
    struct ThreadTest t = { .arm = dlsym(h, "arm_tls") };
    pthread_t thread;
    CHECK(t.arm && !pthread_create(&thread, NULL, tls_worker, &t));
    while (!__atomic_load_n(&t.ready, __ATOMIC_ACQUIRE)) usleep(1000);
    int held = t.ready == 1 && dlclose(h) == 0 && !events && dladdr(touch, &info);
    __atomic_store_n(&t.stop, 1, __ATOMIC_RELEASE);
    CHECK(!pthread_join(thread, NULL));
    CHECK(held && events == 4321 && !dladdr(touch, &info));

    // A pending thread entry must retain its image even without TLS.
    events = 0;
    h = dlopen(DATA "libcycle.so", RTLD_NOW);
    CHECK(h);
    touch = dlsym(h, "touch");
    CHECK(touch && touch(&events) == 18);
    void* (*worker)(void*) = dlsym(h, "worker");
    int flags[2] = {0};
    CHECK(worker && !pthread_create(&thread, NULL, worker, flags));
    while (!__atomic_load_n(&flags[0], __ATOMIC_ACQUIRE)) usleep(1000);
    held = dlclose(h) == 0 && !events && dladdr(worker, &info);
    __atomic_store_n(&flags[1], 1, __ATOMIC_RELEASE);
    void* result = NULL;
    CHECK(!pthread_join(thread, &result) && result == flags);
    CHECK(held && events == 321 && !dladdr(worker, &info));

    // Closing during enumeration keeps the snapshot alive through the
    // visitor. Its ELF destructor closes a second, unrelated image.
    struct CloseTest test = { .handle = dlopen(DATA "libcycle.so", RTLD_NOW) };
    void* next = dlopen(DATA "libother.so", RTLD_NOW);
    CHECK(test.handle && next);
    touch = dlsym(test.handle, "touch");
    Touch second = dlsym(next, "touch");
    void (*on_exit)(void*) = dlsym(test.handle, "close_on_exit");
    CHECK(touch && second && on_exit && dladdr(touch, &info));
    test.base = info.dli_fbase;
    CHECK(touch(&test.events) == 18 && second(&test.events) == 28);
    on_exit(next);
    CHECK(dl_iterate_phdr(close_visitor, &test) == 73);
    CHECK(test.events == 321321 && !dladdr(touch, &info) && !dladdr(second, &info));

    // Caller-owned reservations survive dlclose and can be reused without
    // stale translated blocks, branches, TLS values or C++ callbacks.
    size_t size = 1024 * 1024;
    void* region = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(region != MAP_FAILED);
    android_dlextinfo ext = { .flags = ANDROID_DLEXT_RESERVED_ADDRESS,
                              .reserved_addr = region, .reserved_size = size };
    const char* paths[] = { DATA "libcycle.so", DATA "libother.so" };
    uintptr_t pc = 0;
    for (int i = 0; i < 16; ++i) {
        events = 0;
        h = android_dlopen_ext(paths[i % 2], RTLD_NOW, &ext);
        CHECK(h);
        touch = dlsym(h, "touch");
        CHECK(touch && dladdr(touch, &info) && info.dli_fbase == region);
        CHECK(!pc || pc == (uintptr_t)touch);
        pc = (uintptr_t)touch;
        CHECK(touch(&events) == 18 + 10 * (i % 2));
        CHECK(dlclose(h) == 0 && events == 321 && !dladdr(touch, &info));
    }
    CHECK(munmap(region, size) == 0);
    return NULL;
}

// A JNI library is resident, but its exports must not interpose on unrelated DSOs.
int probe_collision(void) { return 11; }
int probe_jni_only(void) { return 7; }

static const char* probe(void) {
    int (*self)(void) = dlsym(RTLD_DEFAULT, "probe_collision");
    CHECK(self && self() == 11);
    void* peer = dlopen(DATA "libpeer.so", RTLD_NOW);
    CHECK(peer);
    int (*check_peer)(void) = dlsym(peer, "check_peer");
    CHECK(check_peer && check_peer() == 22);
    CHECK(dlclose(peer) == 0);
    const char* issue = namespaces();
    if (issue) return issue;
    issue = unload();
    if (issue) return issue;
    static const char* names[] = {
#include "libdl_exports.inc"
    };
    void* lib = dlopen("libdl.so", RTLD_NOW);
    CHECK(lib);
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i)
        CHECK(dlsym(lib, names[i]));
    CHECK(android_get_application_target_sdk_version() == EXPECTED_SDK);
    CHECK(dlvsym(lib, "dlopen", "LIBC") == dlsym(lib, "dlopen"));
    CHECK(dlvsym(lib, "dlvsym", "LIBC_N"));
    CHECK(!dlvsym(lib, "dlopen", "LIBC_N"));
    CHECK(dlerror() && !dlerror());
    size_t (*shadow_size)(void) = dlvsym(lib, "__cfi_shadow_size", "LIBC_OMR1");
    CHECK(shadow_size && shadow_size() == 0);
    CHECK(!dlopen(DATA "libbadcheck.so", RTLD_NOW) && dlerror());
    CHECK(shadow_size() == 0);

    int fd = open("/data/app/dev.artlet.factorytest/base.apk", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && lseek(fd, 13, SEEK_SET) == 13);
    android_dlextinfo ext = { .flags = ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET, .library_fd = fd };
    CHECK(!android_dlopen_ext("libversions.so", RTLD_NOW, &ext) && dlerror());
    ext.flags |= ANDROID_DLEXT_USE_LIBRARY_FD;
    ext.library_fd_offset = MEMBER_OFFSET + 1;
    CHECK(!android_dlopen_ext("libversions.so", RTLD_NOW, &ext) && dlerror());
    ext.library_fd_offset = MEMBER_OFFSET;
    CHECK(!dlopen("libversions.so", RTLD_NOW | RTLD_NOLOAD) && dlerror());
    void* v = android_dlopen_ext("libversions.so", RTLD_NOW | RTLD_GLOBAL, &ext);
    CHECK(v);
    CHECK(lseek(fd, 0, SEEK_CUR) == 13 && close(fd) == 0);
    CHECK(!android_dlopen_ext("libversions.so", RTLD_NOW, &ext) && dlerror());
    void* again = dlopen("libversions.so", RTLD_NOW | RTLD_NOLOAD);
    CHECK(v == again && dlclose(again) == 0);
    Unary current = dlsym(v, "transform");
    Unary old = dlvsym(v, "transform", "V1");
    CHECK(current && old && current(5) == 7 && old(5) == 6);
    CHECK(current == dlvsym(v, "transform", "V2"));
    CHECK(current == dlsym(RTLD_DEFAULT, "transform"));
    CHECK(current == dlsym(RTLD_NEXT, "transform"));
    CHECK(!dlvsym(v, "transform", "V3") && dlerror() && !dlerror());
    Dl_info info = {0};
    CHECK(dladdr(current, &info) && info.dli_fbase && info.dli_sname);
    CHECK(strstr(info.dli_fname, "/data/app/dev.artlet.factorytest/base.apk!/") == info.dli_fname);
    CHECK(dl_iterate_phdr(visit, info.dli_fbase) == 73);
    void* weak = dlopen(DATA "libweak.so", RTLD_NOW);
    CHECK(weak);
    int (*see_global)(void) = dlsym(weak, "see_global");
    CHECK(see_global && see_global() == 7);
    CHECK(dlclose(v) == 0);
    CHECK(!dlsym(v, "transform") && dlerror());
    CHECK(dlclose(v) != 0 && dlerror());
    CHECK(see_global() == 7 && dlclose(weak) == 0);
    CHECK(!dlopen("libversions.so", RTLD_NOLOAD | RTLD_NOW) && dlerror());
    CHECK(!dlsym(RTLD_DEFAULT, "transform") && dlerror());
    CHECK(dl_iterate_phdr(visit, info.dli_fbase) == 0);
    ext.flags = ANDROID_DLEXT_FORCE_LOAD;
    weak = android_dlopen_ext(DATA "libweak.so", RTLD_NOW, &ext);
    CHECK(weak);
    see_global = dlsym(weak, "see_global");
    CHECK(see_global && see_global() == -1 && dlclose(weak) == 0);
    fd = open("/data/app/dev.artlet.factorytest/base.apk", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_LIBRARY_FD_OFFSET;
    ext.library_fd = fd;
    void* local = android_dlopen_ext("libversions.so", RTLD_NOW | RTLD_LOCAL, &ext);
    CHECK(close(fd) == 0);
    ext.flags = ANDROID_DLEXT_FORCE_LOAD;
    CHECK(local && local != v && !dlsym(RTLD_DEFAULT, "transform") && dlerror());
    weak = android_dlopen_ext(DATA "libweak.so", RTLD_NOW, &ext);
    CHECK(weak);
    see_global = dlsym(weak, "see_global");
    CHECK(see_global && see_global() == -1 && dlclose(weak) == 0 && dlclose(local) == 0);

    void* guard = dlopen(DATA "libguard.so", RTLD_NOW | RTLD_NODELETE);
    CHECK(guard && shadow_size() > 0);
    unsigned (*observed)(void) = dlsym(guard, "observed");
    void (*slow)(uint64_t, void*) = dlsym(lib, "__cfi_slowpath");
    void (*diagnose)(uint64_t, void*, void*) = dlsym(lib, "__cfi_slowpath_diag");
    CHECK(observed && slow && diagnose);
    unsigned detail = 73;
    slow(UINT64_C(0xabcdef0123456789), (void*)observed);
    CHECK(observed() == 1);
    diagnose(UINT64_C(0xabcdef0123456789), (void*)observed, &detail);
    CHECK(observed() == 3);
    CHECK(dlclose(guard) == 0);
    void* kept = dlopen("libguard.so", RTLD_NOLOAD | RTLD_NOW);
    CHECK(kept && kept != guard && dlclose(kept) == 0);
    kept = dlopen(DATA "libguard.so", RTLD_NOLOAD | RTLD_NOW);
    CHECK(kept && dlclose(kept) == 0);
    ext.flags = ANDROID_DLEXT_FORCE_LOAD;
    void* copy = android_dlopen_ext(DATA "libguard.so", RTLD_NOW, &ext);
    CHECK(copy);
    unsigned (*copy_observed)(void) = dlsym(copy, "observed");
    CHECK(copy_observed && copy_observed != observed && !copy_observed() && dlclose(copy) == 0);

    fd = open(DATA "libtarget.so", O_RDONLY);
    CHECK(fd >= 0);
    ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
    ext.library_fd = fd;
    void* target = android_dlopen_ext("libtarget.so", RTLD_NOW, &ext);
    CHECK(target && close(fd) == 0);
    CHECK(shadow_size() > 0);
    Unary increment = dlsym(target, "increment");
    CHECK(increment && increment(41) == 42);
    CHECK(!dlvsym(target, "increment", "MISSING") && dlerror());
    const char* paths[] = { DATA "libcaller.so", DATA "libdiagnostic.so" };
    for (unsigned i = 0; i < 2; ++i) {
        void* caller = dlopen(paths[i], RTLD_NOW);
        if (!caller) {
            const char* error = dlerror();
            if (error) return error;
        }
        CHECK(caller);
        Call apply = dlsym(caller, "apply");
        CHECK(apply && apply(increment, 41) == 42);
        CHECK(dlclose(caller) == 0);
    }
    CHECK(dlclose(target) == 0);
    CHECK(!dladdr(increment, &info));
    CHECK(dlclose(lib) == 0 && !dlsym(lib, "dlopen") && dlerror());
    return NULL;
}

JNIEXPORT jstring JNICALL
Java_dev_artlet_factorytest_MainActivity_nativeRunAbiFamiliesProbe(JNIEnv* env, jclass cls) {
    (void)cls;
    const char* error = probe();
    return (*env)->NewStringUTF(env, error ? error : "LIBDL_OK");
}
