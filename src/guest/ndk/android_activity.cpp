#include "guest/ndk/android_activity.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

struct AAssetManager;
extern "C" {
AAssetManager* bionic_AAssetManager_fromJava(JNIEnv*, jobject);
void* bionic_ANativeWindow_fromSurface(JNIEnv*, jobject);
void bionic_ANativeWindow_release(void*);
}

namespace artlet::guest {
namespace {
ActivityBridge api;
thread_local std::string load_error;

// android/native_activity.h, LP64. Callback addresses belong to the guest.
struct Callbacks {
    uintptr_t start, resume, save, pause, stop, destroy, focus;
    uintptr_t created, resized, redraw, destroyed, input_created, input_destroyed;
    uintptr_t rect, config, low_memory;
};
struct NativeActivity {
    Callbacks* callbacks;
    void* vm;
    void* env;
    jobject clazz;
    const char* internal_path;
    const char* external_path;
    int32_t sdk;
    void* instance;
    AAssetManager* assets;
    const char* obb_path;
};
static_assert(sizeof(NativeActivity) == 80 && offsetof(NativeActivity, instance) == 56);
static_assert(sizeof(Callbacks) == 128);

jfieldID native_handle;

struct State {
    NativeActivity app{};
    Callbacks callbacks{};
    std::string internal, external, obb;
    void* window = nullptr;
    JavaVM* vm = nullptr;

