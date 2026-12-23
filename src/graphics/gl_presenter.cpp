#if defined(__linux__) && defined(ARTLET_ENABLE_SDL)

#include "graphics/gl_presenter.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "graphics/resize_transition.hpp"

namespace artlet::gfx {
namespace {

constexpr uint64_t kDrmModInvalid = 0x00ffffffffffffffULL;

constexpr const char* kVertSrc = R"(
attribute vec2 a_pos;
attribute vec2 a_uv;
varying vec2 v_uv;
void main() {
    v_uv = a_uv;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

constexpr const char* kFragImage = R"(
precision mediump float;
varying vec2 v_uv;
uniform sampler2D u_tex;
void main() {
    gl_FragColor = texture2D(u_tex, v_uv);
}
)";

constexpr const char* kFragImageAlpha = R"(
precision mediump float;
varying vec2 v_uv;
uniform sampler2D u_tex;
uniform float u_alpha;
void main() {
    vec4 c = texture2D(u_tex, v_uv);
    gl_FragColor = vec4(c.rgb * u_alpha, c.a * u_alpha);
}
)";

constexpr const char* kFragBlur = R"(
precision mediump float;
varying vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_step;
void main() {
    vec3 acc = texture2D(u_tex, v_uv).rgb * 0.22702703;
    acc += (texture2D(u_tex, v_uv + u_step * 1.0).rgb + texture2D(u_tex, v_uv - u_step * 1.0).rgb) * 0.19459459;
    acc += (texture2D(u_tex, v_uv + u_step * 2.0).rgb + texture2D(u_tex, v_uv - u_step * 2.0).rgb) * 0.12162162;
    acc += (texture2D(u_tex, v_uv + u_step * 3.0).rgb + texture2D(u_tex, v_uv - u_step * 3.0).rgb) * 0.05405405;
    acc += (texture2D(u_tex, v_uv + u_step * 4.0).rgb + texture2D(u_tex, v_uv - u_step * 4.0).rgb) * 0.01621622;
    gl_FragColor = vec4(acc, 1.0);
}
)";

constexpr const char* kFragFrost = R"(
precision mediump float;
varying vec2 v_uv;
uniform sampler2D u_tex;
uniform vec4 u_uv_rect;
uniform float u_blur_alpha;
uniform float u_out_alpha;
void main() {
    vec2 uv = mix(u_uv_rect.xy, u_uv_rect.zw, v_uv);
    vec3 base = texture2D(u_tex, uv).rgb;
    vec3 q = (texture2D(u_tex, vec2(0.25, 0.25)).rgb +
              texture2D(u_tex, vec2(0.75, 0.25)).rgb +
              texture2D(u_tex, vec2(0.25, 0.75)).rgb +
              texture2D(u_tex, vec2(0.75, 0.75)).rgb) * 0.25;
    float luma = dot(q, vec3(0.2126, 0.7152, 0.0722));
    float light_t = smoothstep(0.35, 0.65, luma);
    vec3 dark_veil = vec3(14.0 / 255.0, 18.0 / 255.0, 26.0 / 255.0);
    vec3 light_veil = vec3(248.0 / 255.0, 250.0 / 255.0, 252.0 / 255.0);
    vec3 veil_rgb = mix(dark_veil, light_veil, light_t);
    float veil_alpha = mix(0.22, 0.14, light_t) * clamp(u_blur_alpha, 0.0, 1.0);
    vec3 rgb = mix(base, veil_rgb, veil_alpha);
    float a = clamp(u_out_alpha, 0.0, 1.0);
    gl_FragColor = vec4(rgb * a, a);
}
)";

struct GlFns {
    PFNEGLGETCURRENTDISPLAYPROC eglGetCurrentDisplay = nullptr;
    PFNEGLGETCURRENTCONTEXTPROC eglGetCurrentContext = nullptr;
    PFNEGLQUERYSTRINGPROC eglQueryString = nullptr;
    PFNEGLGETPROCADDRESSPROC eglGetProcAddress = nullptr;
    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = nullptr;
    PFNEGLCREATESYNCKHRPROC create_sync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync = nullptr;
    PFNEGLWAITSYNCKHRPROC wait_sync = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = nullptr;

