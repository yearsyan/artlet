#include "arm64_matrix_base.hpp"

#include <arm_neon.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdarg.h>
#include <sys/auxv.h>
#include <sys/ifunc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_main_ctor_seen_base = 0;
std::atomic<int> g_tls_dtor_calls{0};
std::atomic<int> g_pthread_key_dtor_calls{0};
std::atomic<int> g_once_calls{0};
pthread_once_t g_once_ctrl = PTHREAD_ONCE_INIT;

struct TlsGuard {
    int id = 0;
    TlsGuard() : id(42) {}
    ~TlsGuard() { g_tls_dtor_calls.fetch_add(1, std::memory_order_acq_rel); }
};

thread_local TlsGuard tl_main_guard;
thread_local int tl_main_val = 7;

__attribute__((constructor)) void main_init() {
    g_main_ctor_seen_base = base_get_ctor_order();
}

void once_fn() { g_once_calls.fetch_add(1, std::memory_order_acq_rel); }

void key_dtor(void* p) {
    if (p) g_pthread_key_dtor_calls.fetch_add(1, std::memory_order_acq_rel);
}

// 10. Extended AArch64 IFUNC resolver checking x0 = hwcap | _IFUNC_ARG_HWCAP and x1 = __ifunc_arg_t*
uint64_t g_ifunc_seen_x0 = 0;
uint64_t g_ifunc_seen_size = 0;
uint64_t g_ifunc_seen_hwcap = 0;

int ifunc_impl_fast(int x) { return x * 11 + 3; }
int ifunc_impl_slow(int x) { return x * 2; }

extern "C" int (*resolve_my_ifunc(uint64_t x0, const __ifunc_arg_t* arg))(int) {
    g_ifunc_seen_x0 = x0;
    if ((x0 & _IFUNC_ARG_HWCAP) != 0 && arg != nullptr) {
        g_ifunc_seen_size = arg->_size;
        g_ifunc_seen_hwcap = arg->_hwcap;
        if ((arg->_hwcap & HWCAP_ASIMD) != 0) {
            return &ifunc_impl_fast;
        }
    }
    return &ifunc_impl_slow;
}

extern "C" __attribute__((visibility("default"), ifunc("resolve_my_ifunc")))
int a64_ifunc_compute(int x);

// Variadic wrapper testing AArch64 va_list (32-byte struct passed indirectly per AAPCS64!)
int format_via_valist(char* buf, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

// Helper for JNI CallDoubleMethodV test
jdouble call_double_method_v(JNIEnv* env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jdouble r = env->CallDoubleMethodV(obj, mid, ap);
    va_end(ap);
    return r;
}

struct WorkerArg {
    int id;
    std::atomic<uint64_t>* shared_counter;
    pthread_mutex_t* mu;
    int* protected_sum;
    pthread_key_t key;
    int out_tls_val;
    int out_base_tls;
};

void* worker_entry(void* raw) {
    auto* a = static_cast<WorkerArg*>(raw);
    pthread_once(&g_once_ctrl, &once_fn);
    pthread_setspecific(a->key, raw);

    // Touch thread_local C++ object with destructor (triggers __cxa_thread_atexit_impl!)
    tl_main_guard.id += a->id;
    tl_main_val += a->id * 10;
    a->out_tls_val = tl_main_val;
    a->out_base_tls = base_tls_inc(a->id);

    for (int i = 0; i < 5000; ++i) {
        a->shared_counter->fetch_add(1, std::memory_order_acq_rel);
    }

    pthread_mutex_lock(a->mu);
    *a->protected_sum += a->id * 100;
    pthread_mutex_unlock(a->mu);

    return reinterpret_cast<void*>(static_cast<uintptr_t>(a->id * 1000 + a->out_tls_val));
}

int int_cmp_desc(const void* a, const void* b) {
    int ia = *static_cast<const int*>(a);
    int ib = *static_cast<const int*>(b);
    return (ib > ia) - (ib < ia);
}

// Registered via RegisterNatives inside JNI_OnLoad!
jlong JNICALL native_mixed_args(JNIEnv* env,
                                jobject thiz,
                                jint a,
                                jlong b,
                                jfloat c,
                                jdouble d,
                                jint e,
                                jint f,
                                jint g,
                                jint h,
                                jint spill1,
                                jstring s) {
    const char* utf = env->GetStringUTFChars(s, nullptr);
    int slen = utf ? static_cast<int>(std::strlen(utf)) : 0;
    if (utf) env->ReleaseStringUTFChars(s, utf);

    jclass cls = env->GetObjectClass(thiz);
    jmethodID mid_i = env->GetMethodID(cls, "combine", "(IDFLjava/lang/String;)I");
    jstring tag = env->NewStringUTF("from-arm64");
    jint cb_i = env->CallIntMethod(thiz, mid_i, a + spill1, d, c, tag);

    jmethodID mid_d = env->GetMethodID(cls, "scale", "(DF)D");
    jdouble cb_d = call_double_method_v(env, thiz, mid_d, d, c);

    return static_cast<jlong>(a) + b + e + f + g + h + spill1 + slen + cb_i +
           static_cast<jlong>(std::llround(cb_d * 10.0));
}

jdouble JNICALL native_critical_math(jint a, jdouble b, jfloat c, jlong d) {
    return static_cast<double>(a) + b * static_cast<double>(c) + static_cast<double>(d);
}

}  // namespace

