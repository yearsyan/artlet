#pragma once

#include <jni.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "guest/translate/aapcs64.hpp"
#include "guest/translate/host_closure.hpp"

namespace artlet::guest::translate {

// Callback allowing ART's NativeBridgeRuntimeCallbacks::getMethodShorty (or test fixtures)
// to supply a JNI method shorty when a jmethodID was obtained outside Guest GetMethodID.
using JniShortyResolverFn = std::function<std::string(JNIEnv*, jmethodID)>;

// Callback allowing ART / runtime hosts to classify a RegisterNatives method as JniRegular
// or JniCritical (e.g. for @CriticalNative methods registered via RegisterNatives).
using JniCallTypeResolverFn =
    std::function<HostClosureKind(JNIEnv*, jclass, const char* name, const char* sig)>;

// Synthetic Guest AArch64 JNIEnv / JavaVM bridge.
// Exposes authentic LP64 JNINativeInterface / JNIInvokeInterface function pointer tables
// populated with AArch64 SVC stubs, handles all variadic Call*Method/NewObject marshaling
// via Aapcs64ArgCursor -> host Call*MethodA, and wraps RegisterNatives AArch64 fnPtrs via
// HostClosurePool.
class JniArm64Bridge {
public:
    static JniArm64Bridge& instance();

    // Wraps a Host JNIEnv* / JavaVM* into a pointer-stable Guest AArch64 JNIEnv* / JavaVM*.
    void* wrap_host_env(void* host_env);
    void* wrap_host_vm(void* host_vm);

    // Retires a cached Host JNIEnv* mapping (e.g. on DetachCurrentThread or thread exit).
    void retire_host_env(JNIEnv* host_env);
    void retire_current_thread_envs();

    // Unwraps a Guest AArch64 JNIEnv* / JavaVM* back to the underlying Host pointer.
    JNIEnv* unwrap_guest_env(uint64_t guest_env_addr) const;
    JavaVM* unwrap_guest_vm(uint64_t guest_vm_addr) const;

    // Optional external shorty resolver (e.g. ART NativeBridgeRuntimeCallbacks::getMethodShorty).
    void set_shorty_resolver(JniShortyResolverFn resolver);

    // Optional classifier for RegisterNatives (distinguishing @CriticalNative vs regular JNI).
    void set_call_type_resolver(JniCallTypeResolverFn resolver);

    // When enabled (e.g. under ART NativeBridgeCallbacksV9), RegisterNatives passes raw guest
    // AArch64 function pointers through so ART selects the closure kind via
    // getTrampolineForFunctionPointer(..., JNICallType).
    void set_register_natives_passthrough(bool passthrough);

    // Explicitly records a jmethodID -> signature mapping (also populated automatically by
    // GetMethodID / GetStaticMethodID).
    void cache_method_shorty(jmethodID mid, const char* desc_or_shorty);

    // Resolves a cached or externally supplied JniShorty for a jmethodID.
    bool resolve_method_shorty(JNIEnv* host_env, jmethodID mid, JniShorty* out) const;

private:
    JniArm64Bridge();
    void init_tables();

    struct GuestEnvBox {
        const uint64_t* functions;
        JNIEnv* host_env;
    };
    struct GuestVmBox {
        const uint64_t* functions;
        JavaVM* host_vm;
    };

    static constexpr size_t kJniEnvSlots = sizeof(JNINativeInterface_) / sizeof(void*);
    static constexpr size_t kJavaVmSlots = sizeof(JNIInvokeInterface_) / sizeof(void*);

    uint64_t env_vtable_[kJniEnvSlots]{};
    uint64_t vm_vtable_[kJavaVmSlots]{};

    mutable std::mutex mu_;
    std::unordered_map<JNIEnv*, GuestEnvBox*> host_to_guest_env_;
    std::unordered_map<uint64_t, JNIEnv*> guest_to_host_env_;
    std::unordered_map<std::thread::id, std::vector<JNIEnv*>> thread_envs_;
    std::unordered_map<JavaVM*, GuestVmBox*> host_to_guest_vm_;
    std::unordered_map<uint64_t, JavaVM*> guest_to_host_vm_;
    mutable std::unordered_map<jmethodID, JniShorty> method_shorties_;
    JniShortyResolverFn shorty_resolver_;
    JniCallTypeResolverFn call_type_resolver_;
    bool register_natives_passthrough_ = false;
};

}  // namespace artlet::guest::translate
