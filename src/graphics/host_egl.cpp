#include "graphics/host_egl.hpp"

#if defined(__linux__)
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

#include <algorithm>
#include <bit>
#include <chrono>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <thread>

#include "graphics/host_gles_dispatch.hpp"
#include "graphics/physical_egl.hpp"
#include "graphics/hardware_buffer.hpp"
#include "graphics/host_surface_registry.hpp"
#include "platform/startup_trace.hpp"

namespace artlet::gfx {

namespace {

constexpr uintptr_t kDefaultDisplayHandle = 0x00010001u;
constexpr uintptr_t kConfigHandleMask = 0x10000000u;
constexpr uintptr_t kContextHandleMask = 0x20000000u;
constexpr uintptr_t kSurfaceHandleMask = 0x30000000u;
constexpr uintptr_t kImageHandleMask = 0x40000000u;
constexpr uintptr_t kSyncHandleMask = 0x50000000u;

constexpr int32_t kWindowFormatRgba8888 = 1;
constexpr int32_t kWindowFormatRgbx8888 = 2;
constexpr EGLint kRobustAccessExt = 0x30bf;
constexpr EGLint kRobustAccessCore = 0x31b2;
constexpr EGLint kResetStrategyExt = 0x3138;
constexpr EGLint kResetStrategyCore = 0x31bd;
constexpr EGLint kNoResetNotification = 0x31be;
constexpr EGLint kLoseContextOnReset = 0x31bf;

// Some EGL 1.5 drivers accept the core robustness tokens only for desktop GL.
// A dispatch stub for glGetGraphicsResetStatus says nothing about GLES support.
bool supports_core_robustness(const PhysEglFns& egl, EGLDisplay display, EGLConfig config) {
    const auto& gl = HostGlesDispatch::instance().core();
    if (!gl.getIntegerv || !gl.getError || !egl.queryAPI) return false;
    const auto api = egl.queryAPI();
    if (api != kEglOpenglEsApi && !egl.bindAPI(kEglOpenglEsApi)) return false;
    const auto previous = egl.getCurrentContext();
    const auto previous_display = egl.getCurrentDisplay();
    const auto draw = egl.getCurrentSurface(kEglDraw);
    const auto read = egl.getCurrentSurface(kEglRead);
    constexpr EGLint attrs[] = {kEglContextClientVersion, 2, kRobustAccessCore, kEglTrue,
                                kResetStrategyCore, kLoseContextOnReset, kEglNone};
    constexpr EGLint size[] = {kEglWidth, 1, kEglHeight, 1, kEglNone};
    auto ctx = egl.createContext(display, config, nullptr, attrs);
    auto pb = ctx ? egl.createPbufferSurface(display, config, size) : nullptr;
    bool supported = false;
    if (pb && egl.makeCurrent(display, pb, pb, ctx)) {
        GLint strategy = 0;
        gl.getIntegerv(0x8256 /* GL_RESET_NOTIFICATION_STRATEGY */, &strategy);
        supported = gl.getError() == kGlNoError && strategy == 0x8252 /* GL_LOSE_CONTEXT_ON_RESET */;
        if (!egl.makeCurrent(previous ? previous_display : display, draw, read, previous)) {
            egl.makeCurrent(display, nullptr, nullptr, nullptr);
            supported = false;
        }
    }
    if (pb) egl.destroySurface(display, pb);
    if (ctx) egl.destroyContext(display, ctx);
    if (api != kEglOpenglEsApi && !egl.bindAPI(api)) supported = false;
    egl.getError();
    return supported;
}

bool has_extension(const char* list, std::string_view name) {
    std::string_view rest = list ? list : "";
    while (!rest.empty()) {
        const auto end = rest.find(' ');
        if (rest.substr(0, end) == name) return true;
        if (end == rest.npos) break;
        rest.remove_prefix(end + 1);
    }
    return false;
}

#if defined(__APPLE__)
template <class Copy>
bool read_pack_buffer(const HostGlesDispatch::CoreFns& gl, int w, int h, Copy copy) {
    const auto bytes = static_cast<GLsizeiptr>(w) * h * 4;
    // A client-memory read on ANGLE Metal can wait for work from another
    // context while holding the share-group lock. Queue the copy on the GPU
    // first, then finish our own commands before mapping the result.
    if (!gl.genBuffers || !gl.deleteBuffers || !gl.bindBuffer || !gl.bufferData ||
        !gl.mapBufferRange || !gl.unmapBuffer || !gl.finish) return false;
    constexpr GLenum kGlStreamRead = 0x88E1;
    constexpr GLbitfield kGlMapReadBit = 0x0001;
    GLuint pbo = 0;
    gl.genBuffers(1, &pbo);
    if (!pbo) return false;
    gl.bindBuffer(kGlPixelPackBuffer, pbo);
    gl.bufferData(kGlPixelPackBuffer, bytes, nullptr, kGlStreamRead);
    gl.readPixels(0, 0, w, h, kGlRgba, kGlUnsignedByte, nullptr);
    gl.finish();
    const auto* mapped = static_cast<const uint8_t*>(
        gl.mapBufferRange(kGlPixelPackBuffer, 0, bytes, kGlMapReadBit));
    if (mapped) copy(mapped);
    const bool ok = mapped && gl.unmapBuffer(kGlPixelPackBuffer);
    gl.bindBuffer(kGlPixelPackBuffer, 0);
    gl.deleteBuffers(1, &pbo);
    return ok;
}
#endif

bool read_window_pixels(const HostGlesDispatch::CoreFns& gl, [[maybe_unused]] bool es3,
                        int32_t w, int32_t h, bool opaque_alpha, std::vector<uint8_t>& top_down) {
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    auto copy = [&](const uint8_t* pixels) {
        // Flip Y from OpenGL bottom-up origin to Android top-down RGBA.
        for (int32_t y = 0; y < h; ++y) {
            const uint8_t* src_row = pixels + static_cast<size_t>(h - 1 - y) * row_bytes;
            uint8_t* dst_row = top_down.data() + static_cast<size_t>(y) * row_bytes;
            if (!opaque_alpha) {
                std::memcpy(dst_row, src_row, row_bytes);
                continue;
            }
            // Fuse the RGBX alpha fixup into the row copy. Small memcpy calls
            // let the compiler vectorize even for unaligned mapped buffers.
            constexpr uint32_t alpha = std::endian::native == std::endian::little
                                           ? 0xff000000u : 0x000000ffu;
            for (size_t offset = 0; offset < row_bytes; offset += 4) {
                uint32_t pixel;
                std::memcpy(&pixel, src_row + offset, sizeof(pixel));
                pixel |= alpha;
                std::memcpy(dst_row + offset, &pixel, sizeof(pixel));
            }
        }
    };

#if defined(__APPLE__)
    if (es3) return read_pack_buffer(gl, w, h, copy);
    // ES2 fallback needs a completed resolve before reading a multisampled Pbuffer.
    if (gl.finish) gl.finish();
#endif
    std::vector<uint8_t> raw(top_down.size());
    gl.readPixels(0, 0, w, h, kGlRgba, kGlUnsignedByte, raw.data());
    copy(raw.data());
    return true;
}

bool read_guest_window(const HostGlesDispatch::CoreFns& gl, int client_ver, int w, int h,
                       bool opaque_alpha, std::vector<uint8_t>& top_down) {
    // Save GL framebuffer & pixel-pack state cleanly (ES2 vs ES3 aware).
    bool is_es3 = client_ver >= 3;
    // Mesa and ANGLE can return ES3 for an ES2 request. Use the actual
    // version both for the pack-buffer path and for saving guest GL state.
    if (!is_es3 && gl.getString) {
        constexpr GLenum kGlVersion = 0x1F02;
        const auto* version = reinterpret_cast<const char*>(gl.getString(kGlVersion));
        is_es3 = version && std::strncmp(version, "OpenGL ES 3.", 12) == 0;
    }
    GLint prev_draw_fbo = 0;
    GLint prev_read_fbo = 0;
    GLint prev_default_read_buf = static_cast<GLint>(kGlBack);
    GLint prev_pack_pbo = 0;
    GLint prev_pack_align = 4;
    GLint prev_pack_row_len = 0;
    GLint prev_pack_skip_rows = 0;
    GLint prev_pack_skip_pixels = 0;

    if (is_es3) {
        gl.getIntegerv(kGlDrawFramebufferBinding, &prev_draw_fbo);
        gl.getIntegerv(kGlReadFramebufferBinding, &prev_read_fbo);
        gl.getIntegerv(kGlPixelPackBufferBinding, &prev_pack_pbo);
        gl.getIntegerv(kGlPackRowLength, &prev_pack_row_len);
        gl.getIntegerv(kGlPackSkipRows, &prev_pack_skip_rows);
        gl.getIntegerv(kGlPackSkipPixels, &prev_pack_skip_pixels);
    } else {
        gl.getIntegerv(kGlFramebufferBinding, &prev_draw_fbo);
        prev_read_fbo = prev_draw_fbo;
    }
    gl.getIntegerv(kGlPackAlignment, &prev_pack_align);

    if (is_es3) {
        if (prev_read_fbo != 0) gl.bindFramebuffer(kGlReadFramebuffer, 0);
        // GL_READ_BUFFER is per-FBO state in ES 3.0; save and restore default FBO 0's own value
        // while FBO 0 is bound so neither FBO 0 nor a custom FBO's read buffer is clobbered.
        // Mesa Pbuffers can report GL_FRONT, which GLES cannot set explicitly.
        // Only override GL_NONE. Leave an already readable buffer selected.
        gl.getIntegerv(kGlReadBuffer, &prev_default_read_buf);
        if (gl.readBuffer && prev_default_read_buf == 0) {
            gl.readBuffer(kGlBack);
        }
        if (gl.bindBuffer && prev_pack_pbo != 0) gl.bindBuffer(kGlPixelPackBuffer, 0);
        if (prev_pack_row_len != 0) gl.pixelStorei(kGlPackRowLength, 0);
        if (prev_pack_skip_rows != 0) gl.pixelStorei(kGlPackSkipRows, 0);
        if (prev_pack_skip_pixels != 0) gl.pixelStorei(kGlPackSkipPixels, 0);
    } else {
        if (prev_draw_fbo != 0) gl.bindFramebuffer(kGlFramebuffer, 0);
    }
    if (prev_pack_align != 4) gl.pixelStorei(kGlPackAlignment, 4);

    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    top_down.resize(row_bytes * static_cast<size_t>(h));
    const bool read_ok = read_window_pixels(gl, is_es3, w, h, opaque_alpha, top_down);

    // Restore saved GL state in exact reverse order.
    if (prev_pack_align != 4) gl.pixelStorei(kGlPackAlignment, prev_pack_align);
    if (is_es3) {
        if (prev_pack_skip_pixels != 0) gl.pixelStorei(kGlPackSkipPixels, prev_pack_skip_pixels);
        if (prev_pack_skip_rows != 0) gl.pixelStorei(kGlPackSkipRows, prev_pack_skip_rows);
        if (prev_pack_row_len != 0) gl.pixelStorei(kGlPackRowLength, prev_pack_row_len);
        if (gl.bindBuffer && prev_pack_pbo != 0) {
            gl.bindBuffer(kGlPixelPackBuffer, static_cast<GLuint>(prev_pack_pbo));
        }
        if (gl.readBuffer && prev_default_read_buf == 0) {
            gl.readBuffer(static_cast<GLenum>(prev_default_read_buf));
        }
        if (prev_read_fbo != 0) {
            gl.bindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(prev_read_fbo));
        }
    } else {
        if (prev_draw_fbo != 0) {
            gl.bindFramebuffer(kGlFramebuffer, static_cast<GLuint>(prev_draw_fbo));
        }
    }
    return read_ok;
}

}  // namespace

struct HostEglLayer::VirtualConfig {
    EGLConfig logical_handle = nullptr;
    void* phys_config = nullptr;
    EGLint config_id = 0;
    EGLint red_size = 0;
    EGLint green_size = 0;
    EGLint blue_size = 0;
    EGLint alpha_size = 0;
    EGLint buffer_size = 0;
    EGLint depth_size = 0;
    EGLint stencil_size = 0;
    EGLint sample_buffers = 0;
    EGLint samples = 0;
    EGLint surface_type = 0;
    EGLint renderable_type = 0;
    EGLint conformant = 0;
    EGLint caveat = kEglNone;
    EGLint color_buffer_type = kEglRgbBuffer;
    EGLint level = 0;
    EGLint max_pbuffer_w = 4096;
    EGLint max_pbuffer_h = 4096;
    EGLint max_pbuffer_px = 4096 * 4096;
    EGLint native_visual_id = kWindowFormatRgba8888;
    EGLint native_visual_type = 0;
    EGLint native_renderable = kEglFalse;
    EGLint transparent_type = kEglNone;
    EGLint bind_rgb = kEglFalse;
    EGLint bind_rgba = kEglFalse;
    EGLint luminance_size = 0;
    EGLint alpha_mask_size = 0;
    EGLint min_swap_interval = 0;
    EGLint max_swap_interval = 4;
};

struct HostEglLayer::DisplayRecord {
    EGLDisplay handle = reinterpret_cast<EGLDisplay>(kDefaultDisplayHandle);
    int32_t init_count = 0;
};

struct HostEglLayer::ContextRecord {
#ifdef __APPLE__
    std::vector<GLenum> saved_errors;
#endif
    EGLint reset_strategy = kNoResetNotification;
    EGLContext handle = nullptr;
    void* phys_ctx = nullptr;
    EGLConfig config = nullptr;
    EGLint config_id = 0;
    EGLint client_version = 2;
    EGLenum client_api = kEglOpenglEsApi;
    bool prefer_pixels = false;
    bool driver_checked = false;
    GlesWorkarounds rules;
    uint32_t bound_threads = 0;
    bool pending_destroy = false;
};

struct HostEglLayer::SurfaceRecord {
    ~SurfaceRecord() {
        if (host_surface_id) HostSurfaceRegistry::instance().replace_producer(host_surface_id, this, nullptr);
    }

    EGLSurface handle = nullptr;
    void* phys_pbuffer = nullptr;
    void* phys_config = nullptr;
    EGLConfig config = nullptr;
    EGLint config_id = 0;
    bool is_window = false;
    bool opaque_alpha = false;
    uint64_t host_surface_id = 0;
    void* native_window = nullptr;
    int32_t width = 1;
    int32_t height = 1;
    EGLint swap_interval = 1;
    EGLint swap_behavior = kEglBufferDestroyed;
    EGLint gl_colorspace = kEglGlColorspaceLinear;
    int64_t presentation_time_ns = 0;
    std::shared_ptr<SwapState> pacing;
    std::shared_ptr<GlesFrameCopier> copier;
    uint32_t bound_count = 0;
    bool pending_destroy = false;
};

struct HostEglLayer::ThreadEglState {
#ifdef __APPLE__
    ContextRecord* bound = nullptr;  // Kept alive by bound_threads.
#endif
    GlesWorkarounds rules;
    EGLint last_error = kEglSuccess;
    EGLenum bound_api = kEglOpenglEsApi;
    EGLDisplay current_display = nullptr;
    EGLContext current_context = nullptr;
    EGLSurface current_draw = nullptr;
    EGLSurface current_read = nullptr;
};

