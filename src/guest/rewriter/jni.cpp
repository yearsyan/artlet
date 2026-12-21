#include "guest/rewriter/jni.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "guest/rewriter/loader.hpp"
#include "guest/translate/aapcs64.hpp"
#include "platform/startup_trace.hpp"

#include <jni.h>
#include <array>
#include <atomic>
#include <unordered_map>
#include "guest/abi/jni_arguments.hpp"
#include "guest/rewriter/imports.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace artlet::guest::a64 {
namespace {

// Guest JNIEnv/JavaVM tables contain only import tokens. An unsupported slot
// branches to zero, which the dispatcher rejects before entering host code.
JNINativeInterface_ functions{};
JNIInvokeInterface_ vm_functions{};
JavaVM guest_vm{&vm_functions};
std::atomic<JavaVM*> host_vm{};
constexpr size_t kMethodShards = 64;
struct alignas(64) MethodShard {
    std::mutex mu;
    std::unordered_map<uintptr_t, translate::JniShorty> methods;
};
std::array<MethodShard, kMethodShards> method_shards;

MethodShard& method_shard(uintptr_t mid_key) {
    uint64_t h = mid_key >> 3;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return method_shards[h & (kMethodShards - 1)];
}
thread_local JNIEnv guest_env{&functions};
thread_local JNIEnv* host_env = nullptr;

char class_obj_to_shorty_char(JNIEnv* env, jclass cls_obj, jmethodID class_get_name, bool allow_void) {
    if (!cls_obj || !class_get_name) return 'L';
    auto name_obj = static_cast<jstring>(env->CallObjectMethod(cls_obj, class_get_name));
    if (env->ExceptionCheck() || !name_obj) {
        env->ExceptionClear();
        return 'L';
    }
    const char* utf = env->GetStringUTFChars(name_obj, nullptr);
    char out = 'L';
    if (utf) {
        if (std::strcmp(utf, "boolean") == 0) out = 'Z';
        else if (std::strcmp(utf, "byte") == 0) out = 'B';
        else if (std::strcmp(utf, "char") == 0) out = 'C';
        else if (std::strcmp(utf, "short") == 0) out = 'S';
        else if (std::strcmp(utf, "int") == 0) out = 'I';
        else if (std::strcmp(utf, "long") == 0) out = 'J';
        else if (std::strcmp(utf, "float") == 0) out = 'F';
        else if (std::strcmp(utf, "double") == 0) out = 'D';
        else if (allow_void && std::strcmp(utf, "void") == 0) out = 'V';
        env->ReleaseStringUTFChars(name_obj, utf);
    }
    env->DeleteLocalRef(name_obj);
    return out;
}

std::string extract_shorty_from_executable(JNIEnv* env, jobject executable) {
    if (!env || !executable || env->ExceptionCheck()) return {};
    if (env->PushLocalFrame(32) != JNI_OK) {
        env->ExceptionClear();
        return {};
    }
    std::string shorty;
    do {
        jclass exec_cls = env->FindClass("java/lang/reflect/Executable");
        jclass method_cls = env->FindClass("java/lang/reflect/Method");
        jclass class_cls = env->FindClass("java/lang/Class");
        if (env->ExceptionCheck() || !exec_cls || !method_cls || !class_cls) {
            env->ExceptionClear();
            break;
        }
        jmethodID get_param_types = env->GetMethodID(exec_cls, "getParameterTypes", "()[Ljava/lang/Class;");
        jmethodID get_return_type = env->GetMethodID(method_cls, "getReturnType", "()Ljava/lang/Class;");
        jmethodID class_get_name = env->GetMethodID(class_cls, "getName", "()Ljava/lang/String;");
        if (env->ExceptionCheck() || !get_param_types || !get_return_type || !class_get_name) {
            env->ExceptionClear();
            break;
        }
        char ret_ch = 'V';
        if (env->IsInstanceOf(executable, method_cls)) {
            auto ret_cls = static_cast<jclass>(env->CallObjectMethod(executable, get_return_type));
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                break;
            }
            ret_ch = class_obj_to_shorty_char(env, ret_cls, class_get_name, /*allow_void=*/true);
        }
        auto params = static_cast<jobjectArray>(env->CallObjectMethod(executable, get_param_types));
        if (env->ExceptionCheck() || !params) {
            env->ExceptionClear();
            break;
        }
        const jsize n = env->GetArrayLength(params);
        shorty.reserve(static_cast<size_t>(n) + 1);
        shorty.push_back(ret_ch);
        for (jsize idx = 0; idx < n; ++idx) {
            auto pcls = static_cast<jclass>(env->GetObjectArrayElement(params, idx));
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                shorty.clear();
                break;
            }
            shorty.push_back(class_obj_to_shorty_char(env, pcls, class_get_name, /*allow_void=*/false));
            env->DeleteLocalRef(pcls);
        }
    } while (false);
    env->PopLocalFrame(nullptr);
    return shorty;
}

