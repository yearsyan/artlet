#include "graphics/host_surface_texture.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "graphics/host_egl.hpp"
#include "graphics/gl_pixel_unpack.hpp"

namespace artlet::gfx {

namespace {

// Standard Android SurfaceTexture column-major 4x4 Y-flip matrix:
//   (u, v) -> (u, 1.0 - v)
// Matches top-left RGBA row-0 upload into GL_TEXTURE_2D sampled via OpenGL bottom-left UVs.
constexpr float kAndroidSurfaceTextureFlipY[16] = {
    1.0f,  0.0f, 0.0f, 0.0f,
    0.0f, -1.0f, 0.0f, 0.0f,
    0.0f,  0.0f, 1.0f, 0.0f,
    0.0f,  1.0f, 0.0f, 1.0f,
};

constexpr int32_t kDataSpaceSrgb = 0x08810000;  // HAL_DATASPACE_V0_SRGB

}  // namespace

struct HostSurfaceTextureRegistry::Entry {
    // Serializes GL/EGLImage lifecycle operations (update_tex_image, release_tex_image,
    // attach/detach, release). Lock order: always acquire op_mu BEFORE HostSurfaceTextureRegistry::mu_.
    std::mutex op_mu;

    uint64_t id = 0;
    uint64_t producer_surface_id = 0;
    bool attached = false;
    uint32_t external_tex_name = 0;
    void* attached_ctx = nullptr;

    uint32_t backing_tex_2d = 0;
    int32_t backing_w = 0;
    int32_t backing_h = 0;
    void* phys_egl_image = nullptr;

    int32_t default_w = 1;
    int32_t default_h = 1;
    int64_t timestamp_ns = 0;
    bool released = false;

    std::shared_ptr<const FrameSnapshot> latest_produced;
    std::shared_ptr<const FrameSnapshot> latched_frame;

    SurfaceTextureFrameAvailableCb on_frame_cb = nullptr;
    void* cb_ctx = nullptr;
    SurfaceTextureReleaseCbCtxFn release_cb_ctx_fn = nullptr;
};

HostSurfaceTextureRegistry& HostSurfaceTextureRegistry::instance() {
    static HostSurfaceTextureRegistry* s = new HostSurfaceTextureRegistry();
    return *s;
}

void HostSurfaceTextureRegistry::on_producer_frame_trampoline(
    uint64_t /*surface_id*/,
    uint64_t owner_id,
    const std::shared_ptr<const FrameSnapshot>& frame,
    void* /*userdata*/) {
    HostSurfaceTextureRegistry::instance().on_producer_frame(owner_id, frame);
}

void HostSurfaceTextureRegistry::on_producer_frame(
    uint64_t st_id,
    const std::shared_ptr<const FrameSnapshot>& frame) {
    SurfaceTextureFrameAvailableCb cb = nullptr;
    void* cb_ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(st_id);
        if (it == entries_.end() || !it->second || it->second->released) {
            return;
        }
        it->second->latest_produced = frame;
        cb = it->second->on_frame_cb;
        cb_ctx = it->second->cb_ctx;
    }
    if (cb) {
        cb(st_id, cb_ctx);
    }
}

uint64_t HostSurfaceTextureRegistry::create(bool is_detached,
                                            uint32_t tex_name,
                                            SurfaceTextureFrameAvailableCb on_frame_cb,
                                            void* cb_ctx,
                                            SurfaceTextureReleaseCbCtxFn release_cb_ctx_fn) {
    auto entry = std::make_shared<Entry>();
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        id = next_id_++;
        entry->id = id;
        entry->attached = !is_detached;
        entry->external_tex_name = is_detached ? 0u : tex_name;
        entry->on_frame_cb = on_frame_cb;
        entry->cb_ctx = cb_ctx;
        entry->release_cb_ctx_fn = release_cb_ctx_fn;
        entries_.emplace(id, entry);
    }

    const uint64_t surf_id = HostSurfaceRegistry::instance().create_child_surface(
        1, 1, ChildSurfaceKind::SurfaceTextureProducer, id, &on_producer_frame_trampoline, nullptr);
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(id);
        if (it != entries_.end() && it->second) {
            it->second->producer_surface_id = surf_id;
        }
    }
    return id;
}

void HostSurfaceTextureRegistry::set_default_buffer_size(uint64_t st_id,
                                                         int32_t width,
                                                         int32_t height) {
    const int32_t w = std::max<int32_t>(1, width);
    const int32_t h = std::max<int32_t>(1, height);
    uint64_t surf_id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(st_id);
        if (it == entries_.end() || !it->second || it->second->released) return;
        it->second->default_w = w;
        it->second->default_h = h;
        surf_id = it->second->producer_surface_id;
    }
    if (surf_id != 0) {
        HostSurfaceRegistry::instance().resize_child_surface(surf_id, w, h);
    }
}

