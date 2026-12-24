#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "graphics/webview_functor.hpp"
#include "platform/pal.hpp"

namespace artlet::runtime {

// Versioned C ABI matching frameworks/base/libs/hwui/platform/artlet/HostGraphicsBridge.h.
// Keeps artlet decoupled from AOSP/Skia/EGL C++ headers.
constexpr uint32_t kHwuiBridgeVersionMin = 1u;
constexpr uint32_t kHwuiBridgeVersionCurrent = 2u;
constexpr int32_t kHwuiRendererCpu = 0;
constexpr int32_t kHwuiRendererGl = 1;

enum class RendererMode {
    Cpu,
    Gpu,
    Auto,
};

inline const char* renderer_mode_name(RendererMode mode) {
    switch (mode) {
        case RendererMode::Cpu:
            return "cpu";
        case RendererMode::Gpu:
            return "gpu";
        case RendererMode::Auto:
            return "auto";
    }
    return "cpu";
}

using HwuiFrameCallback = void (*)(const uint8_t* rgba_pixels,
                                   int32_t width,
                                   int32_t height,
                                   int32_t stride_bytes,
                                   uint64_t frame_number,
                                   void* userdata);

struct HwuiTextureLayerFrame {
    const uint8_t* rgba_pixels = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride_bytes = 0;
    float transform_4x4[16]{};
    int32_t has_transform = 0;
    void (*release_fn)(void* ctx) = nullptr;
    void* release_ctx = nullptr;
};

using HwuiTextureSnapshotFn = int32_t (*)(uint64_t surface_texture_id,
                                          HwuiTextureLayerFrame* out_frame,
                                          void* userdata);

struct HwuiGlProbeResult {
    int32_t ok = 0;
    int32_t accelerated = 0;
    int32_t gles_major = 0;
    int32_t gles_minor = 0;
    int32_t max_texture_size = 0;
    char egl_platform[64]{};
    char egl_vendor[128]{};
    char egl_version[128]{};
    char gl_vendor[128]{};
    char gl_renderer[256]{};
    char gl_version[256]{};
    char error[256]{};
};

struct HwuiStats {
    int32_t pipeline_mode = 0;
    int32_t gl_initialized = 0;
    int32_t accelerated = 0;
    int32_t max_texture_size = 0;
    uint64_t submitted_frames = 0;
    uint64_t completed_frames = 0;
    uint64_t dropped_frames = 0;
    uint64_t gpu_layers_created = 0;
    uint64_t context_losses = 0;
    double readback_ms_last = 0.0;
    double readback_ms_p50 = 0.0;
    char egl_vendor[128]{};
    char gl_vendor[128]{};
    char gl_renderer[256]{};
    char gl_version[256]{};
};

struct GraphicsTelemetry {
    std::string requested = "cpu";
    std::string selected = "cpu";
    std::string pipeline = "skia-cpu";
    bool accelerated = false;
    int32_t gles_major = 0;
    int32_t gles_minor = 0;
    int32_t max_texture_size = 0;
    std::string egl_platform;
    std::string egl_vendor;
    std::string gl_vendor;
    std::string gl_renderer;
    std::string gl_version;
    std::string fallback_reason;
};

class HwuiBridge {
public:
    bool bind(const pal::DynamicLibrary& libhwui, std::string* error = nullptr) {
        using FnVer = uint32_t (*)();
        auto fn_ver = reinterpret_cast<FnVer>(libhwui.symbol("artlet_hwui_get_bridge_version", nullptr));
        if (!fn_ver) {
            if (error) *error = "Runtime Pack libhwui_artlet lacks Artlet graphics bridge";
            return false;
        }
        const uint32_t ver = fn_ver();
        if (ver < kHwuiBridgeVersionMin || ver > kHwuiBridgeVersionCurrent) {
            if (error) {
                *error = "Unsupported HWUI graphics bridge version: " + std::to_string(ver);
            }
            return false;
        }

        // Newer Linux packs can hand the detached probe EGL context to RenderThread.
        // The original self-contained smoke test remains valid on older packs.
        probe_gl_ = reinterpret_cast<FnProbeGl>(libhwui.symbol("artlet_hwui_prepare_gl", nullptr));
        if (!probe_gl_) {
            probe_gl_ = reinterpret_cast<FnProbeGl>(libhwui.symbol("artlet_hwui_probe_gl", nullptr));
        }
        configure_renderer_ = reinterpret_cast<FnConfigureRenderer>(
            libhwui.symbol("artlet_hwui_configure_renderer", nullptr));
        webview_ = reinterpret_cast<gfx::webview::Factory>(
            libhwui.symbol("artlet_hwui_webview_functor_v1", nullptr));
        create_host_surface_ = reinterpret_cast<FnCreateHostSurface>(
            libhwui.symbol("artlet_hwui_create_host_surface", nullptr));
        set_metal_ = reinterpret_cast<SetMetalCallback>(
            libhwui.symbol("artlet_hwui_set_metal_frame_callback", nullptr));
        draw_with_acquire_ = reinterpret_cast<DrawWithAcquire>(
            libhwui.symbol("artlet_hwui_draw_hardware_buffer_v2", nullptr));
        draw_hardware_buffer_ = reinterpret_cast<DrawHardwareBuffer>(
            libhwui.symbol("artlet_hwui_draw_hardware_buffer", nullptr));
        prepare_window_gl_ = reinterpret_cast<PrepareWindowGl>(
            libhwui.symbol("artlet_hwui_prepare_window_gl", nullptr));
        set_egl_ = reinterpret_cast<SetEglCallback>(
            libhwui.symbol("artlet_hwui_set_egl_frame_callback", nullptr));
        set_dmabuf_ = reinterpret_cast<SetDmaBufCallback<void>>(
            libhwui.symbol("artlet_hwui_set_dmabuf_frame_callback", nullptr));
        set_dmabuf_v2_ = reinterpret_cast<SetDmaBufCallback<int32_t>>(
            libhwui.symbol("artlet_hwui_set_dmabuf_frame_callback_v2", nullptr));
        resize_host_surface_ = reinterpret_cast<FnResizeHostSurface>(
            libhwui.symbol("artlet_hwui_resize_host_surface", nullptr));
        destroy_host_surface_ = reinterpret_cast<FnDestroyHostSurface>(
            libhwui.symbol("artlet_hwui_destroy_host_surface", nullptr));
        shutdown_gl_ = reinterpret_cast<FnShutdownGl>(
            libhwui.symbol("artlet_hwui_shutdown_gl", nullptr));
        get_stats_ = reinterpret_cast<FnGetStats>(
            libhwui.symbol("artlet_hwui_get_stats", nullptr));
        if (!probe_gl_ || !configure_renderer_ || !create_host_surface_ ||
            !resize_host_surface_ || !destroy_host_surface_ || !shutdown_gl_ || !get_stats_) {
            reset();
            if (error) *error = "Incomplete Artlet graphics bridge exports in libhwui_artlet";
            return false;
        }

        // Optional v2 exports (app GLES / SurfaceView / TextureView).
        if (ver >= 2u) {
            get_host_surface_window_ = reinterpret_cast<FnGetHostSurfaceWindow>(
                libhwui.symbol("artlet_hwui_get_host_surface_window", nullptr));
            find_surface_id_by_window_ = reinterpret_cast<FnFindSurfaceIdByWindow>(
                libhwui.symbol("artlet_hwui_find_surface_id_by_window", nullptr));
            publish_host_surface_rgba_ = reinterpret_cast<FnPublishHostSurfaceRgba>(
                libhwui.symbol("artlet_hwui_publish_host_surface_rgba", nullptr));
            create_java_surface_from_id_ = reinterpret_cast<FnCreateJavaSurfaceFromId>(
                libhwui.symbol("artlet_hwui_create_java_surface_from_id", nullptr));
            get_native_surface_ptr_for_id_ = reinterpret_cast<FnGetNativeSurfacePtrForId>(
                libhwui.symbol("artlet_hwui_get_native_surface_ptr_for_id", nullptr));
            get_host_surface_size_ = reinterpret_cast<FnGetHostSurfaceSize>(
                libhwui.symbol("artlet_hwui_get_host_surface_size", nullptr));
            is_host_surface_valid_ = reinterpret_cast<FnIsHostSurfaceValid>(
                libhwui.symbol("artlet_hwui_is_host_surface_valid", nullptr));

            set_texture_snapshot_cb_ = reinterpret_cast<FnSetTextureSnapshotCb>(
                libhwui.symbol("artlet_hwui_set_texture_snapshot_callback", nullptr));
            create_texture_layer_ = reinterpret_cast<FnCreateTextureLayer>(
                libhwui.symbol("artlet_hwui_create_texture_layer", nullptr));
            texture_layer_prepare_ = reinterpret_cast<FnTextureLayerPrepare>(
                libhwui.symbol("artlet_hwui_texture_layer_prepare", nullptr));
            texture_layer_set_paint_ = reinterpret_cast<FnTextureLayerSetPtr>(
                libhwui.symbol("artlet_hwui_texture_layer_set_paint", nullptr));
            texture_layer_set_transform_ = reinterpret_cast<FnTextureLayerSetPtr>(
                libhwui.symbol("artlet_hwui_texture_layer_set_transform", nullptr));
            texture_layer_set_st_id_ = reinterpret_cast<FnTextureLayerSetStId>(
                libhwui.symbol("artlet_hwui_texture_layer_set_surface_texture_id", nullptr));
            texture_layer_mark_updated_ = reinterpret_cast<FnTextureLayerVoid>(
                libhwui.symbol("artlet_hwui_texture_layer_mark_updated", nullptr));
            texture_layer_detach_ = reinterpret_cast<FnTextureLayerVoid>(
                libhwui.symbol("artlet_hwui_texture_layer_detach", nullptr));
            texture_layer_copy_into_bitmap_ = reinterpret_cast<FnTextureLayerCopyIntoBitmap>(
                libhwui.symbol("artlet_hwui_texture_layer_copy_into_bitmap", nullptr));
        }

        bridge_version_ = ver;
        bound_ = true;
        return true;
    }