extern "C" {

__attribute__((visibility("default"))) int test_ctor_order() {
    return g_main_ctor_seen_base;
}

__attribute__((visibility("default"))) int test_ifunc_and_hwcap(int x, uint64_t* out_hwcap) {
    if (out_hwcap) *out_hwcap = getauxval(AT_HWCAP);
    if ((g_ifunc_seen_x0 & _IFUNC_ARG_HWCAP) == 0 || g_ifunc_seen_size != sizeof(__ifunc_arg_t) ||
        (g_ifunc_seen_hwcap & HWCAP_ASIMD) == 0) {
        return -1;
    }
    return a64_ifunc_compute(x);
}

__attribute__((visibility("default"))) double test_neon_and_libm(const float* in, int n) {
    float32x4_t acc = vdupq_n_f32(0.0f);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        acc = vaddq_f32(acc, vld1q_f32(in + i));
    }
    double sum = vgetq_lane_f32(acc, 0) + vgetq_lane_f32(acc, 1) +
                 vgetq_lane_f32(acc, 2) + vgetq_lane_f32(acc, 3);
    for (; i < n; ++i) sum += in[i];
    return std::sqrt(sum) + std::sin(0.0) + std::cos(0.0);
}

__attribute__((visibility("default"))) int test_variadic_printf(char* out, size_t cap) {
    char tmp[128]{};
    int n1 = std::snprintf(tmp, sizeof(tmp), "i=%d,ll=%lld,f=%.2f,s=%s", -42, 9876543210LL, 3.25f, "ok");
    int n2 = format_via_valist(out, cap, "%s|w=%*.*f|hex=%x", tmp, 6, 2, 7.5, 0xCAFE);
    return (n1 > 0 && n2 > 0) ? n2 : -1;
}

__attribute__((visibility("default"))) int test_cross_dso_cpp_exceptions() {
    int dtor_ran = 0;
    struct ScopedFlag {
        int* p;
        ~ScopedFlag() { *p = 1; }
    };
    try {
        ScopedFlag guard{&dtor_ran};
        base_throw_derived(77, 999);
        return -1;
    } catch (const ArtletBaseError& base_ref) {
        if (!dtor_ran) return -2;
        if (base_ref.code != 77 || base_ref.kind() != 2) return -3;
        const auto* derived = dynamic_cast<const ArtletDerivedError*>(&base_ref);
        if (!derived || derived->detail != 999) return -4;
        if (std::string(derived->what()) != "cross-dso-arm64") return -5;
        return 12345;
    } catch (...) {
        return -6;
    }
}