uint64_t HostSurfaceTextureRegistry::producer_surface_id(uint64_t st_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(st_id);
    if (it == entries_.end() || !it->second || it->second->released) return 0;
    return it->second->producer_surface_id;
}

void* HostSurfaceTextureRegistry::acquire_native_window(uint64_t id, void (*acquire)(void*)) const {
    auto entry = find_entry(id);
    if (!entry) return nullptr;
    // Hold the producer alive across lookup and ANativeWindow_acquire.
    std::lock_guard guard(entry->op_mu);
    void* window = HostSurfaceRegistry::instance().get_window_for_surface(producer_surface_id(id));
    if (window) acquire(window);
    return window;
}

std::shared_ptr<HostSurfaceTextureRegistry::Entry> HostSurfaceTextureRegistry::find_entry(
    uint64_t st_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(st_id);
    return (it != entries_.end()) ? it->second : nullptr;
}

int32_t HostSurfaceTextureRegistry::update_tex_image(uint64_t st_id) {
    auto entry = find_entry(st_id);
    if (!entry) return -EINVAL;
    std::lock_guard<std::mutex> op_lock(entry->op_mu);
    return update_tex_image_op_locked(*entry);
}

int32_t HostSurfaceTextureRegistry::update_tex_image_op_locked(Entry& e) {
    std::shared_ptr<const FrameSnapshot> frame;
    uint32_t ext_tex = 0;
    uint32_t backing_tex = 0;
    int32_t backing_w = 0;
    int32_t backing_h = 0;
    void* phys_img = nullptr;
    void* prev_ctx = nullptr;

    void* cur_ctx = HostEglLayer::instance().current_logical_context();
    const int32_t client_ver = HostEglLayer::instance().current_context_client_version();

    {
        std::lock_guard<std::mutex> lock(mu_);
        if (e.released || !e.attached || !cur_ctx || (e.attached_ctx && e.attached_ctx != cur_ctx)) {
            return -EINVAL;
        }
        // The first update establishes EGL ownership even if the queue is empty.
        if (!e.attached_ctx) e.attached_ctx = cur_ctx;
        frame = e.latest_produced;
        // Each producer submission owns a distinct immutable snapshot. A second
        // update before the next submission need not upload the same pixels again.
        if (frame && frame == e.latched_frame) return 0;
        ext_tex = e.external_tex_name;
        backing_tex = e.backing_tex_2d;
        backing_w = e.backing_w;
        backing_h = e.backing_h;
        phys_img = e.phys_egl_image;
        prev_ctx = e.attached_ctx;
    }

    if (!frame || frame->rgba.empty() || frame->width <= 0 || frame->height <= 0) {
        return 0;  // No frame produced yet; legal no-op per Android SurfaceTexture.
    }

    const auto& gl = HostGlesDispatch::instance().core();
#if defined(__APPLE__)
    const bool direct = HostGlesDispatch::emulate_external_texture();
#else
    constexpr bool direct = false;
#endif
    if (!gl.getIntegerv || !gl.pixelStorei || !gl.genTextures || !gl.bindTexture ||
        !gl.texImage2D || !gl.texSubImage2D || !gl.texParameteri ||
        (!direct && !gl.eglImageTargetTexture2DOES)) {
        return -ENOSYS;
    }
    if (direct && !ext_tex) return -EINVAL;

    // Save consumer GLES texture & unpack state cleanly.
    ScopedRgbaUnpack unpack(gl, client_ver);
    GLint prev_tex_2d = 0, prev_tex_ext = 0;
    gl.getIntegerv(kGlTextureBinding2D, &prev_tex_2d);
    if (!direct) gl.getIntegerv(kGlTextureBindingExternalOes, &prev_tex_ext);

    const bool need_recreate_image =
        (!direct && (!backing_tex || !phys_img)) || prev_ctx != cur_ctx ||
        backing_w != frame->width || backing_h != frame->height;

    if (need_recreate_image) {
        if (phys_img) {
            HostEglLayer::instance().destroy_physical_image(phys_img);
            phys_img = nullptr;
        }
        if (backing_tex != 0 && prev_ctx == cur_ctx && gl.deleteTextures) {
            gl.deleteTextures(1, &backing_tex);
        }
        backing_tex = 0;
        // On Metal the application owns the texture name. Never put it in
        // backing_tex_2d, which this registry deletes on detach/release.
        if (!direct) gl.genTextures(1, &backing_tex);
        gl.bindTexture(kGlTexture2D, direct ? ext_tex : backing_tex);
        gl.texParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GLint>(kGlLinear));
        gl.texParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GLint>(kGlLinear));
        gl.texParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GLint>(kGlClampToEdge));
        gl.texParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GLint>(kGlClampToEdge));
        gl.texImage2D(kGlTexture2D, 0, static_cast<GLint>(kGlRgba), frame->width, frame->height, 0,
                      kGlRgba, kGlUnsignedByte, frame->rgba.data());
        if (!direct) {
            phys_img = HostEglLayer::instance().create_physical_gl_texture_image(backing_tex);
        }
        backing_w = frame->width;
        backing_h = frame->height;
    } else {
        gl.bindTexture(kGlTexture2D, direct ? ext_tex : backing_tex);
        gl.texSubImage2D(kGlTexture2D, 0, 0, 0, frame->width, frame->height, kGlRgba,
                         kGlUnsignedByte, frame->rgba.data());
    }

    if (phys_img && ext_tex != 0) {
        gl.bindTexture(kGlTextureExternalOes, ext_tex);
        gl.eglImageTargetTexture2DOES(kGlTextureExternalOes, phys_img);
        gl.texParameteri(kGlTextureExternalOes, kGlTextureMinFilter, static_cast<GLint>(kGlLinear));
        gl.texParameteri(kGlTextureExternalOes, kGlTextureMagFilter, static_cast<GLint>(kGlLinear));
        gl.texParameteri(kGlTextureExternalOes, kGlTextureWrapS, static_cast<GLint>(kGlClampToEdge));
        gl.texParameteri(kGlTextureExternalOes, kGlTextureWrapT, static_cast<GLint>(kGlClampToEdge));
    }

    // Restore consumer GLES state cleanly.
    gl.bindTexture(kGlTexture2D, static_cast<GLuint>(prev_tex_2d));
    if (!direct) gl.bindTexture(kGlTextureExternalOes, static_cast<GLuint>(prev_tex_ext));

    {
        std::lock_guard<std::mutex> lock(mu_);
        // Because op_mu is held continuously across this call, e.released cannot have become true.
        e.backing_tex_2d = backing_tex;
        e.backing_w = backing_w;
        e.backing_h = backing_h;
        e.phys_egl_image = phys_img;
        if (direct || phys_img) {
            e.latched_frame = frame;
            e.timestamp_ns = frame->timestamp_ns;
        }
        ++tex_image_updates_;
    }

    return (direct || phys_img) ? 0 : -EIO;
}

