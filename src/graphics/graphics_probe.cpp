#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "graphics/framebuffer.hpp"
#include "platform/pal.hpp"

namespace {

const char* safe_str(const char* s) {
    return s ? s : "(null)";
}

const char* safe_gl_str(const GLubyte* s) {
    return s ? reinterpret_cast<const char*>(s) : "(null)";
}

bool run_fbo_readback_benchmark(uint32_t width,
                                uint32_t height,
                                int iterations,
                                const std::string& png_out) {
    GLuint tex = 0;
    GLuint fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "[graphics-probe] FBO incomplete: 0x" << std::hex << status << std::dec << "\n";
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return false;
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u, 0);
    std::vector<double> times_ms;
    times_ms.reserve(static_cast<size_t>(iterations));

    // Draw an asymmetric 4-corner + center-alpha pattern so Y-flip, X-flip, R/B channel swaps,
    // and odd-width stride issues are all caught immediately.
    // Note: in OpenGL ES, glScissor(x, y, w, h) has origin at BOTTOM-LEFT:
    //   y=0 is bottom row (pixels[0..]), y=height-1 is top row (pixels[(height-1)*width*4..]).
    const GLsizei qx = std::max<GLsizei>(1, static_cast<GLsizei>(width / 4));
    const GLsizei qy = std::max<GLsizei>(1, static_cast<GLsizei>(height / 4));
    for (int i = 0; i < iterations; ++i) {
        int64_t t0 = artlet::pal::host_monotonic_ns();
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.10f, 0.20f, 0.35f, 1.0f);  // Background: (26, 51, 89, 255)
        glClear(GL_COLOR_BUFFER_BIT);

        glEnable(GL_SCISSOR_TEST);
        // GL bottom-left -> RGBA red (~220, 30, 40)
        glScissor(0, 0, qx, qy);
        glClearColor(220.0f / 255.0f, 30.0f / 255.0f, 40.0f / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        // GL bottom-right -> RGBA green (~30, 210, 50)
        glScissor(static_cast<GLint>(width) - qx, 0, qx, qy);
        glClearColor(30.0f / 255.0f, 210.0f / 255.0f, 50.0f / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        // GL top-left -> RGBA blue (~35, 60, 230)
        glScissor(0, static_cast<GLint>(height) - qy, qx, qy);
        glClearColor(35.0f / 255.0f, 60.0f / 255.0f, 230.0f / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        // GL top-right -> RGBA yellow (~235, 220, 30)
        glScissor(static_cast<GLint>(width) - qx, static_cast<GLint>(height) - qy, qx, qy);
        glClearColor(235.0f / 255.0f, 220.0f / 255.0f, 30.0f / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        // Center translucent-premul-style purple (~140, 60, 180, 128)
        glScissor(static_cast<GLint>(width / 4), static_cast<GLint>(height / 4),
                  static_cast<GLsizei>(width / 2), static_cast<GLsizei>(height / 2));
        glClearColor(140.0f / 255.0f, 60.0f / 255.0f, 180.0f / 255.0f, 128.0f / 255.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);

        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glFinish();
        glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                     GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        int64_t t1 = artlet::pal::host_monotonic_ns();
        times_ms.push_back(static_cast<double>(t1 - t0) / 1'000'000.0);
    }

    auto near_px = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
        return std::abs(int(pixels[idx + 0]) - int(r)) <= 4 &&
               std::abs(int(pixels[idx + 1]) - int(g)) <= 4 &&
               std::abs(int(pixels[idx + 2]) - int(b)) <= 4 &&
               std::abs(int(pixels[idx + 3]) - int(a)) <= 4;
    };
    const bool bl_ok = near_px(2, 2, 220, 30, 40, 255);
    const bool br_ok = near_px(width - 3, 2, 30, 210, 50, 255);
    const bool tl_ok = near_px(2, height - 3, 35, 60, 230, 255);
    const bool tr_ok = near_px(width - 3, height - 3, 235, 220, 30, 255);
    const bool center_ok = near_px(width / 2, height / 2, 140, 60, 180, 128);
    const bool all_ok = bl_ok && br_ok && tl_ok && tr_ok && center_ok;

    std::sort(times_ms.begin(), times_ms.end());
    double median_ms = times_ms[times_ms.size() / 2];
    double min_ms = times_ms.front();

    std::cout << "  FBO " << width << "x" << height
              << ": pixel_verify=" << (all_ok ? "PASS" : "FAIL")
              << " (bl=" << bl_ok << " br=" << br_ok << " tl=" << tl_ok
              << " tr=" << tr_ok << " ctr=" << center_ok << ")"
              << ", readback_min=" << std::fixed << std::setprecision(2) << min_ms << " ms"
              << ", readback_p50=" << median_ms << " ms\n";

    if (!png_out.empty()) {
        // Flip GL bottom-left rows to top-left PNG scanlines before writing.
        std::vector<uint8_t> top_down(pixels.size());
        const size_t row_bytes = static_cast<size_t>(width) * 4u;
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(top_down.data() + static_cast<size_t>(y) * row_bytes,
                        pixels.data() + static_cast<size_t>(height - 1u - y) * row_bytes,
                        row_bytes);
        }
        std::string err;
        if (artlet::gfx::write_png_rgba(png_out, width, height, width * 4u, top_down.data(), &err)) {
            std::cout << "  Saved PNG: " << png_out << "\n";
        } else {
            std::cerr << "  Failed to save PNG: " << err << "\n";
        }
    }

    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    return all_ok;
}

}  // namespace

