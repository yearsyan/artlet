#include <execinfo.h>
#include <fcntl.h>
#include <jni.h>
#include <net/if.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "guest/translate/aarch64_elf_loader.hpp"
#include "guest/translate/aapcs64.hpp"
#include "guest/translate/abi_bindings.hpp"
#include "guest/translate/dynarmic_engine.hpp"
#include "guest/translate/host_closure.hpp"
#include "guest/translate/jni_bridge.hpp"
#include "guest/translate/raw_syscall_aarch64.hpp"
#include "guest/translate/stub_arena.hpp"
#include "platform/app_paths.hpp"

using namespace artlet::guest::translate;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond, msg)                                                                   \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg);                 \
            ++g_failures;                                                                        \
            return;                                                                              \
        }                                                                                        \
    } while (0)

#define EXPECT_EQ(a, b, msg)                                                                     \
    do {                                                                                         \
        auto _va = (a);                                                                          \
        auto _vb = (b);                                                                          \
        if (!(_va == _vb)) {                                                                     \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (got=%lld expected=%lld)\n", __FILE__,        \
                         __LINE__, msg, static_cast<long long>(_va),                             \
                         static_cast<long long>(_vb));                                           \
            ++g_failures;                                                                        \
            return;                                                                              \
        }                                                                                        \
    } while (0)

// ----------------------------------------------------------------------------
// Minimal authentic Host JNIEnv / JavaVM mock for testing full bidirectional
// JNI_OnLoad -> RegisterNatives -> Host->Guest JNI -> Guest->Host variadic JNI!
// ----------------------------------------------------------------------------

struct MockJniState {
    JNIInvokeInterface_ vm_iface{};
    JNINativeInterface_ env_iface{};
    JavaVM host_vm{};
    JNIEnv host_env{};
    void* registered_mixed_fn = nullptr;
    std::unordered_map<std::string, void*> registered_natives;
    int combine_calls = 0;
    int scale_calls = 0;
    std::string last_tag;
};

MockJniState g_mock;

jint JNICALL mock_get_env(JavaVM* /*vm*/, void** penv, jint /*version*/) {
    *penv = &g_mock.host_env;
    return JNI_OK;
}
jclass JNICALL mock_find_class(JNIEnv*, const char* /*name*/) {
    return reinterpret_cast<jclass>(0x1001);
}
jclass JNICALL mock_get_object_class(JNIEnv*, jobject /*obj*/) {
    return reinterpret_cast<jclass>(0x1001);
}
jobject JNICALL mock_new_global_ref(JNIEnv*, jobject obj) { return obj; }
void JNICALL mock_delete_global_ref(JNIEnv*, jobject) {}
void JNICALL mock_delete_local_ref(JNIEnv*, jobject) {}
jboolean JNICALL mock_exception_check(JNIEnv*) { return JNI_FALSE; }
void JNICALL mock_exception_clear(JNIEnv*) {}
jint JNICALL mock_throw_new(JNIEnv*, jclass, const char* msg) {
    std::fprintf(stderr, "[MockJNI] ThrowNew: %s\n", msg ? msg : "");
    return 0;
}
jint JNICALL mock_register_natives(JNIEnv*, jclass, const JNINativeMethod* methods, jint n) {
    if (!methods || n < 0) return JNI_ERR;
    for (jint i = 0; i < n; ++i) {
        if (methods[i].name && methods[i].fnPtr) {
            g_mock.registered_natives[std::string(methods[i].name) + methods[i].signature] =
                methods[i].fnPtr;
            g_mock.registered_natives[methods[i].name] = methods[i].fnPtr;
            if (std::strcmp(methods[i].name, "mixedArgs") == 0) {
                g_mock.registered_mixed_fn = methods[i].fnPtr;
            }
        }
    }
    return JNI_OK;
}
jstring JNICALL mock_new_string_utf(JNIEnv*, const char* utf) {
    return reinterpret_cast<jstring>(new std::string(utf ? utf : ""));
}
jstring JNICALL mock_new_string(JNIEnv*, const jchar* unicode, jsize len) {
    auto* s = new std::string();
    if (unicode && len > 0) {
        for (jsize i = 0; i < len; ++i) s->push_back(static_cast<char>(unicode[i] & 0x7Fu));
    }
    return reinterpret_cast<jstring>(s);
}
jsize JNICALL mock_get_string_utf_length(JNIEnv*, jstring s) {
    return s ? static_cast<jsize>(reinterpret_cast<const std::string*>(s)->size()) : 0;
}
jsize JNICALL mock_get_string_length(JNIEnv*, jstring s) {
    return mock_get_string_utf_length(nullptr, s);
}
const char* JNICALL mock_get_string_utf_chars(JNIEnv*, jstring s, jboolean* is_copy) {
    if (is_copy) *is_copy = JNI_FALSE;
    return s ? reinterpret_cast<const std::string*>(s)->c_str() : "";
}
void JNICALL mock_release_string_utf_chars(JNIEnv*, jstring, const char*) {}
const jchar* JNICALL mock_get_string_chars(JNIEnv*, jstring s, jboolean* is_copy) {
    if (is_copy) *is_copy = JNI_TRUE;
    const auto* str = reinterpret_cast<const std::string*>(s);
    size_t n = str ? str->size() : 0;
    auto* buf = new jchar[n + 1]();
    for (size_t i = 0; i < n; ++i) buf[i] = static_cast<unsigned char>((*str)[i]);
    return buf;
}
void JNICALL mock_release_string_chars(JNIEnv*, jstring, const jchar* chars) { delete[] chars; }
jfloat* JNICALL mock_get_float_array_elements(JNIEnv*, jfloatArray arr, jboolean* is_copy) {
    if (is_copy) *is_copy = JNI_FALSE;
    return arr ? reinterpret_cast<std::vector<float>*>(arr)->data() : nullptr;
}
void JNICALL mock_release_float_array_elements(JNIEnv*, jfloatArray, jfloat*, jint) {}
jsize JNICALL mock_get_array_length(JNIEnv*, jarray arr) {
    return arr ? static_cast<jsize>(reinterpret_cast<std::vector<float>*>(arr)->size()) : 0;
}
jfieldID JNICALL mock_get_field_id(JNIEnv*, jclass, const char*, const char*) {
    return reinterpret_cast<jfieldID>(0x4001);
}
jmethodID JNICALL mock_get_method_id(JNIEnv*, jclass, const char* name, const char* /*sig*/) {
    if (std::strcmp(name, "combine") == 0) return reinterpret_cast<jmethodID>(0x2001);
    if (std::strcmp(name, "scale") == 0) return reinterpret_cast<jmethodID>(0x2002);
    return reinterpret_cast<jmethodID>(0x2099);
}
jmethodID JNICALL mock_get_static_method_id(JNIEnv*, jclass, const char*, const char*) {
    return reinterpret_cast<jmethodID>(0x20AA);
}
jint JNICALL mock_call_int_method_a(JNIEnv*, jobject, jmethodID mid, const jvalue* args) {
    if (mid == reinterpret_cast<jmethodID>(0x2001)) {
        ++g_mock.combine_calls;
        int i_arg = args[0].i;
        double d_arg = args[1].d;
        float f_arg = args[2].f;
        auto* s_arg = reinterpret_cast<const std::string*>(args[3].l);
        g_mock.last_tag = s_arg ? *s_arg : "";
        return i_arg + static_cast<int>(std::llround(d_arg * 10.0)) +
               static_cast<int>(std::llround(f_arg * 10.0)) +
               static_cast<int>(g_mock.last_tag.size());
    }
    return -1;
}
jdouble JNICALL mock_call_double_method_a(JNIEnv*, jobject, jmethodID mid, const jvalue* args) {
    if (mid == reinterpret_cast<jmethodID>(0x2002)) {
        ++g_mock.scale_calls;
        return args[0].d * static_cast<double>(args[1].f);
    }
    return -1.0;
}

void init_mock_jni() {
    g_mock.vm_iface.GetEnv = &mock_get_env;
    g_mock.host_vm.functions = &g_mock.vm_iface;

    g_mock.env_iface.FindClass = &mock_find_class;
    g_mock.env_iface.GetObjectClass = &mock_get_object_class;
    g_mock.env_iface.NewGlobalRef = &mock_new_global_ref;
    g_mock.env_iface.DeleteGlobalRef = &mock_delete_global_ref;
    g_mock.env_iface.DeleteLocalRef = &mock_delete_local_ref;
    g_mock.env_iface.ExceptionCheck = &mock_exception_check;
    g_mock.env_iface.ExceptionClear = &mock_exception_clear;
    g_mock.env_iface.ThrowNew = &mock_throw_new;
    g_mock.env_iface.RegisterNatives = &mock_register_natives;
    g_mock.env_iface.NewStringUTF = &mock_new_string_utf;
    g_mock.env_iface.NewString = &mock_new_string;
    g_mock.env_iface.GetStringUTFLength = &mock_get_string_utf_length;
    g_mock.env_iface.GetStringLength = &mock_get_string_length;
    g_mock.env_iface.GetStringUTFChars = &mock_get_string_utf_chars;
    g_mock.env_iface.ReleaseStringUTFChars = &mock_release_string_utf_chars;
    g_mock.env_iface.GetStringChars = &mock_get_string_chars;
    g_mock.env_iface.ReleaseStringChars = &mock_release_string_chars;
    g_mock.env_iface.GetFloatArrayElements = &mock_get_float_array_elements;
    g_mock.env_iface.ReleaseFloatArrayElements = &mock_release_float_array_elements;
    g_mock.env_iface.GetArrayLength = &mock_get_array_length;
    g_mock.env_iface.GetFieldID = &mock_get_field_id;
    g_mock.env_iface.GetMethodID = &mock_get_method_id;
    g_mock.env_iface.GetStaticMethodID = &mock_get_static_method_id;
    g_mock.env_iface.CallIntMethodA = &mock_call_int_method_a;
    g_mock.env_iface.CallDoubleMethodA = &mock_call_double_method_a;
    g_mock.host_env.functions = &g_mock.env_iface;
}

void test_bridge_cache_lifetimes() {
    auto& stubs = StubArena::instance();
    const auto pc = stubs.allocate_stub("test", [](GuestThreadContext&) {});
    auto* handler = stubs.handler_at(pc);
    EXPECT_TRUE(handler && !stubs.handler_at(pc + 4), "aligned stub lookup");
    EXPECT_TRUE(!stubs.handler_at(stubs.return_sentinel_pc()), "return sentinel is not a stub");
    std::thread writer([&] {
        for (int i = 0; i < 1024; ++i)
            stubs.allocate_stub("test", [](GuestThreadContext&) {});
    });
    for (int i = 0; i < 4096; ++i)
        EXPECT_TRUE(stubs.handler_at(pc) == handler, "published stub must not move");
    writer.join();
    EXPECT_TRUE(stubs.handler_at(pc) == handler, "published stub survives growth");

    auto& bridge = JniArm64Bridge::instance();
    JNIEnv env{};
    const auto box = reinterpret_cast<uintptr_t>(bridge.wrap_host_env(&env));
    EXPECT_TRUE(bridge.unwrap_guest_env(box) == &env, "cached environment");
    bridge.retire_host_env(&env);
    EXPECT_TRUE(bridge.unwrap_guest_env(box) != &env, "retired environment");
    const auto again = reinterpret_cast<uintptr_t>(bridge.wrap_host_env(&env));
    EXPECT_TRUE(bridge.unwrap_guest_env(again) == &env, "reattach environment");
    bridge.retire_current_thread_envs();
    EXPECT_TRUE(bridge.unwrap_guest_env(again) != &env, "thread exit invalidates cache");
}

void test_shorty_parser() {
    auto s1 = parse_jni_descriptor_or_shorty("(IJFDLjava/lang/String;[B[[I)Z");
    EXPECT_TRUE(s1.valid(), "descriptor valid");
    EXPECT_EQ(s1.ret, 'Z', "descriptor ret");
    EXPECT_TRUE(s1.params == "IJFDLLL", "descriptor params");

    auto s2 = parse_jni_descriptor_or_shorty("DIJL");
    EXPECT_TRUE(s2.valid(), "shorty valid");
    EXPECT_EQ(s2.ret, 'D', "shorty ret");
    EXPECT_TRUE(s2.params == "IJL", "shorty params");
    std::printf("[PASS] test_shorty_parser\n");
}

void test_fast_atomics_and_fp() {
    auto& engine = Arm64Engine::instance();
    if (!std::getenv("ARTLET_ARM64_STRICT_ATOMICS")) {
        EXPECT_TRUE(engine.ignore_global_monitor(), "P0 ignore_global_monitor enabled by default");
    }
    if (!std::getenv("ARTLET_ARM64_STRICT_FP")) {
        EXPECT_TRUE(engine.fast_fp(), "P1 fast_fp enabled by default");
    }

    // Verify cache-line-strided processor ID leasing (spacing by 8 avoids false sharing
    // across ExclusiveMonitor::exclusive_addresses[id] and exclusive_values[id]).
    std::vector<size_t> leased;
    for (int i = 0; i < 8; ++i) {
        size_t id = engine.acquire_processor_id();
        leased.push_back(id);
        EXPECT_EQ(id % 8u, 0u, "initial processor IDs are 8-strided across cache lines");
    }
    for (size_t id : leased) {
        engine.release_processor_id(id);
    }

    // Verified via llvm-mc -triple=aarch64-linux-android:
    // add64_loop(uint64_t* ptr [x0], uint64_t count [x1]):
    //   cbz x1, +28 ; 1: ldaxr x2, [x0] ; add x2, x2, #1 ; stlxr w3, x2, [x0] ;
    //   cbnz w3, 1b ; subs x1, x1, #1 ; b.ne 1b ; ret
    alignas(16) static const uint32_t kAdd64Loop[] = {
        0xb40000e1u, 0xc85ffc02u, 0x91000442u, 0xc803fc02u,
        0x35ffffa3u, 0xf1000421u, 0x54ffff61u, 0xd65f03c0u,
    };

    // add128_loop(uint64_t pair[2] [x0], uint64_t count [x1]):
    //   cbz x1, +32 ; 1: ldaxp x2, x3, [x0] ; add x2, x2, #1 ; add x3, x3, #2 ;
    //   stlxp w4, x2, x3, [x0] ; cbnz w4, 1b ; subs x1, x1, #1 ; b.ne 1b ; ret
    alignas(16) static const uint32_t kAdd128Loop[] = {
        0xb4000101u, 0xc87f8c02u, 0x91000442u, 0x91000863u,
        0xc8248c02u, 0x35ffff84u, 0xf1000421u, 0x54ffff41u,
        0xd65f03c0u,
    };

    // fma_neon_test(const float a[4] [x0], const float b[4] [x1], float out[7] [x2]):
    //   out[0..3] += a[0..3] * b[0..3] (ASIMD fmla v0.4s)
    //   out[4] = a[0] * b[0] + out[0] (scalar fmadd)
    //   out[5] = frecpe(a[0]) ; out[6] = frsqrte(b[0])
    alignas(16) static const uint32_t kFmaNeonTest[] = {
        0x3dc00040u, 0x3dc00001u, 0x3dc00022u, 0x4e22cc20u,
        0x3d800040u, 0xbd400003u, 0xbd400024u, 0xbd400045u,
        0x1f041466u, 0xbd001046u, 0x5ea1d867u, 0xbd001447u,
        0x7ea1d888u, 0xbd001848u, 0xd65f03c0u,
    };

    constexpr uint64_t kIters = 50000;
    constexpr int kGuestThreads = 4;

    // 64-bit ldaxr/stlxr across 4 guest threads + 1 host thread (cross-ISA lock cmpxchg).
    alignas(64) std::atomic<uint64_t> counter64{0};
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> threads;
        threads.reserve(kGuestThreads + 1);
        for (int i = 0; i < kGuestThreads; ++i) {
            threads.emplace_back([&]() {
                GuestThreadContext::current().invoke_u64(
                    reinterpret_cast<uint64_t>(kAdd64Loop),
                    reinterpret_cast<uint64_t>(&counter64), kIters);
            });
        }
        threads.emplace_back([&]() {
            for (uint64_t i = 0; i < kIters; ++i) {
                counter64.fetch_add(1, std::memory_order_acq_rel);
            }
        });
        for (auto& t : threads) t.join();
    }
    const auto t1 = std::chrono::steady_clock::now();
    const uint64_t expected64 = static_cast<uint64_t>(kGuestThreads + 1) * kIters;
    EXPECT_EQ(counter64.load(), expected64, "64-bit ldaxr/stlxr + host atomic exact count");

    // 128-bit ldaxp/stlxp across 4 guest threads (lock cmpxchg16b, same pattern as Unity AtomicStack).
    alignas(64) uint64_t pair128[2] = {0, 0};
    {
        std::vector<std::thread> threads;
        threads.reserve(kGuestThreads);
        for (int i = 0; i < kGuestThreads; ++i) {
            threads.emplace_back([&]() {
                GuestThreadContext::current().invoke_u64(
                    reinterpret_cast<uint64_t>(kAdd128Loop),
                    reinterpret_cast<uint64_t>(pair128), kIters);
            });
        }
        for (auto& t : threads) t.join();
    }
    const auto t2 = std::chrono::steady_clock::now();
    EXPECT_EQ(pair128[0], static_cast<uint64_t>(kGuestThreads) * kIters,
              "128-bit ldaxp/stlxp lo word exact count");
    EXPECT_EQ(pair128[1], static_cast<uint64_t>(kGuestThreads) * kIters * 2u,
              "128-bit ldaxp/stlxp hi word exact count");

    // Scalar + ASIMD FMA / FRECPE / FRSQRTE under fast_fp.
    alignas(16) const float a[4] = {2.0f, 3.0f, -4.0f, 5.5f};
    alignas(16) const float b[4] = {4.0f, -2.0f, 0.5f, 2.0f};
    alignas(16) float out[8] = {1.0f, 10.0f, 3.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    GuestThreadContext::current().invoke_u64(
        reinterpret_cast<uint64_t>(kFmaNeonTest),
        reinterpret_cast<uint64_t>(a),
        reinterpret_cast<uint64_t>(b),
        reinterpret_cast<uint64_t>(out));
    EXPECT_TRUE(std::fabs(out[0] - 9.0f) < 1e-5f, "ASIMD fmla lane 0");
    EXPECT_TRUE(std::fabs(out[1] - 4.0f) < 1e-5f, "ASIMD fmla lane 1");
    EXPECT_TRUE(std::fabs(out[2] - 1.0f) < 1e-5f, "ASIMD fmla lane 2");
    EXPECT_TRUE(std::fabs(out[3] - 10.0f) < 1e-5f, "ASIMD fmla lane 3");
    EXPECT_TRUE(std::fabs(out[4] - 17.0f) < 1e-5f, "scalar fmadd == 2*4 + 9");
    EXPECT_TRUE(std::fabs(out[5] - 0.5f) < 1e-2f, "frecpe(2.0) ~= 0.5");
    EXPECT_TRUE(std::fabs(out[6] - 0.5f) < 1e-2f, "frsqrte(4.0) ~= 0.5");

    const auto ms64 = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    const auto ms128 = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
    std::printf("[PASS] test_fast_atomics_and_fp (ldaxr64=%lldms, ldaxp128=%lldms)\n",
                static_cast<long long>(ms64), static_cast<long long>(ms128));
}

void test_indirect_dispatch_invalidation() {
    // BR uses the fast dispatch table. Keep the branch hot while its destination
    // is invalidated and recompiled, then repeat after dropping the entire cache.
    static constexpr uint32_t branch[] = {0xd61f0000};  // br x0
    alignas(16) uint32_t target[] = {0x52800020, 0xd65f03c0};  // mov w0, #1; ret
    auto& ctx = GuestThreadContext::current();
    const auto pc = reinterpret_cast<uint64_t>(target);
    auto invoke = [&] { return ctx.invoke_u64(reinterpret_cast<uint64_t>(branch), pc); };
    EXPECT_EQ(invoke(), 1u, "first indirect dispatch");
    EXPECT_EQ(invoke(), 1u, "cached indirect dispatch");
    target[0] = 0x52800040;  // mov w0, #2
    ctx.invalidate_code_range(pc, sizeof(target));
    EXPECT_EQ(invoke(), 2u, "indirect dispatch after range invalidation");
    target[0] = 0x52800060;  // mov w0, #3
    ctx.clear_code_cache();
    EXPECT_EQ(invoke(), 3u, "indirect dispatch after full invalidation");
    ctx.invalidate_code_range(pc, sizeof(target));
    std::printf("[PASS] test_indirect_dispatch_invalidation\n");
}

void test_rounding_saturating_shift() {
    static constexpr uint32_t code[] = {
        0x3dc00010, 0x3dc0003f,  // ldr q16,[x0]; ldr q31,[x1]
        0x4ebf5e10,              // sqrshl v16.4s, v16.4s, v31.4s
        0x3d800010, 0xd53b4420, 0xd65f03c0  // str q16,[x0]; mrs x0,fpsr; ret
    };
    alignas(16) int32_t input[] = {7, -7, 0x40000000, -4};
    alignas(16) int32_t shifts[] = {255, -1, 1, 32};
    const auto fpsr = GuestThreadContext::current().invoke_u64(
        reinterpret_cast<uint64_t>(code), reinterpret_cast<uint64_t>(input),
        reinterpret_cast<uint64_t>(shifts));
    EXPECT_EQ(input[0], 4, "rounded right shift with low byte count");
    EXPECT_EQ(input[1], -3, "negative rounded right shift");
    EXPECT_EQ(input[2], INT32_MAX, "signed positive saturation");
    EXPECT_EQ(input[3], INT32_MIN, "signed negative saturation");
    EXPECT_TRUE(fpsr & (1u << 27), "FPSR.QC set on saturation");
    static constexpr uint32_t unsigned_code[] = {
        0x3dc00010, 0x3dc0003f, 0x2e3f5e10, 0x3d800010, 0xd65f03c0  // uqrshl v16.8b,v16.8b,v31.8b
    };
    alignas(16) uint8_t bytes[16] = {0xff, 0x7f, 0, 1, 0xff, 7, 8, 3, 42};
    alignas(16) int8_t counts[16] = {-8, -8, 127, 9, -9, 5, 5, -1};
    GuestThreadContext::current().invoke_u64(reinterpret_cast<uint64_t>(unsigned_code),
        reinterpret_cast<uint64_t>(bytes), reinterpret_cast<uint64_t>(counts));
    const uint8_t expected[16] = {1, 0, 0, 255, 0, 224, 255, 2};
    EXPECT_TRUE(std::memcmp(bytes, expected, sizeof(bytes)) == 0, "UQRSHL and zero upper half");
    std::printf("[PASS] test_rounding_saturating_shift\n");
}

void test_read_only_acquire_loads() {
    // Dart's VM snapshot is read-only. Even a locked add of zero faults here.
    const size_t size = ::sysconf(_SC_PAGESIZE);
    void* page = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    EXPECT_TRUE(page != MAP_FAILED, "map VM snapshot");
    constexpr uint64_t value = 0x87654321fedcba98ULL;
    std::memcpy(page, &value, sizeof(value));
    EXPECT_EQ(::mprotect(page, size, PROT_READ), 0, "protect VM snapshot");

    static constexpr uint32_t loads[][3] = {
        {0x08dffc00, 0xd65f03c0},              // ldarb w0, [x0]; ret
        {0x48dffc00, 0xd65f03c0},              // ldarh w0, [x0]; ret
        {0x88dffc00, 0xd65f03c0},              // ldar  w0, [x0]; ret
        {0xc8dffc00, 0xd65f03c0},              // ldar  x0, [x0]; ret
        {0xc85ffc00, 0xd5033f5f, 0xd65f03c0},  // ldaxr x0, [x0]; clrex; ret
    };
    constexpr uint64_t expected[] = {uint8_t(value), uint16_t(value), uint32_t(value), value, value};
    auto& ctx = GuestThreadContext::current();
    for (size_t i = 0; i < std::size(loads); ++i) {
        EXPECT_EQ(ctx.invoke_u64(reinterpret_cast<uint64_t>(loads[i]), reinterpret_cast<uint64_t>(page)),
                  expected[i], "acquire load from read-only memory");
    }
    ::munmap(page, size);
    std::printf("[PASS] test_read_only_acquire_loads\n");
}

void test_guest_libc_imports() {
    auto& abi = AArch64AbiRegistry::instance();
    auto& ctx = GuestThreadContext::current();
    for (const char* name : {"perror", "if_indextoname", "inotify_init", "inotify_init1",
                             "inotify_add_watch", "inotify_rm_watch", "execvp", "setsid", "wait"}) {
        const auto sym = abi.resolve(name);
        EXPECT_TRUE(sym.found && sym.kind == AbiSymbolKind::Function, name);
    }

    // Capture the guest diagnostic and check the errno visible to Bionic.
    FILE* output = std::tmpfile();
    EXPECT_TRUE(output != nullptr, "open temporary stream");
    const auto report = abi.resolve("perror").guest_address;
    const int saved = ::dup(STDERR_FILENO);
    EXPECT_TRUE(saved >= 0, "save stderr");
    std::fflush(stderr);
    EXPECT_EQ(::dup2(fileno(output), STDERR_FILENO), STDERR_FILENO, "redirect stderr");
    errno = ENOENT;
    ctx.invoke_u64(report, reinterpret_cast<uint64_t>("guest %s"));
    const int after = errno;
    std::fflush(stderr);
    const int restored = ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    std::rewind(output);
    char line[512]{};
    const bool have_line = std::fgets(line, sizeof(line), output) != nullptr;
    std::fclose(output);
    EXPECT_EQ(restored, STDERR_FILENO, "restore stderr");
    EXPECT_EQ(after, ENOENT, "perror preserves errno");
    EXPECT_TRUE(have_line && line == std::string("guest %s: ") + std::strerror(ENOENT) + "\n",
                "perror writes the literal prefix and errno message");

    const int fd = ctx.invoke_u64(abi.resolve("inotify_init1").guest_address, IN_CLOEXEC | IN_NONBLOCK);
    EXPECT_TRUE(fd >= 0, "inotify_init1");
    const int wd = ctx.invoke_u64(abi.resolve("inotify_add_watch").guest_address, fd,
                                  reinterpret_cast<uint64_t>("."), IN_ATTRIB);
    const int rc = ctx.invoke_u64(abi.resolve("inotify_rm_watch").guest_address, fd, wd);
    ::close(fd);
    EXPECT_TRUE(wd >= 0 && rc == 0, "add and remove a watch");
    char name[IF_NAMESIZE]{};
    const auto buf = reinterpret_cast<uint64_t>(name);
    EXPECT_EQ(ctx.invoke_u64(abi.resolve("if_indextoname").guest_address, ::if_nametoindex("lo"), buf),
              buf, "if_indextoname returns the caller's buffer");
    EXPECT_TRUE(std::strcmp(name, "lo") == 0, "loopback interface name");
    std::printf("[PASS] test_guest_libc_imports\n");
}

void test_closed_guest_stream() {
    auto& abi = AArch64AbiRegistry::instance();
    auto& ctx = GuestThreadContext::current();
    int fd = ::open("/dev/null", O_WRONLY);
    EXPECT_TRUE(fd >= 0, "open test descriptor");
    const auto file = ctx.invoke_u64(abi.resolve("fdopen").guest_address, fd,
                                     reinterpret_cast<uint64_t>("w"));
    EXPECT_TRUE(file != 0, "wrap guest stream");
    if (!file) {
        ::close(fd);
        return;
    }
    auto call = [&](const char* name, uint64_t stream) {
        return static_cast<int>(ctx.invoke_u64(abi.resolve(name).guest_address, stream));
    };
    EXPECT_EQ(call("fileno", file), fd, "open descriptor");
    EXPECT_EQ(call("fileno_unlocked", file), fd, "open unlocked descriptor");
    EXPECT_EQ(call("fclose", file), 0, "close guest stream");
    for (auto name : {"fflush", "fileno", "fileno_unlocked", "fflush_unlocked"}) {
        errno = 0;
        int rc = call(name, file);
        int error = errno;
        EXPECT_EQ(rc, -1, name);
        EXPECT_EQ(error, EBADF, "closed guest stream");
    }
    EXPECT_EQ(call("fflush", 0), 0, "explicit fflush(NULL) still works");
}

void test_guest_font_paths() {
    char root[] = "/tmp/artlet-fonts-XXXXXX";
    EXPECT_TRUE(::mkdtemp(root) != nullptr, "temporary Runtime Pack");
    const std::filesystem::path dir(root);
    const auto pack = dir / "runtime-pack";
    std::filesystem::create_directories(pack / "fonts");
    std::filesystem::create_directory(dir / "data");
    std::ofstream(dir / "base.apk") << "apk";
    std::ofstream(pack / "fonts/fonts.xml") << "xml";
    std::ofstream(pack / "fonts/font_fallback.xml") << "fallback";
    std::ofstream(pack / "fonts/sample.ttf") << "font";
    EXPECT_TRUE(artlet::vfs::paths::install("app.test", dir / "base.apk", dir / "data", pack, {}),
                "install Runtime Pack mounts");

    auto& abi = AArch64AbiRegistry::instance();
    auto& ctx = GuestThreadContext::current();
    // The guest's Bionic FILE handle need not be a host libc FILE*.
    const auto xml = ctx.invoke_u64(abi.resolve("fopen").guest_address,
        reinterpret_cast<uint64_t>("/system/etc/fonts.xml"), reinterpret_cast<uint64_t>("rb"));
    const int first = xml ? int(ctx.invoke_u64(abi.resolve("fgetc").guest_address, xml)) : EOF;
    if (xml) EXPECT_EQ(ctx.invoke_u64(abi.resolve("fclose").guest_address, xml), 0, "close XML");
    const auto font = reinterpret_cast<uint64_t>("/system/fonts/sample.ttf");
    const int fd = ctx.invoke_u64(abi.resolve("openat").guest_address, AT_FDCWD, font, O_RDONLY);
    char byte = 0;
    const auto count = fd >= 0 ? ::read(fd, &byte, 1) : -1;
    if (fd >= 0) ::close(fd);
    const auto fallback = reinterpret_cast<uint64_t>("/system/etc/font_fallback.xml");
    const auto access = abi.resolve("access").guest_address;
    const int readable = ctx.invoke_u64(access, fallback, R_OK);
    const int writable = ctx.invoke_u64(access, fallback, W_OK);
    std::filesystem::remove_all(dir);
    EXPECT_TRUE(readable == 0 && writable == -1, "font configuration is mounted read-only");
    EXPECT_EQ(first, 'x', "fopen maps Android font configuration");
    EXPECT_TRUE(count == 1 && byte == 'f', "openat maps Android font files");
    std::printf("[PASS] test_guest_font_paths\n");
}

void test_mincore_and_pgid() {
    auto& abi = AArch64AbiRegistry::instance();
    const auto sym_mincore = abi.resolve("mincore");
    const auto sym_getpgid = abi.resolve("getpgid");
    const auto sym_getpgrp = abi.resolve("getpgrp");
    EXPECT_TRUE(sym_mincore.found && sym_mincore.kind == AbiSymbolKind::Function,
                "mincore resolved as AArch64 ABI function");
    EXPECT_TRUE(sym_getpgid.found && sym_getpgid.kind == AbiSymbolKind::Function,
                "getpgid resolved as AArch64 ABI function");
    EXPECT_TRUE(sym_getpgrp.found && sym_getpgrp.kind == AbiSymbolKind::Function,
                "getpgrp resolved as AArch64 ABI function");

    auto& gctx = GuestThreadContext::current();
    const pid_t expected_pgid = 1;  // Initial group in the guest session.
    EXPECT_EQ(static_cast<pid_t>(gctx.invoke_u64(sym_getpgid.guest_address, 0)), expected_pgid,
              "guest getpgid(0) matches procfs");
    EXPECT_EQ(static_cast<pid_t>(gctx.invoke_u64(sym_getpgid.guest_address,
                                                 static_cast<uint64_t>(::getpid()))),
              expected_pgid, "guest getpgid(getpid()) matches procfs");
    EXPECT_EQ(static_cast<pid_t>(gctx.invoke_u64(sym_getpgrp.guest_address)), expected_pgid,
              "guest getpgrp() matches procfs");

    const size_t page_sz = static_cast<size_t>(::getpagesize());
    void* mapped = ::mmap(nullptr, page_sz, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_TRUE(mapped != MAP_FAILED, "mmap test page for mincore");
    std::memset(mapped, 0x5a, 64);

    unsigned char vec = 0;
    const uint64_t tagged_addr = reinterpret_cast<uintptr_t>(mapped) | (0xb4ULL << 56);
    const uint64_t tagged_vec = reinterpret_cast<uintptr_t>(&vec) | (0x3cULL << 56);
    const int64_t rc_ok = static_cast<int64_t>(
        gctx.invoke_u64(sym_mincore.guest_address, tagged_addr, page_sz, tagged_vec));
    EXPECT_EQ(rc_ok, 0, "guest mincore on resident page succeeds");
    EXPECT_EQ(vec & 1u, 1u, "guest mincore reports touched page resident");

    errno = 0;
    const int64_t rc_unaligned = static_cast<int64_t>(
        gctx.invoke_u64(sym_mincore.guest_address,
                        reinterpret_cast<uintptr_t>(mapped) + 1, page_sz,
                        reinterpret_cast<uintptr_t>(&vec)));
    EXPECT_EQ(rc_unaligned, -1, "guest mincore rejects unaligned address");
    EXPECT_EQ(errno, EINVAL, "guest mincore sets EINVAL on unaligned address");

    // Raw AArch64 SVC syscalls: __NR_getpgid (155) and __NR_mincore (232).
    // mov x8, #155 ; svc #0 ; ret
    alignas(16) static const uint32_t kSvcGetpgid[] = {0xd2801368u, 0xd4000001u, 0xd65f03c0u};
    // mov x8, #232 ; svc #0 ; ret
    alignas(16) static const uint32_t kSvcMincore[] = {0xd2801d08u, 0xd4000001u, 0xd65f03c0u};

    EXPECT_EQ(static_cast<pid_t>(gctx.invoke_u64(reinterpret_cast<uint64_t>(kSvcGetpgid), 0)),
              expected_pgid, "raw svc __NR_getpgid(0) matches procfs");

    vec = 0;
    const int64_t svc_rc = static_cast<int64_t>(gctx.invoke_u64(
        reinterpret_cast<uint64_t>(kSvcMincore), tagged_addr, page_sz, tagged_vec));
    EXPECT_EQ(svc_rc, 0, "raw svc __NR_mincore succeeds");
    EXPECT_EQ(vec & 1u, 1u, "raw svc __NR_mincore reports resident page");

    ::munmap(mapped, page_sz);

    // arc4random / arc4random_buf / arc4random_uniform
    const auto sym_arc4 = abi.resolve("arc4random");
    const auto sym_arc4_buf = abi.resolve("arc4random_buf");
    const auto sym_arc4_uni = abi.resolve("arc4random_uniform");
    EXPECT_TRUE(sym_arc4.found && sym_arc4_buf.found && sym_arc4_uni.found,
                "arc4random family resolved");
    uint8_t rnd[32]{};
    gctx.invoke_u64(sym_arc4_buf.guest_address, reinterpret_cast<uintptr_t>(rnd), sizeof(rnd));
    bool any_nonzero = false;
    for (uint8_t b : rnd) {
        if (b != 0) any_nonzero = true;
    }
    EXPECT_TRUE(any_nonzero, "arc4random_buf produces entropy");
    EXPECT_TRUE(gctx.invoke_u64(sym_arc4_uni.guest_address, 17) < 17,
                "arc4random_uniform respects upper bound");

    // stat64 + popen/pclose safety boundary + system libstdc++ new/delete
    const auto sym_stat64 = abi.resolve("stat64");
    const auto sym_popen = abi.resolve("popen");
    const auto sym_pclose = abi.resolve("pclose");
    const auto sym_new = abi.resolve("_Znwm");
    const auto sym_del = abi.resolve("_ZdlPv");
    EXPECT_TRUE(sym_stat64.found && sym_popen.found && sym_pclose.found &&
                    sym_new.found && sym_del.found,
                "stat64/popen/pclose/libstdc++ symbols resolved");

    AArch64Stat st64{};
    const int64_t st_rc = static_cast<int64_t>(gctx.invoke_u64(
        sym_stat64.guest_address, reinterpret_cast<uintptr_t>("/"),
        reinterpret_cast<uintptr_t>(&st64)));
    EXPECT_EQ(st_rc, 0, "stat64(\"/\") succeeds");
    EXPECT_TRUE(S_ISDIR(st64.st_mode), "stat64(\"/\") reports directory");

    errno = 0;
    EXPECT_EQ(gctx.invoke_u64(sym_popen.guest_address, reinterpret_cast<uintptr_t>("id"),
                              reinterpret_cast<uintptr_t>("r")),
              0u, "popen refuses host shell execution");
    EXPECT_EQ(errno, ENOSYS, "popen sets ENOSYS");
    errno = 0;
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(sym_pclose.guest_address, 0)), -1,
              "pclose returns -1");
    EXPECT_EQ(errno, ECHILD, "pclose sets ECHILD");

    const uint64_t ptr = gctx.invoke_u64(sym_new.guest_address, 64);
    EXPECT_TRUE(ptr != 0, "system libstdc++ _Znwm allocates");
    std::memset(reinterpret_cast<void*>(ptr), 0x33, 64);
    gctx.invoke_u64(sym_del.guest_address, ptr);

    // epoll_create1 / epoll_ctl / epoll_wait: verify 16-byte AArch64 <-> 12-byte x86_64 marshaling
    const auto sym_ep_create1 = abi.resolve("epoll_create1");
    const auto sym_ep_ctl = abi.resolve("epoll_ctl");
    const auto sym_ep_wait = abi.resolve("epoll_wait");
    EXPECT_TRUE(sym_ep_create1.found && sym_ep_ctl.found && sym_ep_wait.found,
                "epoll symbols resolved");

    const int epfd = static_cast<int>(gctx.invoke_u64(sym_ep_create1.guest_address, EPOLL_CLOEXEC));
    EXPECT_TRUE(epfd >= 0, "epoll_create1 succeeds");
    const int efd = ::eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    EXPECT_TRUE(efd >= 0, "eventfd created for epoll test");
    constexpr uint64_t kCookie = 0x1122334455667788ULL;
    AArch64EpollEvent in_ev{EPOLLIN, 0xdeadbeefu, kCookie};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_ep_ctl.guest_address, static_cast<uint64_t>(epfd), EPOLL_CTL_ADD,
                  static_cast<uint64_t>(efd), reinterpret_cast<uintptr_t>(&in_ev))),
              0, "epoll_ctl ADD succeeds");
    AArch64EpollEvent out_ev{};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_ep_wait.guest_address, static_cast<uint64_t>(epfd),
                  reinterpret_cast<uintptr_t>(&out_ev), 1, 100)),
              1, "epoll_wait returns 1 ready event");
    EXPECT_TRUE((out_ev.events & EPOLLIN) != 0, "epoll_wait reports EPOLLIN");
    EXPECT_EQ(out_ev.data, kCookie, "epoll_wait preserves 64-bit data across ABI boundary");
    ::close(efd);
    ::close(epfd);

    // Raw AArch64 SVC syscalls: __NR_truncate (45), __NR_faccessat (48), __NR_uname (160), __NR_process_vm_readv (270).
    // mov x8, #45 ; svc #0 ; ret
    alignas(16) static const uint32_t kSvcTruncate[] = {0xd28005a8u, 0xd4000001u, 0xd65f03c0u};
    // mov x8, #48 ; svc #0 ; ret
    alignas(16) static const uint32_t kSvcFaccessat[] = {0xd2800608u, 0xd4000001u, 0xd65f03c0u};
    // mov x8, #160 ; svc #0 ; ret
    alignas(16) static const uint32_t kSvcUname[] = {0xd2801408u, 0xd4000001u, 0xd65f03c0u};
    // mov x8, #270 ; svc #0 ; ret
    alignas(16) static const uint32_t kSvcVmReadv[] = {0xd28021c8u, 0xd4000001u, 0xd65f03c0u};

    {
        char tmpl[] = "/tmp/artlet-trunc-XXXXXX";
        const int tfd = ::mkstemp(tmpl);
        EXPECT_TRUE(tfd >= 0, "mkstemp succeeds for __NR_truncate test");
        const char payload[] = "0123456789abcdef";
        EXPECT_EQ(::write(tfd, payload, 16), 16, "write initial payload for __NR_truncate");
        ::close(tfd);
        const int64_t trunc_ok = static_cast<int64_t>(gctx.invoke_u64(
            reinterpret_cast<uint64_t>(kSvcTruncate), reinterpret_cast<uintptr_t>(tmpl), 5));
        EXPECT_EQ(trunc_ok, 0, "raw svc __NR_truncate shrinks file to 5 bytes");
        struct stat tst{};
        EXPECT_EQ(::stat(tmpl, &tst), 0, "stat truncated file succeeds");
        EXPECT_EQ(tst.st_size, 5, "truncated file size equals 5");
        ::unlink(tmpl);

        const int64_t trunc_missing = static_cast<int64_t>(gctx.invoke_u64(
            reinterpret_cast<uint64_t>(kSvcTruncate),
            reinterpret_cast<uintptr_t>("/nonexistent_artlet_trunc_path"), 0));
        EXPECT_EQ(trunc_missing, -ENOENT, "raw svc __NR_truncate missing path returns -ENOENT");

        const int64_t trunc_null = static_cast<int64_t>(gctx.invoke_u64(
            reinterpret_cast<uint64_t>(kSvcTruncate), 0, 0));
        EXPECT_EQ(trunc_null, -EFAULT, "raw svc __NR_truncate null path returns -EFAULT");
    }

    // Pass non-zero garbage in x3 to prove 3-arg __NR_faccessat ignores flags register.
    const int64_t facc_ok = static_cast<int64_t>(gctx.invoke_u64(
        reinterpret_cast<uint64_t>(kSvcFaccessat), static_cast<uint64_t>(AT_FDCWD),
        reinterpret_cast<uintptr_t>("/"), F_OK, 0xdeadbeefULL));
    EXPECT_EQ(facc_ok, 0, "raw svc __NR_faccessat(\"/\") succeeds with garbage x3");

    const int64_t facc_missing = static_cast<int64_t>(gctx.invoke_u64(
        reinterpret_cast<uint64_t>(kSvcFaccessat), static_cast<uint64_t>(AT_FDCWD),
        reinterpret_cast<uintptr_t>("/nonexistent_artlet_probe_path"), F_OK, 0));
    EXPECT_EQ(facc_missing, -ENOENT, "raw svc __NR_faccessat missing path returns -ENOENT");

    struct utsname uts{};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  reinterpret_cast<uint64_t>(kSvcUname), reinterpret_cast<uintptr_t>(&uts))),
              0, "raw svc __NR_uname succeeds");
    EXPECT_TRUE(uts.sysname[0] != '\0', "raw svc __NR_uname populates sysname");

    uint64_t src_word = 0xfeedfacecafebeefULL;
    uint64_t dst_word = 0;
    struct iovec local_iov{&dst_word, sizeof(dst_word)};
    struct iovec remote_iov{&src_word, sizeof(src_word)};
    const int64_t vm_self = static_cast<int64_t>(gctx.invoke_u64(
        reinterpret_cast<uint64_t>(kSvcVmReadv), static_cast<uint64_t>(::getpid()),
        reinterpret_cast<uintptr_t>(&local_iov), 1,
        reinterpret_cast<uintptr_t>(&remote_iov), 1, 0));
    EXPECT_EQ(vm_self, static_cast<int64_t>(sizeof(dst_word)),
              "raw svc __NR_process_vm_readv self-pid succeeds");
    EXPECT_EQ(dst_word, src_word, "raw svc __NR_process_vm_readv copies expected word");

    const int64_t vm_other = static_cast<int64_t>(gctx.invoke_u64(
        reinterpret_cast<uint64_t>(kSvcVmReadv), 1,
        reinterpret_cast<uintptr_t>(&local_iov), 1,
        reinterpret_cast<uintptr_t>(&remote_iov), 1, 0));
    EXPECT_EQ(vm_other, -EPERM, "raw svc __NR_process_vm_readv rejects non-self pid");

    // Cross-platform parity libc/libm/timerfd/statfs64/prctl symbols.
    const auto sym_tfd_create = abi.resolve("timerfd_create");
    const auto sym_tfd_set = abi.resolve("timerfd_settime");
    const auto sym_statfs64 = abi.resolve("statfs64");
    const auto sym_statvfs64 = abi.resolve("statvfs64");
    const auto sym_rusage = abi.resolve("getrusage");
    const auto sym_prctl = abi.resolve("prctl");
    const auto sym_strcasestr = abi.resolve("strcasestr");
    const auto sym_faccessat = abi.resolve("faccessat");
    const auto sym_openat64 = abi.resolve("openat64");
    const auto sym_cbrtf = abi.resolve("cbrtf");
    const auto sym_lrintf = abi.resolve("lrintf");
    EXPECT_TRUE(sym_tfd_create.found && sym_tfd_set.found && sym_statfs64.found &&
                    sym_statvfs64.found && sym_rusage.found && sym_prctl.found &&
                    sym_strcasestr.found && sym_faccessat.found && sym_openat64.found &&
                    sym_cbrtf.found && sym_lrintf.found,
                "parity libc/timerfd/statfs64/prctl/libm symbols resolved");

    const int tfd = static_cast<int>(
        gctx.invoke_u64(sym_tfd_create.guest_address, CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK));
    EXPECT_TRUE(tfd >= 0, "timerfd_create succeeds");
    struct itimerspec its{};
    its.it_value.tv_nsec = 1000000;  // 1ms
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_tfd_set.guest_address, static_cast<uint64_t>(tfd), 0,
                  reinterpret_cast<uintptr_t>(&its), 0)),
              0, "timerfd_settime succeeds");
    ::close(tfd);

    struct statfs sfs{};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_statfs64.guest_address, reinterpret_cast<uintptr_t>("/"),
                  reinterpret_cast<uintptr_t>(&sfs))),
              0, "statfs64(\"/\") succeeds");
    EXPECT_TRUE(sfs.f_bsize > 0, "statfs64 reports positive block size");

    struct statvfs svfs{};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_statvfs64.guest_address, reinterpret_cast<uintptr_t>("/"),
                  reinterpret_cast<uintptr_t>(&svfs))),
              0, "statvfs64(\"/\") succeeds");
    EXPECT_TRUE(svfs.f_bsize > 0, "statvfs64 reports positive block size");

    struct rusage ru{};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_rusage.guest_address, static_cast<uint64_t>(RUSAGE_SELF),
                  reinterpret_cast<uintptr_t>(&ru))),
              0, "getrusage(RUSAGE_SELF) succeeds");

    char tname[32]{};
    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_prctl.guest_address, PR_GET_NAME, reinterpret_cast<uintptr_t>(tname), 0, 0, 0)),
              0, "prctl(PR_GET_NAME) succeeds");
    EXPECT_TRUE(tname[0] != '\0', "prctl(PR_GET_NAME) populates thread name");

    const char* hay = "Hello Artlet World";
    const uint64_t found_p = gctx.invoke_u64(sym_strcasestr.guest_address,
                                             reinterpret_cast<uintptr_t>(hay),
                                             reinterpret_cast<uintptr_t>("artlet"));
    EXPECT_EQ(found_p, reinterpret_cast<uintptr_t>(hay + 6), "strcasestr matches case-insensitively");

    EXPECT_EQ(static_cast<int64_t>(gctx.invoke_u64(
                  sym_faccessat.guest_address, static_cast<uint64_t>(AT_FDCWD),
                  reinterpret_cast<uintptr_t>("/"), F_OK, 0)),
              0, "faccessat(\"/\") succeeds");

    std::printf("[PASS] test_mincore_and_pgid\n");
}