void HostSurfaceTextureRegistry::release_tex_image_op_locked(Entry& e) {
    void* phys_img = nullptr;
    uint32_t backing_tex = 0;
    void* prev_ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        phys_img = e.phys_egl_image;
        backing_tex = e.backing_tex_2d;
        prev_ctx = e.attached_ctx;
        e.phys_egl_image = nullptr;
        e.backing_tex_2d = 0;
        e.backing_w = 0;
        e.backing_h = 0;
        e.latched_frame.reset();
    }
    if (phys_img) {
        HostEglLayer::instance().destroy_physical_image(phys_img);
    }
    if (backing_tex != 0 && prev_ctx != nullptr &&
        prev_ctx == HostEglLayer::instance().current_logical_context()) {
        if (auto* del = HostGlesDispatch::instance().core().deleteTextures) {
            del(1, &backing_tex);
        }
    }
}

void HostSurfaceTextureRegistry::release_tex_image(uint64_t st_id) {
    auto entry = find_entry(st_id);
    if (!entry) return;
    std::lock_guard<std::mutex> op_lock(entry->op_mu);
    release_tex_image_op_locked(*entry);
}

int32_t HostSurfaceTextureRegistry::detach_from_gl_context(uint64_t st_id) {
    auto entry = find_entry(st_id);
    if (!entry) return -EINVAL;
    void* cur_ctx = HostEglLayer::instance().current_logical_context();
    std::lock_guard<std::mutex> op_lock(entry->op_mu);
    // SurfaceTexture(0) can be detached before any GL thread has claimed it.
    // Once claimed, only the owning context may detach the texture.
    if (!entry->attached ||
        (entry->attached_ctx && entry->attached_ctx != cur_ctx)) return -EINVAL;
    release_tex_image_op_locked(*entry);
    std::lock_guard<std::mutex> lock(mu_);
    if (entry->released) {
        return -EINVAL;
    }
    entry->attached = false;
    entry->external_tex_name = 0;
    entry->attached_ctx = nullptr;
    return 0;
}

