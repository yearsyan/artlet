#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "graphics/gfx_export.hpp"
#include "graphics/host_surface_registry.hpp"

namespace artlet::gfx {

using SurfaceTextureFrameAvailableCb = void (*)(uint64_t st_id, void* cb_ctx);
using SurfaceTextureReleaseCbCtxFn = void (*)(void* cb_ctx);

struct SurfaceTextureStats {
    uint64_t live_surface_textures = 0;
    uint64_t tex_image_updates = 0;
};

// Single process-wide SurfaceTexture backend (in libartlet_gfx.so).
// Supports BOTH:
//   1. GLES GL_TEXTURE_EXTERNAL_OES sampling (private GL_TEXTURE_2D -> EGLImageKHR ->
//      glEGLImageTargetTexture2DOES) with Android-exact Y-flip transform matrix;
//   2. Unmodified android.view.TextureView HWUI compositing via snapshot_latest_frame().
class ARTLET_GFX_API HostSurfaceTextureRegistry {
public:
    static HostSurfaceTextureRegistry& instance();

    uint64_t create(bool is_detached,
                    uint32_t tex_name,
                    SurfaceTextureFrameAvailableCb on_frame_cb,
                    void* cb_ctx,
                    SurfaceTextureReleaseCbCtxFn release_cb_ctx_fn);

    void set_default_buffer_size(uint64_t st_id, int32_t width, int32_t height);
    uint64_t producer_surface_id(uint64_t st_id) const;
    void* acquire_native_window(uint64_t st_id, void (*acquire)(void*)) const;

    // Latches latest produced frame and updates GL_TEXTURE_EXTERNAL_OES in current GLES context.
    // Returns 0 on success, negative errno on error.
    int32_t update_tex_image(uint64_t st_id);
    void release_tex_image(uint64_t st_id);
    int32_t detach_from_gl_context(uint64_t st_id);
    int32_t attach_to_gl_context(uint64_t st_id, uint32_t tex_name);

    void get_transform_matrix(uint64_t st_id, float out_mtx16[16]) const;
    int64_t get_timestamp(uint64_t st_id) const;
    int32_t get_dataspace(uint64_t st_id) const;

    void release(uint64_t st_id);
    bool is_released(uint64_t st_id) const;
    void destroy(uint64_t st_id);

    // Returns latest available or latched RGBA snapshot for HWUI TextureLayer / TextureView.
    std::shared_ptr<const FrameSnapshot> snapshot_frame(uint64_t st_id) const;

    SurfaceTextureStats stats() const;
    void reset_for_teardown();

private:
    HostSurfaceTextureRegistry() = default;

    struct Entry;

    std::shared_ptr<Entry> find_entry(uint64_t st_id) const;
    int32_t update_tex_image_op_locked(Entry& entry);
    void release_tex_image_op_locked(Entry& entry);

    static void on_producer_frame_trampoline(uint64_t surface_id,
                                             uint64_t owner_id,
                                             const std::shared_ptr<const FrameSnapshot>& frame,
                                             void* userdata);
    void on_producer_frame(uint64_t st_id, const std::shared_ptr<const FrameSnapshot>& frame);

    mutable std::mutex mu_;
    uint64_t next_id_ = 1;
    uint64_t tex_image_updates_ = 0;
    std::unordered_map<uint64_t, std::shared_ptr<Entry>> entries_;
};

}  // namespace artlet::gfx