    void reset() {
        gfx::webview::configure(nullptr);
        webview_ = nullptr;
        bound_ = false;
        bridge_version_ = 0;
        probe_gl_ = nullptr;
        configure_renderer_ = nullptr;
        create_host_surface_ = nullptr;
        set_metal_ = nullptr;
        draw_with_acquire_ = nullptr;
        draw_hardware_buffer_ = nullptr;
        prepare_window_gl_ = nullptr;
        set_egl_ = nullptr;
        set_dmabuf_ = nullptr;
        set_dmabuf_v2_ = nullptr;
        resize_host_surface_ = nullptr;
        destroy_host_surface_ = nullptr;
        shutdown_gl_ = nullptr;
        get_stats_ = nullptr;
        get_host_surface_window_ = nullptr;
        find_surface_id_by_window_ = nullptr;
        publish_host_surface_rgba_ = nullptr;
        create_java_surface_from_id_ = nullptr;
        get_native_surface_ptr_for_id_ = nullptr;
        get_host_surface_size_ = nullptr;
        is_host_surface_valid_ = nullptr;
        set_texture_snapshot_cb_ = nullptr;
        create_texture_layer_ = nullptr;
        texture_layer_prepare_ = nullptr;
        texture_layer_set_paint_ = nullptr;
        texture_layer_set_transform_ = nullptr;
        texture_layer_set_st_id_ = nullptr;
        texture_layer_mark_updated_ = nullptr;
        texture_layer_detach_ = nullptr;
        texture_layer_copy_into_bitmap_ = nullptr;
    }

