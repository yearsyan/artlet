#include "guest/ndk/ndk_apis.hpp"
#include "graphics/host_surface_registry.hpp"

#include <dlfcn.h>
#include <errno.h>
#include <jni.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

namespace artlet::guest {
namespace {

std::mutex g_rt_mu;
#if defined(__APPLE__)
constexpr auto kRuntime = "libandroid_runtime_artlet.dylib";
#else
constexpr auto kRuntime = "libandroid_runtime_artlet.so";
#endif
std::string g_pack_lib64;
void* g_libandroid_rt = nullptr;

void* get_runtime_lib_handle() {
    std::lock_guard<std::mutex> lock(g_rt_mu);
    if (g_libandroid_rt) return g_libandroid_rt;
    // Prefer already-loaded libandroid_runtime_artlet.so via RTLD_NOLOAD so ANativeWindow
    // and ALooper share the exact AOSP RefBase / Looper instances with ART Java threads.
    if (!g_pack_lib64.empty()) {
        auto full = (std::filesystem::path(g_pack_lib64) / kRuntime).string();
        g_libandroid_rt = ::dlopen(full.c_str(), RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
        if (!g_libandroid_rt && std::filesystem::exists(full)) {
            g_libandroid_rt = ::dlopen(full.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        }
    }
    if (!g_libandroid_rt) {
        g_libandroid_rt =
            ::dlopen(kRuntime, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    }
    return g_libandroid_rt;
}

template <typename Fn>
Fn resolve_rt_sym(std::atomic<void*>& cache, const char* name) {
    void* p = cache.load(std::memory_order_acquire);
    if (!p) {
        void* h = get_runtime_lib_handle();
        if (h) {
            p = ::dlsym(h, name);
            if (p) {
                cache.store(p, std::memory_order_release);
            }
        }
    }
    return reinterpret_cast<Fn>(p);
}

// Exact NDK <android/native_window.h> ABI layouts.
struct ArtletANativeWindowBuffer {
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t format;
    void* bits;
    uint32_t reserved[6];
};

struct ArtletARect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

static_assert(sizeof(ArtletANativeWindowBuffer) == 48);
static_assert(sizeof(ArtletARect) == 16);

struct WindowProps {
    int32_t data_space = 0;  // ADATASPACE_UNKNOWN
    int32_t transform = 0;   // ANATIVEWINDOW_TRANSFORM_IDENTITY
    float frame_rate = 0.0f;
};

std::mutex g_win_props_mu;
std::unordered_map<void*, WindowProps> g_win_props;

extern "C" {

void* bionic_ANativeWindow_fromSurface(JNIEnv* env, jobject surface) {
    using Fn = void* (*)(JNIEnv*, jobject);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_fromSurface");
    return fn ? fn(env, surface) : nullptr;
}

jobject bionic_ANativeWindow_toSurface(JNIEnv* env, void* window) {
    if (!env || !window) return nullptr;
    auto& registry = gfx::HostSurfaceRegistry::instance();
    // HWUI calls the runtime's android_view_Surface_createFromSurface, which
    // takes an independent strong reference and handles Surface's base offset.
    auto id = registry.find_surface_id_by_window(window);
    return static_cast<jobject>(registry.create_java_surface(env, id));
}

void bionic_ANativeWindow_acquire(void* window) {
    using Fn = void (*)(void*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_acquire");
    if (fn) fn(window);
}

void bionic_ANativeWindow_release(void* window) {
    using Fn = void (*)(void*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_release");
    if (fn) fn(window);
}

int32_t bionic_ANativeWindow_getWidth(void* window) {
    // NATIVE_WINDOW_WIDTH/HEIGHT query the consumer's default size. A producer
    // may first queue a tiny scratch buffer, then use this query to size video.
    int32_t width;
    if (gfx::HostSurfaceRegistry::instance().get_consumer_size(window, &width, nullptr))
        return width;
    using Fn = int32_t (*)(void*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_getWidth");
    return fn ? fn(window) : -EINVAL;
}

int32_t bionic_ANativeWindow_getHeight(void* window) {
    int32_t height;
    if (gfx::HostSurfaceRegistry::instance().get_consumer_size(window, nullptr, &height))
        return height;
    using Fn = int32_t (*)(void*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_getHeight");
    return fn ? fn(window) : -EINVAL;
}

int32_t bionic_ANativeWindow_getFormat(void* window) {
    using Fn = int32_t (*)(void*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_getFormat");
    return fn ? fn(window) : -EINVAL;
}

int32_t bionic_ANativeWindow_setBuffersGeometry(void* window,
                                                int32_t width,
                                                int32_t height,
                                                int32_t format) {
    if (width < 0 || height < 0 || (width == 0) != (height == 0)) return -EINVAL;
    auto& registry = gfx::HostSurfaceRegistry::instance();
    const auto id = registry.find_surface_id_by_window(window);
    // The Runtime Pack applies concrete producer dimensions. Preserve the
    // distinction between an explicit size and a reset to the consumer size.
    const bool reset = !width;
    if (reset) registry.get_consumer_size(window, &width, &height);
    using Fn = int32_t (*)(void*, int32_t, int32_t, int32_t);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_setBuffersGeometry");
    const int rc = fn ? fn(window, width, height, format) : -EINVAL;
    if (!rc && id) registry.set_user_dimensions(id, reset ? 0 : width, reset ? 0 : height);
    return rc;
}

int32_t bionic_ANativeWindow_lock(void* window,
                                  ArtletANativeWindowBuffer* out_buffer,
                                  ArtletARect* in_out_dirty_bounds) {
    using Fn = int32_t (*)(void*, ArtletANativeWindowBuffer*, ArtletARect*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_lock");
    return fn ? fn(window, out_buffer, in_out_dirty_bounds) : -EINVAL;
}

int32_t bionic_ANativeWindow_unlockAndPost(void* window) {
    using Fn = int32_t (*)(void*);
    static std::atomic<void*> slot{nullptr};
    auto fn = resolve_rt_sym<Fn>(slot, "artlet_ANativeWindow_unlockAndPost");
    return fn ? fn(window) : -EINVAL;
}

int32_t bionic_ANativeWindow_setBuffersTransform(void* window, int32_t transform) {
    if (!window || transform < 0) return -EINVAL;
    std::lock_guard<std::mutex> lock(g_win_props_mu);
    g_win_props[window].transform = transform;
    return 0;
}

int32_t bionic_ANativeWindow_setBuffersDataSpace(void* window, int32_t data_space) {
    if (!window) return -EINVAL;
    std::lock_guard<std::mutex> lock(g_win_props_mu);
    g_win_props[window].data_space = data_space;
    return 0;
}

int32_t bionic_ANativeWindow_getBuffersDataSpace(void* window) {
    if (!window) return -EINVAL;
    std::lock_guard<std::mutex> lock(g_win_props_mu);
    auto it = g_win_props.find(window);
    return it != g_win_props.end() ? it->second.data_space : 0;  // ADATASPACE_UNKNOWN
}

int32_t bionic_ANativeWindow_getBuffersDefaultDataSpace(void* window) {
    if (!window) return -EINVAL;
    return 0;  // ADATASPACE_UNKNOWN (matches Android default for RGBA8888/sRGB surfaces)
}

int32_t bionic_ANativeWindow_setFrameRateWithChangeStrategy(void* window,
                                                            float frame_rate,
                                                            int8_t compatibility,
                                                            int8_t change_strategy) {
    if (!window || std::isnan(frame_rate) || std::isinf(frame_rate) || frame_rate < 0.0f) {
        return -EINVAL;
    }
    if (compatibility < 0 || compatibility > 1 || change_strategy < 0 || change_strategy > 1) {
        return -EINVAL;
    }
    std::lock_guard<std::mutex> lock(g_win_props_mu);
    g_win_props[window].frame_rate = frame_rate;
    return 0;
}

int32_t bionic_ANativeWindow_setFrameRate(void* window, float frame_rate, int8_t compatibility) {
    return bionic_ANativeWindow_setFrameRateWithChangeStrategy(window, frame_rate, compatibility, 0);
}

void bionic_ANativeWindow_tryAllocateBuffers(void* window) {
    (void)window;
}

}  // extern "C"

}  // namespace

void configure_ndk_runtime_pack_lib64(const std::string& runtime_pack_lib64) {
    std::lock_guard<std::mutex> lock(g_rt_mu);
    g_pack_lib64 = runtime_pack_lib64;
}

void* resolve_ndk_runtime_pack_symbol(const char* name) {
    void* h = get_runtime_lib_handle();
    return h ? ::dlsym(h, name) : nullptr;
}

void register_ndk_native_window_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("ANativeWindow_fromSurface", &bionic_ANativeWindow_fromSurface);
    reg("ANativeWindow_toSurface", &bionic_ANativeWindow_toSurface);
    register_ndk_graphics_symbols(add, &bionic_ANativeWindow_acquire);
    register_ndk_surface_control_symbols(add);
    reg("ANativeWindow_acquire", &bionic_ANativeWindow_acquire);
    reg("ANativeWindow_release", &bionic_ANativeWindow_release);
    reg("ANativeWindow_getWidth", &bionic_ANativeWindow_getWidth);
    reg("ANativeWindow_getHeight", &bionic_ANativeWindow_getHeight);
    reg("ANativeWindow_getFormat", &bionic_ANativeWindow_getFormat);
    reg("ANativeWindow_setBuffersGeometry", &bionic_ANativeWindow_setBuffersGeometry);
    reg("ANativeWindow_lock", &bionic_ANativeWindow_lock);
    reg("ANativeWindow_unlockAndPost", &bionic_ANativeWindow_unlockAndPost);
    reg("ANativeWindow_setBuffersTransform", &bionic_ANativeWindow_setBuffersTransform);
    reg("ANativeWindow_setBuffersDataSpace", &bionic_ANativeWindow_setBuffersDataSpace);
    reg("ANativeWindow_getBuffersDataSpace", &bionic_ANativeWindow_getBuffersDataSpace);
    reg("ANativeWindow_getBuffersDefaultDataSpace", &bionic_ANativeWindow_getBuffersDefaultDataSpace);
    reg("ANativeWindow_setFrameRate", &bionic_ANativeWindow_setFrameRate);
    reg("ANativeWindow_setFrameRateWithChangeStrategy",
        &bionic_ANativeWindow_setFrameRateWithChangeStrategy);
    reg("ANativeWindow_tryAllocateBuffers", &bionic_ANativeWindow_tryAllocateBuffers);
}

}  // namespace artlet::guest
