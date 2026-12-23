#if defined(__linux__)

#include "graphics/shared_frame.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>

namespace artlet::gfx {
namespace {

constexpr uint64_t kDrmModInvalid = 0x00ffffffffffffffULL;
std::atomic<bool> window_supports_dmabuf{true};  // No SDL window in headless mode.

int dup_cloexec(int fd) {
    if (fd < 0) return -1;
    return ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
}

struct LazyReadbackContext {
    std::mutex mu;
    bool attempted = false;
    bool ready = false;
    void* egl_lib = nullptr;
    void* gles_lib = nullptr;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;

    PFNEGLGETPROCADDRESSPROC get_proc = nullptr;
    PFNEGLINITIALIZEPROC init = nullptr;
    PFNEGLBINDAPIPROC bind_api = nullptr;
    PFNEGLCHOOSECONFIGPROC choose_cfg = nullptr;
    PFNEGLCREATECONTEXTPROC create_ctx = nullptr;
    PFNEGLMAKECURRENTPROC make_current = nullptr;
    PFNEGLGETCURRENTDISPLAYPROC cur_dpy = nullptr;
    PFNEGLGETCURRENTCONTEXTPROC cur_ctx = nullptr;
    PFNEGLGETCURRENTSURFACEPROC cur_surf = nullptr;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_plat = nullptr;
    PFNEGLCREATEIMAGEKHRPROC create_img = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroy_img = nullptr;

    PFNGLGENTEXTURESPROC gen_tex = nullptr;
    PFNGLDELETETEXTURESPROC del_tex = nullptr;
    PFNGLBINDTEXTUREPROC bind_tex = nullptr;
    PFNGLTEXPARAMETERIPROC tex_parami = nullptr;
    PFNGLGENFRAMEBUFFERSPROC gen_fbo = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC del_fbo = nullptr;
    PFNGLBINDFRAMEBUFFERPROC bind_fbo = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC fbo_tex2d = nullptr;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC check_fbo = nullptr;
    PFNGLREADPIXELSPROC read_pixels = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC img_tex2d = nullptr;