    // Optional Darwin extension. Older v2 packs keep publishing RGBA.
    using MetalCallback = void (*)(void*, void*, uint64_t, void*);
    using DrawHardwareBuffer = int32_t (*)(void*, int32_t, int32_t, float, float, float,
                                          int32_t, void*, void*, const void* (*)(void*),
                                          void (*)(void*), void (*)(void*, int32_t));
    using DrawWithAcquire = int32_t (*)(void*, int32_t, int32_t, float, float, float,
                                       int32_t, void*, void*, const void* (*)(void*),
                                       void (*)(void*), void (*)(void*, int32_t), int32_t (*)(void*));
    DrawWithAcquire raw_draw_with_acquire() const { return draw_with_acquire_; }
    DrawHardwareBuffer raw_draw_hardware_buffer() const { return draw_hardware_buffer_; }
    using SetMetalCallback = int32_t (*)(uint64_t, MetalCallback);
    bool set_metal_callback(uint64_t id, MetalCallback cb) const {
        return bound_ && set_metal_ && set_metal_(id, cb);
    }

    // The checked callback lets HWUI retry the same frame as RGBA if the
    // recipient cannot retain the descriptors. Older clients stay on RGBA.
    template <typename Result>
    using DmaBufCallback = Result (*)(int dmabuf_fd,
                                    int sync_fd,
                                    int32_t width,
                                    int32_t height,
                                    uint32_t drm_fourcc,
                                    uint32_t stride,
                                    uint32_t offset,
                                    uint64_t drm_modifier,
                                    uint64_t frame_number,
                                    void* userdata);
    template <typename Result>
    using SetDmaBufCallback = int32_t (*)(uint64_t, DmaBufCallback<Result>);
    bool set_dmabuf_callback(uint64_t id, DmaBufCallback<int32_t> cb,
                             DmaBufCallback<void> legacy) const {
        if (!bound_) return false;
        if (set_dmabuf_v2_) return set_dmabuf_v2_(id, cb);
        return set_dmabuf_ && set_dmabuf_(id, legacy);
    }