HostEglLayer& HostEglLayer::instance() {
    static HostEglLayer* s = new HostEglLayer();
    return *s;
}

HostEglLayer::ThreadEglState& HostEglLayer::tls() {
    thread_local ThreadEglState state;
    return state;
}

EGLBoolean HostEglLayer::set_error(EGLint err, EGLBoolean ret) {
    tls().last_error = err;
    return ret;
}

void HostEglLayer::set_required_gles(int version) {
    std::lock_guard lock(mu_);
    required_gles_ = version;
}

bool HostEglLayer::ensure_physical_display_locked() {
    if (phys_ready_) return true;
    if (phys_loaded_ && !phys_ready_) return false;
    phys_loaded_ = true;

#if defined(__linux__) || defined(__APPLE__)
    if (!HostGlesDispatch::instance().ensure_loaded(nullptr)) {
        return false;
    }
    void* egl_lib = HostGlesDispatch::instance().egl_lib_handle();
    if (!egl_lib) return false;

    fns_ = std::make_unique<PhysEglFns>();
    auto load_egl = [&](const char* name, auto* out) -> bool {
        void* sym = dlsym(egl_lib, name);
        if (!sym && fns_->getProcAddress) {
            sym = reinterpret_cast<void*>(fns_->getProcAddress(name));
        }
        *out = reinterpret_cast<std::decay_t<decltype(*out)>>(sym);
        return sym != nullptr;
    };

    if (!load_egl("eglGetProcAddress", &fns_->getProcAddress) ||
        !load_egl("eglQueryString", &fns_->queryString) ||
        !load_egl("eglGetDisplay", &fns_->getDisplay) ||
        !load_egl("eglInitialize", &fns_->initialize) ||
        !load_egl("eglBindAPI", &fns_->bindAPI) ||
        !load_egl("eglGetConfigs", &fns_->getConfigs) ||
        !load_egl("eglGetConfigAttrib", &fns_->getConfigAttrib) ||
        !load_egl("eglCreatePbufferSurface", &fns_->createPbufferSurface) ||
        !load_egl("eglDestroySurface", &fns_->destroySurface) ||
        !load_egl("eglCreateContext", &fns_->createContext) ||
        !load_egl("eglDestroyContext", &fns_->destroyContext) ||
        !load_egl("eglMakeCurrent", &fns_->makeCurrent) ||
        !load_egl("eglGetCurrentDisplay", &fns_->getCurrentDisplay) ||
        !load_egl("eglGetCurrentContext", &fns_->getCurrentContext) ||
        !load_egl("eglGetCurrentSurface", &fns_->getCurrentSurface) ||
        !load_egl("eglReleaseThread", &fns_->releaseThread) ||
        !load_egl("eglWaitClient", &fns_->waitClient) ||
        !load_egl("eglGetError", &fns_->getError)) {
        return false;
    }

    load_egl("eglQueryAPI", &fns_->queryAPI);
    load_egl("eglGetPlatformDisplayEXT", &fns_->getPlatformDisplayEXT);
    load_egl("eglBindTexImage", &fns_->bindTexImage);
    load_egl("eglReleaseTexImage", &fns_->releaseTexImage);
    load_egl("eglCreateImageKHR", &fns_->createImageKHR);
    load_egl("eglDestroyImageKHR", &fns_->destroyImageKHR);
    load_egl("eglCreateSyncKHR", &fns_->createSyncKHR);
    load_egl("eglDestroySyncKHR", &fns_->destroySyncKHR);
    load_egl("eglClientWaitSyncKHR", &fns_->clientWaitSyncKHR);
    load_egl("eglGetSyncAttribKHR", &fns_->getSyncAttribKHR);
    load_egl("eglWaitSyncKHR", &fns_->waitSyncKHR);

#if defined(__APPLE__)
    if (fns_->getPlatformDisplayEXT) {
        // Metal exposes ES 3.0. ANGLE over a local Vulkan ICD can provide
        // ES 3.1 for guest pbuffers without changing HWUI's Metal display.
        const bool vulkan = GraphicsPolicy::instance().use_angle_vulkan(required_gles_);
        if (vulkan && !std::getenv("VK_DRIVER_FILES") && !std::getenv("VK_ICD_FILENAMES")) {
            // Homebrew's ICD directory isn't searched by every bundled Vulkan loader.
            constexpr auto icd = "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json";
            if (std::filesystem::exists(icd)) setenv("VK_DRIVER_FILES", icd, 0);
        }
        if (vulkan)
            std::fprintf(stderr, "[Artlet][EGL] guest ANGLE Vulkan, required GLES=0x%x\n", required_gles_);
        const EGLint attrs[] = {kPlatformTypeAngle,
                                vulkan ? kPlatformTypeVulkanAngle : kPlatformTypeMetalAngle, kEglNone};
        phys_display_ = fns_->getPlatformDisplayEXT(kPlatformAngle, nullptr, attrs);
    }
#endif
    const char* client_exts = fns_->queryString(nullptr, kEglExtensions);
    if (!phys_display_ && client_exts && std::strstr(client_exts, "EGL_MESA_platform_surfaceless") &&
        fns_->getPlatformDisplayEXT) {
        phys_display_ =
            fns_->getPlatformDisplayEXT(kEglPlatformSurfacelessMesa, nullptr, nullptr);
    }
    if (!phys_display_) {
        phys_display_ = fns_->getDisplay(nullptr);
    }
    if (!phys_display_) {
        return false;
    }

    EGLint maj = 0, min = 0;
    if (!fns_->initialize(phys_display_, &maj, &min)) {
        phys_display_ = nullptr;
        return false;
    }
    phys_major_ = maj > 0 ? maj : 1;
    phys_minor_ = min >= 0 ? min : 5;
    if (const char* v = fns_->queryString(phys_display_, kEglVendor)) phys_vendor_ = v;
    if (const char* v = fns_->queryString(phys_display_, kEglVersion)) phys_version_ = v;

    std::string exts =
        "EGL_KHR_create_context EGL_KHR_surfaceless_context EGL_KHR_config_attribs "
        "EGL_KHR_no_config_context EGL_ANDROID_presentation_time EGL_ANDROID_recordable "
        "EGL_ANDROID_framebuffer_target EGL_KHR_swap_buffers_with_damage "
        "EGL_EXT_swap_buffers_with_damage EGL_KHR_partial_update";
    // Android clients use EXT tokens. EGL 1.5 promoted both attributes
    // with different token values, including on ANGLE's Metal backend.
    load_virtual_configs_locked();
    const auto* physical = fns_->queryString(phys_display_, kEglExtensions);
    no_config_context_ = has_extension(physical, "EGL_KHR_no_config_context");
    if (has_extension(physical, "EGL_EXT_create_context_robustness")) {
        robustness_ = Robustness::Ext;
    } else if ((maj > 1 || (maj == 1 && min >= 5)) && !configs_.empty() &&
               supports_core_robustness(*fns_, phys_display_, configs_.front().phys_config)) {
        robustness_ = Robustness::Core;
    }
    if (robustness_ != Robustness::None) exts += " EGL_EXT_create_context_robustness";
    if (fns_->createImageKHR && fns_->destroyImageKHR) {
        exts += " EGL_KHR_image_base"
                " EGL_ANDROID_get_native_client_buffer EGL_ANDROID_image_native_buffer";
        bool texture2d = physical && std::strstr(physical, "EGL_KHR_gl_texture_2D_image");
#ifdef __APPLE__
        // ANGLE Metal imports native textures but lacks direct GL texture
        // export. Other displays (including ANGLE Vulkan) use the driver.
        metal_texture_export_ = !texture2d && physical &&
                std::strstr(physical, "EGL_ANGLE_metal_texture_client_buffer") &&
                fns_->getProcAddress("glGetTexLevelParameterivANGLE") &&
                fns_->getProcAddress("glEGLImageTargetTexture2DOES");
        texture2d |= metal_texture_export_;
#endif
        if (texture2d) exts += " EGL_KHR_image EGL_KHR_gl_texture_2D_image";
    }
    if (fns_->createSyncKHR && fns_->destroySyncKHR && fns_->clientWaitSyncKHR) {
        exts += " EGL_KHR_fence_sync";
        if (fns_->waitSyncKHR) exts += " EGL_KHR_wait_sync";
        if (physical && std::strstr(physical, "EGL_ANDROID_native_fence_sync") &&
            load_egl("eglDupNativeFenceFDANDROID", &fns_->dupNativeFenceFDANDROID)) {
            exts += " EGL_ANDROID_native_fence_sync";
        }
    }
    advertised_extensions_ = std::move(exts);

    default_display_ = std::make_unique<DisplayRecord>();
    phys_ready_ = !configs_.empty();
    return phys_ready_;
#else
    return false;
#endif
}

void HostEglLayer::load_virtual_configs_locked() {
    configs_.clear();
    if (!fns_ || !phys_display_) return;
    EGLint total = 0;
    if (!fns_->getConfigs(phys_display_, nullptr, 0, &total) || total <= 0) {
        return;
    }
    std::vector<void*> raw(static_cast<size_t>(total), nullptr);
    EGLint got = 0;
    if (!fns_->getConfigs(phys_display_, raw.data(), total, &got) || got <= 0) {
        return;
    }

    auto q = [&](void* cfg, EGLint attr, EGLint def) -> EGLint {
        EGLint v = def;
        if (fns_->getConfigAttrib(phys_display_, cfg, attr, &v)) return v;
        return def;
    };

    uint32_t idx = 1;
    for (EGLint i = 0; i < got; ++i) {
        void* pc = raw[static_cast<size_t>(i)];
        if (!pc) continue;
        const EGLint st = q(pc, kEglSurfaceType, 0);
        const EGLint rt = q(pc, kEglRenderableType, 0);
        if ((st & kEglPbufferBit) == 0) continue;
        if ((rt & (kEglOpenglEs2Bit | kEglOpenglEs3Bit)) == 0) continue;
        // Skip floating-point (RGBA16F/RGBA32F) and >8bpc HDR configs: per EGL_EXT_pixel_format_float,
        // standard EGL_RED/GREEN/BLUE/ALPHA_SIZE=8 queries must select 8-bit fixed-point configs
        // whose Pbuffer supports standard GL_RGBA / GL_UNSIGNED_BYTE readback.
        const EGLint comp_type = q(pc, kEglColorComponentTypeExt, kEglColorComponentTypeFixedExt);
        if (comp_type != kEglColorComponentTypeFixedExt) continue;
        const EGLint r_sz = q(pc, kEglRedSize, 0);
        const EGLint g_sz = q(pc, kEglGreenSize, 0);
        const EGLint b_sz = q(pc, kEglBlueSize, 0);
        const EGLint a_sz = q(pc, kEglAlphaSize, 0);
        if (r_sz > 8 || g_sz > 8 || b_sz > 8 || a_sz > 8) continue;

        VirtualConfig vc{};
        vc.phys_config = pc;
        vc.config_id = static_cast<EGLint>(idx);
        vc.logical_handle = reinterpret_cast<EGLConfig>(kConfigHandleMask | idx);
        vc.red_size = r_sz;
        vc.green_size = g_sz;
        vc.blue_size = b_sz;
        vc.alpha_size = a_sz;
        vc.buffer_size = vc.red_size + vc.green_size + vc.blue_size + vc.alpha_size;
        vc.depth_size = q(pc, kEglDepthSize, 0);
        vc.stencil_size = q(pc, kEglStencilSize, 0);
        vc.sample_buffers = q(pc, kEglSampleBuffers, 0);
        vc.samples = q(pc, kEglSamples, 0);
        // Expose BOTH EGL_WINDOW_BIT and EGL_PBUFFER_BIT so Android GLSurfaceView, Flutter,
        // and NDK apps find window-compatible configs backed by Mesa Pbuffers.
        vc.surface_type = st | kEglWindowBit | kEglPbufferBit | kEglSwapBehaviorPreservedBit;
        vc.renderable_type = rt | kEglOpenglEsBit | kEglOpenglEs2Bit;
        vc.conformant = q(pc, kEglConformant, rt) | kEglOpenglEs2Bit;
        vc.caveat = q(pc, kEglConfigCaveat, kEglNone);
        vc.color_buffer_type = q(pc, kEglColorBufferType, kEglRgbBuffer);
        vc.level = q(pc, kEglLevel, 0);
        vc.max_pbuffer_w = std::max<EGLint>(4096, q(pc, kEglMaxPbufferWidth, 4096));
        vc.max_pbuffer_h = std::max<EGLint>(4096, q(pc, kEglMaxPbufferHeight, 4096));
        vc.max_pbuffer_px = std::max<EGLint>(4096 * 4096, q(pc, kEglMaxPbufferPixels, 4096 * 4096));
        vc.native_visual_id =
            (vc.alpha_size == 0) ? kWindowFormatRgbx8888 : kWindowFormatRgba8888;
        vc.native_visual_type = 0;
        vc.native_renderable = kEglTrue;
        vc.transparent_type = kEglNone;
        if (fns_->bindTexImage && fns_->releaseTexImage) {
            vc.bind_rgb = q(pc, kEglBindToTextureRgb, kEglFalse);
            vc.bind_rgba = q(pc, kEglBindToTextureRgba, kEglFalse);
        }
        vc.luminance_size = q(pc, kEglLuminanceSize, 0);
        vc.alpha_mask_size = q(pc, kEglAlphaMaskSize, 0);
        configs_.push_back(vc);
        ++idx;
    }

    // Backends such as ANGLE Metal only expose 32-bit RGBA configs (alpha_size=8).
    // Android apps (e.g. libGDX/Arc GLSurfaceView config choosers) frequently look for
    // an exact opaque RGBX8888 (8-8-8-0) config with depth >= 16. Synthesize opaque
    // virtual configs backed by the matching 8-8-8-8 Pbuffer configs; swap readback
    // already forces alpha=0xFF whenever alpha_size == 0.
    const bool has_opaque_rgbx_with_depth = std::any_of(
        configs_.begin(), configs_.end(), [](const VirtualConfig& c) {
            return c.red_size == 8 && c.green_size == 8 && c.blue_size == 8 &&
                   c.alpha_size == 0 && c.depth_size >= 16;
        });
    if (!has_opaque_rgbx_with_depth) {
        const size_t base_count = configs_.size();
        for (size_t i = 0; i < base_count; ++i) {
            const VirtualConfig src = configs_[i];
            if (src.red_size != 8 || src.green_size != 8 || src.blue_size != 8 ||
                src.alpha_size != 8) {
                continue;
            }
            const bool dup = std::any_of(
                configs_.begin() + static_cast<std::ptrdiff_t>(base_count), configs_.end(),
                [&](const VirtualConfig& existing) {
                    return existing.depth_size == src.depth_size &&
                           existing.stencil_size == src.stencil_size &&
                           existing.sample_buffers == src.sample_buffers &&
                           existing.samples == src.samples;
                });
            if (dup) continue;
            VirtualConfig rgbx = src;
            rgbx.config_id = static_cast<EGLint>(idx);
            rgbx.logical_handle = reinterpret_cast<EGLConfig>(kConfigHandleMask | idx);
            rgbx.alpha_size = 0;
            rgbx.buffer_size = 24;
            rgbx.native_visual_id = kWindowFormatRgbx8888;
            configs_.push_back(rgbx);
            ++idx;
        }
    }
}

