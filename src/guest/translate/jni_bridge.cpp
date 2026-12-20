#include "guest/abi/jni_arguments.hpp"
#include "guest/libdl.hpp"
#include "guest/translate/jni_bridge.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "guest/translate/dynarmic_engine.hpp"
#include "guest/translate/host_closure.hpp"
#include "guest/translate/stub_arena.hpp"

namespace artlet::guest::translate {

namespace {

// ----------------------------------------------------------------------------
// Compile-time AAPCS64 argument & return marshaling for non-variadic JNI calls
// ----------------------------------------------------------------------------

struct Aapcs64Reader {
    const GuestThreadContext& ctx;
    size_t gr = 0;
    size_t vr = 0;
    uint64_t stack_ptr = 0;

    explicit Aapcs64Reader(const GuestThreadContext& c, size_t start_gr = 0, size_t start_vr = 0)
        : ctx(c), gr(start_gr), vr(start_vr), stack_ptr(strip_a64_tbi(c.sp())) {}

    uint64_t next_gpr() {
        if (gr < 8) return ctx.reg(gr++);
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(stack_ptr), sizeof(v));
        stack_ptr += 8;
        return v;
    }

    uint64_t next_vr_u64() {
        if (vr < 8) return ctx.vec(vr++)[0];
        uint64_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(stack_ptr), sizeof(v));
        stack_ptr += 8;
        return v;
    }

    template <typename T>
    T read() {
        using D = std::decay_t<T>;
        if constexpr (std::is_same_v<D, float>) {
            return u32_to_f32(static_cast<uint32_t>(next_vr_u64()));
        } else if constexpr (std::is_same_v<D, double>) {
            return u64_to_f64(next_vr_u64());
        } else if constexpr (std::is_pointer_v<D>) {
            return reinterpret_cast<D>(strip_a64_tbi(next_gpr()));
        } else if constexpr (std::is_enum_v<D>) {
            return static_cast<D>(next_gpr());
        } else if constexpr (std::is_integral_v<D>) {
            return static_cast<D>(next_gpr());
        } else {
            static_assert(sizeof(D) == 0, "Unsupported JNI parameter type");
        }
    }
};

template <typename Ret>
void write_aapcs64_return(GuestThreadContext& ctx, Ret val) {
    using D = std::decay_t<Ret>;
    if constexpr (std::is_same_v<D, float>) {
        ctx.set_vec(0, {static_cast<uint64_t>(f32_to_u32(val)), 0});
    } else if constexpr (std::is_same_v<D, double>) {
        ctx.set_vec(0, {f64_to_u64(val), 0});
    } else if constexpr (std::is_pointer_v<D>) {
        ctx.set_reg(0, reinterpret_cast<uint64_t>(val));
    } else if constexpr (std::is_enum_v<D>) {
        ctx.set_reg(0, static_cast<uint64_t>(val));
    } else if constexpr (std::is_signed_v<D>) {
        ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(val)));
    } else {
        ctx.set_reg(0, static_cast<uint64_t>(val));
    }
}

template <typename... Args, size_t... Is>
std::tuple<std::decay_t<Args>...> read_args_in_order(Aapcs64Reader& r, std::index_sequence<Is...>) {
    std::tuple<std::decay_t<Args>...> tup{};
    ((std::get<Is>(tup) = r.read<Args>()), ...);
    return tup;
}