    using PrepareWindowGl = int32_t (*)(HwuiGlProbeResult*, void*);
    using EglCallback = int32_t (*)(void*, void*, void*, int32_t, int32_t, uint64_t, void*);
    using SetEglCallback = int32_t (*)(uint64_t, EglCallback);
    bool supports_window_gl() const { return bound_ && prepare_window_gl_ && set_egl_; }
    bool prepare_window_gl(HwuiGlProbeResult* out, void* display) const {
        return supports_window_gl() && prepare_window_gl_(out, display) && out->accelerated;
    }
    bool set_egl_callback(uint64_t id, EglCallback cb) const {
        return supports_window_gl() && set_egl_(id, cb);
    }

    bool bound() const { return bound_; }
    uint32_t version() const { return bridge_version_; }

    bool probe_gl(HwuiGlProbeResult* out) const {
        return bound_ && probe_gl_ && probe_gl_(out) != 0;
    }

    bool configure_renderer(int32_t mode) const {
        bool ok = bound_ && configure_renderer_ && configure_renderer_(mode) != 0;
        gfx::webview::configure(ok && mode == kHwuiRendererGl ? webview_ : nullptr);
        return ok;
    }

    bool create_host_surface(void* jni_env,
                             int32_t width,
                             int32_t height,
                             HwuiFrameCallback callback,
                             void* userdata,
                             void** out_java_surface,
                             uint64_t* out_surface_id) const {
        return bound_ && create_host_surface_ &&
               create_host_surface_(jni_env, width, height, callback, userdata,
                                    out_java_surface, out_surface_id) != 0;
    }

    bool resize_host_surface(uint64_t surface_id, int32_t width, int32_t height) const {
        return bound_ && resize_host_surface_ &&
               resize_host_surface_(surface_id, width, height) != 0;
    }

    void destroy_host_surface(uint64_t surface_id) const {
        if (bound_ && destroy_host_surface_) {
            destroy_host_surface_(surface_id);
        }
    }

    void shutdown_gl() const {
        if (bound_ && shutdown_gl_) {
            shutdown_gl_();
        }
    }

    void get_stats(HwuiStats* out) const {
        if (!out) return;
        std::memset(out, 0, sizeof(*out));
        if (bound_ && get_stats_) {
            get_stats_(out);
        }
    }