    template<class... Args>
    uintptr_t call(uintptr_t pc, Args... args) {
        if (!pc) return 0;
        if (!api.call) {
            if constexpr (sizeof...(Args) == 1) {
                if (pc == callbacks.save) {
                    using Save = void* (*)(NativeActivity*, Args...);
                    return uintptr_t(reinterpret_cast<Save>(pc)(&app, args...));
                }
            }
            using Fn = void (*)(NativeActivity*, Args...);
            reinterpret_cast<Fn>(pc)(&app, args...);
            return 0;
        }
        uintptr_t words[2]{uintptr_t(args)...};
        std::string error;
        auto result = api.call(pc, uintptr_t(&app), words[0], words[1], error);
        if (!error.empty()) {
            std::fprintf(stderr, "[Artlet][NativeActivity] %s\n", error.c_str());
            JNIEnv* env = nullptr;
            if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK &&
                    !env->ExceptionCheck())
                env->ThrowNew(env->FindClass("java/lang/UnsatisfiedLinkError"), error.c_str());
        }
        return result;
    }
    void release_window() {
        if (!window) return;
        call(callbacks.destroyed, window);
        bionic_ANativeWindow_release(window);
        window = nullptr;
    }
    bool set_window(JNIEnv* env, jobject surface) {
        auto* w = bionic_ANativeWindow_fromSurface(env, surface);
        if (w && w == window) {
            bionic_ANativeWindow_release(w);
            return false;
        }
        release_window();
        window = w;
        if (window) call(callbacks.created, window);
        return true;
    }
};

std::string utf8(JNIEnv* env, jstring s) {
    if (!s) return {};
    auto* p = env->GetStringUTFChars(s, nullptr);
    if (!p) return {};
    std::string str(p);
    env->ReleaseStringUTFChars(s, p);
    return str;
}

jlong load(JNIEnv* env, jobject activity, jstring path, jstring symbol, jobject, jstring internal,
           jstring obb, jstring external, jint sdk, jobject assets, jbyteArray saved, jobject, jstring) {
    load_error.clear();
    auto name = utf8(env, symbol);
    auto entry = api.load(utf8(env, path).c_str(), name.c_str(), load_error);
    if (!entry) {
        if (load_error.empty()) load_error = "Missing entry point " + name;
        return 0;
    }
    auto s = std::make_unique<State>();
    s->internal = utf8(env, internal);
    s->external = utf8(env, external);
    s->obb = utf8(env, obb);
    auto& a = s->app;
    if (env->GetJavaVM(&s->vm) != JNI_OK) return 0;
    api.wrap(env, s->vm, &a.env, &a.vm);
    a.callbacks = &s->callbacks;
    a.internal_path = internal ? s->internal.c_str() : nullptr;
    a.external_path = external ? s->external.c_str() : nullptr;
    a.obb_path = obb ? s->obb.c_str() : nullptr;
    a.sdk = sdk;
    a.assets = bionic_AAssetManager_fromJava(env, assets);
    if (!a.assets || env->ExceptionCheck()) return 0;
    std::vector<jbyte> state(saved ? env->GetArrayLength(saved) : 0);
    if (!state.empty()) env->GetByteArrayRegion(saved, 0, state.size(), state.data());
    a.clazz = env->NewGlobalRef(activity);
    if (!a.clazz) return 0;
    s->call(entry, static_cast<void*>(state.data()), state.size());
    if (env->ExceptionCheck()) {
        env->DeleteGlobalRef(a.clazz);
        return 0;
    }
    return jlong(s.release());
}

jstring dl_error(JNIEnv* env, jobject) {
    return env->NewStringUTF(load_error.c_str());
}
State* get(jlong ptr) { return reinterpret_cast<State*>(ptr); }

template<uintptr_t Callbacks::*slot>
void event(JNIEnv*, jobject, jlong ptr) {
    if (auto* s = get(ptr)) {
        s->call(s->callbacks.*slot);
    }
}
void unload(JNIEnv* env, jobject, jlong ptr) {
    std::unique_ptr<State> s(get(ptr));
    if (!s) return;
    env->SetLongField(s->app.clazz, native_handle, 0);
    s->release_window();
    s->call(s->callbacks.destroy);
    env->DeleteGlobalRef(s->app.clazz);
}
void focus(JNIEnv*, jobject, jlong ptr, jboolean focused) {
    if (auto* s = get(ptr)) s->call(s->callbacks.focus, int(focused));
}
void created(JNIEnv* env, jobject, jlong ptr, jobject surface) {
    if (auto* s = get(ptr)) s->set_window(env, surface);
}
void resized(JNIEnv* env, jobject, jlong ptr, jobject surface, jint, jint, jint) {
    if (auto* s = get(ptr); s && !s->set_window(env, surface) && s->window)
        s->call(s->callbacks.resized, s->window);
}
void redraw(JNIEnv*, jobject, jlong ptr, jobject) {
    if (auto* s = get(ptr); s && s->window) s->call(s->callbacks.redraw, s->window);
}
void destroyed(JNIEnv*, jobject, jlong ptr) {
    if (auto* s = get(ptr)) s->release_window();
}
void rect(JNIEnv*, jobject, jlong ptr, jint x, jint y, jint w, jint h) {
    int32_t box[] = {x, y, x+w, y+h};
    if (auto* s = get(ptr)) s->call(s->callbacks.rect, box);
}
jbyteArray save(JNIEnv* env, jobject, jlong ptr) {
    auto* s = get(ptr);
    if (!s) return nullptr;
    size_t size = 0;
    auto* bytes = reinterpret_cast<jbyte*>(s->call(s->callbacks.save, &size));
    if (!bytes) return nullptr;
    auto result = size <= INT32_MAX ? env->NewByteArray(jsize(size)) : nullptr;
    if (result) env->SetByteArrayRegion(result, 0, jsize(size), bytes);
    std::free(bytes);
    return result;
}

// NativeActivity owns the Java InputQueue. Its callbacks hand us the
// framework's native pointer for precisely the lifetime of that queue.
template<uintptr_t Callbacks::*slot>
void input_queue(JNIEnv*, jobject, jlong ptr, jlong queue) {
    if (auto* s = get(ptr)) s->call(s->callbacks.*slot, reinterpret_cast<void*>(queue));
}

jclass helper;
jmethodID command;
void post(NativeActivity* app, jint op, int x, int y) {
    auto* s = reinterpret_cast<State*>(app);
    JNIEnv* env = nullptr;
    bool attached = s->vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED;
    if (attached && s->vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr)) return;
    if (env) env->CallStaticVoidMethod(helper, command, app->clazz, op, x, y);
    if (attached) s->vm->DetachCurrentThread();
}
void set_format(NativeActivity* a, int f) { post(a, 1, f, 0); }
void set_flags(NativeActivity* a, int add, int remove) { post(a, 2, add, add | remove); }
void finish(NativeActivity* a) { post(a, 3, 0, 0); }
void show(NativeActivity* a, int f) { post(a, 4, f, 0); }
void hide(NativeActivity* a, int f) { post(a, 5, f, 0); }
} // namespace