template <auto Member, typename Ret, typename... Args>
HostCallHandler make_jni_member_handler(Ret (*JNINativeInterface_::*)(JNIEnv*, Args...)) {
    return [](GuestThreadContext& ctx) {
        JNIEnv* host_env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
        if (!host_env || !host_env->functions) {
            ctx.set_reg(0, 0);
            return;
        }
        auto fn = host_env->functions->*Member;
        if (!fn) {
            ctx.set_reg(0, 0);
            return;
        }
        Aapcs64Reader reader(ctx, /*start_gr=*/1, /*start_vr=*/0);
        auto args = read_args_in_order<Args...>(reader, std::index_sequence_for<Args...>{});
        if constexpr (std::is_void_v<Ret>) {
            std::apply([&](auto&&... a) { fn(host_env, a...); }, args);
        } else {
            Ret r = std::apply([&](auto&&... a) { return fn(host_env, a...); }, args);
            write_aapcs64_return(ctx, r);
        }
    };
}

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
        for (jsize i = 0; i < n; ++i) {
            auto pcls = static_cast<jclass>(env->GetObjectArrayElement(params, i));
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

bool resolve_or_reflect_method_shorty(JNIEnv* env, jclass cls_hint, jobject obj_hint,
                                      jmethodID mid, bool prefer_static, JniShorty* out) {
    if (JniArm64Bridge::instance().resolve_method_shorty(env, mid, out)) return true;
    if (!env || !mid || env->ExceptionCheck()) return false;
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
                    JniArm64Bridge::instance().cache_method_shorty(mid, shorty_str.c_str());
                    ok = JniArm64Bridge::instance().resolve_method_shorty(env, mid, out);
                    if (ok) break;
                }
            }
        }
    }
    env->PopLocalFrame(nullptr);
    return ok;
}

template <auto ArrayMember, bool IsVaList, int FixedGprs, typename Ret, typename A1>
HostCallHandler make_variadic_jni_handler(
    Ret (*JNINativeInterface_::*)(JNIEnv*, A1, jmethodID, const jvalue*)) {
    return [](GuestThreadContext& ctx) {
        JNIEnv* host_env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
        if (!host_env || !host_env->functions) {
            ctx.set_reg(0, 0);
            return;
        }
        auto fn_a = host_env->functions->*ArrayMember;
        if (!fn_a) {
            ctx.set_reg(0, 0);
            return;
        }
        Aapcs64Reader reader(ctx, /*start_gr=*/1, /*start_vr=*/0);
        A1 a1 = reader.read<A1>();
        jmethodID mid = reader.read<jmethodID>();

        JniShorty shorty;
        const bool is_class_arg = std::is_same_v<std::decay_t<A1>, jclass>;
        jclass cls_hint = is_class_arg ? reinterpret_cast<jclass>(a1) : nullptr;
        jobject obj_hint = is_class_arg ? nullptr : reinterpret_cast<jobject>(a1);
        if (!resolve_or_reflect_method_shorty(host_env, cls_hint, obj_hint, mid,
                                              /*prefer_static=*/is_class_arg, &shorty)) {
            std::fprintf(stderr,
                         "[Artlet][ARM64][JNI] Missing shorty for variadic jmethodID=%p\n",
                         static_cast<void*>(mid));
            std::abort();
        }
        std::vector<jvalue> jvals;
        if constexpr (IsVaList) {
            auto* guest_va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(FixedGprs)));
            Aapcs64ArgCursor cursor(guest_va);
            jvals = decode_jni_variadic_args(shorty, cursor);
        } else {
            Aapcs64ArgCursor cursor = ctx.make_vararg_cursor(FixedGprs, 0);
            jvals = decode_jni_variadic_args(shorty, cursor);
        }
        const jvalue* arr = jvals.empty() ? nullptr : jvals.data();
        if constexpr (std::is_void_v<Ret>) {
            fn_a(host_env, a1, mid, arr);
        } else {
            write_aapcs64_return(ctx, fn_a(host_env, a1, mid, arr));
        }
    };
}