    // Bridge v2 surface & TextureLayer accessors.
    void* get_host_surface_window(uint64_t surface_id) const {
        return (bound_ && get_host_surface_window_) ? get_host_surface_window_(surface_id) : nullptr;
    }
    uint64_t find_surface_id_by_window(const void* native_window) const {
        return (bound_ && find_surface_id_by_window_) ? find_surface_id_by_window_(native_window) : 0;
    }
    bool publish_host_surface_rgba(uint64_t surface_id,
                                   const uint8_t* rgba_pixels,
                                   int32_t width,
                                   int32_t height,
                                   int32_t stride_bytes) const {
        return bound_ && publish_host_surface_rgba_ &&
               publish_host_surface_rgba_(surface_id, rgba_pixels, width, height, stride_bytes) != 0;
    }
    void* create_java_surface_from_id(void* jni_env, uint64_t surface_id) const {
        return (bound_ && create_java_surface_from_id_)
                   ? create_java_surface_from_id_(jni_env, surface_id)
                   : nullptr;
    }
    int64_t get_native_surface_ptr_for_id(uint64_t surface_id, int64_t existing_native_ptr) const {
        return (bound_ && get_native_surface_ptr_for_id_)
                   ? get_native_surface_ptr_for_id_(surface_id, existing_native_ptr)
                   : 0;
    }
    bool get_host_surface_size(uint64_t surface_id, int32_t* out_w, int32_t* out_h) const {
        return bound_ && get_host_surface_size_ &&
               get_host_surface_size_(surface_id, out_w, out_h) != 0;
    }
    bool is_host_surface_valid(uint64_t surface_id) const {
        return bound_ && is_host_surface_valid_ && is_host_surface_valid_(surface_id) != 0;
    }

    void set_texture_snapshot_callback(HwuiTextureSnapshotFn fn, void* userdata) const {
        if (bound_ && set_texture_snapshot_cb_) {
            set_texture_snapshot_cb_(fn, userdata);
        }
    }
    int64_t create_texture_layer() const {
        return (bound_ && create_texture_layer_) ? create_texture_layer_() : 0;
    }
    bool texture_layer_prepare(int64_t layer_ptr, int32_t width, int32_t height, bool is_opaque) const {
        return bound_ && texture_layer_prepare_ &&
               texture_layer_prepare_(layer_ptr, width, height, is_opaque ? 1 : 0) != 0;
    }
    void texture_layer_set_paint(int64_t layer_ptr, int64_t paint_ptr) const {
        if (bound_ && texture_layer_set_paint_) texture_layer_set_paint_(layer_ptr, paint_ptr);
    }
    void texture_layer_set_transform(int64_t layer_ptr, int64_t matrix_ptr) const {
        if (bound_ && texture_layer_set_transform_) texture_layer_set_transform_(layer_ptr, matrix_ptr);
    }
    void texture_layer_set_surface_texture_id(int64_t layer_ptr, uint64_t st_id) const {
        if (bound_ && texture_layer_set_st_id_) texture_layer_set_st_id_(layer_ptr, st_id);
    }
    void texture_layer_mark_updated(int64_t layer_ptr) const {
        if (bound_ && texture_layer_mark_updated_) texture_layer_mark_updated_(layer_ptr);
    }
    void texture_layer_detach(int64_t layer_ptr) const {
        if (bound_ && texture_layer_detach_) texture_layer_detach_(layer_ptr);
    }
    bool texture_layer_copy_into_bitmap(int64_t layer_ptr, int64_t bitmap_handle) const {
        return bound_ && texture_layer_copy_into_bitmap_ &&
               texture_layer_copy_into_bitmap_(layer_ptr, bitmap_handle) != 0;
    }

    // Raw function pointers exposed for wiring into libartlet_gfx.so.
    using FnProbeGl = int32_t (*)(HwuiGlProbeResult*);
    using FnConfigureRenderer = int32_t (*)(int32_t);
    using FnCreateHostSurface = int32_t (*)(void*, int32_t, int32_t, HwuiFrameCallback,
                                            void*, void**, uint64_t*);
    using FnResizeHostSurface = int32_t (*)(uint64_t, int32_t, int32_t);
    using FnDestroyHostSurface = void (*)(uint64_t);
    using FnShutdownGl = void (*)();
    using FnGetStats = void (*)(HwuiStats*);
    using FnGetHostSurfaceWindow = void* (*)(uint64_t);
    using FnFindSurfaceIdByWindow = uint64_t (*)(const void*);
    using FnPublishHostSurfaceRgba = int32_t (*)(uint64_t, const uint8_t*, int32_t, int32_t, int32_t);
    using FnCreateJavaSurfaceFromId = void* (*)(void*, uint64_t);
    using FnGetNativeSurfacePtrForId = int64_t (*)(uint64_t, int64_t);
    using FnGetHostSurfaceSize = int32_t (*)(uint64_t, int32_t*, int32_t*);
    using FnIsHostSurfaceValid = int32_t (*)(uint64_t);
    using FnSetTextureSnapshotCb = void (*)(HwuiTextureSnapshotFn, void*);
    using FnCreateTextureLayer = int64_t (*)();
    using FnTextureLayerPrepare = int32_t (*)(int64_t, int32_t, int32_t, int32_t);
    using FnTextureLayerSetPtr = void (*)(int64_t, int64_t);
    using FnTextureLayerSetStId = void (*)(int64_t, uint64_t);
    using FnTextureLayerVoid = void (*)(int64_t);
    using FnTextureLayerCopyIntoBitmap = int32_t (*)(int64_t, int64_t);