__attribute__((visibility("default"))) int test_pthreads_tls_and_atomics(
    std::atomic<uint64_t>* shared_counter) {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_key_t key{};
    if (pthread_key_create(&key, &key_dtor) != 0) return -1;

    int protected_sum = 0;
    constexpr int kNum = 4;
    pthread_t tids[kNum]{};
    WorkerArg args[kNum]{};
    for (int i = 0; i < kNum; ++i) {
        args[i] = WorkerArg{i + 1, shared_counter, &mu, &protected_sum, key, 0, 0};
        if (pthread_create(&tids[i], nullptr, &worker_entry, &args[i]) != 0) return -2;
    }
    int join_check = 0;
    for (int i = 0; i < kNum; ++i) {
        void* ret = nullptr;
        if (pthread_join(tids[i], &ret) != 0) return -3;
        int expected_ret = (i + 1) * 1000 + (7 + (i + 1) * 10);
        if (static_cast<int>(reinterpret_cast<uintptr_t>(ret)) != expected_ret) return -4;
        if (args[i].out_base_tls != 100 + (i + 1)) return -5;
        join_check += args[i].out_tls_val;
    }
    pthread_key_delete(key);

    if (protected_sum != (1 + 2 + 3 + 4) * 100) return -6;
    if (g_once_calls.load() != 1) return -7;
    if (g_tls_dtor_calls.load() != kNum) return -8;
    if (g_pthread_key_dtor_calls.load() != kNum) return -9;
    return join_check;
}

__attribute__((visibility("default"))) int test_setjmp_longjmp() {
    jmp_buf env{};
    volatile int state = 10;
    double keep_d = 123.75;
    int rc = setjmp(env);
    if (rc == 0) {
        state = 20;
        longjmp(env, 55);
        return -1;
    }
    if (rc != 55 || state != 20 || std::fabs(keep_d - 123.75) > 1e-9) return -2;
    return rc + state;
}

__attribute__((visibility("default"))) int test_qsort_callback() {
    int arr[6] = {3, 1, 9, 4, 2, 7};
    std::qsort(arr, 6, sizeof(int), &int_cmp_desc);
    const int exp[6] = {9, 7, 4, 3, 2, 1};
    for (int i = 0; i < 6; ++i) {
        if (arr[i] != exp[i]) return -1;
    }
    return arr[0] * 10 + arr[5];  // 91
}

__attribute__((visibility("default"))) int test_stat_and_raw_syscall(const char* path, int64_t* out_size) {
    struct stat st{};
    if (stat(path, &st) != 0) return -1;
    if (out_size) *out_size = st.st_size;

    // Direct raw AArch64 SVC #0 syscall: __NR_gettid (178) & __NR_clock_gettime (113)
    long tid = 0;
    {
        register long x8 asm("x8") = 178;
        register long x0 asm("x0") = 0;
        asm volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
        tid = x0;
    }
    struct timespec ts{};
    long clk_rc = -1;
    {
        register long x8 asm("x8") = 113;
        register long x0 asm("x0") = CLOCK_MONOTONIC;
        register long x1 asm("x1") = reinterpret_cast<long>(&ts);
        asm volatile("svc #0" : "=r"(x0) : "r"(x8), "0"(x0), "r"(x1) : "memory");
        clk_rc = x0;
    }
    return (tid > 0 && clk_rc == 0 && (ts.tv_sec > 0 || ts.tv_nsec > 0) && S_ISREG(st.st_mode)) ? 1 : -2;
}

__attribute__((visibility("default"))) jint JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }
    jclass cls = env->FindClass("dev/artlet/test/Arm64JniTarget");
    if (!cls) return JNI_ERR;
    static const JNINativeMethod kMethods[] = {
        {"mixedArgs", "(IJFDIIIIILjava/lang/String;)J", reinterpret_cast<void*>(&native_mixed_args)},
        {"criticalMath", "(IDFJ)D", reinterpret_cast<void*>(&native_critical_math)},
    };
    if (env->RegisterNatives(cls, kMethods, 2) != JNI_OK) {
        return JNI_ERR;
    }
    return JNI_VERSION_1_6;
}

__attribute__((visibility("default"))) jdouble test_critical_entry(jint a, jdouble b, jfloat c, jlong d) {
    return native_critical_math(a, b, c, d);
}

__attribute__((visibility("default"))) thread_local int g_exported_tls_var = 777;

__attribute__((visibility("default"))) uint64_t test_cntfrq_el0() {
    uint64_t freq = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
}

