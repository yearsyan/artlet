#include "guest/ndk/ndk_apis.hpp"

#include "graphics/host_egl.hpp"

#include <dlfcn.h>
#include <jni.h>

#include <cstdio>
#include <filesystem>
#include <mutex>
#include <utility>
#include <vector>

struct AAssetManager;

namespace artlet::guest {
namespace {

#ifdef __APPLE__
constexpr auto kLibrary = "libandroid_artlet.dylib";
#else
constexpr auto kLibrary = "libandroid_artlet.so";
#endif

// These pointers and the objects they create belong to the same Runtime Pack
// as the VM. Keep the image mapped until process exit, like the guest imports.
std::once_flag initialized;
using Binding = std::pair<const char*, void*>;
std::vector<Binding> bindings;
using FromJava = AAssetManager* (*)(JNIEnv*, jobject);
FromJava from_java = nullptr;

void read_display_clock(int64_t* pulse, int64_t* period) {
    const auto grid = gfx::HostEglLayer::instance().display_timeline();
    *pulse = grid.pulse_ns;
    *period = grid.period_ns;
}

}  // namespace

void configure_ndk_android(const std::string& lib64) {
    if (lib64.empty()) return;
    std::call_once(initialized, [&] {
        auto path = std::filesystem::path(lib64) / kLibrary;
        void* library = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!library) {
            std::fprintf(stderr, "[Artlet] NDK libandroid unavailable, rebuild the Runtime Pack: %s\n",
                         ::dlerror());
            return;
        }

        // Never expose arbitrary symbols in the framework dependency graph.
        // Publish only a complete set: handles cannot cross implementations.
        std::vector<Binding> resolved;
        for (auto name : {
            "AAssetDir_close", "AAssetDir_getNextFileName", "AAssetDir_rewind",
            "AAssetManager_fromJava", "AAssetManager_open", "AAssetManager_openDir",
            "AAsset_close", "AAsset_getBuffer", "AAsset_getLength", "AAsset_getLength64",
            "AAsset_getRemainingLength", "AAsset_getRemainingLength64", "AAsset_isAllocated",
            "AAsset_openFileDescriptor", "AAsset_openFileDescriptor64", "AAsset_read",
            "AAsset_seek", "AAsset_seek64", "AConfiguration_copy", "AConfiguration_delete",
            "AConfiguration_diff", "AConfiguration_fromAssetManager", "AConfiguration_getCountry",
            "AConfiguration_getDensity", "AConfiguration_getGrammaticalGender",
            "AConfiguration_getKeyboard", "AConfiguration_getKeysHidden",
            "AConfiguration_getLanguage", "AConfiguration_getLayoutDirection",
            "AConfiguration_getMcc", "AConfiguration_getMnc", "AConfiguration_getNavHidden",
            "AConfiguration_getNavigation", "AConfiguration_getOrientation",
            "AConfiguration_getScreenHeightDp", "AConfiguration_getScreenLong",
            "AConfiguration_getScreenRound", "AConfiguration_getScreenSize",
            "AConfiguration_getScreenWidthDp", "AConfiguration_getSdkVersion",
            "AConfiguration_getSmallestScreenWidthDp", "AConfiguration_getTouchscreen",
            "AConfiguration_getUiModeNight", "AConfiguration_getUiModeType",
            "AConfiguration_isBetterThan", "AConfiguration_match", "AConfiguration_new",
            "AConfiguration_setCountry", "AConfiguration_setDensity",
            "AConfiguration_setGrammaticalGender", "AConfiguration_setKeyboard",
            "AConfiguration_setKeysHidden", "AConfiguration_setLanguage",
            "AConfiguration_setLayoutDirection", "AConfiguration_setMcc", "AConfiguration_setMnc",
            "AConfiguration_setNavHidden", "AConfiguration_setNavigation",
            "AConfiguration_setOrientation", "AConfiguration_setScreenHeightDp",
            "AConfiguration_setScreenLong", "AConfiguration_setScreenSize",
            "AConfiguration_setScreenWidthDp", "AConfiguration_setSdkVersion",
            "AConfiguration_setSmallestScreenWidthDp", "AConfiguration_setTouchscreen",
            "AConfiguration_setUiModeNight", "AConfiguration_setUiModeType",
        }) {
            void* fn = ::dlsym(library, name);
            if (!fn) {
                std::fprintf(stderr, "[Artlet] Incomplete NDK resources in %s: %s\n",
                             path.c_str(), name);
                ::dlclose(library);
                return;
            }
            resolved.emplace_back(name, fn);
        }
        bindings = std::move(resolved);
        from_java = reinterpret_cast<FromJava>(::dlsym(library, "AAssetManager_fromJava"));

        // A resources-only pack can still serve assets. Never mix Looper or
        // Choreographer handles with another library's TLS or RefBase.
        using SetClock = void (*)(decltype(&read_display_clock));
        auto set_clock = reinterpret_cast<SetClock>(::dlsym(library, "artlet_ndk_set_display_clock"));
        auto refresh = reinterpret_cast<gfx::HostEglLayer::RefreshCallback>(
                ::dlsym(library, "artlet_ndk_signal_refresh"));
        if (!set_clock || !refresh) {
            std::fprintf(stderr, "[Artlet] NDK frame callbacks require an updated Runtime Pack\n");
            return;
        }
        std::vector<Binding> events;
        for (auto name : {
            "ALooper_forThread", "ALooper_prepare", "ALooper_acquire", "ALooper_release",
            "ALooper_pollOnce", "ALooper_pollAll", "ALooper_wake", "ALooper_addFd", "ALooper_removeFd",
            "AChoreographer_getInstance", "AChoreographer_postFrameCallback",
            "AChoreographer_postFrameCallback64", "AChoreographer_postFrameCallbackDelayed",
            "AChoreographer_postFrameCallbackDelayed64", "AChoreographer_postVsyncCallback",
            "AChoreographer_registerRefreshRateCallback", "AChoreographer_unregisterRefreshRateCallback",
            "AChoreographerFrameCallbackData_getFrameTimeNanos",
            "AChoreographerFrameCallbackData_getFrameTimelinesLength",
            "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex",
            "AChoreographerFrameCallbackData_getFrameTimelineVsyncId",
            "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos",
            "AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos",
        }) {
            void* fn = ::dlsym(library, name);
            if (!fn) {
                std::fprintf(stderr, "[Artlet] Incomplete NDK event APIs in %s: %s\n", path.c_str(), name);
                return;
            }
            events.emplace_back(name, fn);
        }
        set_clock(read_display_clock);
        gfx::HostEglLayer::instance().set_refresh_callback(refresh);
        bindings.insert(bindings.end(), events.begin(), events.end());

        // These entry points live in the paired framework JNI image, so
        // the public NDK and Java always operate on the very same libinput.
        std::vector<Binding> input;
        for (auto name : {
            "AInputEvent_getDeviceId", "AInputEvent_getSource", "AInputEvent_getType",
            "AInputEvent_release", "AInputEvent_toJava", "AInputQueue_attachLooper",
            "AInputQueue_detachLooper", "AInputQueue_finishEvent", "AInputQueue_fromJava",
            "AInputQueue_getEvent", "AInputQueue_hasEvents", "AInputQueue_preDispatchEvent",
            "AKeyEvent_fromJava", "AKeyEvent_getAction", "AKeyEvent_getDownTime",
            "AKeyEvent_getEventTime", "AKeyEvent_getFlags", "AKeyEvent_getKeyCode",
            "AKeyEvent_getMetaState", "AKeyEvent_getRepeatCount", "AKeyEvent_getScanCode",
            "AMotionEvent_fromJava", "AMotionEvent_getAction", "AMotionEvent_getActionButton",
            "AMotionEvent_getAxisValue", "AMotionEvent_getButtonState",
            "AMotionEvent_getClassification", "AMotionEvent_getDownTime",
            "AMotionEvent_getEdgeFlags", "AMotionEvent_getEventTime", "AMotionEvent_getFlags",
            "AMotionEvent_getHistoricalAxisValue", "AMotionEvent_getHistoricalEventTime",
            "AMotionEvent_getHistoricalOrientation", "AMotionEvent_getHistoricalPressure",
            "AMotionEvent_getHistoricalRawX", "AMotionEvent_getHistoricalRawY",
            "AMotionEvent_getHistoricalSize", "AMotionEvent_getHistoricalToolMajor",
            "AMotionEvent_getHistoricalToolMinor", "AMotionEvent_getHistoricalTouchMajor",
            "AMotionEvent_getHistoricalTouchMinor", "AMotionEvent_getHistoricalX",
            "AMotionEvent_getHistoricalY", "AMotionEvent_getHistorySize",
            "AMotionEvent_getMetaState", "AMotionEvent_getOrientation",
            "AMotionEvent_getPointerCount", "AMotionEvent_getPointerId",
            "AMotionEvent_getPressure", "AMotionEvent_getRawX", "AMotionEvent_getRawY",
            "AMotionEvent_getSize", "AMotionEvent_getToolMajor", "AMotionEvent_getToolMinor",
            "AMotionEvent_getToolType", "AMotionEvent_getTouchMajor",
            "AMotionEvent_getTouchMinor", "AMotionEvent_getX", "AMotionEvent_getXOffset",
            "AMotionEvent_getXPrecision", "AMotionEvent_getY", "AMotionEvent_getYOffset",
            "AMotionEvent_getYPrecision",
        }) {
            void* fn = ::dlsym(library, name);
            if (!fn) {
                std::fprintf(stderr, "[Artlet] NDK input requires an updated Runtime Pack: %s\n", name);
                return;
            }
            input.emplace_back(name, fn);
        }
        bindings.insert(bindings.end(), input.begin(), input.end());
    });
}

void* ndk_android_symbol(std::string_view name) {
    for (auto [key, fn] : bindings) if (key == name) return fn;
    return nullptr;
}

void register_ndk_android_symbols(const std::function<void(const char*, void*)>& add) {
    for (const auto& [name, fn] : bindings) add(name, fn);
    register_ndk_network_symbols(add);
    register_ndk_storage_symbols(add);
    register_ndk_input_receiver_symbols(add);
}

// NativeActivity is created by the host, with a real JNIEnv. Guest calls
// use the backend's normal JNI unwrapping before entering the same function.
extern "C" AAssetManager* bionic_AAssetManager_fromJava(JNIEnv* env, jobject manager) {
    return from_java && manager ? from_java(env, manager) : nullptr;
}

}  // namespace artlet::guest