    FnCreateHostSurface raw_create_host_surface() const { return create_host_surface_; }
    FnResizeHostSurface raw_resize_host_surface() const { return resize_host_surface_; }
    FnDestroyHostSurface raw_destroy_host_surface() const { return destroy_host_surface_; }
    FnGetHostSurfaceWindow raw_get_host_surface_window() const { return get_host_surface_window_; }
    FnFindSurfaceIdByWindow raw_find_surface_id_by_window() const { return find_surface_id_by_window_; }
    FnPublishHostSurfaceRgba raw_publish_host_surface_rgba() const { return publish_host_surface_rgba_; }
    FnCreateJavaSurfaceFromId raw_create_java_surface_from_id() const { return create_java_surface_from_id_; }
    FnGetNativeSurfacePtrForId raw_get_native_surface_ptr_for_id() const { return get_native_surface_ptr_for_id_; }
    FnGetHostSurfaceSize raw_get_host_surface_size() const { return get_host_surface_size_; }
    FnIsHostSurfaceValid raw_is_host_surface_valid() const { return is_host_surface_valid_; }

private:
    gfx::webview::Factory webview_ = nullptr;
    PrepareWindowGl prepare_window_gl_ = nullptr;
    SetEglCallback set_egl_ = nullptr;
    SetMetalCallback set_metal_ = nullptr;
    DrawWithAcquire draw_with_acquire_ = nullptr;
    DrawHardwareBuffer draw_hardware_buffer_ = nullptr;
    SetDmaBufCallback<void> set_dmabuf_ = nullptr;
    SetDmaBufCallback<int32_t> set_dmabuf_v2_ = nullptr;
    bool bound_ = false;
    uint32_t bridge_version_ = 0;
    FnProbeGl probe_gl_ = nullptr;
    FnConfigureRenderer configure_renderer_ = nullptr;
    FnCreateHostSurface create_host_surface_ = nullptr;
    FnResizeHostSurface resize_host_surface_ = nullptr;
    FnDestroyHostSurface destroy_host_surface_ = nullptr;
    FnShutdownGl shutdown_gl_ = nullptr;
    FnGetStats get_stats_ = nullptr;
    FnGetHostSurfaceWindow get_host_surface_window_ = nullptr;
    FnFindSurfaceIdByWindow find_surface_id_by_window_ = nullptr;
    FnPublishHostSurfaceRgba publish_host_surface_rgba_ = nullptr;
    FnCreateJavaSurfaceFromId create_java_surface_from_id_ = nullptr;
    FnGetNativeSurfacePtrForId get_native_surface_ptr_for_id_ = nullptr;
    FnGetHostSurfaceSize get_host_surface_size_ = nullptr;
    FnIsHostSurfaceValid is_host_surface_valid_ = nullptr;
    FnSetTextureSnapshotCb set_texture_snapshot_cb_ = nullptr;
    FnCreateTextureLayer create_texture_layer_ = nullptr;
    FnTextureLayerPrepare texture_layer_prepare_ = nullptr;
    FnTextureLayerSetPtr texture_layer_set_paint_ = nullptr;
    FnTextureLayerSetPtr texture_layer_set_transform_ = nullptr;
    FnTextureLayerSetStId texture_layer_set_st_id_ = nullptr;
    FnTextureLayerVoid texture_layer_mark_updated_ = nullptr;
    FnTextureLayerVoid texture_layer_detach_ = nullptr;
    FnTextureLayerCopyIntoBitmap texture_layer_copy_into_bitmap_ = nullptr;
};

}  // namespace artlet::runtime