    PFNGLCREATESHADERPROC glCreateShader = nullptr;
    PFNGLSHADERSOURCEPROC glShaderSource = nullptr;
    PFNGLCOMPILESHADERPROC glCompileShader = nullptr;
    PFNGLGETSHADERIVPROC glGetShaderiv = nullptr;
    PFNGLDELETESHADERPROC glDeleteShader = nullptr;
    PFNGLCREATEPROGRAMPROC glCreateProgram = nullptr;
    PFNGLATTACHSHADERPROC glAttachShader = nullptr;
    PFNGLBINDATTRIBLOCATIONPROC glBindAttribLocation = nullptr;
    PFNGLLINKPROGRAMPROC glLinkProgram = nullptr;
    PFNGLGETPROGRAMIVPROC glGetProgramiv = nullptr;
    PFNGLDELETEPROGRAMPROC glDeleteProgram = nullptr;
    PFNGLUSEPROGRAMPROC glUseProgram = nullptr;
    PFNGLGETUNIFORMLOCATIONPROC glGetUniformLocation = nullptr;
    PFNGLUNIFORM1IPROC glUniform1i = nullptr;
    PFNGLUNIFORM1FPROC glUniform1f = nullptr;
    PFNGLUNIFORM2FPROC glUniform2f = nullptr;
    PFNGLUNIFORM4FPROC glUniform4f = nullptr;
    PFNGLGENTEXTURESPROC glGenTextures = nullptr;
    PFNGLDELETETEXTURESPROC glDeleteTextures = nullptr;
    PFNGLACTIVETEXTUREPROC glActiveTexture = nullptr;
    PFNGLBINDTEXTUREPROC glBindTexture = nullptr;
    PFNGLTEXIMAGE2DPROC glTexImage2D = nullptr;
    PFNGLTEXPARAMETERIPROC glTexParameteri = nullptr;
    PFNGLGENFRAMEBUFFERSPROC glGenFramebuffers = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC glDeleteFramebuffers = nullptr;
    PFNGLBINDFRAMEBUFFERPROC glBindFramebuffer = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC glFramebufferTexture2D = nullptr;
    PFNGLGENBUFFERSPROC glGenBuffers = nullptr;
    PFNGLDELETEBUFFERSPROC glDeleteBuffers = nullptr;
    PFNGLBINDBUFFERPROC glBindBuffer = nullptr;
    PFNGLBUFFERDATAPROC glBufferData = nullptr;
    PFNGLENABLEVERTEXATTRIBARRAYPROC glEnableVertexAttribArray = nullptr;
    PFNGLGENVERTEXARRAYSOESPROC glGenVertexArrays = nullptr;
    PFNGLBINDVERTEXARRAYOESPROC glBindVertexArray = nullptr;
    PFNGLDELETEVERTEXARRAYSOESPROC glDeleteVertexArrays = nullptr;
    PFNGLGETSTRINGPROC glGetString = nullptr;
    PFNGLVERTEXATTRIBPOINTERPROC glVertexAttribPointer = nullptr;
    PFNGLDRAWARRAYSPROC glDrawArrays = nullptr;
    PFNGLVIEWPORTPROC glViewport = nullptr;
    PFNGLCLEARCOLORPROC glClearColor = nullptr;
    PFNGLCLEARPROC glClear = nullptr;
    PFNGLENABLEPROC glEnable = nullptr;
    PFNGLDISABLEPROC glDisable = nullptr;
    PFNGLBLENDFUNCPROC glBlendFunc = nullptr;
    PFNGLGETINTEGERVPROC glGetIntegerv = nullptr;
    PFNGLISENABLEDPROC glIsEnabled = nullptr;