void test_ndk_arm64_matrix(const std::string& fixture_dir) {
    auto& loader = AArch64ElfLoader::instance();
    loader.add_search_path(fixture_dir);

    std::string err;
    auto main_mod = loader.load_library(fixture_dir + "/libarm64_matrix_main.so", &err);
    EXPECT_TRUE(main_mod != nullptr, ("load libarm64_matrix_main.so failed: " + err).c_str());
    std::printf("[INFO] Loaded %zu AArch64 modules (including unmodified NDK libc++_shared.so)\n",
                loader.loaded_module_count());

    auto& ctx = GuestThreadContext::current();

    // 1. Dependency-first constructor order
    uint64_t sym_ctor = loader.lookup_symbol(main_mod, "test_ctor_order");
    EXPECT_TRUE(sym_ctor != 0, "lookup test_ctor_order");
    EXPECT_EQ(static_cast<int>(ctx.invoke_u64(sym_ctor)), 1, "base constructor ran before main");
    std::printf("[PASS] 1. Constructor order (.init_array dependency-first)\n");

    // 2. Extended AArch64 IFUNC + synthetic AT_HWCAP (ASIMD=1, LSE=0)
    uint64_t sym_ifunc = loader.lookup_symbol(main_mod, "test_ifunc_and_hwcap");
    uint64_t seen_hwcap = 0;
    int ifunc_res = static_cast<int>(ctx.invoke_u64(sym_ifunc, 9, reinterpret_cast<uint64_t>(&seen_hwcap)));
    EXPECT_EQ(ifunc_res, 9 * 11 + 3, "AArch64 extended IFUNC fast path");
    EXPECT_TRUE((seen_hwcap & (1ull << 1)) != 0, "HWCAP_ASIMD advertised");
    EXPECT_TRUE((seen_hwcap & (1ull << 8)) == 0, "HWCAP_ATOMICS withheld");
    std::printf("[PASS] 2. AArch64 R_AARCH64_IRELATIVE IFUNC + synthetic AT_HWCAP (0x%llx)\n",
                static_cast<unsigned long long>(seen_hwcap));

    // 3. NEON + libm + TBI tagged pointer + Xbyak Host->Guest closure
    uint64_t sym_neon = loader.lookup_symbol(main_mod, "test_neon_and_libm");
    using NeonFn = double (*)(const float*, int);
    auto neon_closure = reinterpret_cast<NeonFn>(
        HostClosurePool::instance().get_or_create(sym_neon, HostClosureKind::CFunction, "DLI"));
    EXPECT_TRUE(neon_closure != nullptr, "neon host closure");
    std::vector<float> vals = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 10.0f};  // sum = 25 -> sqrt = 5 -> + cos(0)=1 -> 6.0
    const float* tagged_vals = reinterpret_cast<const float*>(
        reinterpret_cast<uintptr_t>(vals.data()) | (0x7Bull << 56));
    double neon_res = neon_closure(tagged_vals, static_cast<int>(vals.size()));
    EXPECT_TRUE(std::fabs(neon_res - 6.0) < 1e-6, "NEON + libm + TBI result == 6.0");
    std::printf("[PASS] 3. NEON + libm + TBI + HostClosure (res=%.4f)\n", neon_res);

    // 4. Variadic snprintf + AArch64 32-byte va_list vsnprintf
    uint64_t sym_var = loader.lookup_symbol(main_mod, "test_variadic_printf");
    char fmt_buf[256]{};
    int fmt_n = static_cast<int>(
        ctx.invoke_u64(sym_var, reinterpret_cast<uint64_t>(fmt_buf), sizeof(fmt_buf)));
    EXPECT_TRUE(fmt_n > 0, "variadic printf returned > 0");
    const std::string expected_fmt = "i=-42,ll=9876543210,f=3.25,s=ok|w=  7.50|hex=cafe";
    EXPECT_TRUE(std::string(fmt_buf) == expected_fmt,
                ("variadic printf mismatch: " + std::string(fmt_buf)).c_str());
    std::printf("[PASS] 4. Variadic snprintf + AArch64 va_list vsnprintf ('%s')\n", fmt_buf);

    // 5. Cross-DSO C++ Exceptions + RTTI + Destructor Unwinding via unmodified NDK libc++_shared.so!
    uint64_t sym_exc = loader.lookup_symbol(main_mod, "test_cross_dso_cpp_exceptions");
    int exc_res = static_cast<int>(ctx.invoke_u64(sym_exc));
    EXPECT_EQ(exc_res, 12345, "cross-DSO C++ throw/catch + dynamic_cast + RAII unwind");
    std::printf("[PASS] 5. Cross-DSO C++ Exceptions + RTTI + .eh_frame unwind (libc++_shared.so)\n");

    // 6. Pthreads + R_AARCH64_TLSDESC + __cxa_thread_atexit_impl + pthread_key dtor + Host/Guest Atomics
    uint64_t sym_pt = loader.lookup_symbol(main_mod, "test_pthreads_tls_and_atomics");
    std::atomic<uint64_t> shared_counter{0};
    std::thread host_hammer([&]() {
        for (int i = 0; i < 20000; ++i) shared_counter.fetch_add(1, std::memory_order_acq_rel);
    });
    int pt_res = static_cast<int>(ctx.invoke_u64(sym_pt, reinterpret_cast<uint64_t>(&shared_counter)));
    host_hammer.join();
    // 4 threads: (7+10)+(7+20)+(7+30)+(7+40) = 17+27+37+47 = 128
    EXPECT_EQ(pt_res, 128, "pthreads + TLSDESC + dtors + once + mutex");
    EXPECT_EQ(shared_counter.load(), 40000ull, "4 guest threads (20k) + host thread (20k) == 40000");
    std::printf("[PASS] 6. Pthreads + TLSDESC + LIFO TLS dtors + cross-ISA atomics (40000/40000)\n");

    // 7. AArch64 setjmp / longjmp
    uint64_t sym_jmp = loader.lookup_symbol(main_mod, "test_setjmp_longjmp");
    EXPECT_EQ(static_cast<int>(ctx.invoke_u64(sym_jmp)), 75, "AArch64 setjmp/longjmp");
    std::printf("[PASS] 7. AArch64 setjmp / longjmp\n");

    // 8. qsort callback (Guest -> Host qsort -> Xbyak closure -> Guest comparator)
    uint64_t sym_qsort = loader.lookup_symbol(main_mod, "test_qsort_callback");
    EXPECT_EQ(static_cast<int>(ctx.invoke_u64(sym_qsort)), 91, "qsort guest callback");
    std::printf("[PASS] 8. qsort Guest -> Host -> Guest comparator closure\n");

    // 9. AArch64 128-byte struct stat + raw SVC #0 Linux AArch64 syscalls
    uint64_t sym_stat = loader.lookup_symbol(main_mod, "test_stat_and_raw_syscall");
    std::string test_file = fixture_dir + "/libarm64_matrix_main.so";
    struct stat expected_st{};
    EXPECT_EQ(::stat(test_file.c_str(), &expected_st), 0, "host stat test file");
    int64_t got_size = -1;
    int stat_rc = static_cast<int>(ctx.invoke_u64(
        sym_stat, reinterpret_cast<uint64_t>(test_file.c_str()),
        reinterpret_cast<uint64_t>(&got_size)));
    EXPECT_EQ(stat_rc, 1, "stat + raw SVC #0 gettid/clock_gettime");
    EXPECT_EQ(got_size, expected_st.st_size, "AArch64 stat st_size matches host");
    std::printf("[PASS] 9. AArch64 128B struct stat + raw SVC #0 syscalls (size=%lld)\n",
                static_cast<long long>(got_size));

    // 10. Full Bidirectional JNI Bridge (JNI_OnLoad -> RegisterNatives (10-arg stack spill +
    //     @CriticalNative via call_type_resolver) -> variadic CallIntMethod & CallDoubleMethodV!)
    init_mock_jni();
    JniArm64Bridge::instance().set_call_type_resolver(
        [](JNIEnv*, jclass, const char* name, const char*) {
            if (name && std::strcmp(name, "criticalMath") == 0) {
                return HostClosureKind::JniCritical;
            }
            return HostClosureKind::JniRegular;
        });
    uint64_t sym_onload = loader.lookup_symbol(main_mod, "JNI_OnLoad");
    EXPECT_TRUE(sym_onload != 0, "lookup JNI_OnLoad");
    using OnLoadFn = jint (*)(JavaVM*, void*);
    auto onload_thunk = reinterpret_cast<OnLoadFn>(
        HostClosurePool::instance().get_or_create(sym_onload, HostClosureKind::JniOnLoad, ""));
    EXPECT_EQ(onload_thunk(&g_mock.host_vm, nullptr), JNI_VERSION_1_6, "JNI_OnLoad returns 1.6");
    EXPECT_TRUE(g_mock.registered_mixed_fn != nullptr, "RegisterNatives populated x86_64 closure");

    using MixedJniFn = jlong (*)(JNIEnv*, jobject, jint, jlong, jfloat, jdouble,
                                 jint, jint, jint, jint, jint, jstring);
    auto mixed_fn = reinterpret_cast<MixedJniFn>(g_mock.registered_mixed_fn);
    std::string input_str = "hello-arm64";
    jlong jni_res = mixed_fn(&g_mock.host_env, reinterpret_cast<jobject>(0x3001),
                             10, 200, 1.5f, 2.5, 3, 4, 5, 6, 70,
                             reinterpret_cast<jstring>(&input_str));
    // Verify exact calculation:
    // cb_i = (10+70) + round(2.5*10)=25 + round(1.5*10)=15 + strlen("from-arm64")=10 => 130
    // cb_d = 2.5 * 1.5 = 3.75 => round(cb_d*10) = 38
    // total = 10 + 200 + 3 + 4 + 5 + 6 + 70 + 11 + 130 + 38 = 477
    EXPECT_EQ(jni_res, 477, "10-arg JNI closure + variadic CallIntMethod + CallDoubleMethodV");
    EXPECT_EQ(g_mock.combine_calls, 1, "CallIntMethod invoked once");
    EXPECT_EQ(g_mock.scale_calls, 1, "CallDoubleMethodV invoked once");
    EXPECT_TRUE(g_mock.last_tag == "from-arm64", "NewStringUTF passed back intact");

    // Registered @CriticalNative closure via RegisterNatives + call_type_resolver (no JNIEnv*/jclass!)
    auto crit_reg_it = g_mock.registered_natives.find("criticalMath(IDFJ)D");
    EXPECT_TRUE(crit_reg_it != g_mock.registered_natives.end(), "RegisterNatives registered criticalMath");
    using CritFn = jdouble (*)(jint, jdouble, jfloat, jlong);
    auto crit_reg_fn = reinterpret_cast<CritFn>(crit_reg_it->second);
    double crit_reg_res = crit_reg_fn(5, 3.5, 2.0f, 100);  // 5 + 7.0 + 100 = 112.0
    EXPECT_TRUE(std::fabs(crit_reg_res - 112.0) < 1e-6, "Registered @CriticalNative closure == 112.0");

    // Direct CriticalNative closure
    uint64_t sym_crit = loader.lookup_symbol(main_mod, "test_critical_entry");
    auto crit_fn = reinterpret_cast<CritFn>(
        HostClosurePool::instance().get_or_create(sym_crit, HostClosureKind::JniCritical, "(IDFJ)D"));
    double crit_res = crit_fn(5, 3.5, 2.0f, 100);
    EXPECT_TRUE(std::fabs(crit_res - 112.0) < 1e-6, "CriticalNative closure result == 112.0");
    JniArm64Bridge::instance().set_call_type_resolver({});
    std::printf("[PASS] 10. Full JNI_OnLoad + RegisterNatives (10-arg spill + @CriticalNative) + Variadic JNI\n");

    // 11. ARMv8.1 LSE Atomic InterpreterFallback (LDADD/LDSET/LDCLR/LDEOR/SWP/CAS/CASP 128-bit)
    auto lse_mod = loader.load_library(fixture_dir + "/libarm64_lse_kernel.so", &err);
    EXPECT_TRUE(lse_mod != nullptr, ("load libarm64_lse_kernel.so failed: " + err).c_str());
    uint64_t sym_lse = loader.lookup_symbol(lse_mod, "test_lse_all_ops");
    alignas(16) uint64_t c64 = 0;
    alignas(16) uint32_t c32 = 0;
    alignas(16) __uint128_t c128 = 0;
    int lse_rc = static_cast<int>(ctx.invoke_u64(
        sym_lse, reinterpret_cast<uint64_t>(&c64), reinterpret_cast<uint64_t>(&c32),
        reinterpret_cast<uint64_t>(&c128)));
    EXPECT_EQ(lse_rc, 1, "ARMv8.1 LSE LDADD/LDSET/LDCLR/LDEOR/SWP/CAS/CASP 128-bit");
    std::printf("[PASS] 11. ARMv8.1 LSE atomic fallback (LDADD/LDSET/LDCLR/LDEOR/SWP/CAS/CASP128)\n");

    // 11b. Phase 1 review hardening regressions (CNTFRQ_EL0, sscanf bounds, O_* flags + raw errno,
    //      recycled pthread_key generation, MAP_FIXED JIT invalidation, dlsym STT_TLS).
    uint64_t sym_cntfrq = loader.lookup_symbol(main_mod, "test_cntfrq_el0");
    EXPECT_EQ(ctx.invoke_u64(sym_cntfrq), 1000000000ull, "CNTFRQ_EL0 == 1 GHz");

    uint64_t sym_sscanf = loader.lookup_symbol(main_mod, "test_sscanf_limits");
    EXPECT_EQ(static_cast<int>(ctx.invoke_u64(sym_sscanf)), 1, "sscanf 10-arg ok & >16 rejected safely");

    std::string sym_link_path = fixture_dir + "/artlet_test_symlink.tmp";
    std::string sym_target = fixture_dir + "/libarm64_matrix_main.so";
    ::unlink(sym_link_path.c_str());
    EXPECT_EQ(::symlink(sym_target.c_str(), sym_link_path.c_str()), 0, "create test symlink");
    uint64_t sym_flags = loader.lookup_symbol(main_mod, "test_open_flags_and_fcntl");
    int flags_rc = static_cast<int>(ctx.invoke_u64(
        sym_flags, reinterpret_cast<uint64_t>(fixture_dir.c_str()),
        reinterpret_cast<uint64_t>(sym_link_path.c_str())));
    ::unlink(sym_link_path.c_str());
    EXPECT_EQ(flags_rc, 1, "ARM64 O_DIRECTORY/O_NOFOLLOW translation & raw SVC errno preservation");

    uint64_t sym_key_rec = loader.lookup_symbol(main_mod, "test_pthread_key_recycle");
    EXPECT_EQ(static_cast<int>(ctx.invoke_u64(sym_key_rec)), 1, "recycled pthread_key generation isolation");

    uint64_t sym_mapfix = loader.lookup_symbol(main_mod, "test_map_fixed_jit_invalidation");
    EXPECT_EQ(static_cast<int>(ctx.invoke_u64(sym_mapfix)), 1, "MAP_FIXED JIT code-cache invalidation");

    uint64_t tls_main_addr = loader.lookup_symbol(main_mod, "g_exported_tls_var");
    EXPECT_TRUE(tls_main_addr != 0, "dlsym STT_TLS resolved on main thread");
    EXPECT_EQ(*reinterpret_cast<int*>(tls_main_addr), 777, "dlsym STT_TLS initial value == 777");
    uint64_t tls_worker_addr = 0;
    int tls_worker_val = 0;
    std::thread tls_t([&]() {
        tls_worker_addr = loader.lookup_symbol(main_mod, "g_exported_tls_var");
        if (tls_worker_addr) tls_worker_val = *reinterpret_cast<int*>(tls_worker_addr);
    });
    tls_t.join();
    EXPECT_TRUE(tls_worker_addr != 0 && tls_worker_addr != tls_main_addr,
                "dlsym STT_TLS returns distinct per-thread addresses");
    EXPECT_EQ(tls_worker_val, 777, "dlsym STT_TLS worker initial value == 777");
    std::printf("[PASS] 11b. Hardening regressions (CNTFRQ=1GHz, sscanf, O_* flags, raw errno, key gen, MAP_FIXED JIT, STT_TLS)\n");
}