int main(int argc, char** argv) {
    std::string png_out;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            png_out = argv[++i];
        }
    }

    std::cout << "=== Artlet Graphics Probe ===\n";
    std::cout << "Host page_size: " << artlet::pal::page_size() << " bytes\n";

    EGLDisplay display = EGL_NO_DISPLAY;
    const char* client_exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    bool tried_surfaceless = false;
    if (client_exts && std::strstr(client_exts, "EGL_MESA_platform_surfaceless") != nullptr) {
        auto get_platform_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (get_platform_display) {
            tried_surfaceless = true;
            display = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        }
    }
    if (display == EGL_NO_DISPLAY) {
        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }

    if (display == EGL_NO_DISPLAY) {
        std::cerr << "FAIL: unable to obtain EGLDisplay\n";
        return 1;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(display, &major, &minor)) {
        std::cerr << "FAIL: eglInitialize failed (err=0x" << std::hex << eglGetError() << std::dec << ")\n";
        return 1;
    }

    std::cout << "EGL platform: " << (tried_surfaceless ? "surfaceless_mesa" : "default") << "\n";
    std::cout << "EGL version:  " << major << "." << minor << " (" << safe_str(eglQueryString(display, EGL_VERSION)) << ")\n";
    std::cout << "EGL vendor:   " << safe_str(eglQueryString(display, EGL_VENDOR)) << "\n";

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        std::cerr << "FAIL: eglBindAPI(EGL_OPENGL_ES_API) failed\n";
        eglTerminate(display);
        return 1;
    }

    const EGLint config_attribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };

    EGLConfig config = nullptr;
    EGLint num_configs = 0;
    int gles_major = 3;
    if (!eglChooseConfig(display, config_attribs, &config, 1, &num_configs) || num_configs == 0) {
        const EGLint fallback_attribs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        gles_major = 2;
        if (!eglChooseConfig(display, fallback_attribs, &config, 1, &num_configs) || num_configs == 0) {
            std::cerr << "FAIL: eglChooseConfig found no ES2/ES3 PBuffer config\n";
            eglTerminate(display);
            return 1;
        }
    }

    const EGLint pbuffer_attribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(display, config, pbuffer_attribs);
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, gles_major, EGL_NONE};
    EGLContext ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT) {
        std::cerr << "FAIL: eglCreateContext(ES " << gles_major << ") failed\n";
        if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
        eglTerminate(display);
        return 1;
    }

    if (!eglMakeCurrent(display, surface, surface, ctx)) {
        std::cerr << "FAIL: eglMakeCurrent failed\n";
        eglDestroyContext(display, ctx);
        if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
        eglTerminate(display);
        return 1;
    }

    std::cout << "GL_VENDOR:    " << safe_gl_str(glGetString(GL_VENDOR)) << "\n";
    std::cout << "GL_RENDERER:  " << safe_gl_str(glGetString(GL_RENDERER)) << "\n";
    std::cout << "GL_VERSION:   " << safe_gl_str(glGetString(GL_VERSION)) << "\n";

    bool ok_odd = run_fbo_readback_benchmark(257, 193, 5, "");
    bool ok_720 = run_fbo_readback_benchmark(720, 1280, 10, png_out);
    bool ok_1080 = run_fbo_readback_benchmark(1080, 1920, 10, "");

    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, ctx);
    if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
    eglTerminate(display);

    return (ok_odd && ok_720 && ok_1080) ? 0 : 1;
}