bool HostEglLayer::validate_display_locked(EGLDisplay dpy, bool require_init) const {
    if (!default_display_ || dpy != default_display_->handle) {
        return false;
    }
    if (require_init && default_display_->init_count <= 0) {
        return false;
    }
    return true;
}

const HostEglLayer::VirtualConfig* HostEglLayer::find_config_locked(EGLConfig cfg) const {
    const uintptr_t raw = reinterpret_cast<uintptr_t>(cfg);
    if ((raw & kConfigHandleMask) != kConfigHandleMask) return nullptr;
    const size_t idx = static_cast<size_t>(raw & ~kConfigHandleMask);
    if (idx == 0 || idx > configs_.size()) return nullptr;
    return &configs_[idx - 1];
}

EGLint HostEglLayer::egl_get_error() {
    auto& st = tls();
    const EGLint err = st.last_error;
    st.last_error = kEglSuccess;
    return err;
}

EGLDisplay HostEglLayer::egl_get_display(EGLNativeDisplayType display_id) {
    // Android apps pass EGL_DEFAULT_DISPLAY (0).
    if (display_id != nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (!ensure_physical_display_locked()) {
        set_error(kEglBadAlloc);
        return nullptr;
    }
    set_error(kEglSuccess);
    return default_display_->handle;
}

EGLDisplay HostEglLayer::egl_get_platform_display(EGLenum /*platform*/,
                                                  void* native_display,
                                                  const EGLAttrib* /*attrib_list*/) {
    return egl_get_display(native_display);
}

EGLBoolean HostEglLayer::egl_initialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!ensure_physical_display_locked() || !validate_display_locked(dpy, false)) {
        return set_error(kEglBadDisplay);
    }
    ++default_display_->init_count;
    static startup::First first_display;
    first_display.mark("guest_egl_ready");
    if (major) *major = phys_major_;
    if (minor) *minor = phys_minor_;
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_terminate(EGLDisplay dpy) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, false)) {
        return set_error(kEglBadDisplay);
    }
    if (default_display_->init_count > 0) {
        --default_display_->init_count;
    }
    if (default_display_->init_count == 0) {
        // Per EGL spec, mark all logical contexts/surfaces for destruction and reap any
        // that are not currently bound; bound ones will be reaped when unbound/released.
        std::vector<ContextRecord*> ctx_list;
        ctx_list.reserve(contexts_.size());
        for (auto& [_, rec] : contexts_) {
            if (rec) {
                rec->pending_destroy = true;
                ctx_list.push_back(rec.get());
            }
        }
        for (ContextRecord* rec : ctx_list) {
            reap_context_if_unreferenced_locked(rec);
        }

        std::vector<SurfaceRecord*> surf_list;
        surf_list.reserve(surfaces_.size());
        for (auto& [_, rec] : surfaces_) {
            if (rec) {
                rec->pending_destroy = true;
                cancel_swap(rec->pacing);
                surf_list.push_back(rec.get());
            }
        }
        for (SurfaceRecord* rec : surf_list) {
            reap_surface_if_unreferenced_locked(rec);
        }

        if (fns_ && phys_display_) {
            if (fns_->destroyImageKHR) {
                for (auto& [_, phys_img] : images_) {
                    if (phys_img) fns_->destroyImageKHR(phys_display_, phys_img);
                }
            }
            if (fns_->destroySyncKHR) {
                for (auto& [_, phys_sync] : syncs_) {
                    if (phys_sync) fns_->destroySyncKHR(phys_display_, phys_sync);
                }
            }
        }
        images_.clear();
        buffer_images_.clear();
        syncs_.clear();
    }
    // Never terminate physical Mesa surfaceless display (shared with HWUI RenderThread).
    return set_error(kEglSuccess, kEglTrue);
}

EGLint HostEglLayer::get_init_count(EGLDisplay dpy) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, false)) return 0;
    return default_display_->init_count;
}

const char* HostEglLayer::egl_query_string(EGLDisplay dpy, EGLint name) {
    std::lock_guard<std::mutex> lock(mu_);
    if (dpy == nullptr) {
        if (name == kEglExtensions) {
            set_error(kEglSuccess);
            return "EGL_EXT_client_extensions EGL_EXT_platform_base EGL_MESA_platform_surfaceless";
        }
        if (name == kEglVersion) {
            set_error(kEglSuccess);
            return "1.5";
        }
        set_error(kEglBadDisplay);
        return nullptr;
    }
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return nullptr;
    }
    set_error(kEglSuccess);
    switch (name) {
        case kEglVendor:
            return phys_vendor_.empty() ? "Artlet/Mesa" : phys_vendor_.c_str();
        case kEglVersion:
            return phys_version_.empty() ? "1.5 Artlet" : phys_version_.c_str();
        case kEglExtensions:
            return advertised_extensions_.c_str();
        case kEglClientApis:
            return "OpenGL_ES";
        default:
            set_error(kEglBadParameter);
            return nullptr;
    }
}

EGLBoolean HostEglLayer::egl_get_configs(EGLDisplay dpy,
                                         EGLConfig* configs,
                                         EGLint config_size,
                                         EGLint* num_config) {
    if (!num_config) return set_error(kEglBadParameter);
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    const EGLint total = static_cast<EGLint>(configs_.size());
    if (!configs) {
        *num_config = total;
        return set_error(kEglSuccess, kEglTrue);
    }
    const EGLint count = std::max<EGLint>(0, std::min(config_size, total));
    for (EGLint i = 0; i < count; ++i) {
        configs[i] = configs_[static_cast<size_t>(i)].logical_handle;
    }
    *num_config = count;
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_choose_config(EGLDisplay dpy,
                                           const EGLint* attrib_list,
                                           EGLConfig* configs,
                                           EGLint config_size,
                                           EGLint* num_config) {
    if (!num_config) return set_error(kEglBadParameter);
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }

    EGLint req_config_id = kEglDontCare;
    EGLint req_r = 0, req_g = 0, req_b = 0, req_a = 0, req_buf = 0;
    EGLint req_depth = 0, req_stencil = 0;
    EGLint req_sb = 0, req_samples = 0;
    EGLint req_cov_buffers = 0, req_cov_samples = 0;
    EGLint req_surface_type = kEglWindowBit;
    EGLint req_renderable = kEglOpenglEsBit;
    EGLint req_conformant = 0;
    EGLint req_caveat = kEglDontCare;
    EGLint req_color_buf = kEglRgbBuffer;
    EGLint req_level = 0;
    EGLint req_transparent = kEglDontCare;
    EGLint req_bind_rgb = kEglDontCare, req_bind_rgba = kEglDontCare;
    bool has_r = false, has_g = false, has_b = false, has_a = false;

    if (attrib_list) {
        for (int i = 0; attrib_list[i] != kEglNone; i += 2) {
            const EGLint attr = attrib_list[i];
            const EGLint val = attrib_list[i + 1];
            switch (attr) {
                case kEglConfigId:
                    req_config_id = val;
                    break;
                case kEglRedSize:
                    if (val != kEglDontCare) { req_r = val; has_r = (val > 0); }
                    break;
                case kEglGreenSize:
                    if (val != kEglDontCare) { req_g = val; has_g = (val > 0); }
                    break;
                case kEglBlueSize:
                    if (val != kEglDontCare) { req_b = val; has_b = (val > 0); }
                    break;
                case kEglAlphaSize:
                    if (val != kEglDontCare) { req_a = val; has_a = (val > 0); }
                    break;
                case kEglBufferSize:
                    if (val != kEglDontCare) req_buf = val;
                    break;
                case kEglDepthSize:
                    if (val != kEglDontCare) req_depth = val;
                    break;
                case kEglStencilSize:
                    if (val != kEglDontCare) req_stencil = val;
                    break;
                case kEglSampleBuffers:
                    if (val != kEglDontCare) req_sb = val;
                    break;
                case kEglSamples:
                    if (val != kEglDontCare) req_samples = val;
                    break;
                case kEglCoverageBuffersNv:
                    if (val != kEglDontCare) req_cov_buffers = val;
                    break;
                case kEglCoverageSamplesNv:
                    if (val != kEglDontCare) req_cov_samples = val;
                    break;
                case kEglSurfaceType:
                    if (val != kEglDontCare) req_surface_type = val;
                    break;
                case kEglRenderableType:
                    if (val != kEglDontCare) req_renderable = val;
                    break;
                case kEglConformant:
                    if (val != kEglDontCare) req_conformant = val;
                    break;
                case kEglConfigCaveat:
                    req_caveat = val;
                    break;
                case kEglColorBufferType:
                    if (val != kEglDontCare) req_color_buf = val;
                    break;
                case kEglLevel:
                    req_level = val;
                    break;
                case kEglTransparentType:
                    req_transparent = val;
                    break;
                case kEglBindToTextureRgb: req_bind_rgb = val; break;
                case kEglBindToTextureRgba: req_bind_rgba = val; break;
                case kEglRecordableAndroid:
                case kEglFramebufferTargetAndroid:
                case kEglNativeRenderable:
                case kEglMinSwapInterval:
                case kEglMaxSwapInterval:
                case kEglLuminanceSize:
                case kEglAlphaMaskSize:
                case kEglNativeVisualType:
                case kEglColorComponentTypeExt:
                    // Accepted Android/EGL attributes.
                    break;
                default:
                    return set_error(kEglBadAttribute);
            }
        }
    }

    std::vector<const VirtualConfig*> matched;
    for (const auto& vc : configs_) {
        if (req_config_id != kEglDontCare) {
            if (vc.config_id == req_config_id) {
                matched.push_back(&vc);
            }
            continue;
        }
        if (vc.red_size < req_r || vc.green_size < req_g || vc.blue_size < req_b ||
            vc.alpha_size < req_a || vc.buffer_size < req_buf) {
            continue;
        }
        if (vc.depth_size < req_depth || vc.stencil_size < req_stencil) continue;
        if (vc.sample_buffers < req_sb || vc.samples < req_samples) continue;
        if (req_cov_buffers > 0 || req_cov_samples > 0) continue;
        if ((vc.surface_type & req_surface_type) != req_surface_type) continue;
        if ((vc.renderable_type & req_renderable) != req_renderable) continue;
        if (req_conformant != 0 && (vc.conformant & req_conformant) != req_conformant) continue;
        if (req_caveat != kEglDontCare && vc.caveat != req_caveat) continue;
        if (vc.color_buffer_type != req_color_buf) continue;
        if (vc.level != req_level) continue;
        if (req_bind_rgb != kEglDontCare && req_bind_rgb != vc.bind_rgb) continue;
        if (req_bind_rgba != kEglDontCare && req_bind_rgba != vc.bind_rgba) continue;
        if (req_transparent != kEglDontCare && vc.transparent_type != req_transparent) continue;
        matched.push_back(&vc);
    }

    auto caveat_rank = [](EGLint c) -> int {
        if (c == kEglNone) return 0;
        if (c == kEglSlowConfig) return 1;
        return 2;
    };

    std::sort(matched.begin(), matched.end(), [&](const VirtualConfig* a, const VirtualConfig* b) {
        const int ca = caveat_rank(a->caveat);
        const int cb = caveat_rank(b->caveat);
        if (ca != cb) return ca < cb;

        // Per EGL 1.5 spec: higher requested color bits first when explicitly requested.
        const int req_bits_a = (has_r ? a->red_size : 0) + (has_g ? a->green_size : 0) +
                               (has_b ? a->blue_size : 0) + (has_a ? a->alpha_size : 0);
        const int req_bits_b = (has_r ? b->red_size : 0) + (has_g ? b->green_size : 0) +
                               (has_b ? b->blue_size : 0) + (has_a ? b->alpha_size : 0);
        if (req_bits_a != req_bits_b) return req_bits_a > req_bits_b;

        if (a->buffer_size != b->buffer_size) return a->buffer_size < b->buffer_size;
        if (a->sample_buffers != b->sample_buffers) return a->sample_buffers < b->sample_buffers;
        if (a->samples != b->samples) return a->samples < b->samples;
        if (a->depth_size != b->depth_size) return a->depth_size < b->depth_size;
        if (a->stencil_size != b->stencil_size) return a->stencil_size < b->stencil_size;
        return a->config_id < b->config_id;
    });

    if (!configs) {
        *num_config = static_cast<EGLint>(matched.size());
        return set_error(kEglSuccess, kEglTrue);
    }
    const EGLint out_n =
        std::max<EGLint>(0, std::min<EGLint>(config_size, static_cast<EGLint>(matched.size())));
    for (EGLint i = 0; i < out_n; ++i) {
        configs[i] = matched[static_cast<size_t>(i)]->logical_handle;
    }
    *num_config = out_n;
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_get_config_attrib(EGLDisplay dpy,
                                               EGLConfig config,
                                               EGLint attribute,
                                               EGLint* value) {
    if (!value) return set_error(kEglBadParameter);
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    const VirtualConfig* vc = find_config_locked(config);
    if (!vc) {
        return set_error(kEglBadConfig);
    }
    switch (attribute) {
        case kEglConfigId: *value = vc->config_id; break;
        case kEglRedSize: *value = vc->red_size; break;
        case kEglGreenSize: *value = vc->green_size; break;
        case kEglBlueSize: *value = vc->blue_size; break;
        case kEglAlphaSize: *value = vc->alpha_size; break;
        case kEglBufferSize: *value = vc->buffer_size; break;
        case kEglDepthSize: *value = vc->depth_size; break;
        case kEglStencilSize: *value = vc->stencil_size; break;
        case kEglSampleBuffers: *value = vc->sample_buffers; break;
        case kEglSamples: *value = vc->samples; break;
        case kEglSurfaceType: *value = vc->surface_type; break;
        case kEglRenderableType: *value = vc->renderable_type; break;
        case kEglConformant: *value = vc->conformant; break;
        case kEglConfigCaveat: *value = vc->caveat; break;
        case kEglColorBufferType: *value = vc->color_buffer_type; break;
        case kEglLevel: *value = vc->level; break;
        case kEglMaxPbufferWidth: *value = vc->max_pbuffer_w; break;
        case kEglMaxPbufferHeight: *value = vc->max_pbuffer_h; break;
        case kEglMaxPbufferPixels: *value = vc->max_pbuffer_px; break;
        case kEglNativeVisualId: *value = vc->native_visual_id; break;
        case kEglNativeVisualType: *value = vc->native_visual_type; break;
        case kEglNativeRenderable: *value = vc->native_renderable; break;
        case kEglTransparentType: *value = vc->transparent_type; break;
        case kEglBindToTextureRgb: *value = vc->bind_rgb; break;
        case kEglBindToTextureRgba: *value = vc->bind_rgba; break;
        case kEglLuminanceSize: *value = vc->luminance_size; break;
        case kEglAlphaMaskSize: *value = vc->alpha_mask_size; break;
        case kEglMinSwapInterval: *value = vc->min_swap_interval; break;
        case kEglMaxSwapInterval: *value = vc->max_swap_interval; break;
        case kEglRecordableAndroid: *value = kEglTrue; break;
        case kEglFramebufferTargetAndroid: *value = kEglTrue; break;
        case kEglCoverageBuffersNv:
        case kEglCoverageSamplesNv: *value = 0; break;
        default:
            if (!fns_ || !fns_->getConfigAttrib(phys_display_, vc->phys_config, attribute, value)) {
                return set_error(kEglBadAttribute);
            }
            break;
    }
    return set_error(kEglSuccess, kEglTrue);
}

bool HostEglLayer::recreate_window_pbuffer_locked(SurfaceRecord& surf, int32_t w, int32_t h) {
    if (!fns_ || !phys_display_ || !surf.phys_config) return false;
    const int32_t clamped_w = std::max<int32_t>(1, w);
    const int32_t clamped_h = std::max<int32_t>(1, h);
    const EGLint pb_attribs[] = {
        kEglWidth, clamped_w,
        kEglHeight, clamped_h,
        kEglNone,
    };
    void* next_pb = fns_->createPbufferSurface(phys_display_, surf.phys_config, pb_attribs);
    if (!next_pb) {
        return false;
    }
    void* old_pb = surf.phys_pbuffer;
    surf.phys_pbuffer = next_pb;
    surf.width = clamped_w;
    surf.height = clamped_h;
    if (old_pb) {
        fns_->destroySurface(phys_display_, old_pb);
    }
    return true;
}

EGLSurface HostEglLayer::egl_create_window_surface(EGLDisplay dpy,
                                                   EGLConfig config,
                                                   EGLNativeWindowType win,
                                                   const EGLint* attrib_list) {
    if (!win) {
        set_error(kEglBadNativeWindow);
        return nullptr;
    }
    const uint64_t host_surface_id =
        HostSurfaceRegistry::instance().find_surface_id_by_window(win);
    if (host_surface_id == 0 || !HostSurfaceRegistry::instance().is_surface_valid(host_surface_id)) {
        set_error(kEglBadNativeWindow);
        return nullptr;
    }
    int32_t w = 1, h = 1;
    HostSurfaceRegistry::instance().get_surface_size(host_surface_id, &w, &h);
    w = std::max<int32_t>(1, w);
    h = std::max<int32_t>(1, h);

    EGLint colorspace = kEglGlColorspaceLinear;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != kEglNone; i += 2) {
            const EGLint attr = attrib_list[i];
            const EGLint val = attrib_list[i + 1];
            if (attr == kEglGlColorspace) {
                colorspace = val;
            }
            // Tolerate EGL_RENDER_BUFFER / EGL_WIDTH / EGL_HEIGHT / Android window attribs.
        }
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return nullptr;
    }
    const VirtualConfig* vc = find_config_locked(config);
    if (!vc) {
        set_error(kEglBadConfig);
        return nullptr;
    }

    auto rec = std::make_unique<SurfaceRecord>();
    rec->phys_config = vc->phys_config;
    rec->config = vc->logical_handle;
    rec->config_id = vc->config_id;
    rec->is_window = true;
    if (!HostSurfaceRegistry::instance().replace_producer(host_surface_id, nullptr, rec.get())) {
        set_error(kEglBadAlloc);
        return nullptr;
    }
    rec->host_surface_id = host_surface_id;
    rec->pacing = std::make_shared<SwapState>();
    rec->copier = std::make_shared<GlesFrameCopier>(*fns_, phys_display_, rec->phys_config);
    rec->opaque_alpha = (vc->alpha_size == 0);
    rec->native_window = win;
    rec->gl_colorspace = colorspace;
    if (!recreate_window_pbuffer_locked(*rec, w, h)) {
        set_error(kEglBadAlloc);
        return nullptr;
    }

    const EGLSurface handle =
        reinterpret_cast<EGLSurface>(kSurfaceHandleMask | (next_handle_id_++));
    rec->handle = handle;
    surfaces_.emplace(handle, std::move(rec));
    static startup::First first_window;
    first_window.mark("guest_window_ready");
    set_error(kEglSuccess);
    return handle;
}