template <auto ArrayMember, bool IsVaList, int FixedGprs, typename Ret, typename A1, typename A2>
HostCallHandler make_variadic_jni_handler(
    Ret (*JNINativeInterface_::*)(JNIEnv*, A1, A2, jmethodID, const jvalue*)) {
    return [](GuestThreadContext& ctx) {
        JNIEnv* host_env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
        if (!host_env || !host_env->functions) {
            ctx.set_reg(0, 0);
            return;
        }
        auto fn_a = host_env->functions->*ArrayMember;
        if (!fn_a) {
            ctx.set_reg(0, 0);
            return;
        }
        Aapcs64Reader reader(ctx, /*start_gr=*/1, /*start_vr=*/0);
        A1 a1 = reader.read<A1>();
        A2 a2 = reader.read<A2>();
        jmethodID mid = reader.read<jmethodID>();

        JniShorty shorty;
        if (!resolve_or_reflect_method_shorty(host_env, reinterpret_cast<jclass>(a2),
                                              reinterpret_cast<jobject>(a1), mid,
                                              /*prefer_static=*/false, &shorty)) {
            std::fprintf(stderr,
                         "[Artlet][ARM64][JNI] Missing shorty for variadic jmethodID=%p\n",
                         static_cast<void*>(mid));
            std::abort();
        }
        std::vector<jvalue> jvals;
        if constexpr (IsVaList) {
            auto* guest_va = reinterpret_cast<Aapcs64VaList*>(strip_a64_tbi(ctx.reg(FixedGprs)));
            Aapcs64ArgCursor cursor(guest_va);
            jvals = decode_jni_variadic_args(shorty, cursor);
        } else {
            Aapcs64ArgCursor cursor = ctx.make_vararg_cursor(FixedGprs, 0);
            jvals = decode_jni_variadic_args(shorty, cursor);
        }
        const jvalue* arr = jvals.empty() ? nullptr : jvals.data();
        if constexpr (std::is_void_v<Ret>) {
            fn_a(host_env, a1, a2, mid, arr);
        } else {
            write_aapcs64_return(ctx, fn_a(host_env, a1, a2, mid, arr));
        }
    };
}

}  // namespace

JniArm64Bridge& JniArm64Bridge::instance() {
    static JniArm64Bridge* inst = new JniArm64Bridge();
    return *inst;
}

JniArm64Bridge::JniArm64Bridge() {
    init_tables();
}

void JniArm64Bridge::init_tables() {
    auto& arena = StubArena::instance();

    auto set_env_slot = [&](size_t byte_off, const char* name, HostCallHandler handler) {
        size_t idx = byte_off / sizeof(void*);
        env_vtable_[idx] = arena.allocate_stub(std::string("JNIEnv::") + name, std::move(handler));
    };

    auto set_vm_slot = [&](size_t byte_off, const char* name, HostCallHandler handler) {
        size_t idx = byte_off / sizeof(void*);
        vm_vtable_[idx] = arena.allocate_stub(std::string("JavaVM::") + name, std::move(handler));
    };

#define BIND_JNI(name)                                                                           \
    set_env_slot(offsetof(JNINativeInterface_, name), #name,                                     \
                 make_jni_member_handler<&JNINativeInterface_::name>(                            \
                     static_cast<decltype(&JNINativeInterface_::name)>(nullptr)))

#define BIND_JNI_VAR(name, array_name, is_va, fixed_gprs)                                        \
    set_env_slot(offsetof(JNINativeInterface_, name), #name,                                     \
                 make_variadic_jni_handler<&JNINativeInterface_::array_name, is_va, fixed_gprs>( \
                     static_cast<decltype(&JNINativeInterface_::array_name)>(nullptr)))

    // Core JNI functions (non-variadic)
    BIND_JNI(GetVersion);
    BIND_JNI(DefineClass);
    BIND_JNI(FindClass);
    set_env_slot(offsetof(JNINativeInterface_, FromReflectedMethod), "FromReflectedMethod",
                 [](GuestThreadContext& ctx) {
                     JNIEnv* env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
                     auto method_obj = reinterpret_cast<jobject>(ctx.reg(1));
                     jmethodID mid = env ? env->FromReflectedMethod(method_obj) : nullptr;
                     if (mid && method_obj) {
                         std::string shorty_str = extract_shorty_from_executable(env, method_obj);
                         if (!shorty_str.empty()) {
                             JniArm64Bridge::instance().cache_method_shorty(mid, shorty_str.c_str());
                         }
                     }
                     ctx.set_reg(0, reinterpret_cast<uint64_t>(mid));
                 });
    BIND_JNI(FromReflectedField);
    BIND_JNI(ToReflectedMethod);
    BIND_JNI(GetSuperclass);
    BIND_JNI(IsAssignableFrom);
    BIND_JNI(ToReflectedField);
    BIND_JNI(Throw);
    BIND_JNI(ThrowNew);
    BIND_JNI(ExceptionOccurred);
    BIND_JNI(ExceptionDescribe);
    BIND_JNI(ExceptionClear);
    BIND_JNI(FatalError);
    BIND_JNI(PushLocalFrame);
    BIND_JNI(PopLocalFrame);
    BIND_JNI(NewGlobalRef);
    BIND_JNI(DeleteGlobalRef);
    BIND_JNI(DeleteLocalRef);
    BIND_JNI(IsSameObject);
    BIND_JNI(NewLocalRef);
    BIND_JNI(EnsureLocalCapacity);
    BIND_JNI(AllocObject);
    BIND_JNI(NewObjectA);
    BIND_JNI(GetObjectClass);
    BIND_JNI(IsInstanceOf);

    // Intercept GetMethodID & GetStaticMethodID to cache jmethodID -> JniShorty automatically!
    set_env_slot(offsetof(JNINativeInterface_, GetMethodID), "GetMethodID",
                 [](GuestThreadContext& ctx) {
                     JNIEnv* env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
                     auto cls = reinterpret_cast<jclass>(ctx.reg(1));
                     const char* name = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
                     const char* sig = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(3)));
                     jmethodID mid = env ? env->GetMethodID(cls, name, sig) : nullptr;
                     if (mid && sig) JniArm64Bridge::instance().cache_method_shorty(mid, sig);
                     ctx.set_reg(0, reinterpret_cast<uint64_t>(mid));
                 });
    set_env_slot(offsetof(JNINativeInterface_, GetStaticMethodID), "GetStaticMethodID",
                 [](GuestThreadContext& ctx) {
                     JNIEnv* env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
                     auto cls = reinterpret_cast<jclass>(ctx.reg(1));
                     const char* name = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(2)));
                     const char* sig = reinterpret_cast<const char*>(strip_a64_tbi(ctx.reg(3)));
                     jmethodID mid = env ? env->GetStaticMethodID(cls, name, sig) : nullptr;
                     if (mid && sig) JniArm64Bridge::instance().cache_method_shorty(mid, sig);
                     ctx.set_reg(0, reinterpret_cast<uint64_t>(mid));
                 });

    // Variadic object construction
    BIND_JNI_VAR(NewObject, NewObjectA, false, 3);
    BIND_JNI_VAR(NewObjectV, NewObjectA, true, 3);

    // Instance method calls (..., V, A)