void register_ndk_activity_symbols(const std::function<void(const char*, void*)>& add) {
    add("ANativeActivity_setWindowFormat", reinterpret_cast<void*>(set_format));
    add("ANativeActivity_setWindowFlags", reinterpret_cast<void*>(set_flags));
    add("ANativeActivity_finish", reinterpret_cast<void*>(finish));
    add("ANativeActivity_showSoftInput", reinterpret_cast<void*>(show));
    add("ANativeActivity_hideSoftInput", reinterpret_cast<void*>(hide));
}

bool register_native_activity(JNIEnv* env, ActivityBridge bridge) {
    api = bridge;
    auto clazz = env->FindClass("android/app/NativeActivity");
    if (!clazz) return false;
    auto host = env->FindClass("dev/artlet/window/HostNativeActivity");
    if (!host) return false;
    helper = static_cast<jclass>(env->NewGlobalRef(host));
    command = env->GetStaticMethodID(helper, "post", "(Landroid/app/Activity;III)V");
    if (!command) return false;
    native_handle = env->GetFieldID(clazz, "mNativeHandle", "J");
    if (!native_handle) return false;
#define METHOD(name, sig, fn) {const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(fn)}
    JNINativeMethod methods[] = {
        METHOD("loadNativeCode", "(Ljava/lang/String;Ljava/lang/String;Landroid/os/MessageQueue;"
                "Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ILandroid/content/res/AssetManager;"
                "[BLjava/lang/ClassLoader;Ljava/lang/String;)J", load),
        METHOD("getDlError", "()Ljava/lang/String;", dl_error),
        METHOD("unloadNativeCode", "(J)V", unload),
        METHOD("onInputQueueCreatedNative", "(JJ)V", input_queue<&Callbacks::input_created>),
        METHOD("onInputQueueDestroyedNative", "(JJ)V", input_queue<&Callbacks::input_destroyed>),
        METHOD("onStartNative", "(J)V", event<&Callbacks::start>),
        METHOD("onResumeNative", "(J)V", event<&Callbacks::resume>),
        METHOD("onPauseNative", "(J)V", event<&Callbacks::pause>),
        METHOD("onStopNative", "(J)V", event<&Callbacks::stop>),
        METHOD("onConfigurationChangedNative", "(J)V", event<&Callbacks::config>),
        METHOD("onLowMemoryNative", "(J)V", event<&Callbacks::low_memory>),
        METHOD("onSaveInstanceStateNative", "(J)[B", save),
        METHOD("onWindowFocusChangedNative", "(JZ)V", focus),
        METHOD("onSurfaceCreatedNative", "(JLandroid/view/Surface;)V", created),
        METHOD("onSurfaceChangedNative", "(JLandroid/view/Surface;III)V", resized),
        METHOD("onSurfaceRedrawNeededNative", "(JLandroid/view/Surface;)V", redraw),
        METHOD("onSurfaceDestroyedNative", "(J)V", destroyed),
        METHOD("onContentRectChangedNative", "(JIIII)V", rect),
    };
#undef METHOD
    return env->RegisterNatives(clazz, methods, std::size(methods)) == JNI_OK;
}
} // namespace artlet::guest