    // Some Mesa backends advertise the entry points but cannot export an
    // RGBA texture as a single DRM plane. Check once before choosing SDL's
    // EGL driver, rather than paying for an unsuccessful GPU copy every frame.
    bool can_share_rgba() {
        auto query = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC>(
            get_proc("eglExportDMABUFImageQueryMESA"));
        auto export_fd = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEMESAPROC>(
            get_proc("eglExportDMABUFImageMESA"));
        auto allocate = reinterpret_cast<PFNGLTEXIMAGE2DPROC>(get_proc("glTexImage2D"));
        if (!query || !export_fd || !allocate) return false;
        auto old_ctx = cur_ctx();
        auto old_dpy = cur_dpy();
        auto draw = cur_surf(EGL_DRAW), read = cur_surf(EGL_READ);
        if (!make_current(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) return false;
        GLuint tex = 0;
        gen_tex(1, &tex);
        bind_tex(GL_TEXTURE_2D, tex);
        allocate(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        auto image = create_img(dpy, ctx, EGL_GL_TEXTURE_2D_KHR,
                                reinterpret_cast<EGLClientBuffer>(uintptr_t(tex)), attrs);
        del_tex(1, &tex);
        bool ok = false;
        if (image) {
            int fourcc = 0, planes = 0, fd = -1, stride = 0, offset = 0;
            EGLuint64KHR modifier = 0;
            ok = query(dpy, image, &fourcc, &planes, &modifier) && planes == 1 &&
                 export_fd(dpy, image, &fd, &stride, &offset) && fd >= 0 && stride > 0;
            if (fd >= 0) ::close(fd);
            destroy_img(dpy, image);
        }
        return make_current(old_ctx ? old_dpy : dpy, draw, read, old_ctx) && ok;
    }

    bool ensure_ready_locked() {
        if (attempted) return ready;
        attempted = true;
        egl_lib = ::dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (!egl_lib) egl_lib = ::dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        gles_lib = ::dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (!gles_lib) gles_lib = ::dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (!egl_lib || !gles_lib) return false;

        auto load_egl = [&](const char* name, auto* out) {
            *out = reinterpret_cast<std::remove_reference_t<decltype(*out)>>(::dlsym(egl_lib, name));
            return *out != nullptr;
        };
        auto load_gl = [&](const char* name, auto* out) {
            void* s = ::dlsym(gles_lib, name);
            if (!s && get_proc) s = reinterpret_cast<void*>(get_proc(name));
            *out = reinterpret_cast<std::remove_reference_t<decltype(*out)>>(s);
            return *out != nullptr;
        };

        if (!load_egl("eglGetProcAddress", &get_proc) ||
            !load_egl("eglInitialize", &init) ||
            !load_egl("eglBindAPI", &bind_api) ||
            !load_egl("eglChooseConfig", &choose_cfg) ||
            !load_egl("eglCreateContext", &create_ctx) ||
            !load_egl("eglMakeCurrent", &make_current) ||
            !load_egl("eglGetCurrentDisplay", &cur_dpy) ||
            !load_egl("eglGetCurrentContext", &cur_ctx) ||
            !load_egl("eglGetCurrentSurface", &cur_surf)) {
            return false;
        }
        get_plat = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(get_proc("eglGetPlatformDisplayEXT"));
        create_img = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(get_proc("eglCreateImageKHR"));
        destroy_img = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(get_proc("eglDestroyImageKHR"));
        if (!get_plat || !create_img || !destroy_img) return false;

        if (!load_gl("glGenTextures", &gen_tex) ||
            !load_gl("glDeleteTextures", &del_tex) ||
            !load_gl("glBindTexture", &bind_tex) ||
            !load_gl("glTexParameteri", &tex_parami) ||
            !load_gl("glGenFramebuffers", &gen_fbo) ||
            !load_gl("glDeleteFramebuffers", &del_fbo) ||
            !load_gl("glBindFramebuffer", &bind_fbo) ||
            !load_gl("glFramebufferTexture2D", &fbo_tex2d) ||
            !load_gl("glCheckFramebufferStatus", &check_fbo) ||
            !load_gl("glReadPixels", &read_pixels) ||
            !load_gl("glEGLImageTargetTexture2DOES", &img_tex2d)) {
            return false;
        }

        dpy = get_plat(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        if (dpy == EGL_NO_DISPLAY) return false;
        EGLint maj = 0, min = 0;
        if (!init(dpy, &maj, &min)) return false;
        auto query = reinterpret_cast<PFNEGLQUERYSTRINGPROC>(::dlsym(egl_lib, "eglQueryString"));
        const auto* exts = query ? query(dpy, EGL_EXTENSIONS) : nullptr;
        if (!exts || !std::strstr(exts, "EGL_EXT_image_dma_buf_import") ||
            !std::strstr(exts, "EGL_MESA_image_dma_buf_export")) return false;
        bind_api(EGL_OPENGL_ES_API);
        const EGLint cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        EGLConfig cfg = nullptr;
        EGLint count = 0;
        if (!choose_cfg(dpy, cfg_attrs, &cfg, 1, &count) || count < 1) return false;
        const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        ctx = create_ctx(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
        ready = ctx != EGL_NO_CONTEXT && can_share_rgba();
        return ready;
    }
};

LazyReadbackContext& readback_ctx() {
    static auto* s = new LazyReadbackContext();
    return *s;
}

}  // namespace

bool DmaBufFrame::supported() {
    auto& r = readback_ctx();
    std::lock_guard lock(r.mu);
    return r.ensure_ready_locked();
}

void DmaBufFrame::set_window_compatible(bool compatible) { window_supports_dmabuf = compatible; }
bool DmaBufFrame::window_compatible() { return window_supports_dmabuf.load(); }

DmaBufFrame::DmaBufFrame(const DmaBufDescriptor& desc)
    : dmabuf_fd_(dup_cloexec(desc.dmabuf_fd)),
      sync_fd_(dup_cloexec(desc.sync_fd)),
      width_(desc.width),
      height_(desc.height),
      drm_fourcc_(desc.drm_fourcc),
      stride_(desc.stride),
      offset_(desc.offset),
      drm_modifier_(desc.drm_modifier) {
    if (desc.sync_fd >= 0 && sync_fd_ < 0 && dmabuf_fd_ >= 0) {
        ::close(dmabuf_fd_);
        dmabuf_fd_ = -1;
    }
}

DmaBufFrame::~DmaBufFrame() {
    if (sync_fd_ >= 0) ::close(sync_fd_);
    if (dmabuf_fd_ >= 0) ::close(dmabuf_fd_);
}

bool DmaBufFrame::wait_until_ready(int timeout_ms) const {
    if (sync_fd_ < 0) return true;
    struct pollfd pfd{};
    pfd.fd = sync_fd_;
    pfd.events = POLLIN;
    int rc = 0;
    do {
        rc = ::poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && (pfd.revents & POLLIN) && !(pfd.revents & (POLLERR | POLLNVAL));
}

const uint8_t* DmaBufFrame::pixels() const {
    std::call_once(read_once_, [this]() {
        if (!valid()) return;
        if (!wait_until_ready(1000)) return;
        auto& r = readback_ctx();
        std::lock_guard<std::mutex> lock(r.mu);
        if (!r.ensure_ready_locked()) return;

        const EGLDisplay prev_dpy = r.cur_dpy();
        const EGLContext prev_ctx = r.cur_ctx();
        const EGLSurface prev_draw = r.cur_surf(EGL_DRAW);
        const EGLSurface prev_read = r.cur_surf(EGL_READ);

        if (!r.make_current(r.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, r.ctx)) return;

        EGLint attrs[20];
        int k = 0;
        attrs[k++] = EGL_WIDTH;
        attrs[k++] = static_cast<EGLint>(width_);
        attrs[k++] = EGL_HEIGHT;
        attrs[k++] = static_cast<EGLint>(height_);
        attrs[k++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[k++] = static_cast<EGLint>(drm_fourcc_);
        attrs[k++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attrs[k++] = dmabuf_fd_;
        attrs[k++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attrs[k++] = static_cast<EGLint>(offset_);
        attrs[k++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attrs[k++] = static_cast<EGLint>(stride_);
        if (drm_modifier_ != kDrmModInvalid) {
            attrs[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[k++] = static_cast<EGLint>(drm_modifier_ & 0xffffffffu);
            attrs[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[k++] = static_cast<EGLint>(drm_modifier_ >> 32);
        }
        attrs[k++] = EGL_NONE;

        EGLImageKHR img = r.create_img(r.dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        if (img != EGL_NO_IMAGE_KHR) {
            GLuint tex = 0, fbo = 0;
            r.gen_tex(1, &tex);
            r.bind_tex(GL_TEXTURE_2D, tex);
            r.tex_parami(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            r.tex_parami(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            r.img_tex2d(GL_TEXTURE_2D, img);

            r.gen_fbo(1, &fbo);
            r.bind_fbo(GL_FRAMEBUFFER, fbo);
            r.fbo_tex2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            if (r.check_fbo(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                std::vector<uint8_t> out(static_cast<size_t>(width_) * height_ * 4u);
                r.read_pixels(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_),
                              GL_RGBA, GL_UNSIGNED_BYTE, out.data());
                // glReadPixels already converts the imported layout to RGBA.
                snapshot_ = std::move(out);
            }
            r.bind_fbo(GL_FRAMEBUFFER, 0);
            r.del_fbo(1, &fbo);
            r.bind_tex(GL_TEXTURE_2D, 0);
            r.del_tex(1, &tex);
            r.destroy_img(r.dpy, img);
        }

        if (prev_dpy != EGL_NO_DISPLAY && prev_ctx != EGL_NO_CONTEXT) {
            r.make_current(prev_dpy, prev_draw, prev_read, prev_ctx);
        } else {
            r.make_current(r.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
    });
    return snapshot_.empty() ? nullptr : snapshot_.data();
}

}  // namespace artlet::gfx

#endif  // defined(__linux__)
