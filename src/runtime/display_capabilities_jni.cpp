#include "runtime/capability_jni.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <unistd.h>
#include <unordered_map>
#ifdef __linux__
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <vector>
#endif

namespace artlet::runtime::art::capabilities {
namespace {

using namespace std::chrono;

// Java long handles can also arrive from parcels and hidden constructors.
// Never interpret a guest-supplied value as a host address.
std::atomic<uintptr_t> next_id{1};

struct Fence {
    explicit Fence(int owned) : fd(owned) {}
    ~Fence() {
        if (fd >= 0) close(fd);
    }
    int fd;
    size_t refs = 1;
    std::atomic<jlong> observed{INT64_MAX};
};
std::mutex fence_lock;
std::unordered_map<uintptr_t, std::shared_ptr<Fence>> fences;

std::shared_ptr<Fence> lookup(jlong id) {
    std::lock_guard lock(fence_lock);
    auto it = fences.find(id);
    return it == fences.end() ? nullptr : it->second;
}

jlong create_fence(JNIEnv*, jclass, jint fd) {
    auto fence = std::make_shared<Fence>(fd);
    std::lock_guard lock(fence_lock);
    auto id = next_id++;
    fences.emplace(id, std::move(fence));
    return id;
}

void retain_fence(JNIEnv*, jclass, jlong id) {
    std::lock_guard lock(fence_lock);
    if (auto it = fences.find(id); it != fences.end()) ++it->second->refs;
}

void destroy_fence(void* handle) {
    std::lock_guard lock(fence_lock);
    auto it = fences.find(reinterpret_cast<uintptr_t>(handle));
    if (it != fences.end() && !--it->second->refs) fences.erase(it);
}

jint fence_fd(JNIEnv*, jclass, jlong id) {
    auto f = lookup(id);
    return f ? f->fd : -1;
}

jboolean valid_fence(JNIEnv* env, jclass cls, jlong id) {
    int fd = fence_fd(env, cls, id);
    return fd >= 0 && fcntl(fd, F_GETFD) >= 0;
}

jlong now_ns() {
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

// Keep a strong reference through poll. Other Java wrappers may be closed
// concurrently. A timeout is relative, negative means wait indefinitely.
jlong signal_time(Fence& f, jlong timeout) {
    if (f.fd < 0) return -1;
    if (auto saved = f.observed.load(); saved != INT64_MAX) return saved;
    pollfd pfd{f.fd, POLLIN, 0};
    auto start = now_ns();
    for (;;) {
        int ms = -1;
        if (timeout >= 0) {
            auto left = std::max<jlong>(0, timeout - (now_ns() - start));
            ms = std::min<jlong>(INT_MAX, left / 1000000 + (left % 1000000 != 0));
        }
        int rc = poll(&pfd, 1, ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || (pfd.revents & (POLLERR | POLLNVAL))) return -1;
        if (rc == 0) {
            if (timeout >= 0 && now_ns() - start >= timeout) return INT64_MAX;
            continue;
        }
        if (!(pfd.revents & POLLIN)) return -1;
        break;
    }
    // Prefer the kernel timestamp for Linux sync_file. Pollable host fences
    // without this ioctl record the first observed completion instead.
    jlong when = now_ns();
#ifdef __linux__
    sync_file_info info{};
    if (ioctl(f.fd, SYNC_IOC_FILE_INFO, &info) == 0 && info.num_fences && info.num_fences <= 4096) {
        std::vector<sync_fence_info> points(info.num_fences);
        info.sync_fence_info = reinterpret_cast<uintptr_t>(points.data());
        if (ioctl(f.fd, SYNC_IOC_FILE_INFO, &info) == 0) {
            if (info.status < 0) return -1;
            jlong latest = 0;
            for (const auto& point : points)
                latest = std::max<jlong>(latest, point.timestamp_ns);
            if (latest > 0) when = latest;
        }
    }
#endif
    jlong pending = INT64_MAX;
    f.observed.compare_exchange_strong(pending, when);
    return f.observed.load();
}

jboolean wait_fence(JNIEnv*, jclass, jlong id, jlong timeout) {
    auto f = lookup(id);
    if (!f) return false;
    auto time = signal_time(*f, timeout);
    return time >= 0 && time != INT64_MAX;
}

jlong get_signal_time(JNIEnv*, jclass, jlong id) {
    auto f = lookup(id);
    return f ? signal_time(*f, 0) : -1;
}

template <void (*Destroy)(void*)>
jlong destructor(JNIEnv*, jclass) {
    return reinterpret_cast<jlong>(Destroy);
}

// No hardware overlay planes or HDR display events on the host compositor.
// The singleton has no native resources to release.
void release_empty(void*) {}
jlong empty_handle(JNIEnv*, jobject) {
    return 1;
}
jlong empty_listener(JNIEnv*, jobject, jobject) {
    return 1;
}
jboolean no_mixing(JNIEnv*, jclass, jlong) {
    return false;
}
jboolean no_combination(JNIEnv*, jclass, jlong, jint, jint) {
    return false;
}
jobjectArray no_luts(JNIEnv*, jclass, jlong) {
    return nullptr;
}

jobject overlay_support(JNIEnv* env, jclass) {
    auto type = env->FindClass("android/hardware/OverlayProperties");
    if (!type) return nullptr;
    auto get = env->GetStaticMethodID(type, "getDefault", "()Landroid/hardware/OverlayProperties;");
    return get ? env->CallStaticObjectMethod(type, get) : nullptr;
}

jmethodID parcel_method(JNIEnv* env, jobject parcel, const char* name, const char* signature) {
    if (!parcel) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "parcel");
        return nullptr;
    }
    auto type = env->GetObjectClass(parcel);
    return type ? env->GetMethodID(type, name, signature) : nullptr;
}

void write_overlay(JNIEnv* env, jclass, jlong, jobject parcel) {
    auto write = parcel_method(env, parcel, "writeInt", "(I)V");
    if (!write) return;
    // android.gui.OverlayProperties AIDL: size, empty combinations, mixed=false, null LUTs.
    for (jint value : {16, 0, 0, -1}) {
        env->CallVoidMethod(parcel, write, value);
        if (env->ExceptionCheck()) return;
    }
}

jlong read_overlay(JNIEnv* env, jclass, jobject parcel) {
    auto read = parcel_method(env, parcel, "readInt", "()I");
    if (!read) return 0;
    // Never accept capabilities from a parcel that the compositor cannot provide.
    for (jint expected : {16, 0, 0, -1}) {
        int value = env->CallIntMethod(parcel, read);
        if (env->ExceptionCheck()) return 0;
        if (value != expected) {
            env->ThrowNew(env->FindClass("android/os/BadParcelableException"),
                          "Unsupported overlay properties");
            return 0;
        }
    }
    return 1;
}

// Intern local input-transfer tokens by Binder identity. Only the Binder
// crosses Parcel; the native handle remains process-local.
struct Token {
    JavaVM* vm;
    jobject binder;
    size_t refs;
};
std::mutex token_lock;
std::unordered_map<uintptr_t, Token> tokens;

jlong wrap_token(JNIEnv* env, jclass, jobject binder) {
    if (!binder) {
        env->ThrowNew(env->FindClass("java/lang/NullPointerException"), "binder");
        return 0;
    }
    std::lock_guard lock(token_lock);
    for (auto& [id, token] : tokens) {
        if (env->IsSameObject(token.binder, binder)) {
            ++token.refs;
            return id;
        }
    }
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) return 0;
    auto ref = env->NewGlobalRef(binder);
    if (!ref) return 0;
    auto id = next_id++;
    tokens.emplace(id, Token{vm, ref, 1});
    return id;
}