bool resolve_or_reflect_shorty(JNIEnv* env, jclass cls_hint, jobject obj_hint,
                               uintptr_t mid_key, bool prefer_static, translate::JniShorty* out) {
    MethodShard& shard = method_shard(mid_key);
    {
        std::lock_guard lock(shard.mu);
        auto it = shard.methods.find(mid_key);
        if (it != shard.methods.end()) {
            *out = it->second;
            return true;
        }
    }
    if (!env || !mid_key || env->ExceptionCheck()) return false;
    if (env->PushLocalFrame(16) != JNI_OK) {
        env->ExceptionClear();
        return false;
    }
    bool ok = false;
    jclass cls = cls_hint;
    if (!cls && obj_hint) {
        cls = env->GetObjectClass(obj_hint);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            cls = nullptr;
        }
    }
    if (cls) {
        auto mid = reinterpret_cast<jmethodID>(mid_key);
        for (jboolean is_static : {prefer_static ? JNI_TRUE : JNI_FALSE,
                                   prefer_static ? JNI_FALSE : JNI_TRUE}) {
            jobject reflected = env->ToReflectedMethod(cls, mid, is_static);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                reflected = nullptr;
            }
            if (reflected) {
                std::string shorty_str = extract_shorty_from_executable(env, reflected);
                if (!shorty_str.empty()) {
                    auto parsed = translate::parse_jni_descriptor_or_shorty(shorty_str.c_str());
                    if (parsed.valid()) {
                        std::lock_guard lock(shard.mu);
                        shard.methods.try_emplace(mid_key, parsed);
                        *out = std::move(parsed);
                        ok = true;
                        break;
                    }
                }
            }
        }
    }
    env->PopLocalFrame(nullptr);
    return ok;
}

bool get_env(Registers& r, std::string&) {
    if (!host_vm) {
        r.x[0] = uint64_t(JNI_EDETACHED);
        return true;
    }
    JNIEnv* env = nullptr;
    const jint rc = host_vm.load()->GetEnv(reinterpret_cast<void**>(&env), jint(r.x[2]));
    if (rc == JNI_OK) host_env = env;
    *reinterpret_cast<JNIEnv**>(r.x[1]) = rc == JNI_OK ? &guest_env : nullptr;
    r.x[0] = rc;
    return true;
}

bool register_natives(Registers& r, std::string& error) {
    auto* methods = reinterpret_cast<const JNINativeMethod*>(r.x[2]);
    const jint count = jint(r.x[3]);
    if (!methods || count < 0 || count > 65535) {
        error = "invalid RegisterNatives input";
        return false;
    }
    std::vector<JNINativeMethod> translated(methods, methods + count);
    for (auto& m : translated) {
        auto parsed = translate::parse_jni_descriptor_or_shorty(m.signature);
        std::string sig = parsed.valid() ? parsed.ret + parsed.params : std::string{};
        m.fnPtr = Loader::instance().trampoline_for_pointer(m.fnPtr, sig.c_str());
        if (!m.fnPtr) {
            error = std::string("cannot bridge RegisterNatives method ") + m.name;
            return false;
        }
    }
    r.x[0] = host_env->RegisterNatives(reinterpret_cast<jclass>(r.x[1]), translated.data(), count);
    return true;
}