    bool load() {
        void* egl = ::dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (!egl) egl = ::dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        void* gl = ::dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (!gl) gl = ::dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (!egl || !gl) return false;

        auto le = [&](const char* n, auto* out) {
            *out = reinterpret_cast<std::remove_reference_t<decltype(*out)>>(::dlsym(egl, n));
            return *out != nullptr;
        };
        auto lg = [&](const char* n, auto* out) {
            void* s = ::dlsym(gl, n);
            if (!s && eglGetProcAddress) s = reinterpret_cast<void*>(eglGetProcAddress(n));
            *out = reinterpret_cast<std::remove_reference_t<decltype(*out)>>(s);
            return *out != nullptr;
        };

        if (!le("eglGetCurrentDisplay", &eglGetCurrentDisplay) ||
            !le("eglGetCurrentContext", &eglGetCurrentContext) ||
            !le("eglQueryString", &eglQueryString) ||
            !le("eglGetProcAddress", &eglGetProcAddress)) {
            return false;
        }
        eglCreateImageKHR =
            reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        eglDestroyImageKHR =
            reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        glEGLImageTargetTexture2DOES = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (!eglCreateImageKHR || !eglDestroyImageKHR || !glEGLImageTargetTexture2DOES) {
            return false;
        }

        return lg("glCreateShader", &glCreateShader) &&
               lg("glShaderSource", &glShaderSource) &&
               lg("glCompileShader", &glCompileShader) &&
               lg("glGetShaderiv", &glGetShaderiv) &&
               lg("glDeleteShader", &glDeleteShader) &&
               lg("glCreateProgram", &glCreateProgram) &&
               lg("glAttachShader", &glAttachShader) &&
               lg("glBindAttribLocation", &glBindAttribLocation) &&
               lg("glLinkProgram", &glLinkProgram) &&
               lg("glGetProgramiv", &glGetProgramiv) &&
               lg("glDeleteProgram", &glDeleteProgram) &&
               lg("glUseProgram", &glUseProgram) &&
               lg("glGetUniformLocation", &glGetUniformLocation) &&
               lg("glUniform1i", &glUniform1i) &&
               lg("glUniform1f", &glUniform1f) &&
               lg("glUniform2f", &glUniform2f) &&
               lg("glUniform4f", &glUniform4f) &&
               lg("glGenTextures", &glGenTextures) &&
               lg("glDeleteTextures", &glDeleteTextures) &&
               lg("glActiveTexture", &glActiveTexture) &&
               lg("glBindTexture", &glBindTexture) &&
               lg("glTexImage2D", &glTexImage2D) &&
               lg("glTexParameteri", &glTexParameteri) &&
               lg("glGenFramebuffers", &glGenFramebuffers) &&
               lg("glDeleteFramebuffers", &glDeleteFramebuffers) &&
               lg("glBindFramebuffer", &glBindFramebuffer) &&
               lg("glFramebufferTexture2D", &glFramebufferTexture2D) &&
               lg("glGenBuffers", &glGenBuffers) &&
               lg("glDeleteBuffers", &glDeleteBuffers) &&
               lg("glBindBuffer", &glBindBuffer) &&
               lg("glBufferData", &glBufferData) &&
               lg("glEnableVertexAttribArray", &glEnableVertexAttribArray) &&
               lg("glGetString", &glGetString) &&
               lg("glGenVertexArraysOES", &glGenVertexArrays) &&
               lg("glBindVertexArrayOES", &glBindVertexArray) &&
               lg("glDeleteVertexArraysOES", &glDeleteVertexArrays) &&
               lg("glVertexAttribPointer", &glVertexAttribPointer) &&
               lg("glDrawArrays", &glDrawArrays) &&
               lg("glViewport", &glViewport) &&
               lg("glClearColor", &glClearColor) &&
               lg("glClear", &glClear) &&
               lg("glEnable", &glEnable) &&
               lg("glDisable", &glDisable) &&
               lg("glBlendFunc", &glBlendFunc) &&
               lg("glGetIntegerv", &glGetIntegerv) &&
               lg("glIsEnabled", &glIsEnabled);
    }
};

struct SavedGlState {
    const GlFns& gl;
    GLint prog = 0;
    GLint fbo = 0;
    GLint vp[4]{};
    GLint active_tex = 0;
    GLint tex2d = 0;
    GLint array_buf = 0;
    GLint vao = 0;
    GLboolean blend = GL_FALSE;
    GLboolean scissor = GL_FALSE;

    explicit SavedGlState(const GlFns& f) : gl(f) {
        gl.glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        gl.glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
        gl.glGetIntegerv(GL_VIEWPORT, vp);
        gl.glGetIntegerv(GL_ACTIVE_TEXTURE, &active_tex);
        if (active_tex != GL_TEXTURE0) gl.glActiveTexture(GL_TEXTURE0);
        gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex2d);
        gl.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buf);
        gl.glGetIntegerv(GL_VERTEX_ARRAY_BINDING_OES, &vao);
        blend = gl.glIsEnabled(GL_BLEND);
        scissor = gl.glIsEnabled(GL_SCISSOR_TEST);
    }

    ~SavedGlState() {
        gl.glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(fbo));
        gl.glViewport(vp[0], vp[1], vp[2], vp[3]);
        gl.glUseProgram(static_cast<GLuint>(prog));
        gl.glActiveTexture(GL_TEXTURE0);
        gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex2d));
        if (active_tex != GL_TEXTURE0) gl.glActiveTexture(static_cast<GLenum>(active_tex));
        gl.glBindVertexArray(static_cast<GLuint>(vao));
        gl.glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(array_buf));
        if (blend) gl.glEnable(GL_BLEND); else gl.glDisable(GL_BLEND);
        if (scissor) gl.glEnable(GL_SCISSOR_TEST); else gl.glDisable(GL_SCISSOR_TEST);
    }
};