void destroy_token(void* handle) {
    std::lock_guard lock(token_lock);
    auto it = tokens.find(reinterpret_cast<uintptr_t>(handle));
    if (it == tokens.end() || --it->second.refs) return;
    JNIEnv* env = nullptr;
    if (it->second.vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK)
        env->DeleteGlobalRef(it->second.binder);
    tokens.erase(it);
}

jlong new_token(JNIEnv* env, jclass cls) {
    auto type = env->FindClass("android/os/Binder");
    auto ctor = type ? env->GetMethodID(type, "<init>", "()V") : nullptr;
    auto binder = ctor ? env->NewObject(type, ctor) : nullptr;
    return binder ? wrap_token(env, cls, binder) : 0;
}

jobject token_binder(JNIEnv* env, jclass, jlong id) {
    std::lock_guard lock(token_lock);
    auto it = tokens.find(id);
    return it == tokens.end() ? nullptr : env->NewLocalRef(it->second.binder);
}

jlong token_ref(JNIEnv*, jclass, jlong id) {
    return id;
}
jboolean tokens_equal(JNIEnv*, jclass, jlong a, jlong b) {
    return a == b;
}

void write_token(JNIEnv* env, jclass cls, jlong id, jobject parcel) {
    auto write = parcel_method(env, parcel, "writeStrongBinder", "(Landroid/os/IBinder;)V");
    if (!write) return;
    auto binder = token_binder(env, cls, id);
    if (binder) env->CallVoidMethod(parcel, write, binder);
}