// Darwin packs stack arguments at natural alignment. Android AAPCS64 gives
// every spilled scalar a full 8-byte slot (independent GPR and FP banks).
bool marshal(std::string_view sig, const uint8_t* stack, std::vector<uint64_t>& words, unsigned init_gprs) {
    unsigned gprs = init_gprs, fps = 0;
    size_t offset = 0;
    for (char c : sig.substr(1)) {
        unsigned& bank = c == 'D' || c == 'F' ? fps : gprs;
        if (bank++ < 8) continue;
        if (words.size() == 255) return false;
        if (words.empty()) words.reserve(std::min<size_t>(255, sig.size() - 1));
        size_t n = (c == 'B' || c == 'Z') ? 1 : (c == 'S' || c == 'C') ? 2 :
                   (c == 'I' || c == 'F') ? 4 : 8;
        offset = (offset + n - 1) & ~(n - 1);
        std::memcpy(&words.emplace_back(0), stack + offset, n);
        offset += n;
    }
    return true;
}

Result dispatch(void* opaque, const Arguments& input, const uint8_t* stack) {
    auto& binding = *static_cast<Jni::Binding*>(opaque);
    Arguments args;
    std::copy_n(input.x, 8, args.x);
    std::copy_n(input.d, 8, args.d);
    const bool lifecycle = !binding.critical && binding.signature.starts_with("JNI_");
    JNIEnv* previous = host_env;
    if (lifecycle) {
        host_vm = reinterpret_cast<JavaVM*>(args.x[0]);
        args.x[0] = reinterpret_cast<uintptr_t>(&guest_vm);
    } else if (!binding.critical) {
        host_env = reinterpret_cast<JNIEnv*>(args.x[0]);
        args.x[0] = reinterpret_cast<uintptr_t>(&guest_env);
    }
    std::string error;
    Result result{};
    std::vector<uint64_t> words;
    if (!lifecycle && !marshal(binding.signature, stack, words, binding.critical ? 0u : 2u)) {
        error = "JNI signature exceeds AArch64 stack argument capacity";
    } else {
        args.stack = words.data();
        args.slots = words.size();
        if (lifecycle && binding.signature == "JNI_OnLoad") {
            artlet::startup::Span timing("jni_onload_begin", "jni_onload_end");
            binding.engine->invoke(binding.pc, args, &result, error);
        } else {
            binding.engine->invoke(binding.pc, args, &result, error);
        }
    }
    if (!error.empty()) {
        std::fprintf(stderr, "[Artlet][Rewriter] %s\n", error.c_str());
        if (!lifecycle && !binding.critical && host_env && !host_env->ExceptionCheck()) {
            if (auto cls = host_env->FindClass("java/lang/UnsatisfiedLinkError"))
                host_env->ThrowNew(cls, error.c_str());
        }
        result = {uint64_t(JNI_ERR), 0};
    }
    host_env = previous;
    return result;
}

}  // namespace

void Jni::wrap(void* env, void* vm, void** out_env, void** out_vm) {
    host_env = static_cast<JNIEnv*>(env);
    host_vm = static_cast<JavaVM*>(vm);
    configure_ndk_host_java_vm(vm);
    *out_env = &guest_env;
    *out_vm = &guest_vm;
}

void* Jni::guest_vm_for(void* vm) {
    if (!vm) return nullptr;
    host_vm = static_cast<JavaVM*>(vm);
    return &guest_vm;
}