int32_t HostSurfaceTextureRegistry::attach_to_gl_context(uint64_t st_id, uint32_t tex_name) {
    auto entry = find_entry(st_id);
    if (!entry) return -EINVAL;
    void* cur_ctx = HostEglLayer::instance().current_logical_context();
    std::lock_guard<std::mutex> op_lock(entry->op_mu);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (entry->released || entry->attached || !cur_ctx || !tex_name) {
            return -EINVAL;
        }
        entry->attached = true;
        entry->external_tex_name = tex_name;
        entry->attached_ctx = cur_ctx;
    }
    // If a frame was already latched/produced, bind it onto the newly attached OES texture.
    const auto status = update_tex_image_op_locked(*entry);
    if (status != 0) {
        release_tex_image_op_locked(*entry);
        std::lock_guard lock(mu_);
        entry->attached = false;
        entry->external_tex_name = 0;
        entry->attached_ctx = nullptr;
    }
    return status;
}

void HostSurfaceTextureRegistry::get_transform_matrix(uint64_t /*st_id*/,
                                                      float out_mtx16[16]) const {
    if (!out_mtx16) return;
    std::memcpy(out_mtx16, kAndroidSurfaceTextureFlipY, sizeof(kAndroidSurfaceTextureFlipY));
}

int64_t HostSurfaceTextureRegistry::get_timestamp(uint64_t st_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(st_id);
    if (it == entries_.end() || !it->second) return 0;
    return it->second->timestamp_ns;
}

int32_t HostSurfaceTextureRegistry::get_dataspace(uint64_t /*st_id*/) const {
    return kDataSpaceSrgb;
}

void HostSurfaceTextureRegistry::release(uint64_t st_id) {
    auto entry = find_entry(st_id);
    if (!entry) return;
    uint64_t surf_id = 0;
    void* phys_img = nullptr;
    uint32_t backing_tex = 0;
    void* prev_ctx = nullptr;
    SurfaceTextureReleaseCbCtxFn rel_fn = nullptr;
    void* cb_ctx = nullptr;
    {
        std::lock_guard<std::mutex> op_lock(entry->op_mu);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (entry->released) return;
            entry->released = true;
            entry->attached = false;
            surf_id = entry->producer_surface_id;
            entry->producer_surface_id = 0;
            phys_img = entry->phys_egl_image;
            entry->phys_egl_image = nullptr;
            backing_tex = entry->backing_tex_2d;
            entry->backing_tex_2d = 0;
            entry->backing_w = 0;
            entry->backing_h = 0;
            prev_ctx = entry->attached_ctx;
            entry->attached_ctx = nullptr;
            entry->on_frame_cb = nullptr;
            rel_fn = entry->release_cb_ctx_fn;
            cb_ctx = entry->cb_ctx;
            entry->release_cb_ctx_fn = nullptr;
            entry->cb_ctx = nullptr;
            entry->latest_produced.reset();
            entry->latched_frame.reset();
        }
        if (phys_img) {
            HostEglLayer::instance().destroy_physical_image(phys_img);
        }
        if (backing_tex != 0 && prev_ctx != nullptr &&
            prev_ctx == HostEglLayer::instance().current_logical_context()) {
            if (auto* del = HostGlesDispatch::instance().core().deleteTextures) {
                del(1, &backing_tex);
            }
        }
    }
    // Destroy child surface and JNI callback context outside op_mu to keep lock order acyclic.
    if (surf_id != 0) {
        HostSurfaceRegistry::instance().destroy_child_surface(surf_id);
    }
    if (rel_fn && cb_ctx) {
        rel_fn(cb_ctx);
    }
}

bool HostSurfaceTextureRegistry::is_released(uint64_t st_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(st_id);
    return it == entries_.end() || !it->second || it->second->released;
}

void HostSurfaceTextureRegistry::destroy(uint64_t st_id) {
    release(st_id);
    std::lock_guard<std::mutex> lock(mu_);
    entries_.erase(st_id);
}

std::shared_ptr<const FrameSnapshot> HostSurfaceTextureRegistry::snapshot_frame(
    uint64_t st_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(st_id);
    if (it == entries_.end() || !it->second || it->second->released) {
        return nullptr;
    }
    if (it->second->latest_produced) {
        return it->second->latest_produced;
    }
    return it->second->latched_frame;
}

SurfaceTextureStats HostSurfaceTextureRegistry::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    SurfaceTextureStats st{};
    for (const auto& [_, e] : entries_) {
        if (e && !e->released) ++st.live_surface_textures;
    }
    st.tex_image_updates = tex_image_updates_;
    return st;
}

void HostSurfaceTextureRegistry::reset_for_teardown() {
    std::vector<uint64_t> ids;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [id, _] : entries_) {
            ids.push_back(id);
        }
    }
    for (uint64_t id : ids) {
        destroy(id);
    }
}

}  // namespace artlet::gfx