jlong read_token(JNIEnv* env, jclass cls, jobject parcel) {
    auto read = parcel_method(env, parcel, "readStrongBinder", "()Landroid/os/IBinder;");
    if (!read) return 0;
    auto binder = env->CallObjectMethod(parcel, read);
    return env->ExceptionCheck() ? 0 : wrap_token(env, cls, binder);
}
}  // namespace

int duplicate_fence(jlong handle) {
    auto fence = lookup(handle);
    return fence && fence->fd >= 0 ? fcntl(fence->fd, F_DUPFD_CLOEXEC, 0) : -1;
}

bool register_display(JNIEnv* env, std::string* error) {
    const JNINativeMethod SyncFence[] = {
        method("nCreate", "(I)J", create_fence),
        method("nGetDestructor", "()J", destructor<destroy_fence>),
        method("nGetFd", "(J)I", fence_fd),
        method("nGetSignalTime", "(J)J", get_signal_time),
        method("nIncRef", "(J)V", retain_fence),
        method("nIsValid", "(J)Z", valid_fence),
        method("nWait", "(JJ)Z", wait_fence),
    };
    if (!install(env, error, "android/hardware/SyncFence", SyncFence)) return false;

    const JNINativeMethod OverlayProperties[] = {
        method("nCreateDefault", "()J", empty_handle),
        method("nGetDestructor", "()J", destructor<release_empty>),
        method("nGetLutProperties", "(J)[Landroid/hardware/LutProperties;", no_luts),
        method("nIsCombinationSupported", "(JII)Z", no_combination),
        method("nReadOverlayPropertiesFromParcel", "(Landroid/os/Parcel;)J", read_overlay),
        method("nSupportMixedColorSpaces", "(J)Z", no_mixing),
        method("nWriteOverlayPropertiesToParcel", "(JLandroid/os/Parcel;)V", write_overlay),
    };
    if (!install(env, error, "android/hardware/OverlayProperties", OverlayProperties)) return false;

    const JNINativeMethod SurfaceControl[] = {
        method("nativeGetOverlaySupport", "()Landroid/hardware/OverlayProperties;",
               overlay_support),
    };
    if (!install(env, error, "android/view/SurfaceControl", SurfaceControl)) return false;

    const JNINativeMethod SurfaceControlHdrLayerInfoListener[] = {
        method("nGetDestructor", "()J", destructor<release_empty>),
        method("nRegister", "(Landroid/os/IBinder;)J", empty_listener),
    };
    if (!install(env, error, "android/view/SurfaceControlHdrLayerInfoListener",
                 SurfaceControlHdrLayerInfoListener))
        return false;

    const JNINativeMethod SurfaceControlActivePictureListener[] = {
        method("nativeGetDestructor", "()J", destructor<release_empty>),
        method("nativeMakeAndStartListening", "()J", empty_handle),
    };
    if (!install(env, error, "android/view/SurfaceControlActivePictureListener",
                 SurfaceControlActivePictureListener))
        return false;

    const JNINativeMethod InputTransferToken[] = {
        method("nativeCreate", "()J", new_token),
        method("nativeCreate", "(Landroid/os/IBinder;)J", wrap_token),
        method("nativeEquals", "(JJ)Z", tokens_equal),
        method("nativeGetBinderToken", "(J)Landroid/os/IBinder;", token_binder),
        method("nativeGetBinderTokenRef", "(J)J", token_ref),
        method("nativeGetNativeInputTransferTokenFinalizer", "()J", destructor<destroy_token>),
        method("nativeReadFromParcel", "(Landroid/os/Parcel;)J", read_token),
        method("nativeWriteToParcel", "(JLandroid/os/Parcel;)V", write_token),
    };
    if (!install(env, error, "android/window/InputTransferToken", InputTransferToken)) return false;
#ifdef __APPLE__
    const JNINativeMethod InputEventReceiver[] = {
        method("nativeGetToken", "(J)Landroid/os/IBinder;", token_binder),
        method("nativeDispose", "(JZ)V", +[](JNIEnv*, jclass, jlong, jboolean) {}),
        method("nativeProbablyHasInput", "(J)Z", +[](JNIEnv*, jclass, jlong) -> jboolean { return JNI_FALSE; }),
        method("nativeConsumeBatchedInputEvents", "(JJ)Z",
               +[](JNIEnv*, jclass, jlong, jlong) -> jboolean { return JNI_FALSE; }),
    };
    if (!install(env, error, "android/view/InputEventReceiver", InputEventReceiver)) return false;
#endif

    return true;
}
}  // namespace artlet::runtime::art::capabilities