void* Jni::current_env() {
    if (!host_env && host_vm.load()) {
        void* env = nullptr;
        if (host_vm.load()->GetEnv(&env, JNI_VERSION_1_6) == JNI_OK) host_env = static_cast<JNIEnv*>(env);
    }
    return host_env;
}

Jni::Jni(Rewriter& rewriter) : engine_(rewriter) {
    auto bind = [&](auto& slot, Import fn) {
        using Fn = std::remove_reference_t<decltype(slot)>;
        slot = reinterpret_cast<Fn>(engine_.add_import(std::move(fn)));
    };
    bind(vm_functions.GetEnv, get_env);
    for (bool daemon : {true, false}) {
        bind(daemon ? vm_functions.AttachCurrentThreadAsDaemon : vm_functions.AttachCurrentThread,
             [daemon](Registers& r, std::string&) {
            auto* vm = host_vm.load();
            void* ptr = nullptr;
            auto* args = reinterpret_cast<void*>(r.x[2]);
            jint rc = daemon ? vm->AttachCurrentThreadAsDaemon(&ptr, args) :
                               vm->AttachCurrentThread(&ptr, args);
            if (rc == JNI_OK) host_env = static_cast<JNIEnv*>(ptr);
            *reinterpret_cast<JNIEnv**>(r.x[1]) = rc == JNI_OK ? &guest_env : nullptr;
            r.x[0] = rc;
            return true;
        });
    }
    bind(vm_functions.DetachCurrentThread, [](Registers& r, std::string&) {
        r.x[0] = host_vm.load()->DetachCurrentThread();
        if (!r.x[0]) host_env = nullptr;
        return true;
    });
    bind(functions.GetJavaVM, [](Registers& r, std::string&) {
        JavaVM* vm = nullptr;
        auto rc = host_env->GetJavaVM(&vm);
        if (rc == JNI_OK) host_vm.store(vm);
        *reinterpret_cast<JavaVM**>(r.x[1]) = rc == JNI_OK ? &guest_vm : nullptr;
        r.x[0] = rc;
        return true;
    });
    bind(functions.RegisterNatives, register_natives);

    // JNIEnv is a stable ABI table. The regular Call*, Call*V and Call*A
    // triplets are adjacent. Normalize the first two to the array variant.
    constexpr auto index = [](size_t offset) { return offset / sizeof(void*); };
    using Table = JNINativeInterface_;
    constexpr auto first = index(offsetof(Table, GetVersion));
    constexpr auto last = index(offsetof(Table, GetObjectRefType));
    for (size_t i = first; i <= last; ++i) {
        if (i == index(offsetof(Table, GetJavaVM)) || i == index(offsetof(Table, RegisterNatives)))
            continue;
        bool nonvirtual = i >= index(offsetof(Table, CallNonvirtualObjectMethod)) &&
                          i <= index(offsetof(Table, CallNonvirtualVoidMethodA));
        bool is_new_object = i >= index(offsetof(Table, NewObject)) && i <= index(offsetof(Table, NewObjectA));
        bool is_static_call = i >= index(offsetof(Table, CallStaticObjectMethod)) &&
                              i <= index(offsetof(Table, CallStaticVoidMethodA));
        bool is_from_reflected = i == index(offsetof(Table, FromReflectedMethod));
        int variant = 2;
        if (is_new_object)
            variant = int(i - index(offsetof(Table, NewObject)));
        if (i >= index(offsetof(Table, CallObjectMethod)) && i <= index(offsetof(Table, CallNonvirtualVoidMethodA)))
            variant = int((i - index(offsetof(Table, CallObjectMethod))) % 3);
        if (is_static_call)
            variant = int((i - index(offsetof(Table, CallStaticObjectMethod))) % 3);
        auto token = engine_.add_import([=](Registers& r, std::string& error) {
            if (!Jni::current_env()) {
                error = "JNIEnv on detached guest thread at slot " + std::to_string(i);
                return false;
            }
            size_t target = i + 2 - variant;
            void* fn = nullptr;
            std::memcpy(&fn, reinterpret_cast<const uint8_t*>(host_env->functions) + target * sizeof(void*),
                        sizeof(fn));
            if (!fn) { error = "missing ART JNI slot " + std::to_string(target); return false; }
            static const bool trace = std::getenv("ARTLET_TRACE_JNI") != nullptr;
            if (trace) std::fprintf(stderr, "[jni] slot=%zu LR=%llx\n", i, r.x[30]);
            std::vector<jvalue> vals;
            if (variant != 2) {
                unsigned method = nonvirtual ? 3 : 2;
                jclass cls_hint = (is_new_object || is_static_call)
                                      ? reinterpret_cast<jclass>(r.x[1])
                                      : (nonvirtual ? reinterpret_cast<jclass>(r.x[2]) : nullptr);
                jobject obj_hint = (!is_new_object && !is_static_call)
                                       ? reinterpret_cast<jobject>(r.x[1])
                                       : nullptr;
                translate::JniShorty sig;
                if (!resolve_or_reflect_shorty(host_env, cls_hint, obj_hint, r.x[method],
                                               is_static_call, &sig)) {
                    error = "JNI variadic invocation missing method descriptor";
                    return false;
                }
                unsigned arg = method + 1;
                auto cursor = variant == 1
                    ? translate::Aapcs64ArgCursor(reinterpret_cast<translate::Aapcs64VaList*>(r.x[arg]))
                    : variadic(r, int(arg));
                vals = translate::decode_jni_variadic_args(sig, cursor);
                r.x[arg] = uintptr_t(vals.data());
            }
            bool lookup = i == index(offsetof(Table, GetMethodID)) ||
                          i == index(offsetof(Table, GetStaticMethodID));
            auto* sig = lookup ? reinterpret_cast<const char*>(r.x[3]) : nullptr;
            jobject reflected_exec = is_from_reflected ? reinterpret_cast<jobject>(r.x[1]) : nullptr;
            if (trace && lookup)
                std::fprintf(stderr, "[jni] %s %s\n", reinterpret_cast<const char*>(r.x[2]), sig);
            r.x[0] = uintptr_t(host_env);
            artlet_a64_host(&r, fn, 0, 0);
            if (lookup && r.x[0] && sig) {
                auto parsed = translate::parse_jni_descriptor_or_shorty(sig);
                MethodShard& shard = method_shard(r.x[0]);
                std::lock_guard lock(shard.mu);
                shard.methods[r.x[0]] = std::move(parsed);
            } else if (is_from_reflected && r.x[0] && reflected_exec) {
                std::string shorty_str = extract_shorty_from_executable(host_env, reflected_exec);
                if (!shorty_str.empty()) {
                    auto parsed = translate::parse_jni_descriptor_or_shorty(shorty_str.c_str());
                    if (parsed.valid()) {
                        MethodShard& shard = method_shard(r.x[0]);
                        std::lock_guard lock(shard.mu);
                        shard.methods[r.x[0]] = std::move(parsed);
                    }
                }
            }
            return true;
        });
        std::memcpy(reinterpret_cast<uint8_t*>(&functions) + i * sizeof(void*), &token, sizeof(token));
    }
}

void* Jni::entry(uintptr_t pc, std::string_view signature, std::string& error, bool critical) {
    if (!engine_.contains(pc) || signature.empty()) return nullptr;
    std::lock_guard lock(mu_);
    auto& binding = bindings_[{pc, std::string(signature), critical}];
    if (!binding.address) {
        binding = {&engine_, pc, std::string(signature), critical, nullptr};
        binding.address = engine_.make_entry(&binding, dispatch, error);
    }
    return binding.address;
}
}  // namespace artlet::guest::a64