GLuint compile_program(const GlFns& gl, const char* frag_src) {
    auto compile = [&](GLenum type, const char* src) -> GLuint {
        GLuint sh = gl.glCreateShader(type);
        if (!sh) return 0;
        gl.glShaderSource(sh, 1, &src, nullptr);
        gl.glCompileShader(sh);
        GLint ok = 0;
        gl.glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            gl.glDeleteShader(sh);
            return 0;
        }
        return sh;
    };
    GLuint vs = compile(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile(GL_FRAGMENT_SHADER, frag_src);
    if (!vs || !fs) {
        if (vs) gl.glDeleteShader(vs);
        if (fs) gl.glDeleteShader(fs);
        return 0;
    }
    GLuint prog = gl.glCreateProgram();
    gl.glAttachShader(prog, vs);
    gl.glAttachShader(prog, fs);
    gl.glBindAttribLocation(prog, 0, "a_pos");
    gl.glBindAttribLocation(prog, 1, "a_uv");
    gl.glLinkProgram(prog);
    gl.glDeleteShader(vs);
    gl.glDeleteShader(fs);
    GLint ok = 0;
    gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        gl.glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

class LinuxGlPresenter final : public GlPresenter {
public:
    LinuxGlPresenter(SDL_Renderer* renderer, EGLDisplay dpy, GlFns fns)
        : renderer_(renderer), dpy_(dpy), gl_(fns) {}

    ~LinuxGlPresenter() override {
        clear_resize_snapshot();
        if (quad_vao_) gl_.glDeleteVertexArrays(1, &quad_vao_);
        if (overlay_tex_) gl_.glDeleteTextures(1, &overlay_tex_);
        if (quad_screen_vbo_) gl_.glDeleteBuffers(1, &quad_screen_vbo_);
        if (quad_fbo_vbo_) gl_.glDeleteBuffers(1, &quad_fbo_vbo_);
        if (work_fbo_) gl_.glDeleteFramebuffers(1, &work_fbo_);
        if (prog_image_) gl_.glDeleteProgram(prog_image_);
        if (prog_alpha_) gl_.glDeleteProgram(prog_alpha_);
        if (prog_blur_) gl_.glDeleteProgram(prog_blur_);
        if (prog_frost_) gl_.glDeleteProgram(prog_frost_);
    }

    bool init() {
        const auto* extensions = reinterpret_cast<const char*>(gl_.glGetString(GL_EXTENSIONS));
        if (!extensions || !std::strstr(extensions, "GL_OES_vertex_array_object")) return false;
        SavedGlState guard(gl_);
        gl_.glGenVertexArrays(1, &quad_vao_);
        if (!quad_vao_) return false;
        prog_image_ = compile_program(gl_, kFragImage);
        prog_alpha_ = compile_program(gl_, kFragImageAlpha);
        prog_blur_ = compile_program(gl_, kFragBlur);
        prog_frost_ = compile_program(gl_, kFragFrost);
        if (!prog_image_ || !prog_alpha_ || !prog_blur_ || !prog_frost_) {
            return false;
        }
        gl_.glGenBuffers(1, &quad_screen_vbo_);
        gl_.glGenBuffers(1, &quad_fbo_vbo_);
        gl_.glGenFramebuffers(1, &work_fbo_);
        // Default framebuffer quad: maps top-left texture row (v=0) to screen top (y=+1).
        const float screen_verts[16] = {
            -1.0f,  1.0f, 0.0f, 0.0f,
            -1.0f, -1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 1.0f,
        };
        gl_.glBindBuffer(GL_ARRAY_BUFFER, quad_screen_vbo_);
        gl_.glBufferData(GL_ARRAY_BUFFER, sizeof(screen_verts), screen_verts, GL_STATIC_DRAW);
        // Offscreen FBO quad: identity mapping (v=0 -> row 0 at y=-1, v=1 -> row H-1 at y=+1)
        // so repeated offscreen blur passes never flip the texture vertically.
        const float fbo_verts[16] = {
            -1.0f,  1.0f, 0.0f, 1.0f,
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
        };
        gl_.glBindBuffer(GL_ARRAY_BUFFER, quad_fbo_vbo_);
        gl_.glBufferData(GL_ARRAY_BUFFER, sizeof(fbo_verts), fbo_verts, GL_STATIC_DRAW);
        return true;
    }

    bool present(const SharedFrame& frame) override {
        if (!frame.is_egl()) return false;

        SDL_FlushRenderer(renderer_);
        int out_w = 0, out_h = 0;
        if (!SDL_GetRenderOutputSize(renderer_, &out_w, &out_h) || out_w <= 0 || out_h <= 0) {
            return false;
        }

        EGLImageKHR img = import_frame(frame);
        if (img == EGL_NO_IMAGE_KHR) return false;

        {
            SavedGlState guard(gl_);
            GLuint tex = 0;
            gl_.glGenTextures(1, &tex);
            gl_.glActiveTexture(GL_TEXTURE0);
            gl_.glBindTexture(GL_TEXTURE_2D, tex);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl_.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);

            gl_.glBindFramebuffer(GL_FRAMEBUFFER, 0);
            gl_.glDisable(GL_SCISSOR_TEST);
            gl_.glDisable(GL_BLEND);
            gl_.glViewport(0, 0, out_w, out_h);
            gl_.glClearColor(12.0f / 255.0f, 16.0f / 255.0f, 24.0f / 255.0f, 1.0f);
            gl_.glClear(GL_COLOR_BUFFER_BIT);

            const CoverRectF fit = compute_fit_dst_rect(
                frame.egl_width(), frame.egl_height(), static_cast<uint32_t>(out_w),
                static_cast<uint32_t>(out_h));
            const GLint vx = static_cast<GLint>(std::lround(fit.x));
            const GLint vw = static_cast<GLint>(std::lround(fit.w));
            const GLint vh = static_cast<GLint>(std::lround(fit.h));
            const GLint vy = out_h - static_cast<GLint>(std::lround(fit.y)) - vh;
            gl_.glViewport(vx, vy, std::max(1, vw), std::max(1, vh));

            gl_.glUseProgram(prog_image_);
            gl_.glUniform1i(gl_.glGetUniformLocation(prog_image_, "u_tex"), 0);
            draw_quad();

            gl_.glDeleteTextures(1, &tex);
            draw_overlay(out_w, out_h);
        }
        if (!frame.window_image) gl_.eglDestroyImageKHR(dpy_, img);
        return SDL_RenderPresent(renderer_);
    }

    bool capture_resize_snapshot(const SharedFrame& frame,
                                 uint32_t* out_src_w,
                                 uint32_t* out_src_h,
                                 uint32_t* out_blur_w,
                                 uint32_t* out_blur_h) override {
        if (!frame.is_egl()) return false;
        SDL_FlushRenderer(renderer_);

        EGLImageKHR img = import_frame(frame);
        if (img == EGL_NO_IMAGE_KHR) return false;

        clear_resize_snapshot();
        const uint32_t sw = frame.egl_width();
        const uint32_t sh = frame.egl_height();
        const uint32_t bw = std::max<uint32_t>(32u, sw / 4u);
        const uint32_t bh = std::max<uint32_t>(32u, sh / 4u);

        {
            SavedGlState guard(gl_);
            GLuint imported_tex = 0;
            gl_.glGenTextures(1, &imported_tex);
            gl_.glActiveTexture(GL_TEXTURE0);
            gl_.glBindTexture(GL_TEXTURE_2D, imported_tex);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl_.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);

            sharp_tex_ = alloc_rgba_tex(sw, sh);
            blur_tex_ = alloc_rgba_tex(bw, bh);
            GLuint ping_tex = alloc_rgba_tex(bw, bh);

            gl_.glDisable(GL_SCISSOR_TEST);
            gl_.glDisable(GL_BLEND);

            // 1. Snapshot crisp copy on GPU.
            blit_to_fbo(sharp_tex_, sw, sh, prog_image_, imported_tex, 0.0f, 0.0f);
            // 2. Downsample into blur_tex_.
            blit_to_fbo(blur_tex_, bw, bh, prog_image_, sharp_tex_, 0.0f, 0.0f);
            // 3. 3 rounds of separable Gaussian blur (H + V).
            const float dx = 1.5f / static_cast<float>(bw);
            const float dy = 1.5f / static_cast<float>(bh);
            for (int pass = 0; pass < 3; ++pass) {
                blit_to_fbo(ping_tex, bw, bh, prog_blur_, blur_tex_, dx, 0.0f);
                blit_to_fbo(blur_tex_, bw, bh, prog_blur_, ping_tex, 0.0f, dy);
            }

            gl_.glDeleteTextures(1, &ping_tex);
            gl_.glDeleteTextures(1, &imported_tex);
        }
        if (!frame.window_image) gl_.eglDestroyImageKHR(dpy_, img);

        sharp_w_ = sw;
        sharp_h_ = sh;
        blur_w_ = bw;
        blur_h_ = bh;
        if (out_src_w) *out_src_w = sw;
        if (out_src_h) *out_src_h = sh;
        if (out_blur_w) *out_blur_w = bw;
        if (out_blur_h) *out_blur_h = bh;
        return sharp_tex_ != 0 && blur_tex_ != 0;
    }

    bool has_resize_snapshot() const override { return blur_tex_ != 0 && blur_w_ > 0 && blur_h_ > 0; }

    void clear_resize_snapshot() override {
        if (sharp_tex_) {
            gl_.glDeleteTextures(1, &sharp_tex_);
            sharp_tex_ = 0;
        }
        if (blur_tex_) {
            gl_.glDeleteTextures(1, &blur_tex_);
            blur_tex_ = 0;
        }
        sharp_w_ = sharp_h_ = blur_w_ = blur_h_ = 0;
    }

    bool present_transition(const SharedFrame& live_frame,
                            const GlTransitionParams& params) override {
        if (!has_resize_snapshot()) return false;
        SDL_FlushRenderer(renderer_);
        int out_w = 0, out_h = 0;
        if (!SDL_GetRenderOutputSize(renderer_, &out_w, &out_h) || out_w <= 0 || out_h <= 0) {
            return false;
        }

        EGLImageKHR live_img = EGL_NO_IMAGE_KHR;
        GLuint live_tex = 0;
        if (params.show_new_frame && live_frame.is_egl()) {
            live_img = import_frame(live_frame);
            if (!live_img) return false;
        }

        {
            SavedGlState guard(gl_);
            gl_.glBindFramebuffer(GL_FRAMEBUFFER, 0);
            gl_.glDisable(GL_SCISSOR_TEST);
            gl_.glViewport(0, 0, out_w, out_h);
            gl_.glClearColor(12.0f / 255.0f, 16.0f / 255.0f, 24.0f / 255.0f, 1.0f);
            gl_.glClear(GL_COLOR_BUFFER_BIT);

            const CoverRectF cov = compute_cover_src_rect(
                blur_w_, blur_h_, static_cast<uint32_t>(out_w), static_cast<uint32_t>(out_h));
            const float u0 = cov.x / static_cast<float>(blur_w_);
            const float v0 = cov.y / static_cast<float>(blur_h_);
            const float u1 = (cov.x + cov.w) / static_cast<float>(blur_w_);
            const float v1 = (cov.y + cov.h) / static_cast<float>(blur_h_);

            if (!params.show_new_frame) {
                gl_.glDisable(GL_BLEND);
                draw_frost(u0, v0, u1, v1, params.blur_alpha, 1.0f);
                if (params.sharp_alpha > 0.005f && sharp_tex_) {
                    gl_.glEnable(GL_BLEND);
                    gl_.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                    const CoverRectF fit = compute_fit_dst_rect(
                        sharp_w_, sharp_h_, static_cast<uint32_t>(out_w),
                        static_cast<uint32_t>(out_h));
                    const GLint vx = static_cast<GLint>(std::lround(fit.x));
                    const GLint vw = static_cast<GLint>(std::lround(fit.w));
                    const GLint vh = static_cast<GLint>(std::lround(fit.h));
                    const GLint vy = out_h - static_cast<GLint>(std::lround(fit.y)) - vh;
                    gl_.glViewport(vx, vy, std::max(1, vw), std::max(1, vh));
                    gl_.glActiveTexture(GL_TEXTURE0);
                    gl_.glBindTexture(GL_TEXTURE_2D, sharp_tex_);
                    gl_.glUseProgram(prog_alpha_);
                    gl_.glUniform1i(gl_.glGetUniformLocation(prog_alpha_, "u_tex"), 0);
                    gl_.glUniform1f(gl_.glGetUniformLocation(prog_alpha_, "u_alpha"),
                                    params.sharp_alpha);
                    draw_quad();
                }
            } else {
                // Fill full window with blurred backdrop first so even slight aspect drift
                // during reveal never exposes dark letterbox margins around the new frame.
                gl_.glDisable(GL_BLEND);
                draw_frost(u0, v0, u1, v1, 1.0f, 1.0f);
                if (live_img != EGL_NO_IMAGE_KHR) {
                    gl_.glGenTextures(1, &live_tex);
                    gl_.glActiveTexture(GL_TEXTURE0);
                    gl_.glBindTexture(GL_TEXTURE_2D, live_tex);
                    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    gl_.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, live_img);

                    gl_.glDisable(GL_BLEND);
                    const CoverRectF fit = compute_fit_dst_rect(
                        live_frame.egl_width(), live_frame.egl_height(),
                        static_cast<uint32_t>(out_w), static_cast<uint32_t>(out_h));
                    const GLint vx = static_cast<GLint>(std::lround(fit.x));
                    const GLint vw = static_cast<GLint>(std::lround(fit.w));
                    const GLint vh = static_cast<GLint>(std::lround(fit.h));
                    const GLint vy = out_h - static_cast<GLint>(std::lround(fit.y)) - vh;
                    gl_.glViewport(vx, vy, std::max(1, vw), std::max(1, vh));
                    gl_.glUseProgram(prog_image_);
                    gl_.glUniform1i(gl_.glGetUniformLocation(prog_image_, "u_tex"), 0);
                    draw_quad();
                }
                if (params.blur_alpha > 0.005f) {
                    gl_.glViewport(0, 0, out_w, out_h);
                    gl_.glEnable(GL_BLEND);
                    gl_.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                    draw_frost(u0, v0, u1, v1, params.blur_alpha, params.blur_alpha);
                }
                if (live_tex) gl_.glDeleteTextures(1, &live_tex);
            }
            draw_overlay(out_w, out_h);
        }
        if (live_img != EGL_NO_IMAGE_KHR) {
            if (!live_frame.window_image) gl_.eglDestroyImageKHR(dpy_, live_img);
        }
        return SDL_RenderPresent(renderer_);
    }

    void set_overlay(const DebugOverlayBitmap& overlay) override {
        pending_overlay_ = overlay;
    }