EGLSurface HostEglLayer::egl_create_pbuffer_surface(EGLDisplay dpy,
                                                    EGLConfig config,
                                                    const EGLint* attrib_list) {
    int32_t w = 1;
    int32_t h = 1;
    EGLint largest = kEglFalse;
    std::vector<EGLint> pb_attribs;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != kEglNone; i += 2) {
            const EGLint attr = attrib_list[i];
            const EGLint val = attrib_list[i + 1];
            if (attr == kEglWidth) {
                if (val < 0) { set_error(kEglBadParameter); return nullptr; }
                w = val;
            } else if (attr == kEglHeight) {
                if (val < 0) { set_error(kEglBadParameter); return nullptr; }
                h = val;
            } else if (attr == kEglLargestPbuffer) {
                largest = val;
            } else if (attr == kEglTextureFormat || attr == kEglTextureTarget || attr == kEglMipmapTexture) {
                pb_attribs.insert(pb_attribs.end(), {attr, val});
            }
        }
    }
    const int32_t pb_w = std::max<int32_t>(1, w);
    const int32_t pb_h = std::max<int32_t>(1, h);

    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return nullptr;
    }
    const VirtualConfig* vc = find_config_locked(config);
    if (!vc) {
        set_error(kEglBadConfig);
        return nullptr;
    }
    pb_attribs.insert(pb_attribs.end(), {kEglWidth, pb_w, kEglHeight, pb_h,
                                        kEglLargestPbuffer, largest, kEglNone});
    void* pb = fns_->createPbufferSurface(phys_display_, vc->phys_config, pb_attribs.data());
    if (!pb) {
        set_error(kEglBadAlloc);
        return nullptr;
    }

    auto rec = std::make_unique<SurfaceRecord>();
    rec->phys_pbuffer = pb;
    rec->phys_config = vc->phys_config;
    rec->config = vc->logical_handle;
    rec->config_id = vc->config_id;
    rec->is_window = false;
    rec->opaque_alpha = (vc->alpha_size == 0);
    rec->width = w;
    rec->height = h;
    const EGLSurface handle =
        reinterpret_cast<EGLSurface>(kSurfaceHandleMask | (next_handle_id_++));
    rec->handle = handle;
    surfaces_.emplace(handle, std::move(rec));
    set_error(kEglSuccess);
    return handle;
}

void HostEglLayer::reap_surface_if_unreferenced_locked(SurfaceRecord* rec) {
    if (!rec || !rec->pending_destroy || rec->bound_count > 0) return;
    if (rec->phys_pbuffer && fns_ && phys_display_) {
        fns_->destroySurface(phys_display_, rec->phys_pbuffer);
        rec->phys_pbuffer = nullptr;
    }
    surfaces_.erase(rec->handle);
}

void HostEglLayer::reap_context_if_unreferenced_locked(ContextRecord* rec) {
    if (!rec || !rec->pending_destroy || rec->bound_threads > 0) return;
    if (rec->phys_ctx && fns_ && phys_display_) {
        fns_->destroyContext(phys_display_, rec->phys_ctx);
        rec->phys_ctx = nullptr;
    }
    contexts_.erase(rec->handle);
}