__attribute__((visibility("default"))) int test_sscanf_limits() {
    int v[17]{};
    int n10 = std::sscanf("1 2 3 4 5 6 7 8 9 10",
                          "%d %d %d %d %d %d %d %d %d %d",
                          &v[0], &v[1], &v[2], &v[3], &v[4],
                          &v[5], &v[6], &v[7], &v[8], &v[9]);
    if (n10 != 10 || v[0] != 1 || v[9] != 10) return -1;
    // Suppressed (%*d) + scanset (%[a-z]) + escaped %% should parse cleanly.
    char word[16]{};
    int tail = 0;
    int n_mix = std::sscanf("% 999 abc 42", "%% %*d %15[a-z] %d", word, &tail);
    if (n_mix != 2 || std::strcmp(word, "abc") != 0 || tail != 42) return -2;
    // >16 conversions must be rejected safely without writing host stack.
    errno = 0;
    int n17 = std::sscanf("1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17",
                          "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
                          &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8],
                          &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16]);
    if (n17 != EOF || errno != EINVAL) return -3;
    return 1;
}

__attribute__((visibility("default"))) int test_open_flags_and_fcntl(const char* dir_path,
                                                                     const char* symlink_path) {
    // 1. ARM64 O_DIRECTORY must open a directory (not turn into x86 O_DIRECT!).
    int dfd = open(dir_path, O_RDONLY | O_DIRECTORY);
    if (dfd < 0) return -1;
    int dflags = fcntl(dfd, F_GETFL);
    close(dfd);
    if (dflags < 0) return -2;

    // 2. ARM64 O_NOFOLLOW must reject a symlink with ELOOP (not follow it!).
    errno = 0;
    int sfd = open(symlink_path, O_RDONLY | O_NOFOLLOW);
    if (sfd >= 0) {
        close(sfd);
        return -3;
    }
    if (errno != ELOOP) return -4;

    // 3. Raw SVC #0 openat on nonexistent file must return -ENOENT AND preserve user errno!
    errno = EAGAIN;
    long raw_rc = 0;
    {
        static const char kNoSuch[] = "/nonexistent_artlet_arm64_probe_path";
        register long x8 asm("x8") = 56;  // __NR_openat
        register long x0 asm("x0") = AT_FDCWD;
        register long x1 asm("x1") = reinterpret_cast<long>(kNoSuch);
        register long x2 asm("x2") = O_RDONLY;
        register long x3 asm("x3") = 0;
        asm volatile("svc #0" : "=r"(x0) : "r"(x8), "0"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
        raw_rc = x0;
    }
    if (raw_rc != -ENOENT || errno != EAGAIN) return -5;
    return 1;
}

__attribute__((visibility("default"))) int test_pthread_key_recycle() {
    pthread_key_t k1 = 0;
    if (pthread_key_create(&k1, nullptr) != 0) return -1;
    if (pthread_setspecific(k1, reinterpret_cast<void*>(0x1234)) != 0) return -2;
    if (pthread_getspecific(k1) != reinterpret_cast<void*>(0x1234)) return -3;
    if (pthread_key_delete(k1) != 0) return -4;

    pthread_key_t k2 = 0;
    if (pthread_key_create(&k2, nullptr) != 0) return -5;
    // Recycled key index MUST NOT expose the deleted key's stale value!
    void* stale = pthread_getspecific(k2);
    pthread_key_delete(k2);
    return (k1 == k2 && stale == nullptr) ? 1 : -6;
}

__attribute__((visibility("default"))) int test_map_fixed_jit_invalidation() {
    const size_t ps = static_cast<size_t>(getpagesize());
    void* p = mmap(nullptr, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return -1;
    // AArch64: mov w0, #11 (0x52800160); ret (0xD65F03C0)
    auto* code = static_cast<uint32_t*>(p);
    code[0] = 0x52800160u;
    code[1] = 0xD65F03C0u;
    mprotect(p, ps, PROT_READ | PROT_EXEC);
    using Fn = int (*)();
    int r1 = reinterpret_cast<Fn>(p)();

    // Replace the exact same virtual page via MAP_FIXED with: mov w0, #22 (0x528002C0); ret
    void* p2 = mmap(p, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p2 != p) {
        munmap(p, ps);
        return -2;
    }
    code = static_cast<uint32_t*>(p2);
    code[0] = 0x528002C0u;
    code[1] = 0xD65F03C0u;
    mprotect(p2, ps, PROT_READ | PROT_EXEC);
    int r2 = reinterpret_cast<Fn>(p2)();
    munmap(p2, ps);
    return (r1 == 11 && r2 == 22) ? 1 : -(r1 * 100 + r2);
}

}  // extern "C"