private:
    void draw_overlay(int out_w, int out_h) {
        if (!pending_overlay_.valid() || out_w <= 0 || out_h <= 0) return;
        if (!overlay_tex_) {
            gl_.glGenTextures(1, &overlay_tex_);
        }
        gl_.glActiveTexture(GL_TEXTURE0);
        gl_.glBindTexture(GL_TEXTURE_2D, overlay_tex_);
        if (overlay_uploaded_rev_ != pending_overlay_.revision ||
            overlay_w_ != pending_overlay_.width || overlay_h_ != pending_overlay_.height) {
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl_.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                             static_cast<GLsizei>(pending_overlay_.width),
                             static_cast<GLsizei>(pending_overlay_.height),
                             0, GL_RGBA, GL_UNSIGNED_BYTE, pending_overlay_.rgba);
            overlay_w_ = pending_overlay_.width;
            overlay_h_ = pending_overlay_.height;
            overlay_uploaded_rev_ = pending_overlay_.revision;
        }
        const double margin =
            std::clamp(std::floor(std::min(out_w, out_h) / 48.0), 8.0, 20.0);
        const double max_w = std::max(1.0, static_cast<double>(out_w) - 2.0 * margin);
        const double max_h = std::max(1.0, static_cast<double>(out_h) - 2.0 * margin);
        double draw_w = static_cast<double>(overlay_w_);
        double draw_h = static_cast<double>(overlay_h_);
        if (draw_w > max_w || draw_h > max_h) {
            const double fit = std::min(max_w / draw_w, max_h / draw_h);
            draw_w = std::max(1.0, std::floor(draw_w * fit));
            draw_h = std::max(1.0, std::floor(draw_h * fit));
        }
        const GLint vx = static_cast<GLint>(margin);
        const GLint vw = std::max<GLint>(1, static_cast<GLint>(draw_w));
        const GLint vh = std::max<GLint>(1, static_cast<GLint>(draw_h));
        const GLint vy = std::max<GLint>(0, out_h - static_cast<GLint>(margin) - vh);
        gl_.glViewport(vx, vy, vw, vh);
        gl_.glEnable(GL_BLEND);
        gl_.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        gl_.glUseProgram(prog_image_);
        gl_.glUniform1i(gl_.glGetUniformLocation(prog_image_, "u_tex"), 0);
        draw_quad();
    }
    bool wait_for_frame(const DmaBufFrame& frame) const {
        if (frame.sync_fd() < 0) return true;
        if (gl_.create_sync && gl_.destroy_sync && gl_.wait_sync) {
            int fd = ::fcntl(frame.sync_fd(), F_DUPFD_CLOEXEC, 0);
            if (fd >= 0) {
                const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fd, EGL_NONE};
                auto sync = gl_.create_sync(dpy_, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
                if (sync != EGL_NO_SYNC_KHR) {
                    const bool queued = gl_.wait_sync(dpy_, sync, 0) == EGL_TRUE;
                    gl_.destroy_sync(dpy_, sync);
                    if (queued) return true;
                } else {
                    ::close(fd);
                }
            }
        }
        return frame.wait_until_ready(500);
    }

    EGLImageKHR import_frame(const SharedFrame& frame) {
        if (const auto& image = frame.window_image) {
            if (image->display != dpy_ ||
                ahb::acquire_image(image->buffer.get()) == ahb::AcquireResult::Failed)
                return EGL_NO_IMAGE_KHR;
            return ahb::pending_image(image->buffer.get());
        }
        const auto& f = *frame.dmabuf;
        if (!wait_for_frame(f)) return EGL_NO_IMAGE_KHR;
        EGLint attrs[20];
        int k = 0;
        attrs[k++] = EGL_WIDTH;
        attrs[k++] = static_cast<EGLint>(f.width());
        attrs[k++] = EGL_HEIGHT;
        attrs[k++] = static_cast<EGLint>(f.height());
        attrs[k++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[k++] = static_cast<EGLint>(f.drm_fourcc());
        attrs[k++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attrs[k++] = f.fd();
        attrs[k++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attrs[k++] = static_cast<EGLint>(f.offset());
        attrs[k++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attrs[k++] = static_cast<EGLint>(f.stride());
        if (f.drm_modifier() != kDrmModInvalid) {
            attrs[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[k++] = static_cast<EGLint>(f.drm_modifier() & 0xffffffffu);
            attrs[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[k++] = static_cast<EGLint>(f.drm_modifier() >> 32);
        }
        attrs[k++] = EGL_NONE;
        return gl_.eglCreateImageKHR(dpy_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    }

    GLuint alloc_rgba_tex(uint32_t w, uint32_t h) {
        GLuint tex = 0;
        gl_.glGenTextures(1, &tex);
        gl_.glActiveTexture(GL_TEXTURE0);
        gl_.glBindTexture(GL_TEXTURE_2D, tex);
        gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl_.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w),
                         static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        return tex;
    }

    void blit_to_fbo(GLuint dst_tex, uint32_t w, uint32_t h, GLuint prog, GLuint src_tex,
                     float step_x, float step_y) {
        gl_.glBindFramebuffer(GL_FRAMEBUFFER, work_fbo_);
        gl_.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
        gl_.glViewport(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        gl_.glActiveTexture(GL_TEXTURE0);
        gl_.glBindTexture(GL_TEXTURE_2D, src_tex);
        gl_.glUseProgram(prog);
        gl_.glUniform1i(gl_.glGetUniformLocation(prog, "u_tex"), 0);
        if (prog == prog_blur_) {
            gl_.glUniform2f(gl_.glGetUniformLocation(prog, "u_step"), step_x, step_y);
        }
        draw_quad(quad_fbo_vbo_);
    }

    void draw_frost(float u0, float v0, float u1, float v1, float blur_alpha, float out_alpha) {
        gl_.glActiveTexture(GL_TEXTURE0);
        gl_.glBindTexture(GL_TEXTURE_2D, blur_tex_);
        gl_.glUseProgram(prog_frost_);
        gl_.glUniform1i(gl_.glGetUniformLocation(prog_frost_, "u_tex"), 0);
        gl_.glUniform4f(gl_.glGetUniformLocation(prog_frost_, "u_uv_rect"), u0, v0, u1, v1);
        gl_.glUniform1f(gl_.glGetUniformLocation(prog_frost_, "u_blur_alpha"), blur_alpha);
        gl_.glUniform1f(gl_.glGetUniformLocation(prog_frost_, "u_out_alpha"), out_alpha);
        draw_quad();
    }

    void draw_quad(GLuint vbo = 0) {
        // SDL caches its attribute enables and pointers across presents. Keep
        // them intact when the next frame switches back to SDL_RenderTexture.
        gl_.glBindVertexArray(quad_vao_);
        gl_.glBindBuffer(GL_ARRAY_BUFFER, vbo ? vbo : quad_screen_vbo_);
        gl_.glEnableVertexAttribArray(0);
        gl_.glEnableVertexAttribArray(1);
        gl_.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
        gl_.glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                                  reinterpret_cast<const void*>(2 * sizeof(float)));
        gl_.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    SDL_Renderer* renderer_ = nullptr;
    GLuint quad_vao_ = 0;
    EGLDisplay dpy_ = EGL_NO_DISPLAY;
    GlFns gl_{};
    GLuint prog_image_ = 0;
    GLuint prog_alpha_ = 0;
    GLuint prog_blur_ = 0;
    GLuint prog_frost_ = 0;
    GLuint quad_screen_vbo_ = 0;
    GLuint quad_fbo_vbo_ = 0;
    GLuint work_fbo_ = 0;
    GLuint sharp_tex_ = 0;
    GLuint blur_tex_ = 0;
    uint32_t sharp_w_ = 0;
    uint32_t sharp_h_ = 0;
    uint32_t blur_w_ = 0;
    uint32_t blur_h_ = 0;
    DebugOverlayBitmap pending_overlay_{};
    GLuint overlay_tex_ = 0;
    uint32_t overlay_w_ = 0;
    uint32_t overlay_h_ = 0;
    uint64_t overlay_uploaded_rev_ = 0;
};

}  // namespace

std::unique_ptr<GlPresenter> GlPresenter::create(SDL_Window* /*window*/, SDL_Renderer* renderer) {
    if (!renderer) return nullptr;
    const char* rname = SDL_GetRendererName(renderer);
    if (!rname || std::strcmp(rname, "opengles2") != 0) {
        return nullptr;
    }
    GlFns fns{};
    if (!fns.load()) return nullptr;

    SDL_FlushRenderer(renderer);
    EGLDisplay dpy = fns.eglGetCurrentDisplay();
    EGLContext ctx = fns.eglGetCurrentContext();
    if (dpy == EGL_NO_DISPLAY || ctx == EGL_NO_CONTEXT) {
        return nullptr;
    }
    const char* exts = fns.eglQueryString(dpy, EGL_EXTENSIONS);
    if (!exts || (dpy != WindowImage::sdl_display.load() &&
                  !std::strstr(exts, "EGL_EXT_image_dma_buf_import"))) {
        return nullptr;
    }
    if (std::strstr(exts, "EGL_ANDROID_native_fence_sync") &&
        std::strstr(exts, "EGL_KHR_wait_sync")) {
        fns.create_sync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(fns.eglGetProcAddress("eglCreateSyncKHR"));
        fns.destroy_sync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(fns.eglGetProcAddress("eglDestroySyncKHR"));
        fns.wait_sync = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(fns.eglGetProcAddress("eglWaitSyncKHR"));
    }
    auto p = std::make_unique<LinuxGlPresenter>(renderer, dpy, fns);
    if (!p->init()) return nullptr;
    return p;
}

}  // namespace artlet::gfx

#endif  // defined(__linux__) && defined(ARTLET_ENABLE_SDL)