EGLBoolean HostEglLayer::egl_destroy_surface(EGLDisplay dpy, EGLSurface surface) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    auto it = surfaces_.find(surface);
    if (it == surfaces_.end() || !it->second) {
        return set_error(kEglBadSurface);
    }
    it->second->pending_destroy = true;
    cancel_swap(it->second->pacing);
    reap_surface_if_unreferenced_locked(it->second.get());
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_query_surface(EGLDisplay dpy,
                                           EGLSurface surface,
                                           EGLint attribute,
                                           EGLint* value) {
    if (!value) return set_error(kEglBadParameter);
    uint64_t query_sid = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!validate_display_locked(dpy, true)) {
            return set_error(kEglNotInitialized);
        }
        auto it = surfaces_.find(surface);
        if (it == surfaces_.end() || !it->second) {
            return set_error(kEglBadSurface);
        }
        if (it->second->is_window && (attribute == kEglWidth || attribute == kEglHeight)) {
            query_sid = it->second->host_surface_id;
        }
    }

    int32_t live_w = 0, live_h = 0;
    const bool has_live_size =
        query_sid != 0 && HostSurfaceRegistry::instance().get_surface_size(query_sid, &live_w, &live_h);

    std::lock_guard<std::mutex> lock(mu_);
    auto it = surfaces_.find(surface);
    if (it == surfaces_.end() || !it->second) {
        return set_error(kEglBadSurface);
    }
    const auto& s = *it->second;
    switch (attribute) {
        case kEglWidth:
            *value = (has_live_size && live_w > 0) ? live_w : s.width;
            break;
        case kEglHeight:
            *value = (has_live_size && live_h > 0) ? live_h : s.height;
            break;
        case kEglConfigId:
            *value = s.config_id;
            break;
        case kEglRenderBuffer:
            *value = s.is_window ? kEglBackBuffer : kEglSingleBuffer;
            break;
        case kEglSwapBehavior:
            *value = s.swap_behavior;
            break;
        case kEglGlColorspace:
            *value = s.gl_colorspace;
            break;
        case kEglLargestPbuffer:
            *value = kEglFalse;
            break;
        default:
            *value = 0;
            break;
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_surface_attrib(EGLDisplay dpy,
                                            EGLSurface surface,
                                            EGLint attribute,
                                            EGLint value) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    auto it = surfaces_.find(surface);
    if (it == surfaces_.end() || !it->second) {
        return set_error(kEglBadSurface);
    }
    if (attribute == kEglSwapBehavior) {
        it->second->swap_behavior = value;
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_tex_image(EGLDisplay dpy, EGLSurface surface, EGLint buffer, bool bind) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) return set_error(kEglNotInitialized);
    auto it = surfaces_.find(surface);
    if (it == surfaces_.end() || !it->second || it->second->pending_destroy)
        return set_error(kEglBadSurface);
    if (buffer != kEglBackBuffer) return set_error(kEglBadParameter);
    auto fn = bind ? fns_->bindTexImage : fns_->releaseTexImage;
    if (!fn || it->second->is_window) return set_error(kEglBadMatch);
    if (!fn(phys_display_, it->second->phys_pbuffer, buffer)) return set_error(fns_->getError());
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_bind_api(EGLenum api) {
    if (api != kEglOpenglEsApi) {
        return set_error(kEglBadParameter);
    }
    tls().bound_api = api;
    std::lock_guard<std::mutex> lock(mu_);
    if (ensure_physical_display_locked() && fns_ && fns_->bindAPI) {
        fns_->bindAPI(kEglOpenglEsApi);
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLenum HostEglLayer::egl_query_api() {
    set_error(kEglSuccess);
    return tls().bound_api;
}

EGLBoolean HostEglLayer::egl_wait_client() {
    if (auto* fn = HostGlesDispatch::instance().core().finish) {
        if (tls().current_context != nullptr) {
            fn();
        }
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_wait_gl() {
    return egl_wait_client();
}

EGLBoolean HostEglLayer::egl_wait_native(EGLint /*engine*/) {
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_release_thread() {
    auto& st = tls();
    {
        std::lock_guard<std::mutex> lock(mu_);
        // Unbind logical & physical context even if the logical display was already terminated
        // (init_count == 0), so refcounts and pending_destroy objects are always reaped cleanly.
        if (st.current_display != nullptr || st.current_context != nullptr ||
            st.current_draw != nullptr || st.current_read != nullptr) {
            if (phys_ready_ && fns_ && fns_->makeCurrent) {
                fns_->makeCurrent(phys_display_, nullptr, nullptr, nullptr);
            }
            const EGLContext old_ctx = st.current_context;
            const EGLSurface old_draw = st.current_draw;
            const EGLSurface old_read = st.current_read;
            st.current_display = nullptr;
            st.current_context = nullptr;
#ifdef __APPLE__
            st.bound = nullptr;
#endif
            st.rules = {};
            st.current_draw = nullptr;
            st.current_read = nullptr;

            if (old_ctx) {
                auto it = contexts_.find(old_ctx);
                if (it != contexts_.end() && it->second) {
                    if (it->second->bound_threads > 0) --it->second->bound_threads;
                    reap_context_if_unreferenced_locked(it->second.get());
                }
            }
            if (old_draw) {
                auto it = surfaces_.find(old_draw);
                if (it != surfaces_.end() && it->second) {
                    if (it->second->bound_count > 0) --it->second->bound_count;
                    reap_surface_if_unreferenced_locked(it->second.get());
                }
            }
            if (old_read) {
                auto it = surfaces_.find(old_read);
                if (it != surfaces_.end() && it->second) {
                    if (it->second->bound_count > 0) --it->second->bound_count;
                    reap_surface_if_unreferenced_locked(it->second.get());
                }
            }
        }
        if (phys_ready_ && fns_ && fns_->releaseThread) {
            fns_->releaseThread();
        }
    }
    st.last_error = kEglSuccess;
    return kEglTrue;
}

EGLBoolean HostEglLayer::egl_swap_interval(EGLDisplay dpy, EGLint interval) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    auto& st = tls();
    if (st.current_draw) {
        auto it = surfaces_.find(st.current_draw);
        if (it != surfaces_.end() && it->second) {
            it->second->swap_interval = std::clamp<EGLint>(interval, 0, 4);
        }
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLContext HostEglLayer::egl_create_context(EGLDisplay dpy,
                                            EGLConfig config,
                                            EGLContext share_context,
                                            const EGLint* attrib_list) {
    EGLint req_major = 1;
    EGLint req_minor = 0;
    EGLint robust = kEglFalse;
    EGLint strategy = kNoResetNotification;
    bool has_robust = false, has_strategy = false;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != kEglNone; i += 2) {
            const EGLint attr = attrib_list[i];
            const EGLint val = attrib_list[i + 1];
            if (attr == kEglContextClientVersion) {
                req_major = val;
            } else if (attr == 0x30FB /* EGL_CONTEXT_MINOR_VERSION */) {
                req_minor = val;
            } else if (attr == kRobustAccessExt || attr == kRobustAccessCore) {
                has_robust = true;
                robust = val;
            } else if (attr == kResetStrategyExt || attr == kResetStrategyCore) {
                has_strategy = true;
                strategy = val;
            }
        }
    }
    // Map ES 1.x requests to ES 2.0 on Mesa if needed, while preserving ES 2.0 and ES 3.x.
    const EGLint phys_major = (req_major >= 3) ? 3 : 2;

    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return nullptr;
    }

    void* phys_cfg = nullptr;
    EGLint cfg_id = 0;
    if (config != nullptr) {
        const VirtualConfig* vc = find_config_locked(config);
        if (!vc) {
            set_error(kEglBadConfig);
            return nullptr;
        }
        phys_cfg = vc->phys_config;
        cfg_id = vc->config_id;
    } else if (!no_config_context_ && !configs_.empty()) {
        // Only fall back to a concrete host config when the driver requires
        // one. A configless guest context must retain EGL_CONFIG_ID zero.
        phys_cfg = configs_.front().phys_config;
    }

    if (((has_robust || has_strategy) && robustness_ == Robustness::None) ||
        (robust != kEglTrue && robust != kEglFalse) ||
        (strategy != kNoResetNotification && strategy != kLoseContextOnReset)) {
        set_error(kEglBadAttribute);
        return nullptr;
    }
    void* phys_share = nullptr;
    if (share_context != nullptr) {
        auto sit = contexts_.find(share_context);
        if (sit == contexts_.end() || !sit->second || sit->second->pending_destroy) {
            set_error(kEglBadContext);
            return nullptr;
        }
        if (sit->second->reset_strategy != strategy) {
            set_error(kEglBadMatch);
            return nullptr;
        }
        phys_share = sit->second->phys_ctx;
    }

    fns_->bindAPI(kEglOpenglEsApi);
    std::vector<EGLint> ctx_attribs;
    ctx_attribs.push_back(kEglContextClientVersion);
    ctx_attribs.push_back(phys_major);
    const bool core = robustness_ == Robustness::Core;
    if (has_robust) {
        ctx_attribs.push_back(core ? kRobustAccessCore : kRobustAccessExt);
        ctx_attribs.push_back(robust);
    }
    if (has_strategy) {
        ctx_attribs.push_back(core ? kResetStrategyCore : kResetStrategyExt);
        ctx_attribs.push_back(strategy);
    }
    const auto minor_index = ctx_attribs.size();
    if (phys_major == 3 && req_minor > 0) {
        ctx_attribs.push_back(0x30FB);
        ctx_attribs.push_back(req_minor);
    }
    ctx_attribs.push_back(kEglNone);

    void* phys_ctx = fns_->createContext(phys_display_, phys_cfg, phys_share, ctx_attribs.data());
    if (!phys_ctx && phys_major == 3 && req_minor > 0) {
        // Relax the minor version only. Never downgrade reset behavior.
        fns_->getError();
        ctx_attribs[minor_index] = kEglNone;
        phys_ctx = fns_->createContext(phys_display_, phys_cfg, phys_share, ctx_attribs.data());
    }
    if (!phys_ctx) {
        const EGLint error = fns_->getError();
        set_error(error == kEglSuccess ? kEglBadMatch : error);
        return nullptr;
    }

    auto rec = std::make_unique<ContextRecord>();
    rec->reset_strategy = strategy;
    rec->phys_ctx = phys_ctx;
    rec->config = config;
    rec->config_id = cfg_id;
    rec->client_version = phys_major;
    rec->client_api = kEglOpenglEsApi;
    const EGLContext handle =
        reinterpret_cast<EGLContext>(kContextHandleMask | (next_handle_id_++));
    rec->handle = handle;
    contexts_.emplace(handle, std::move(rec));
    static startup::First first_context;
    first_context.mark("guest_context_ready");
    set_error(kEglSuccess);
    return handle;
}

EGLBoolean HostEglLayer::egl_destroy_context(EGLDisplay dpy, EGLContext ctx) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    auto it = contexts_.find(ctx);
    if (it == contexts_.end() || !it->second) {
        return set_error(kEglBadContext);
    }
    it->second->pending_destroy = true;
    reap_context_if_unreferenced_locked(it->second.get());
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_make_current(EGLDisplay dpy,
                                          EGLSurface draw,
                                          EGLSurface read,
                                          EGLContext ctx) {
    // Check live window surface sizes outside mu_ before locking.
    uint64_t draw_sid = 0;
    uint64_t read_sid = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!validate_display_locked(dpy, true)) {
            return set_error(kEglNotInitialized);
        }
        if (draw) {
            auto it = surfaces_.find(draw);
            if (it != surfaces_.end() && it->second && it->second->is_window) {
                draw_sid = it->second->host_surface_id;
            }
        }
        if (read && read != draw) {
            auto it = surfaces_.find(read);
            if (it != surfaces_.end() && it->second && it->second->is_window) {
                read_sid = it->second->host_surface_id;
            }
        }
    }

    int32_t draw_live_w = 0, draw_live_h = 0;
    int32_t read_live_w = 0, read_live_h = 0;
    if (draw_sid != 0) {
        HostSurfaceRegistry::instance().get_surface_size(draw_sid, &draw_live_w, &draw_live_h);
    }
    if (read_sid != 0) {
        HostSurfaceRegistry::instance().get_surface_size(read_sid, &read_live_w, &read_live_h);
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }

    auto& st = tls();
    ContextRecord* new_ctx = nullptr;
    SurfaceRecord* new_draw = nullptr;
    SurfaceRecord* new_read = nullptr;

    if (ctx == nullptr) {
        if (draw != nullptr || read != nullptr) {
            return set_error(kEglBadMatch);
        }
    } else {
        auto cit = contexts_.find(ctx);
        if (cit == contexts_.end() || !cit->second) {
            return set_error(kEglBadContext);
        }
        new_ctx = cit->second.get();
        if ((draw == nullptr) != (read == nullptr)) {
            return set_error(kEglBadMatch);
        }
        if (draw != nullptr) {
            auto dit = surfaces_.find(draw);
            if (dit == surfaces_.end() || !dit->second) {
                return set_error(kEglBadSurface);
            }
            new_draw = dit->second.get();
            if (new_draw->is_window && draw_live_w > 0 && draw_live_h > 0 &&
                (draw_live_w != new_draw->width || draw_live_h != new_draw->height)) {
                recreate_window_pbuffer_locked(*new_draw, draw_live_w, draw_live_h);
            }
        }
        if (read != nullptr) {
            auto rit = surfaces_.find(read);
            if (rit == surfaces_.end() || !rit->second) {
                return set_error(kEglBadSurface);
            }
            new_read = rit->second.get();
            if (new_read != new_draw && new_read->is_window && read_live_w > 0 && read_live_h > 0 &&
                (read_live_w != new_read->width || read_live_h != new_read->height)) {
                recreate_window_pbuffer_locked(*new_read, read_live_w, read_live_h);
            }
        }
    }

    void* phys_draw = new_draw ? new_draw->phys_pbuffer : nullptr;
    void* phys_read = new_read ? new_read->phys_pbuffer : nullptr;
    void* phys_ctx = new_ctx ? new_ctx->phys_ctx : nullptr;

    if (!fns_->makeCurrent(phys_display_, phys_draw, phys_read, phys_ctx)) {
        const EGLint phys_err = fns_->getError ? fns_->getError() : kEglBadAccess;
        return set_error(phys_err != kEglSuccess ? phys_err : kEglBadAccess);
    }

    // Increment new refs before decrementing old refs so rebinding same objects never reaps them.
    if (new_ctx) ++new_ctx->bound_threads;
    if (new_draw) ++new_draw->bound_count;
    if (new_read) ++new_read->bound_count;

    EGLContext old_ctx = st.current_context;
    EGLSurface old_draw = st.current_draw;
    EGLSurface old_read = st.current_read;

    st.current_display = ctx ? dpy : nullptr;
    st.current_context = ctx;
#ifdef __APPLE__
    st.bound = new_ctx;
#endif
    st.current_draw = draw;
    st.current_read = read;

    if (new_ctx && !new_ctx->driver_checked) {
        const auto get = HostGlesDispatch::instance().core().getString;
        const auto query = [get](GLenum key) {
            const auto* value = get ? reinterpret_cast<const char*>(get(key)) : nullptr;
            return value ? value : "";
        };
        renderer_ = query(0x1f01);  // GL_RENDERER
        version_ = query(0x1f02);   // GL_VERSION
        const auto* extensions = renderer_.starts_with("ANGLE") ? query(0x1f03) : "";
        if (const char* trace = std::getenv("ARTLET_TRACE_WEBVIEW");
            trace && !std::strcmp(trace, "1") && new_ctx->reset_strategy == kLoseContextOnReset) {
            const auto get_int = HostGlesDispatch::instance().core().getIntegerv;
            const auto* available = query(0x1f03);
            if (get_int && (has_extension(available, "GL_EXT_robustness") ||
                            has_extension(available, "GL_KHR_robustness"))) {
                GLint actual = 0;
                get_int(0x8256 /* GL_RESET_NOTIFICATION_STRATEGY */, &actual);
                std::fprintf(stderr, "[EGL] robustness=%s GL_RESET_NOTIFICATION_STRATEGY=%x\n",
                             robustness_ == Robustness::Ext ? "EXT" : "core", actual);
            }
        }
        rules_ = GraphicsPolicy::instance().workarounds(renderer_, version_, extensions);
        new_ctx->rules = rules_;
        new_ctx->driver_checked = true;
    }
    st.rules = new_ctx ? new_ctx->rules : GlesWorkarounds{};

    if (old_ctx) {
        auto it = contexts_.find(old_ctx);
        if (it != contexts_.end() && it->second) {
            if (it->second->bound_threads > 0) --it->second->bound_threads;
            reap_context_if_unreferenced_locked(it->second.get());
        }
    }
    if (old_draw) {
        auto it = surfaces_.find(old_draw);
        if (it != surfaces_.end() && it->second) {
            if (it->second->bound_count > 0) --it->second->bound_count;
            reap_surface_if_unreferenced_locked(it->second.get());
        }
    }
    if (old_read) {
        auto it = surfaces_.find(old_read);
        if (it != surfaces_.end() && it->second) {
            if (it->second->bound_count > 0) --it->second->bound_count;
            reap_surface_if_unreferenced_locked(it->second.get());
        }
    }

    if (new_draw && new_draw->is_window) {
        static startup::First first_binding;
        first_binding.mark("guest_window_bound");
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLContext HostEglLayer::egl_get_current_context() {
    return tls().current_context;
}

EGLSurface HostEglLayer::egl_get_current_surface(EGLint readdraw) {
    if (readdraw == kEglDraw) return tls().current_draw;
    if (readdraw == kEglRead) return tls().current_read;
    set_error(kEglBadParameter);
    return nullptr;
}

EGLDisplay HostEglLayer::egl_get_current_display() {
    return tls().current_display;
}

EGLBoolean HostEglLayer::egl_query_context(EGLDisplay dpy,
                                           EGLContext ctx,
                                           EGLint attribute,
                                           EGLint* value) {
    if (!value) return set_error(kEglBadParameter);
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        return set_error(kEglNotInitialized);
    }
    auto it = contexts_.find(ctx);
    if (it == contexts_.end() || !it->second) {
        return set_error(kEglBadContext);
    }
    switch (attribute) {
        case kEglConfigId:
            *value = it->second->config_id;
            break;
        case kEglContextClientType:
            *value = static_cast<EGLint>(it->second->client_api);
            break;
        case kEglContextClientVersion:
            *value = it->second->client_version;
            break;
        case kEglRenderBuffer:
            *value = kEglBackBuffer;
            break;
        default:
            return set_error(kEglBadAttribute);
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_swap_buffers(EGLDisplay dpy, EGLSurface surface) {
    bool is_window = false;
    bool opaque_alpha = false;
    uint64_t host_surface_id = 0;
    int32_t w = 0;
    int32_t h = 0;
    int64_t pres_time_ns = 0;
    int32_t client_ver = 2;
    void* phys_draw_pb = nullptr;
    void* phys_read_pb = nullptr;
    void* phys_ctx = nullptr;
    void* phys_dpy = nullptr;
    bool need_temp_rebind = false;
    EGLint swap_interval = 1;
    std::shared_ptr<SwapState> pacing;
    std::shared_ptr<GlesFrameCopier> copier;

    auto& st = tls();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!validate_display_locked(dpy, true)) {
            return set_error(kEglNotInitialized);
        }
        auto sit = surfaces_.find(surface);
        if (sit == surfaces_.end() || !sit->second) {
            return set_error(kEglBadSurface);
        }
        SurfaceRecord& surf = *sit->second;
        if (!surf.is_window) {
            // Per EGL spec: eglSwapBuffers on a Pbuffer is a legal no-op.
            return set_error(kEglSuccess, kEglTrue);
        }
        if (st.current_draw != surface || st.current_context == nullptr) {
            return set_error(kEglBadSurface);
        }
        auto cit = contexts_.find(st.current_context);
        if (cit == contexts_.end() || !cit->second) {
            return set_error(kEglBadContext);
        }
        is_window = true;
        opaque_alpha = surf.opaque_alpha;
        host_surface_id = surf.host_surface_id;
        w = surf.width;
        h = surf.height;
        pres_time_ns = surf.presentation_time_ns;
        surf.presentation_time_ns = 0;
        client_ver = cit->second->client_version;
        phys_draw_pb = surf.phys_pbuffer;
        phys_ctx = cit->second->phys_ctx;
        phys_dpy = phys_display_;
        swap_interval = surf.swap_interval;
        pacing = surf.pacing;
        if (!cit->second->prefer_pixels) copier = surf.copier;

        if (st.current_read != surface && st.current_read != nullptr) {
            auto rit = surfaces_.find(st.current_read);
            if (rit != surfaces_.end() && rit->second) {
                phys_read_pb = rit->second->phys_pbuffer;
                need_temp_rebind = (phys_read_pb != phys_draw_pb);
            }
        }
    }

    if (!is_window || host_surface_id == 0 || w <= 0 || h <= 0) {
        return set_error(kEglBadSurface);
    }

    const auto& gl = HostGlesDispatch::instance().core();
    if (!gl.getIntegerv || !gl.pixelStorei || !gl.bindFramebuffer || !gl.readPixels) {
        return set_error(kEglBadAccess);
    }

    static startup::First first_swap;
    first_swap.mark("guest_swap_begin");

    auto& registry = HostSurfaceRegistry::instance();
    std::shared_ptr<ahb::Buffer> frame;
    const auto* fallback = registry.layer_fallback(host_surface_id, BufferProducer::Gles);
    if (copier && !fallback && !copier->capture(phys_draw_pb, w, h, frame)) {
        return set_error(kEglBadAccess);
    }
    if (frame) {
        if (!registry.publish_buffer(host_surface_id, std::move(frame), opaque_alpha,
                                     BufferProducer::Gles, pres_time_ns))
            return set_error(kEglBadNativeWindow);
    } else {
        // Readback is still required for SurfaceTexture, software UI and older packs.
        if (need_temp_rebind && !fns_->makeCurrent(phys_dpy, phys_draw_pb, phys_draw_pb, phys_ctx))
            return set_error(kEglBadAccess);

        std::vector<uint8_t> top_down;
        const bool read_ok = read_guest_window(gl, client_ver, w, h, opaque_alpha, top_down);
        if (need_temp_rebind && !fns_->makeCurrent(phys_dpy, phys_draw_pb, phys_read_pb, phys_ctx))
            return set_error(kEglBadAccess);

        if (!read_ok) return set_error(kEglBadAlloc);
        static startup::First first_readback;
        first_readback.mark("guest_readback_ready");

        if (!registry.publish_rgba(
                host_surface_id, top_down.data(), w, h, w * 4, pres_time_ns)) {
            return set_error(kEglBadNativeWindow);
        }
        if (!fallback) fallback = copier ? "image_copy_failed" : "mesa_d3d12_shadow";
        registry.record_gles_readback(fallback);
    }

    // Check for dynamic window surface resize after swap and update backing Pbuffer if needed.
    int32_t live_w = w, live_h = h;
    const bool size_ok =
        HostSurfaceRegistry::instance().get_surface_size(host_surface_id, &live_w, &live_h);

    {
        std::lock_guard<std::mutex> lock(mu_);
        ++swap_count_;
        auto sit = surfaces_.find(surface);
        if (sit != surfaces_.end() && sit->second) {
            SurfaceRecord& surf = *sit->second;
            if (size_ok && live_w > 0 && live_h > 0 && (live_w != surf.width || live_h != surf.height)) {
                if (recreate_window_pbuffer_locked(surf, live_w, live_h)) {
                    void* new_draw_pb = surf.phys_pbuffer;
                    void* cur_read_pb = (st.current_read == surface) ? new_draw_pb : phys_read_pb;
                    if (fns_ && fns_->makeCurrent) {
                        fns_->makeCurrent(phys_display_, new_draw_pb, cur_read_pb, phys_ctx);
                    }
                }
            }
        }
    }

    // Publish before pacing so this frame can be latched at the next VSync.
    // Only the small pacing state needs to outlive concurrent surface teardown.
    if (pacing) pace_swap(*pacing, swap_interval);
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_swap_buffers_with_damage(EGLDisplay dpy,
                                                      EGLSurface surface,
                                                      const EGLint* /*rects*/,
                                                      EGLint /*n_rects*/) {
    return egl_swap_buffers(dpy, surface);
}

EGLBoolean HostEglLayer::egl_set_damage_region(EGLDisplay dpy,
                                               EGLSurface surface,
                                               EGLint* /*rects*/,
                                               EGLint /*n_rects*/) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) return set_error(kEglNotInitialized);
    if (surfaces_.find(surface) == surfaces_.end()) return set_error(kEglBadSurface);
    return set_error(kEglSuccess, kEglTrue);
}

EGLBoolean HostEglLayer::egl_presentation_time_android(EGLDisplay dpy,
                                                       EGLSurface surface,
                                                       int64_t time_ns) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) return set_error(kEglNotInitialized);
    auto it = surfaces_.find(surface);
    if (it == surfaces_.end() || !it->second) return set_error(kEglBadSurface);
    it->second->presentation_time_ns = time_ns;
    return set_error(kEglSuccess, kEglTrue);
}