#define BIND_CALL_FAMILY(Type)                                      \
    BIND_JNI_VAR(Call##Type##Method, Call##Type##MethodA, false, 3); \
    BIND_JNI_VAR(Call##Type##MethodV, Call##Type##MethodA, true, 3); \
    BIND_JNI(Call##Type##MethodA);                                  \
    BIND_JNI_VAR(CallNonvirtual##Type##Method, CallNonvirtual##Type##MethodA, false, 4); \
    BIND_JNI_VAR(CallNonvirtual##Type##MethodV, CallNonvirtual##Type##MethodA, true, 4); \
    BIND_JNI(CallNonvirtual##Type##MethodA);                        \
    BIND_JNI_VAR(CallStatic##Type##Method, CallStatic##Type##MethodA, false, 3); \
    BIND_JNI_VAR(CallStatic##Type##MethodV, CallStatic##Type##MethodA, true, 3); \
    BIND_JNI(CallStatic##Type##MethodA)

    BIND_CALL_FAMILY(Object);
    BIND_CALL_FAMILY(Boolean);
    BIND_CALL_FAMILY(Byte);
    BIND_CALL_FAMILY(Char);
    BIND_CALL_FAMILY(Short);
    BIND_CALL_FAMILY(Int);
    BIND_CALL_FAMILY(Long);
    BIND_CALL_FAMILY(Float);
    BIND_CALL_FAMILY(Double);
    BIND_CALL_FAMILY(Void);
#undef BIND_CALL_FAMILY

    // Fields
    BIND_JNI(GetFieldID);
    BIND_JNI(GetStaticFieldID);
#define BIND_FIELD_FAMILY(Type)  \
    BIND_JNI(Get##Type##Field);  \
    BIND_JNI(Set##Type##Field);  \
    BIND_JNI(GetStatic##Type##Field); \
    BIND_JNI(SetStatic##Type##Field)

    BIND_FIELD_FAMILY(Object);
    BIND_FIELD_FAMILY(Boolean);
    BIND_FIELD_FAMILY(Byte);
    BIND_FIELD_FAMILY(Char);
    BIND_FIELD_FAMILY(Short);
    BIND_FIELD_FAMILY(Int);
    BIND_FIELD_FAMILY(Long);
    BIND_FIELD_FAMILY(Float);
    BIND_FIELD_FAMILY(Double);
#undef BIND_FIELD_FAMILY

    // Strings & Arrays
    BIND_JNI(NewString);
    BIND_JNI(GetStringLength);
    BIND_JNI(GetStringChars);
    BIND_JNI(ReleaseStringChars);
    BIND_JNI(NewStringUTF);
    BIND_JNI(GetStringUTFLength);
    BIND_JNI(GetStringUTFChars);
    BIND_JNI(ReleaseStringUTFChars);
    BIND_JNI(GetArrayLength);
    BIND_JNI(NewObjectArray);
    BIND_JNI(GetObjectArrayElement);
    BIND_JNI(SetObjectArrayElement);

#define BIND_ARRAY_FAMILY(Type)          \
    BIND_JNI(New##Type##Array);          \
    BIND_JNI(Get##Type##ArrayElements);  \
    BIND_JNI(Release##Type##ArrayElements); \
    BIND_JNI(Get##Type##ArrayRegion);    \
    BIND_JNI(Set##Type##ArrayRegion)

    BIND_ARRAY_FAMILY(Boolean);
    BIND_ARRAY_FAMILY(Byte);
    BIND_ARRAY_FAMILY(Char);
    BIND_ARRAY_FAMILY(Short);
    BIND_ARRAY_FAMILY(Int);
    BIND_ARRAY_FAMILY(Long);
    BIND_ARRAY_FAMILY(Float);
    BIND_ARRAY_FAMILY(Double);
#undef BIND_ARRAY_FAMILY

    // RegisterNatives: wrap every AArch64 fnPtr into a host x86_64 JNI closure!
    set_env_slot(offsetof(JNINativeInterface_, RegisterNatives), "RegisterNatives",
                 [](GuestThreadContext& ctx) {
                     JNIEnv* env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
                     auto cls = reinterpret_cast<jclass>(ctx.reg(1));
                     const auto* guest_methods =
                         reinterpret_cast<const JNINativeMethod*>(strip_a64_tbi(ctx.reg(2)));
                     const jint n = static_cast<jint>(ctx.reg(3));
                     if (!env || !guest_methods || n < 0) {
                         ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(JNI_ERR)));
                         return;
                     }
                     std::vector<JNINativeMethod> wrapped(static_cast<size_t>(n));
                     bool passthrough = false;
                     JniCallTypeResolverFn call_type_resolver;
                     {
                         auto& bridge = JniArm64Bridge::instance();
                         std::lock_guard<std::mutex> lock(bridge.mu_);
                         passthrough = bridge.register_natives_passthrough_;
                         call_type_resolver = bridge.call_type_resolver_;
                     }
                     for (jint i = 0; i < n; ++i) {
                         const char* name = reinterpret_cast<const char*>(
                             strip_a64_tbi(reinterpret_cast<uint64_t>(guest_methods[i].name)));
                         const char* sig = reinterpret_cast<const char*>(
                             strip_a64_tbi(reinterpret_cast<uint64_t>(guest_methods[i].signature)));
                         uint64_t guest_fn = reinterpret_cast<uint64_t>(guest_methods[i].fnPtr);
                         void* target_fn = nullptr;
                         if (passthrough) {
                             target_fn = reinterpret_cast<void*>(strip_a64_tbi(guest_fn));
                         } else {
                             const char* clean_sig = sig ? sig : "";
                             if (clean_sig[0] == '!') ++clean_sig;
                             HostClosureKind kind = HostClosureKind::JniRegular;
                             if (call_type_resolver) {
                                 kind = call_type_resolver(env, cls, name ? name : "", clean_sig);
                             }
                             target_fn = HostClosurePool::instance().get_or_create(
                                 guest_fn, kind, clean_sig);
                             if (!target_fn) {
                                 ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(JNI_ERR)));
                                 return;
                             }
                         }
                         wrapped[static_cast<size_t>(i)] = JNINativeMethod{
                             const_cast<char*>(name),
                             const_cast<char*>(sig),
                             target_fn,
                         };
                     }
                     jint rc = env->RegisterNatives(cls, wrapped.data(), n);
                     if (rc == JNI_OK && passthrough)
                         for (const auto& m : wrapped) dl::pin_address(uintptr_t(m.fnPtr));
                     ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                 });

    BIND_JNI(UnregisterNatives);
    BIND_JNI(MonitorEnter);
    BIND_JNI(MonitorExit);

    // GetJavaVM: return wrapped Guest JavaVM*
    set_env_slot(offsetof(JNINativeInterface_, GetJavaVM), "GetJavaVM",
                 [](GuestThreadContext& ctx) {
                     JNIEnv* env = JniArm64Bridge::instance().unwrap_guest_env(ctx.reg(0));
                     auto** out_vm = reinterpret_cast<void**>(strip_a64_tbi(ctx.reg(1)));
                     JavaVM* host_vm = nullptr;
                     jint rc = env ? env->GetJavaVM(&host_vm) : JNI_ERR;
                     if (rc == JNI_OK && out_vm) {
                         *out_vm = JniArm64Bridge::instance().wrap_host_vm(host_vm);
                     }
                     ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                 });

    BIND_JNI(GetStringRegion);
    BIND_JNI(GetStringUTFRegion);
    BIND_JNI(GetPrimitiveArrayCritical);
    BIND_JNI(ReleasePrimitiveArrayCritical);
    BIND_JNI(GetStringCritical);
    BIND_JNI(ReleaseStringCritical);
    BIND_JNI(NewWeakGlobalRef);
    BIND_JNI(DeleteWeakGlobalRef);
    BIND_JNI(ExceptionCheck);
    BIND_JNI(NewDirectByteBuffer);
    BIND_JNI(GetDirectBufferAddress);
    BIND_JNI(GetDirectBufferCapacity);
    BIND_JNI(GetObjectRefType);
#if defined(JNI_VERSION_9)
    BIND_JNI(GetModule);
#endif

#undef BIND_JNI
#undef BIND_JNI_VAR

    // JavaVM InvokeInterface
    set_vm_slot(offsetof(JNIInvokeInterface_, DestroyJavaVM), "DestroyJavaVM",
                [](GuestThreadContext& ctx) {
                    JavaVM* vm = JniArm64Bridge::instance().unwrap_guest_vm(ctx.reg(0));
                    jint rc = vm ? vm->DestroyJavaVM() : JNI_ERR;
                    ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                });
    set_vm_slot(offsetof(JNIInvokeInterface_, AttachCurrentThread), "AttachCurrentThread",
                [](GuestThreadContext& ctx) {
                    JavaVM* vm = JniArm64Bridge::instance().unwrap_guest_vm(ctx.reg(0));
                    auto** out_env = reinterpret_cast<void**>(strip_a64_tbi(ctx.reg(1)));
                    void* args = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(2)));
                    void* raw_env = nullptr;
                    jint rc = vm ? vm->AttachCurrentThread(&raw_env, args) : JNI_ERR;
                    if (rc == JNI_OK && out_env) {
                        *out_env = JniArm64Bridge::instance().wrap_host_env(raw_env);
                    }
                    ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                });
    set_vm_slot(offsetof(JNIInvokeInterface_, DetachCurrentThread), "DetachCurrentThread",
                [](GuestThreadContext& ctx) {
                    JavaVM* vm = JniArm64Bridge::instance().unwrap_guest_vm(ctx.reg(0));
                    void* cur_env = nullptr;
                    if (vm && vm->functions && vm->functions->GetEnv) {
                        vm->GetEnv(&cur_env, JNI_VERSION_1_6);
                    }
                    jint rc = vm ? vm->DetachCurrentThread() : JNI_ERR;
                    if (rc == JNI_OK && cur_env) {
                        JniArm64Bridge::instance().retire_host_env(static_cast<JNIEnv*>(cur_env));
                    }
                    ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                });
    set_vm_slot(offsetof(JNIInvokeInterface_, GetEnv), "GetEnv",
                [](GuestThreadContext& ctx) {
                    JavaVM* vm = JniArm64Bridge::instance().unwrap_guest_vm(ctx.reg(0));
                    auto** out_env = reinterpret_cast<void**>(strip_a64_tbi(ctx.reg(1)));
                    jint version = static_cast<jint>(ctx.reg(2));
                    void* raw_env = nullptr;
                    jint rc = vm ? vm->GetEnv(&raw_env, version) : JNI_ERR;
                    if (rc == JNI_OK && out_env) {
                        *out_env = JniArm64Bridge::instance().wrap_host_env(raw_env);
                    } else if (out_env) {
                        *out_env = nullptr;
                    }
                    ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                });
    set_vm_slot(offsetof(JNIInvokeInterface_, AttachCurrentThreadAsDaemon),
                "AttachCurrentThreadAsDaemon", [](GuestThreadContext& ctx) {
                    JavaVM* vm = JniArm64Bridge::instance().unwrap_guest_vm(ctx.reg(0));
                    auto** out_env = reinterpret_cast<void**>(strip_a64_tbi(ctx.reg(1)));
                    void* args = reinterpret_cast<void*>(strip_a64_tbi(ctx.reg(2)));
                    void* raw_env = nullptr;
                    jint rc = vm ? vm->AttachCurrentThreadAsDaemon(&raw_env, args) : JNI_ERR;
                    if (rc == JNI_OK && out_env) {
                        *out_env = JniArm64Bridge::instance().wrap_host_env(raw_env);
                    }
                    ctx.set_reg(0, static_cast<uint64_t>(static_cast<int64_t>(rc)));
                });
}

namespace {
// JNIEnv is thread-affine. Cache one round trip through the registry, never
// trust a raw guest pointer as a box. Retirement invalidates even cached
// aliases in another thread before the box can be reused.
struct EnvCache {
    JNIEnv* host;
    void* guest;
    uint64_t generation;
};
thread_local EnvCache last_env{};
std::atomic<uint64_t> env_generation{1};

void retire_thread_envs_hook() {
    JniArm64Bridge::instance().retire_current_thread_envs();
}
}  // namespace

void* JniArm64Bridge::wrap_host_env(void* raw_host_env) {
    if (!raw_host_env) return nullptr;
    auto* host_env = static_cast<JNIEnv*>(raw_host_env);
    if (last_env.host == host_env && last_env.generation == env_generation.load(std::memory_order_acquire))
        return last_env.guest;
    GuestThreadContext::set_thread_exit_jni_hook(&retire_thread_envs_hook);
    std::lock_guard<std::mutex> lock(mu_);
    const auto generation = env_generation.load(std::memory_order_relaxed);
    if (auto it = host_to_guest_env_.find(host_env); it != host_to_guest_env_.end()) {
        last_env = {host_env, it->second, generation};
        return it->second;
    }
    auto* box = new GuestEnvBox{env_vtable_, host_env};
    last_env = {host_env, box, generation};
    host_to_guest_env_[host_env] = box;
    guest_to_host_env_[reinterpret_cast<uint64_t>(box)] = host_env;
    thread_envs_[std::this_thread::get_id()].push_back(host_env);
    return box;
}

void JniArm64Bridge::retire_host_env(JNIEnv* host_env) {
    if (!host_env) return;
    GuestEnvBox* box = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto tit = thread_envs_.find(std::this_thread::get_id()); tit != thread_envs_.end()) {
            std::erase(tit->second, host_env);
            if (tit->second.empty()) thread_envs_.erase(tit);
        }
        auto it = host_to_guest_env_.find(host_env);
        if (it == host_to_guest_env_.end()) return;
        env_generation.fetch_add(1, std::memory_order_release);
        box = it->second;
        host_to_guest_env_.erase(it);
        guest_to_host_env_.erase(reinterpret_cast<uint64_t>(box));
    }
    delete box;
}

void JniArm64Bridge::retire_current_thread_envs() {
    std::vector<GuestEnvBox*> to_delete;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto tit = thread_envs_.find(std::this_thread::get_id());
        if (tit == thread_envs_.end()) return;
        env_generation.fetch_add(1, std::memory_order_release);
        for (JNIEnv* env : tit->second) {
            auto it = host_to_guest_env_.find(env);
            if (it != host_to_guest_env_.end()) {
                to_delete.push_back(it->second);
                guest_to_host_env_.erase(reinterpret_cast<uint64_t>(it->second));
                host_to_guest_env_.erase(it);
            }
        }
        thread_envs_.erase(tit);
    }
    for (GuestEnvBox* box : to_delete) {
        delete box;
    }
}

void JniArm64Bridge::set_call_type_resolver(JniCallTypeResolverFn resolver) {
    std::lock_guard<std::mutex> lock(mu_);
    call_type_resolver_ = std::move(resolver);
}

void JniArm64Bridge::set_register_natives_passthrough(bool passthrough) {
    std::lock_guard<std::mutex> lock(mu_);
    register_natives_passthrough_ = passthrough;
}

void* JniArm64Bridge::wrap_host_vm(void* raw_host_vm) {
    if (!raw_host_vm) return nullptr;
    configure_ndk_host_java_vm(raw_host_vm);
    auto* host_vm = static_cast<JavaVM*>(raw_host_vm);
    std::lock_guard<std::mutex> lock(mu_);
    if (auto it = host_to_guest_vm_.find(host_vm); it != host_to_guest_vm_.end()) {
        return it->second;
    }
    auto* box = new GuestVmBox{vm_vtable_, host_vm};
    host_to_guest_vm_[host_vm] = box;
    guest_to_host_vm_[reinterpret_cast<uint64_t>(box)] = host_vm;
    return box;
}

JNIEnv* JniArm64Bridge::unwrap_guest_env(uint64_t guest_env_addr) const {
    const uint64_t clean = strip_a64_tbi(guest_env_addr);
    if (!clean) return nullptr;
    if (clean == reinterpret_cast<uint64_t>(last_env.guest) &&
        last_env.generation == env_generation.load(std::memory_order_acquire)) return last_env.host;
    std::lock_guard<std::mutex> lock(mu_);
    if (auto it = guest_to_host_env_.find(clean); it != guest_to_host_env_.end()) {
        return it->second;
    }
    return reinterpret_cast<JNIEnv*>(clean);
}

JavaVM* JniArm64Bridge::unwrap_guest_vm(uint64_t guest_vm_addr) const {
    const uint64_t clean = strip_a64_tbi(guest_vm_addr);
    if (!clean) return nullptr;
    std::lock_guard<std::mutex> lock(mu_);
    if (auto it = guest_to_host_vm_.find(clean); it != guest_to_host_vm_.end()) {
        return it->second;
    }
    return reinterpret_cast<JavaVM*>(clean);
}

void JniArm64Bridge::set_shorty_resolver(JniShortyResolverFn resolver) {
    std::lock_guard<std::mutex> lock(mu_);
    shorty_resolver_ = std::move(resolver);
}

void JniArm64Bridge::cache_method_shorty(jmethodID mid, const char* desc_or_shorty) {
    if (!mid || !desc_or_shorty) return;
    JniShorty parsed = parse_jni_descriptor_or_shorty(desc_or_shorty);
    if (!parsed.valid()) return;
    std::lock_guard<std::mutex> lock(mu_);
    method_shorties_[mid] = std::move(parsed);
}

bool JniArm64Bridge::resolve_method_shorty(JNIEnv* host_env, jmethodID mid, JniShorty* out) const {
    if (!mid || !out) return false;
    JniShortyResolverFn resolver;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto it = method_shorties_.find(mid); it != method_shorties_.end()) {
            *out = it->second;
            return true;
        }
        resolver = shorty_resolver_;
    }
    if (resolver && host_env) {
        std::string s = resolver(host_env, mid);
        if (!s.empty()) {
            JniShorty parsed = parse_jni_descriptor_or_shorty(s.c_str());
            if (parsed.valid()) {
                *out = parsed;
                std::lock_guard<std::mutex> lock(mu_);
                method_shorties_[mid] = std::move(parsed);
                return true;
            }
        }
    }
    return false;
}

}  // namespace artlet::guest::translate