void test_real_oss_arm64_libraries(const std::string& oss_dir) {
    init_mock_jni();
    auto& loader = AArch64ElfLoader::instance();
    loader.add_search_path(oss_dir);
    std::string err;

    // 12. Real unmodified Jetpack DataStore libdatastore_shared_counter.so (arm64-v8a)
    if (std::filesystem::exists(oss_dir + "/libdatastore_shared_counter.so")) {
        auto ds = loader.load_library(oss_dir + "/libdatastore_shared_counter.so", &err);
        EXPECT_TRUE(ds != nullptr, ("load arm64 libdatastore_shared_counter.so: " + err).c_str());

        using TruncFn = jlong (*)(JNIEnv*, jobject, jint);
        using CreateFn = jlong (*)(JNIEnv*, jobject, jint);
        using GetFn = jint (*)(JNIEnv*, jobject, jlong);
        using IncFn = jint (*)(JNIEnv*, jobject, jlong);

        auto f_trunc = reinterpret_cast<TruncFn>(HostClosurePool::instance().get_or_create(
            loader.lookup_symbol(ds, "Java_androidx_datastore_core_NativeSharedCounter_nativeTruncateFile"),
            HostClosureKind::JniRegular, "(I)J"));
        auto f_create = reinterpret_cast<CreateFn>(HostClosurePool::instance().get_or_create(
            loader.lookup_symbol(ds, "Java_androidx_datastore_core_NativeSharedCounter_nativeCreateSharedCounter"),
            HostClosureKind::JniRegular, "(I)J"));
        auto f_get = reinterpret_cast<GetFn>(HostClosurePool::instance().get_or_create(
            loader.lookup_symbol(ds, "Java_androidx_datastore_core_NativeSharedCounter_nativeGetCounterValue"),
            HostClosureKind::JniRegular, "(J)I"));
        auto f_inc = reinterpret_cast<IncFn>(HostClosurePool::instance().get_or_create(
            loader.lookup_symbol(ds, "Java_androidx_datastore_core_NativeSharedCounter_nativeIncrementAndGetCounterValue"),
            HostClosureKind::JniRegular, "(J)I"));

        std::string tmp_path = oss_dir + "/ds_arm64_counter.bin";
        int fd = ::open(tmp_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        EXPECT_TRUE(fd >= 0, "open datastore temp file");
        EXPECT_EQ(f_trunc(&g_mock.host_env, nullptr, fd), 0, "DataStore nativeTruncateFile");
        jlong addr = f_create(&g_mock.host_env, nullptr, fd);
        EXPECT_TRUE(addr != 0, "DataStore nativeCreateSharedCounter");
        EXPECT_EQ(f_get(&g_mock.host_env, nullptr, addr), 0, "DataStore initial value 0");

        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                for (int i = 0; i < 1000; ++i) f_inc(&g_mock.host_env, nullptr, addr);
            });
        }
        for (auto& w : workers) w.join();
        EXPECT_EQ(f_get(&g_mock.host_env, nullptr, addr), 4000, "DataStore 4-thread atomic == 4000");
        ::close(fd);
        ::unlink(tmp_path.c_str());
        std::printf("[PASS] 12. Real unmodified arm64-v8a Jetpack DataStore (4 threads = 4000/4000)\n");
    }

    // 13. Real unmodified AndroidX libandroidx.graphics.path.so (arm64-v8a)
    if (std::filesystem::exists(oss_dir + "/libandroidx.graphics.path.so")) {
        auto gp = loader.load_library(oss_dir + "/libandroidx.graphics.path.so", &err);
        EXPECT_TRUE(gp != nullptr, ("load arm64 libandroidx.graphics.path.so: " + err).c_str());
        uint64_t onload = loader.lookup_symbol(gp, "JNI_OnLoad");
        EXPECT_TRUE(onload != 0, "graphics.path JNI_OnLoad");
        using OnLoadFn = jint (*)(JavaVM*, void*);
        auto onload_fn = reinterpret_cast<OnLoadFn>(
            HostClosurePool::instance().get_or_create(onload, HostClosureKind::JniOnLoad, ""));
        g_mock.registered_natives.clear();
        EXPECT_EQ(onload_fn(&g_mock.host_vm, nullptr), JNI_VERSION_1_6, "graphics.path JNI_OnLoad OK");
        auto it = g_mock.registered_natives.find("internalConicToQuadratics");
        EXPECT_TRUE(it != g_mock.registered_natives.end(), "internalConicToQuadratics registered");

        using ConicFn = jint (*)(JNIEnv*, jclass, jfloatArray, jint, jfloatArray, jfloat, jfloat);
        auto conic_fn = reinterpret_cast<ConicFn>(it->second);
        // Quarter-circle arc conic: (1,0), (1,1), (0,1) with weight sqrt(2)/2
        std::vector<float> conic_pts = {1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        std::vector<float> quad_pts(64, 0.0f);
        jint n_quads = conic_fn(&g_mock.host_env, nullptr,
                                reinterpret_cast<jfloatArray>(&conic_pts), 0,
                                reinterpret_cast<jfloatArray>(&quad_pts), 0.70710678f, 0.01f);
        EXPECT_TRUE(n_quads >= 2, "ConicConverter produced >= 2 quadratic curves");
        EXPECT_TRUE(std::fabs(quad_pts[0] - 1.0f) < 1e-4f && std::fabs(quad_pts[1] - 0.0f) < 1e-4f,
                    "ConicConverter start point (1,0)");
        std::printf("[PASS] 13. Real unmodified arm64-v8a AndroidX graphics.path (ConicConverter -> %d quads)\n",
                    static_cast<int>(n_quads));
    }

    // 14. Real unmodified Tencent MMKV v2.5.0 libmmkv.so (1.15 MiB arm64-v8a, AES-256 + CRC32 + mmap!)
    if (std::filesystem::exists(oss_dir + "/libmmkv.so")) {
        auto mmkv = loader.load_library(oss_dir + "/libmmkv.so", &err);
        EXPECT_TRUE(mmkv != nullptr, ("load arm64 libmmkv.so: " + err).c_str());
        uint64_t onload = loader.lookup_symbol(mmkv, "JNI_OnLoad");
        EXPECT_TRUE(onload != 0, "MMKV JNI_OnLoad");
        using OnLoadFn = jint (*)(JavaVM*, void*);
        auto onload_fn = reinterpret_cast<OnLoadFn>(
            HostClosurePool::instance().get_or_create(onload, HostClosureKind::JniOnLoad, ""));
        g_mock.registered_natives.clear();
        EXPECT_EQ(onload_fn(&g_mock.host_vm, nullptr), JNI_VERSION_1_6, "MMKV JNI_OnLoad OK");
        EXPECT_TRUE(g_mock.registered_natives.size() >= 30, "MMKV registered >= 30 native methods");

        std::string mmkv_dir = oss_dir + "/mmkv_arm64_data";
        std::filesystem::remove_all(mmkv_dir);
        std::filesystem::create_directories(mmkv_dir);

        // Exact MMKV v2.5.0 JNI descriptors verified via javap on mmkv-2.5.0.aar:
        //   jniInitialize(String, String, int, boolean, boolean, long) -> V
        //   getMMKVWithID(String, int, String, String, long, boolean, int, int, boolean, int, int, boolean) -> J
        using InitFn = void (*)(JNIEnv*, jobject, jstring, jstring, jint, jboolean, jboolean, jlong);
        using GetMmkvFn = jlong (*)(JNIEnv*, jobject, jstring, jint, jstring, jstring, jlong,
                                    jboolean, jint, jint, jboolean, jint, jint, jboolean);
        using EncIntFn = jboolean (*)(JNIEnv*, jobject, jlong, jstring, jint);
        using DecIntFn = jint (*)(JNIEnv*, jobject, jlong, jstring, jint);
        using EncStrFn = jboolean (*)(JNIEnv*, jobject, jlong, jstring, jstring);
        using DecStrFn = jstring (*)(JNIEnv*, jobject, jlong, jstring, jstring);

        auto find_exact = [&](const char* full_key) -> void* {
            auto it = g_mock.registered_natives.find(full_key);
            return it != g_mock.registered_natives.end() ? it->second : nullptr;
        };

        auto f_init = reinterpret_cast<InitFn>(
            find_exact("jniInitialize(Ljava/lang/String;Ljava/lang/String;IZZJ)V"));
        auto f_get = reinterpret_cast<GetMmkvFn>(
            find_exact("getMMKVWithID(Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;JZIIZIIZ)J"));
        auto f_enc_i = reinterpret_cast<EncIntFn>(find_exact("encodeInt(JLjava/lang/String;I)Z"));
        auto f_dec_i = reinterpret_cast<DecIntFn>(find_exact("decodeInt(JLjava/lang/String;I)I"));
        auto f_enc_s = reinterpret_cast<EncStrFn>(find_exact("encodeString(JLjava/lang/String;Ljava/lang/String;)Z"));
        auto f_dec_s = reinterpret_cast<DecStrFn>(find_exact("decodeString(JLjava/lang/String;Ljava/lang/String;)Ljava/lang/String;"));

        EXPECT_TRUE(f_init && f_get && f_enc_i && f_dec_i && f_enc_s && f_dec_s,
                    "MMKV core JNI methods resolved from RegisterNatives (exact v2.5.0 descriptors)");

        std::string s_root = mmkv_dir;
        std::string s_cache = mmkv_dir;
        f_init(&g_mock.host_env, nullptr, reinterpret_cast<jstring>(&s_root),
               reinterpret_cast<jstring>(&s_cache), 4 /* LevelNone */, JNI_FALSE, JNI_FALSE, 0);

        std::string s_id = "artlet_arm64_vault";
        std::string s_crypt = "artlet-aes256-secret-key-32bytes";
        jlong handle = f_get(&g_mock.host_env, nullptr, reinterpret_cast<jstring>(&s_id),
                             1 /* SINGLE_PROCESS_MODE */, reinterpret_cast<jstring>(&s_crypt),
                             nullptr, 0 /* expectedCapacity */, JNI_TRUE /* aes256 */,
                             0 /* enableKeyExpire */, 0 /* expiredInSeconds */,
                             JNI_FALSE /* enableCompareBeforeSet */, 0 /* recover */,
                             0 /* itemSizeLimit */, JNI_FALSE /* isNameSpace */);
        EXPECT_TRUE(handle != 0, "MMKV getMMKVWithID (AES-256) returned valid handle");

        std::string k_num = "answer";
        std::string k_msg = "greeting";
        std::string v_msg = "Hello from translated ARM64 MMKV 2.5.0 AES-256!";
        EXPECT_EQ(f_enc_i(&g_mock.host_env, nullptr, handle, reinterpret_cast<jstring>(&k_num), 20261218),
                  JNI_TRUE, "MMKV encodeInt");
        EXPECT_EQ(f_dec_i(&g_mock.host_env, nullptr, handle, reinterpret_cast<jstring>(&k_num), -1),
                  20261218, "MMKV decodeInt == 20261218");

        EXPECT_EQ(f_enc_s(&g_mock.host_env, nullptr, handle, reinterpret_cast<jstring>(&k_msg),
                          reinterpret_cast<jstring>(&v_msg)),
                  JNI_TRUE, "MMKV encodeString (AES-256)");
        jstring dec_jstr = f_dec_s(&g_mock.host_env, nullptr, handle,
                                   reinterpret_cast<jstring>(&k_msg), nullptr);
        EXPECT_TRUE(dec_jstr != nullptr, "MMKV decodeString non-null");
        std::string dec_str = *reinterpret_cast<std::string*>(dec_jstr);
        EXPECT_TRUE(dec_str == v_msg, ("MMKV decodeString mismatch: " + dec_str).c_str());

        // Verify MMKV genuinely wrote an encrypted file + CRC file on disk (no plaintext leak).
        std::string vault_file = mmkv_dir + "/" + s_id;
        std::string crc_file = vault_file + ".crc";
        EXPECT_TRUE(std::filesystem::exists(vault_file) && std::filesystem::exists(crc_file),
                    "MMKV vault and .crc files exist on disk");
        {
            std::ifstream ifs(vault_file, std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            EXPECT_TRUE(raw.size() >= 64, "MMKV vault file non-empty");
            EXPECT_TRUE(raw.find("Hello from translated ARM64") == std::string::npos,
                        "MMKV AES-256 ciphertext must not contain plaintext");
        }
        std::filesystem::remove_all(mmkv_dir);
        std::printf("[PASS] 14. Real unmodified 1.15 MiB arm64-v8a Tencent MMKV v2.5.0 (AES-256 + CRC32 + mmap: '%s')\n",
                    dec_str.c_str());
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // Async-signal-safe crash handler (no mutexes, no stdio, no lazy TLS init).
    struct sigaction sa{};
    sa.sa_sigaction = [](int sig, siginfo_t* info, void* raw_uc) {
        auto write_str = [](const char* s) {
            size_t len = 0;
            while (s[len] != '\0') ++len;
            (void)::write(2, s, len);
        };
        auto write_hex = [](uintptr_t v) {
            char buf[2 + sizeof(uintptr_t) * 2];
            buf[0] = '0';
            buf[1] = 'x';
            static constexpr char kHex[] = "0123456789abcdef";
            for (size_t i = 0; i < sizeof(uintptr_t) * 2; ++i) {
                buf[2 + i] = kHex[(v >> ((sizeof(uintptr_t) * 2 - 1 - i) * 4)) & 0xFu];
            }
            (void)::write(2, buf, sizeof(buf));
        };
        auto* uc = static_cast<ucontext_t*>(raw_uc);
        auto rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
        auto fault = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
        write_str("=== CRASH sig=");
        write_hex(static_cast<uintptr_t>(sig));
        write_str(" fault=");
        write_hex(fault);
        write_str(" host_rip=");
        write_hex(rip);
        write_str(" ===\n");
        ::_exit(128 + (sig & 0x7f));
    };
    sa.sa_flags = SA_SIGINFO;
    ::sigaction(SIGSEGV, &sa, nullptr);
    std::set_terminate([]() {
        void* frames[32];
        int n = ::backtrace(frames, 32);
        std::fprintf(stderr, "=== std::terminate backtrace (%d frames) ===\n", n);
        ::backtrace_symbols_fd(frames, n, 2);
        std::_Exit(134);
    });
    test_shorty_parser();
    test_bridge_cache_lifetimes();
    test_fast_atomics_and_fp();
    test_indirect_dispatch_invalidation();
    test_rounding_saturating_shift();
    test_read_only_acquire_loads();
    test_guest_libc_imports();
    test_mincore_and_pgid();

    std::string fixture_dir;
    if (argc >= 2 && argv[1][0] != '\0') {
        fixture_dir = argv[1];
    } else if (const char* env_dir = std::getenv("ARTLET_ARM64_FIXTURE_DIR")) {
        fixture_dir = env_dir;
    }

    if (!fixture_dir.empty() && std::filesystem::exists(fixture_dir + "/libarm64_matrix_main.so")) {
        test_ndk_arm64_matrix(fixture_dir);
    } else {
        std::printf("[INFO] Skipping NDK arm64-v8a fixture matrix (set ARTLET_ARM64_FIXTURE_DIR)\n");
    }

    std::string oss_dir;
    if (argc >= 3 && argv[2][0] != '\0') {
        oss_dir = argv[2];
    } else if (const char* env_oss = std::getenv("ARTLET_ARM64_OSS_DIR")) {
        oss_dir = env_oss;
    }
    if (!oss_dir.empty() && std::filesystem::exists(oss_dir)) {
        test_real_oss_arm64_libraries(oss_dir);
    }

    // Installing application mounts is process-wide and must follow the host-path fixtures.
    test_closed_guest_stream();
    test_guest_font_paths();
    if (g_failures > 0) {
        std::fprintf(stderr, "=== artlet_translate_tests FAILED (%d failures) ===\n", g_failures);
        return 1;
    }
    std::printf("=== artlet_translate_tests PASSED ===\n");
    return 0;
}