EGLImage HostEglLayer::egl_create_image_khr(EGLDisplay dpy,
                                            EGLContext ctx,
                                            EGLenum target,
                                            EGLClientBuffer buffer,
                                            const EGLint* attrib_list) {
    std::unique_lock lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return nullptr;
    }
    constexpr EGLenum native_buffer_android = 0x3140;
    if (target == native_buffer_android) {
        auto* b = static_cast<ahb::Buffer*>(buffer);
        if (ctx || !ahb::can_image(b)) {
            set_error(ctx ? kEglBadContext : kEglBadParameter);
            return nullptr;
        }
        auto handle = reinterpret_cast<EGLImage>(kImageHandleMask | (next_handle_id_++));
        ahb::acquire(b);
        buffer_images_.emplace(handle, std::shared_ptr<ahb::Buffer>(b, ahb::release));
        set_error(kEglSuccess);
        return handle;
    }
    if (!fns_ || !fns_->createImageKHR) {
        set_error(kEglBadAlloc);
        return nullptr;
    }
    void* phys_ctx = nullptr;
    if (ctx != nullptr) {
        auto cit = contexts_.find(ctx);
        if (cit == contexts_.end() || !cit->second) {
            set_error(kEglBadContext);
            return nullptr;
        }
        phys_ctx = cit->second->phys_ctx;
    }
    void* phys_img;
#ifdef __APPLE__
    if (target == kEglGlTexture2DKhr && metal_texture_export_) {
        auto* current = tls().bound;
        if (!current || current->handle != ctx || phys_ctx != fns_->getCurrentContext()) {
            set_error(kEglBadContext);
            return nullptr;
        }
        // The current thread pins the context. The physical display outlives
        // eglTerminate, so no registry lock is needed during the GPU copy.
        lock.unlock();
        EGLint error = kEglBadParameter;
        phys_img = export_metal_texture(*fns_, phys_display_, buffer, attrib_list,
                                        current->saved_errors, error);
        if (!phys_img) {
            set_error(error);
            return nullptr;
        }
        lock.lock();
        if (!validate_display_locked(dpy, true) || current->pending_destroy) {
            fns_->destroyImageKHR(phys_display_, phys_img);
            set_error(kEglBadContext);
            return nullptr;
        }
    } else
#endif
    {
        phys_img = fns_->createImageKHR(phys_display_, phys_ctx, target, buffer, attrib_list);
        if (!phys_img) {
            set_error(fns_->getError ? fns_->getError() : kEglBadAlloc);
            return nullptr;
        }
    }
    const EGLImage handle = reinterpret_cast<EGLImage>(kImageHandleMask | (next_handle_id_++));
    images_.emplace(handle, phys_img);
    set_error(kEglSuccess);
    return handle;
}

EGLBoolean HostEglLayer::egl_destroy_image_khr(EGLDisplay dpy, EGLImage image) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) return set_error(kEglNotInitialized);
    if (buffer_images_.erase(image)) return set_error(kEglSuccess, kEglTrue);
    auto it = images_.find(image);
    if (it == images_.end()) return set_error(kEglBadParameter);
    void* phys_img = it->second;
    images_.erase(it);
    if (fns_ && fns_->destroyImageKHR && phys_img) {
        fns_->destroyImageKHR(phys_display_, phys_img);
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLSync HostEglLayer::egl_create_sync_khr(EGLDisplay dpy, EGLenum type, const EGLint* attrib_list) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return nullptr;
    }
    if (!fns_ || !fns_->createSyncKHR) {
        set_error(kEglBadAlloc);
        return nullptr;
    }
    void* phys_sync = fns_->createSyncKHR(phys_display_, type, attrib_list);
    if (!phys_sync) {
        set_error(fns_->getError ? fns_->getError() : kEglBadAlloc);
        return nullptr;
    }
    const EGLSync handle = reinterpret_cast<EGLSync>(kSyncHandleMask | (next_handle_id_++));
    syncs_.emplace(handle, phys_sync);
    set_error(kEglSuccess);
    return handle;
}

EGLBoolean HostEglLayer::egl_destroy_sync_khr(EGLDisplay dpy, EGLSync sync) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) return set_error(kEglNotInitialized);
    auto it = syncs_.find(sync);
    if (it == syncs_.end()) return set_error(kEglBadParameter);
    void* phys_sync = it->second;
    syncs_.erase(it);
    if (fns_ && fns_->destroySyncKHR && phys_sync) {
        fns_->destroySyncKHR(phys_display_, phys_sync);
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLint HostEglLayer::egl_client_wait_sync_khr(EGLDisplay dpy,
                                              EGLSync sync,
                                              EGLint flags,
                                              EGLTime timeout) {
    void* phys_sync = nullptr;
    void* phys_dpy = nullptr;
    EGLint (*wait_fn)(void*, void*, EGLint, EGLTime) = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!validate_display_locked(dpy, true)) {
            set_error(kEglNotInitialized);
            return 0;
        }
        auto it = syncs_.find(sync);
        if (it == syncs_.end() || !fns_ || !fns_->clientWaitSyncKHR) {
            set_error(kEglBadParameter);
            return 0;
        }
        phys_sync = it->second;
        phys_dpy = phys_display_;
        wait_fn = fns_->clientWaitSyncKHR;
    }
    set_error(kEglSuccess);
    return wait_fn(phys_dpy, phys_sync, flags, timeout);
}

EGLBoolean HostEglLayer::egl_get_sync_attrib_khr(EGLDisplay dpy,
                                                 EGLSync sync,
                                                 EGLint attribute,
                                                 EGLint* value) {
    if (!value) return set_error(kEglBadParameter);
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) return set_error(kEglNotInitialized);
    auto it = syncs_.find(sync);
    if (it == syncs_.end() || !fns_ || !fns_->getSyncAttribKHR) {
        return set_error(kEglBadParameter);
    }
    if (!fns_->getSyncAttribKHR(phys_display_, it->second, attribute, value)) {
        return set_error(kEglBadAttribute);
    }
    return set_error(kEglSuccess, kEglTrue);
}

EGLint HostEglLayer::egl_wait_sync_khr(EGLDisplay dpy, EGLSync sync, EGLint flags) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglNotInitialized);
        return kEglFalse;
    }
    auto it = syncs_.find(sync);
    if (it == syncs_.end()) {
        set_error(kEglBadParameter);
        return kEglFalse;
    }
    if (fns_ && fns_->waitSyncKHR) {
        auto result = fns_->waitSyncKHR(phys_display_, it->second, flags);
        set_error(result == kEglTrue ? kEglSuccess : fns_->getError());
        return result;
    }
    set_error(kEglBadMatch);
    return kEglFalse;
}

EGLint HostEglLayer::egl_dup_native_fence_fd(EGLDisplay dpy, EGLSync sync) {
    std::lock_guard guard(mu_);
    if (!validate_display_locked(dpy, true)) {
        set_error(kEglBadDisplay);
        return -1;
    }
    auto it = syncs_.find(sync);
    if (it == syncs_.end() || !fns_->dupNativeFenceFDANDROID) {
        set_error(kEglBadParameter);
        return -1;
    }
    int fd = fns_->dupNativeFenceFDANDROID(phys_display_, it->second);
    set_error(fd < 0 ? fns_->getError() : kEglSuccess);
    return fd;
}

EGLProc HostEglLayer::egl_get_proc_address(const char* procname) {
    if (!procname || procname[0] == '\0') return nullptr;
    if (std::strncmp(procname, "egl", 3) == 0) {
        if (std::strcmp(procname, "eglCreateImageKHR") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglCreateImageKHR);
        }
        if (std::strcmp(procname, "eglCreateImage") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglCreateImage);
        }
        if (std::strcmp(procname, "eglDestroyImageKHR") == 0 ||
            std::strcmp(procname, "eglDestroyImage") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglDestroyImageKHR);
        }
        if (std::strcmp(procname, "eglCreateSyncKHR") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglCreateSyncKHR);
        }
        if (std::strcmp(procname, "eglCreateSync") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglCreateSync);
        }
        if (std::strcmp(procname, "eglDestroySyncKHR") == 0 ||
            std::strcmp(procname, "eglDestroySync") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglDestroySyncKHR);
        }
        if (std::strcmp(procname, "eglClientWaitSyncKHR") == 0 ||
            std::strcmp(procname, "eglClientWaitSync") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglClientWaitSyncKHR);
        }
        if (std::strcmp(procname, "eglGetSyncAttribKHR") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglGetSyncAttribKHR);
        }
        if (std::strcmp(procname, "eglGetSyncAttrib") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglGetSyncAttrib);
        }
        if (std::strcmp(procname, "eglWaitSyncKHR") == 0 ||
            std::strcmp(procname, "eglWaitSync") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglWaitSyncKHR);
        }
        if (std::strcmp(procname, "eglPresentationTimeANDROID") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglPresentationTimeANDROID);
        }
        if (std::strcmp(procname, "eglSwapBuffersWithDamageKHR") == 0 ||
            std::strcmp(procname, "eglSwapBuffersWithDamageEXT") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglSwapBuffersWithDamageKHR);
        }
        if (std::strcmp(procname, "eglSetDamageRegionKHR") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglSetDamageRegionKHR);
        }
        if (std::strcmp(procname, "eglGetNativeClientBufferANDROID") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglGetNativeClientBufferANDROID);
        }
        if (std::strcmp(procname, "eglDupNativeFenceFDANDROID") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglDupNativeFenceFDANDROID);
        }
        if (std::strcmp(procname, "eglGetPlatformDisplay") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglGetPlatformDisplay);
        }
        if (std::strcmp(procname, "eglGetPlatformDisplayEXT") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglGetPlatformDisplayEXT);
        }
        if (std::strcmp(procname, "eglCreatePlatformWindowSurface") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglCreatePlatformWindowSurface);
        }
        if (std::strcmp(procname, "eglCreatePlatformWindowSurfaceEXT") == 0) {
            return reinterpret_cast<EGLProc>(&artlet_eglCreatePlatformWindowSurfaceEXT);
        }
        if (std::strcmp(procname, "eglGetError") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetError);
        if (std::strcmp(procname, "eglGetDisplay") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetDisplay);
        if (std::strcmp(procname, "eglInitialize") == 0) return reinterpret_cast<EGLProc>(&artlet_eglInitialize);
        if (std::strcmp(procname, "eglTerminate") == 0) return reinterpret_cast<EGLProc>(&artlet_eglTerminate);
        if (std::strcmp(procname, "eglQueryString") == 0) return reinterpret_cast<EGLProc>(&artlet_eglQueryString);
        if (std::strcmp(procname, "eglGetConfigs") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetConfigs);
        if (std::strcmp(procname, "eglChooseConfig") == 0) return reinterpret_cast<EGLProc>(&artlet_eglChooseConfig);
        if (std::strcmp(procname, "eglGetConfigAttrib") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetConfigAttrib);
        if (std::strcmp(procname, "eglCreateWindowSurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCreateWindowSurface);
        if (std::strcmp(procname, "eglCreatePbufferSurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCreatePbufferSurface);
        if (std::strcmp(procname, "eglDestroySurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglDestroySurface);
        if (std::strcmp(procname, "eglQuerySurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglQuerySurface);
        if (std::strcmp(procname, "eglBindTexImage") == 0) return reinterpret_cast<EGLProc>(&artlet_eglBindTexImage);
        if (std::strcmp(procname, "eglReleaseTexImage") == 0) return reinterpret_cast<EGLProc>(&artlet_eglReleaseTexImage);
        if (std::strcmp(procname, "eglCopyBuffers") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCopyBuffers);
        if (std::strcmp(procname, "eglCreatePixmapSurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCreatePixmapSurface);
        if (std::strcmp(procname, "eglCreatePlatformPixmapSurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCreatePlatformPixmapSurface);
        if (std::strcmp(procname, "eglCreatePbufferFromClientBuffer") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCreatePbufferFromClientBuffer);
        if (std::strcmp(procname, "eglSurfaceAttrib") == 0) return reinterpret_cast<EGLProc>(&artlet_eglSurfaceAttrib);
        if (std::strcmp(procname, "eglBindAPI") == 0) return reinterpret_cast<EGLProc>(&artlet_eglBindAPI);
        if (std::strcmp(procname, "eglQueryAPI") == 0) return reinterpret_cast<EGLProc>(&artlet_eglQueryAPI);
        if (std::strcmp(procname, "eglWaitClient") == 0) return reinterpret_cast<EGLProc>(&artlet_eglWaitClient);
        if (std::strcmp(procname, "eglWaitGL") == 0) return reinterpret_cast<EGLProc>(&artlet_eglWaitGL);
        if (std::strcmp(procname, "eglWaitNative") == 0) return reinterpret_cast<EGLProc>(&artlet_eglWaitNative);
        if (std::strcmp(procname, "eglReleaseThread") == 0) return reinterpret_cast<EGLProc>(&artlet_eglReleaseThread);
        if (std::strcmp(procname, "eglSwapInterval") == 0) return reinterpret_cast<EGLProc>(&artlet_eglSwapInterval);
        if (std::strcmp(procname, "eglCreateContext") == 0) return reinterpret_cast<EGLProc>(&artlet_eglCreateContext);
        if (std::strcmp(procname, "eglDestroyContext") == 0) return reinterpret_cast<EGLProc>(&artlet_eglDestroyContext);
        if (std::strcmp(procname, "eglMakeCurrent") == 0) return reinterpret_cast<EGLProc>(&artlet_eglMakeCurrent);
        if (std::strcmp(procname, "eglGetCurrentContext") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetCurrentContext);
        if (std::strcmp(procname, "eglGetCurrentSurface") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetCurrentSurface);
        if (std::strcmp(procname, "eglGetCurrentDisplay") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetCurrentDisplay);
        if (std::strcmp(procname, "eglQueryContext") == 0) return reinterpret_cast<EGLProc>(&artlet_eglQueryContext);
        if (std::strcmp(procname, "eglSwapBuffers") == 0) return reinterpret_cast<EGLProc>(&artlet_eglSwapBuffers);
        if (std::strcmp(procname, "eglGetProcAddress") == 0) return reinterpret_cast<EGLProc>(&artlet_eglGetProcAddress);
        return nullptr;
    }
    if (std::strcmp(procname, "glEGLImageTargetTexture2DOES") == 0) {
        return reinterpret_cast<EGLProc>(&artlet_glEGLImageTargetTexture2DOES);
    }
    if (std::strcmp(procname, "glEGLImageTargetRenderbufferStorageOES") == 0) {
        return reinterpret_cast<EGLProc>(&artlet_glEGLImageTargetRenderbufferStorageOES);
    }
    return reinterpret_cast<EGLProc>(HostGlesDispatch::instance().resolve_proc(procname));
}

std::shared_ptr<ahb::Buffer> HostEglLayer::native_buffer(EGLImage image) const {
    std::lock_guard guard(mu_);
    auto it = buffer_images_.find(image);
    return it == buffer_images_.end() ? nullptr : it->second;
}

bool HostEglLayer::use_window_display(EGLDisplay display) {
    std::lock_guard guard(mu_);
    if (!display || (phys_loaded_ && phys_display_ != display)) return false;
    phys_display_ = display;
    return ensure_physical_display_locked() && fns_->destroyImageKHR &&
           fns_->destroySyncKHR && fns_->clientWaitSyncKHR;
}

std::shared_ptr<ahb::Buffer> HostEglLayer::adopt_window_image(
        EGLDisplay display, EGLImage image, EGLSync sync, uint32_t width, uint32_t height) {
    // The window display was selected at startup. Consume both handles
    // even if wrapping the image fails and HWUI must publish RGBA instead.
    auto ref = std::shared_ptr<void>(image, [display, destroy = fns_->destroyImageKHR](void* p) {
        destroy(display, p);
    });
    auto* buffer = ahb::adopt_image(width, height, std::move(ref));
    if (sync) {
        auto ready = std::shared_ptr<void>(sync, [display, destroy = fns_->destroySyncKHR](void* p) {
            destroy(display, p);
        });
        if (buffer) attach_image_fence(buffer, *fns_, display, ready);
    }
    return {buffer, ahb::release};
}

std::shared_ptr<void> HostEglLayer::import_buffer_image(const ahb::ExternalImage& source) {
    std::lock_guard guard(mu_);
    if (!ensure_physical_display_locked() || !fns_->createImageKHR || !fns_->destroyImageKHR)
        return {};
    auto dpy = phys_display_;
    const char* extensions = fns_->queryString(dpy, kEglExtensions);
    if (!extensions) return {};
    void* image = nullptr;
#if defined(__APPLE__)
    if (!source.metal_texture || !std::strstr(extensions, "EGL_ANGLE_metal_texture_client_buffer"))
        return {};
    constexpr EGLenum kMetalTextureAngle = 0x34a7;
    image = fns_->createImageKHR(dpy, nullptr, kMetalTextureAngle, source.metal_texture, nullptr);
#elif defined(__linux__)
    if (source.fd < 0 || !std::strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers"))
        return {};
    constexpr EGLint kAbgr8888 = 0x34324241;  // DRM_FORMAT_ABGR8888 (RGBA byte order)
    const EGLint attrs[] = {
        EGL_WIDTH, EGLint(source.width), EGL_HEIGHT, EGLint(source.height),
        EGL_LINUX_DRM_FOURCC_EXT, kAbgr8888, EGL_DMA_BUF_PLANE0_FD_EXT, source.fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGLint(source.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGLint(source.stride),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0, EGL_NONE};
    image = fns_->createImageKHR(dpy, nullptr, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
#endif
    if (!image) return {};
    return {image, [dpy, destroy = fns_->destroyImageKHR](void* value) { destroy(dpy, value); }};
}

bool HostEglLayer::ensure_transfer_context_locked(EGLConfig config) {
    auto& egl = *fns_;
    const auto dpy = phys_display_;
    if (!transfer_context_) {
#ifdef __APPLE__
        // Metal storage can be private. Download through an ES3 pack buffer.
        const EGLint attrs[] = {kEglContextClientVersion, 3, kEglNone};
#else
        const EGLint attrs[] = {kEglContextClientVersion, 2, kEglNone};
#endif
        transfer_context_ = egl.createContext(dpy, config, nullptr, attrs);
        if (!transfer_context_) return false;
    }
    if (!transfer_surface_) {
        const EGLint attrs[] = {kEglWidth, 1, kEglHeight, 1, kEglNone};
        transfer_surface_ = egl.createPbufferSurface(dpy, config, attrs);
        if (!transfer_surface_) return false;
    }
    return true;
}

#ifdef __APPLE__
// ANGLE's Metal client wait needs a current context on the producer
// display. A legacy drawable may acquire from the UI thread without one.
bool HostEglLayer::wait_image_fence(EGLDisplay dpy, EGLSync fence) {
    std::lock_guard transfer(transfer_mu_);
    EGLConfig config;
    {
        std::lock_guard guard(mu_);
        if (!phys_ready_ || phys_display_ != dpy || configs_.empty()) return false;
        config = configs_.front().phys_config;
    }
    if (!ensure_transfer_context_locked(config)) return false;
    auto& egl = *fns_;
    const auto prev = egl.getCurrentContext();
    const auto display = egl.getCurrentDisplay();
    const auto draw = egl.getCurrentSurface(kEglDraw);
    const auto read = egl.getCurrentSurface(kEglRead);
    if (!egl.makeCurrent(dpy, transfer_surface_, transfer_surface_, transfer_context_)) return false;
    constexpr EGLint kSatisfied = 0x30f6;
    const bool ready = egl.clientWaitSyncKHR(dpy, fence, 0, ~EGLTime{0}) == kSatisfied;
    return egl.makeCurrent(prev ? display : dpy, draw, read, prev) && ready;
}
#endif

bool HostEglLayer::transfer_buffer(std::shared_ptr<void>& image, int width, int height,
                                   void* pixels, bool upload) {
    // The physical display outlives logical eglTerminate. Never hold the guest
    // registry lock across a GPU wait or disturb guest FBO / pixel-store state.
    std::lock_guard transfer(transfer_mu_);
    EGLConfig config;
    {
        std::lock_guard guard(mu_);
        if (!phys_ready_ || !fns_->createImageKHR || !fns_->destroyImageKHR) return false;
        config = configs_.front().phys_config;
    }
    auto& egl = *fns_;
    const auto dpy = phys_display_;
    auto& driver = HostGlesDispatch::instance();
    const auto& gl = driver.core();
    if (!gl.eglImageTargetTexture2DOES || !gl.genTextures || !gl.deleteTextures ||
        !gl.bindTexture || !gl.texImage2D || !gl.texSubImage2D || !gl.readPixels ||
        !gl.bindFramebuffer || !gl.finish || !gl.getError) return false;
    auto own = [dpy, destroy = egl.destroyImageKHR](void* handle) {
        return std::shared_ptr<void>(handle, [dpy, destroy](void* value) {
            if (value) destroy(dpy, value);
        });
    };
#ifdef __APPLE__
    if (!image && upload) {
        const auto* ext = egl.queryString(dpy, kEglExtensions);
        if (ext && std::strstr(ext, "EGL_ANGLE_metal_texture_client_buffer")) {
            image = own(ahb::create_metal_image(dpy, egl.createImageKHR, width, height, pixels));
            return image != nullptr;
        }
    }
#endif
    if (!ensure_transfer_context_locked(config)) return false;
    const auto prev = egl.getCurrentContext();
    const auto display = egl.getCurrentDisplay();
    const auto draw = egl.getCurrentSurface(kEglDraw);
    const auto read = egl.getCurrentSurface(kEglRead);
    if (!egl.makeCurrent(dpy, transfer_surface_, transfer_surface_, transfer_context_)) return false;
    GLuint tex = 0;
    gl.genTextures(1, &tex);
    gl.bindTexture(kGlTexture2D, tex);
    bool ok = tex != 0;
    if (!image && upload) {
        gl.texImage2D(kGlTexture2D, 0, kGlRgba, width, height, 0, kGlRgba, kGlUnsignedByte, pixels);
        const EGLint attrs[] = {kEglImagePreservedKhr, kEglTrue, kEglNone};
        image = own(egl.createImageKHR(dpy, transfer_context_, kEglGlTexture2DKhr,
                                      reinterpret_cast<void*>(uintptr_t(tex)), attrs));
        ok = ok && image != nullptr;
    } else if (image) {
        gl.eglImageTargetTexture2DOES(kGlTexture2D, image.get());
        if (upload) {
            gl.texSubImage2D(kGlTexture2D, 0, 0, 0, width, height, kGlRgba, kGlUnsignedByte, pixels);
        } else {
            auto gen = reinterpret_cast<void (*)(GLsizei, GLuint*)>(driver.resolve_proc("glGenFramebuffers"));
            auto del = reinterpret_cast<void (*)(GLsizei, const GLuint*)>(driver.resolve_proc("glDeleteFramebuffers"));
            auto attach = reinterpret_cast<void (*)(GLenum, GLenum, GLenum, GLuint, GLint)>(
                driver.resolve_proc("glFramebufferTexture2D"));
            auto status = reinterpret_cast<GLenum (*)(GLenum)>(driver.resolve_proc("glCheckFramebufferStatus"));
            ok = ok && gen && del && attach && status;
            if (ok) {
                GLuint fb = 0;
                gen(1, &fb);
                gl.bindFramebuffer(kGlFramebuffer, fb);
                attach(kGlFramebuffer, 0x8ce0, kGlTexture2D, tex, 0);
                ok = fb && status(kGlFramebuffer) == 0x8cd5;
                if (ok) {
#ifdef __APPLE__
                    ok = read_pack_buffer(gl, width, height, [&](const uint8_t* bytes) {
                        std::memcpy(pixels, bytes, size_t(width) * height * 4);
                    });
#else
                    gl.readPixels(0, 0, width, height, kGlRgba, kGlUnsignedByte, pixels);
#endif
                }
                gl.bindFramebuffer(kGlFramebuffer, 0);
                del(1, &fb);
            }
        }
    } else {
        ok = false;
    }
    // Synchronous unlock returns -1. All previously bound siblings must see
    // the new pixels before we hand ownership back to a different context.
    if (upload) gl.finish();
    gl.deleteTextures(1, &tex);
    ok = gl.getError() == kGlNoError && ok;
    if (!egl.makeCurrent(prev ? display : dpy, draw, read, prev)) return false;
    return ok;
}

void* HostEglLayer::resolve_physical_image(EGLImage image) const {
    if (!image) return nullptr;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = images_.find(image);
    return (it != images_.end()) ? it->second : image;
}

void* HostEglLayer::create_physical_gl_texture_image(uint32_t gl_tex_2d) {
    if (gl_tex_2d == 0) return nullptr;
    std::lock_guard<std::mutex> lock(mu_);
    if (!phys_ready_ || !fns_ || !fns_->createImageKHR) return nullptr;
    auto& st = tls();
    if (!st.current_context) return nullptr;
    auto cit = contexts_.find(st.current_context);
    if (cit == contexts_.end() || !cit->second) return nullptr;
    const EGLint attribs[] = {kEglImagePreservedKhr, kEglTrue, kEglNone};
    return fns_->createImageKHR(phys_display_, cit->second->phys_ctx, kEglGlTexture2DKhr,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(gl_tex_2d)), attribs);
}

void HostEglLayer::destroy_physical_image(void* phys_image) {
    if (!phys_image) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (phys_ready_ && fns_ && fns_->destroyImageKHR) {
        fns_->destroyImageKHR(phys_display_, phys_image);
    }
}

int32_t HostEglLayer::current_context_client_version() const {
    auto& st = tls();
    if (!st.current_context) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = contexts_.find(st.current_context);
    return (it != contexts_.end() && it->second) ? it->second->client_version : 0;
}

GlesWorkarounds HostEglLayer::current_workarounds() {
    return tls().rules;
}

uint32_t HostEglLayer::guest_gl_error() {
#ifdef __APPLE__
    if (auto* ctx = tls().bound; ctx && !ctx->saved_errors.empty()) {
        const auto error = ctx->saved_errors.front();
        ctx->saved_errors.erase(ctx->saved_errors.begin());
        return error;
    }
#endif
    auto get = HostGlesDispatch::instance().core().getError;
    return get ? get() : kGlNoError;
}

void HostEglLayer::prefer_pixel_swaps() {
    std::lock_guard lock(mu_);
    const auto it = contexts_.find(tls().current_context);
    if (it == contexts_.end() || it->second->prefer_pixels) return;
    it->second->prefer_pixels = true;
    std::fprintf(stderr, "[Artlet][GLES] Mesa D3D12 shadow rendering: using pixel swaps for this context\n");
}

void* HostEglLayer::current_logical_context() const {
    return tls().current_context;
}

HostEglStats HostEglLayer::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    HostEglStats s{};
    s.renderer = renderer_;
    s.version = version_;
    s.rules = rules_;
    s.live_displays = (default_display_ && default_display_->init_count > 0) ? 1u : 0u;
    s.live_contexts = contexts_.size();
    s.live_surfaces = surfaces_.size();
    s.live_images = images_.size() + buffer_images_.size();
    s.live_syncs = syncs_.size();
    s.swap_count = swap_count_;
    return s;
}

SwapTimeline HostEglLayer::display_timeline() {
    std::lock_guard lock(pace_mu_);
    return timeline_;
}

void HostEglLayer::set_refresh_callback(RefreshCallback callback) {
    std::lock_guard lock(pace_mu_);
    refresh_callback_ = callback;
}

void HostEglLayer::on_vsync(int64_t intended_ns, int64_t period_ns) {
    RefreshCallback changed = nullptr;
    {
        std::lock_guard lock(pace_mu_);
        if (timeline_.period_ns != period_ns) changed = refresh_callback_;
        timeline_ = {intended_ns, period_ns};
        pace_cv_.notify_all();
    }
    // This posts messages to native Loopers. They can query the clock again.
    if (changed) changed(period_ns);
}

void HostEglLayer::pace_swap(SwapState& state, int interval) {
    std::unique_lock lock(pace_mu_);
    if (interval == 0 || state.cancelled || shutting_down_) {
        state.last_release_ns = 0;
        return;
    }
    const auto now_ns = []() -> int64_t {
        struct timespec ts {};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
    };

    // Wait only for the remaining time. A pulse that arrived during guest
    // rendering already counts. The timeout keeps GL-only producers running
    // when there are no Choreographer callbacks or this is the Looper thread.
    for (;;) {
        const int64_t target = timeline_.target(state.last_release_ns, interval);
        const int64_t now = now_ns();
        if (now >= target || timeline_.reached(target)) {
            state.last_release_ns = timeline_.release(target, now);
            return;
        }
        pace_cv_.wait_for(lock, std::chrono::nanoseconds(target - now));
        if (state.cancelled || shutting_down_) return;
    }
}

void HostEglLayer::cancel_swap(const std::shared_ptr<SwapState>& state) {
    if (!state) return;
    std::lock_guard lock(pace_mu_);
    state->cancelled = true;
    pace_cv_.notify_all();
}

void HostEglLayer::notify_shutdown() {
    std::lock_guard lock(pace_mu_);
    shutting_down_ = true;
    pace_cv_.notify_all();
}

// ---- Exported C entry points ----

namespace {

std::vector<EGLint> narrow_egl_attribs(const EGLAttrib* attrib_list) {
    std::vector<EGLint> narrow;
    if (attrib_list) {
        for (size_t i = 0; attrib_list[i] != kEglNone; i += 2) {
            narrow.push_back(static_cast<EGLint>(attrib_list[i]));
            narrow.push_back(static_cast<EGLint>(attrib_list[i + 1]));
        }
        narrow.push_back(kEglNone);
    }
    return narrow;
}

}  // namespace

extern "C" {

EGLint artlet_eglGetError(void) { return HostEglLayer::instance().egl_get_error(); }
EGLDisplay artlet_eglGetDisplay(EGLNativeDisplayType display_id) {
    return HostEglLayer::instance().egl_get_display(display_id);
}
EGLDisplay artlet_eglGetPlatformDisplay(EGLenum platform,
                                        void* native_display,
                                        const EGLAttrib* attrib_list) {
    return HostEglLayer::instance().egl_get_platform_display(platform, native_display, attrib_list);
}
EGLDisplay artlet_eglGetPlatformDisplayEXT(EGLenum platform,
                                           void* native_display,
                                           const EGLint* /*attrib_list*/) {
    return HostEglLayer::instance().egl_get_platform_display(platform, native_display, nullptr);
}
EGLBoolean artlet_eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
    return HostEglLayer::instance().egl_initialize(dpy, major, minor);
}
EGLBoolean artlet_eglTerminate(EGLDisplay dpy) {
    return HostEglLayer::instance().egl_terminate(dpy);
}
const char* artlet_eglQueryString(EGLDisplay dpy, EGLint name) {
    return HostEglLayer::instance().egl_query_string(dpy, name);
}
EGLBoolean artlet_eglGetConfigs(EGLDisplay dpy,
                                EGLConfig* configs,
                                EGLint config_size,
                                EGLint* num_config) {
    return HostEglLayer::instance().egl_get_configs(dpy, configs, config_size, num_config);
}
EGLBoolean artlet_eglChooseConfig(EGLDisplay dpy,
                                  const EGLint* attrib_list,
                                  EGLConfig* configs,
                                  EGLint config_size,
                                  EGLint* num_config) {
    return HostEglLayer::instance().egl_choose_config(dpy, attrib_list, configs, config_size,
                                                      num_config);
}
EGLBoolean artlet_eglGetConfigAttrib(EGLDisplay dpy,
                                     EGLConfig config,
                                     EGLint attribute,
                                     EGLint* value) {
    return HostEglLayer::instance().egl_get_config_attrib(dpy, config, attribute, value);
}
EGLSurface artlet_eglCreateWindowSurface(EGLDisplay dpy,
                                         EGLConfig config,
                                         EGLNativeWindowType win,
                                         const EGLint* attrib_list) {
    return HostEglLayer::instance().egl_create_window_surface(dpy, config, win, attrib_list);
}
EGLSurface artlet_eglCreatePlatformWindowSurface(EGLDisplay dpy,
                                                 EGLConfig config,
                                                 void* native_window,
                                                 const EGLAttrib* attrib_list) {
    std::vector<EGLint> narrow = narrow_egl_attribs(attrib_list);
    return HostEglLayer::instance().egl_create_window_surface(
        dpy, config, native_window, narrow.empty() ? nullptr : narrow.data());
}
EGLSurface artlet_eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy,
                                                    EGLConfig config,
                                                    void* native_window,
                                                    const EGLint* attrib_list) {
    return HostEglLayer::instance().egl_create_window_surface(dpy, config, native_window,
                                                              attrib_list);
}
EGLSurface artlet_eglCreatePbufferSurface(EGLDisplay dpy,
                                          EGLConfig config,
                                          const EGLint* attrib_list) {
    return HostEglLayer::instance().egl_create_pbuffer_surface(dpy, config, attrib_list);
}
EGLBoolean artlet_eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    return HostEglLayer::instance().egl_destroy_surface(dpy, surface);
}
EGLBoolean artlet_eglQuerySurface(EGLDisplay dpy,
                                  EGLSurface surface,
                                  EGLint attribute,
                                  EGLint* value) {
    return HostEglLayer::instance().egl_query_surface(dpy, surface, attribute, value);
}
EGLBoolean artlet_eglBindTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    return HostEglLayer::instance().egl_tex_image(dpy, surface, buffer, true);
}
EGLBoolean artlet_eglReleaseTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    return HostEglLayer::instance().egl_tex_image(dpy, surface, buffer, false);
}
// EGL core entry points remain discoverable without native pixmaps or OpenVG.
EGLBoolean artlet_eglCopyBuffers(EGLDisplay, EGLSurface, EGLNativePixmapType) {
    return HostEglLayer::set_error(kEglBadNativePixmap);
}
EGLSurface artlet_eglCreatePixmapSurface(EGLDisplay, EGLConfig, EGLNativePixmapType, const EGLint*) {
    HostEglLayer::set_error(kEglBadNativePixmap);
    return nullptr;
}
EGLSurface artlet_eglCreatePlatformPixmapSurface(EGLDisplay, EGLConfig, void*, const EGLAttrib*) {
    HostEglLayer::set_error(kEglBadNativePixmap);
    return nullptr;
}
EGLSurface artlet_eglCreatePbufferFromClientBuffer(EGLDisplay, EGLenum, EGLClientBuffer, EGLConfig, const EGLint*) {
    HostEglLayer::set_error(kEglBadParameter);
    return nullptr;
}
EGLBoolean artlet_eglSurfaceAttrib(EGLDisplay dpy,
                                   EGLSurface surface,
                                   EGLint attribute,
                                   EGLint value) {
    return HostEglLayer::instance().egl_surface_attrib(dpy, surface, attribute, value);
}
EGLBoolean artlet_eglBindAPI(EGLenum api) { return HostEglLayer::instance().egl_bind_api(api); }
EGLenum artlet_eglQueryAPI(void) { return HostEglLayer::instance().egl_query_api(); }
EGLBoolean artlet_eglWaitClient(void) { return HostEglLayer::instance().egl_wait_client(); }
EGLBoolean artlet_eglWaitGL(void) { return HostEglLayer::instance().egl_wait_gl(); }
EGLBoolean artlet_eglWaitNative(EGLint engine) {
    return HostEglLayer::instance().egl_wait_native(engine);
}
EGLBoolean artlet_eglReleaseThread(void) { return HostEglLayer::instance().egl_release_thread(); }
EGLBoolean artlet_eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    return HostEglLayer::instance().egl_swap_interval(dpy, interval);
}
EGLContext artlet_eglCreateContext(EGLDisplay dpy,
                                   EGLConfig config,
                                   EGLContext share_context,
                                   const EGLint* attrib_list) {
    return HostEglLayer::instance().egl_create_context(dpy, config, share_context, attrib_list);
}
EGLBoolean artlet_eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    return HostEglLayer::instance().egl_destroy_context(dpy, ctx);
}
EGLBoolean artlet_eglMakeCurrent(EGLDisplay dpy,
                                 EGLSurface draw,
                                 EGLSurface read,
                                 EGLContext ctx) {
    return HostEglLayer::instance().egl_make_current(dpy, draw, read, ctx);
}
EGLContext artlet_eglGetCurrentContext(void) {
    return HostEglLayer::instance().egl_get_current_context();
}
EGLSurface artlet_eglGetCurrentSurface(EGLint readdraw) {
    return HostEglLayer::instance().egl_get_current_surface(readdraw);
}
EGLDisplay artlet_eglGetCurrentDisplay(void) {
    return HostEglLayer::instance().egl_get_current_display();
}
EGLBoolean artlet_eglQueryContext(EGLDisplay dpy,
                                  EGLContext ctx,
                                  EGLint attribute,
                                  EGLint* value) {
    return HostEglLayer::instance().egl_query_context(dpy, ctx, attribute, value);
}
EGLBoolean artlet_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    return HostEglLayer::instance().egl_swap_buffers(dpy, surface);
}
EGLBoolean artlet_eglSwapBuffersWithDamageKHR(EGLDisplay dpy,
                                              EGLSurface surface,
                                              const EGLint* rects,
                                              EGLint n_rects) {
    return HostEglLayer::instance().egl_swap_buffers_with_damage(dpy, surface, rects, n_rects);
}
EGLBoolean artlet_eglSetDamageRegionKHR(EGLDisplay dpy,
                                        EGLSurface surface,
                                        EGLint* rects,
                                        EGLint n_rects) {
    return HostEglLayer::instance().egl_set_damage_region(dpy, surface, rects, n_rects);
}
EGLBoolean artlet_eglPresentationTimeANDROID(EGLDisplay dpy, EGLSurface surface, int64_t time_ns) {
    return HostEglLayer::instance().egl_presentation_time_android(dpy, surface, time_ns);
}
EGLImage artlet_eglCreateImage(EGLDisplay dpy,
                               EGLContext ctx,
                               EGLenum target,
                               EGLClientBuffer buffer,
                               const EGLAttrib* attrib_list) {
    std::vector<EGLint> narrow = narrow_egl_attribs(attrib_list);
    return HostEglLayer::instance().egl_create_image_khr(
        dpy, ctx, target, buffer, narrow.empty() ? nullptr : narrow.data());
}
EGLImage artlet_eglCreateImageKHR(EGLDisplay dpy,
                                  EGLContext ctx,
                                  EGLenum target,
                                  EGLClientBuffer buffer,
                                  const EGLint* attrib_list) {
    return HostEglLayer::instance().egl_create_image_khr(dpy, ctx, target, buffer, attrib_list);
}
EGLBoolean artlet_eglDestroyImageKHR(EGLDisplay dpy, EGLImage image) {
    return HostEglLayer::instance().egl_destroy_image_khr(dpy, image);
}
EGLSync artlet_eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib* attrib_list) {
    std::vector<EGLint> narrow = narrow_egl_attribs(attrib_list);
    return HostEglLayer::instance().egl_create_sync_khr(
        dpy, type, narrow.empty() ? nullptr : narrow.data());
}
EGLSync artlet_eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint* attrib_list) {
    return HostEglLayer::instance().egl_create_sync_khr(dpy, type, attrib_list);
}
EGLBoolean artlet_eglDestroySyncKHR(EGLDisplay dpy, EGLSync sync) {
    return HostEglLayer::instance().egl_destroy_sync_khr(dpy, sync);
}
EGLint artlet_eglClientWaitSyncKHR(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout) {
    return HostEglLayer::instance().egl_client_wait_sync_khr(dpy, sync, flags, timeout);
}
EGLBoolean artlet_eglGetSyncAttrib(EGLDisplay dpy,
                                   EGLSync sync,
                                   EGLint attribute,
                                   EGLAttrib* value) {
    if (!value) {
        return HostEglLayer::instance().egl_get_sync_attrib_khr(dpy, sync, attribute, nullptr);
    }
    EGLint v = 0;
    const EGLBoolean ok = HostEglLayer::instance().egl_get_sync_attrib_khr(dpy, sync, attribute, &v);
    if (ok) {
        *value = static_cast<EGLAttrib>(v);
    }
    return ok;
}
EGLBoolean artlet_eglGetSyncAttribKHR(EGLDisplay dpy,
                                      EGLSync sync,
                                      EGLint attribute,
                                      EGLint* value) {
    return HostEglLayer::instance().egl_get_sync_attrib_khr(dpy, sync, attribute, value);
}
EGLint artlet_eglWaitSyncKHR(EGLDisplay dpy, EGLSync sync, EGLint flags) {
    return HostEglLayer::instance().egl_wait_sync_khr(dpy, sync, flags);
}
EGLint artlet_eglDupNativeFenceFDANDROID(EGLDisplay dpy, EGLSync sync) {
    return HostEglLayer::instance().egl_dup_native_fence_fd(dpy, sync);
}
EGLClientBuffer artlet_eglGetNativeClientBufferANDROID(const void* buffer) {
    return ahb::can_image(static_cast<const ahb::Buffer*>(buffer)) ? const_cast<void*>(buffer) : nullptr;
}
EGLProc artlet_eglGetProcAddress(const char* procname) {
    return HostEglLayer::instance().egl_get_proc_address(procname);
}
void artlet_glEGLImageTargetTexture2DOES(uint32_t target, void* image) {
    if (auto b = HostEglLayer::instance().native_buffer(image)) {
        ahb::bind_image(b.get(), target, false);
        return;
    }
    auto* fn = HostGlesDispatch::instance().core().eglImageTargetTexture2DOES;
    if (!fn) return;
    fn(target, HostEglLayer::instance().resolve_physical_image(image));
}
void artlet_glEGLImageTargetRenderbufferStorageOES(uint32_t target, void* image) {
    if (auto b = HostEglLayer::instance().native_buffer(image)) {
        ahb::bind_image(b.get(), target, true);
        return;
    }
    using Fn = void (*)(GLenum, void*);
    auto* fn = reinterpret_cast<Fn>(
        HostGlesDispatch::instance().resolve_proc("glEGLImageTargetRenderbufferStorageOES"));
    if (!fn) return;
    fn(target, HostEglLayer::instance().resolve_physical_image(image));
}

}  // extern "C"

}  // namespace artlet::gfx
