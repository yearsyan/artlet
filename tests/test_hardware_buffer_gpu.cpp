#include "graphics/hardware_buffer.hpp"
#include "graphics/host_egl.hpp"
#include "graphics/host_gles_dispatch.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using namespace artlet::gfx;
namespace hb = artlet::gfx::ahb;

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "GPU buffer test failed at %d: %s (EGL %x)\n", __LINE__, #expr, \
                 artlet_eglGetError()); \
    std::abort(); \
} } while (0)

namespace {
constexpr GLenum kColorAttachment = 0x8ce0, kComplete = 0x8cd5, kRenderbuffer = 0x8d41;
constexpr EGLenum kNativeBuffer = 0x3140, kFence = 0x30f9;
constexpr uint64_t kSampled = 0x100, kFramebuffer = 0x200, kRead = 3, kWrite = 0x30;

template <typename T>
T proc(const char* name) {
    auto fn = reinterpret_cast<T>(artlet_eglGetProcAddress(name));
    CHECK(fn);
    return fn;
}

EGLImage image(EGLDisplay dpy, hb::Buffer* b) {
    auto native = artlet_eglGetNativeClientBufferANDROID(b);
    CHECK(native);
    auto result = artlet_eglCreateImageKHR(dpy, nullptr, kNativeBuffer, native, nullptr);
    CHECK(result);
    return result;
}

void bind_texture(EGLImage img) {
    const auto& gl = HostGlesDispatch::instance().core();
    GLuint tex = 0;
    gl.genTextures(1, &tex);
    gl.bindTexture(kGlTexture2D, tex);
    artlet_glEGLImageTargetTexture2DOES(kGlTexture2D, img);
    CHECK(gl.getError() == kGlNoError);
    GLuint fb = 0;
    proc<void (*)(GLsizei, GLuint*)>("glGenFramebuffers")(1, &fb);
    gl.bindFramebuffer(kGlFramebuffer, fb);
    proc<void (*)(GLenum, GLenum, GLenum, GLuint, GLint)>("glFramebufferTexture2D")(
        kGlFramebuffer, kColorAttachment, kGlTexture2D, tex, 0);
    CHECK(proc<GLenum (*)(GLenum)>("glCheckFramebufferStatus")(kGlFramebuffer) == kComplete);
}

void check_pixel(uint32_t expected) {
    const auto& gl = HostGlesDispatch::instance().core();
    uint32_t pixel = 0;
    gl.readPixels(0, 0, 1, 1, kGlRgba, kGlUnsignedByte, &pixel);
    CHECK(gl.getError() == kGlNoError);
    if (pixel != expected) std::fprintf(stderr, "expected %08x, got %08x\n", expected, pixel);
    CHECK(pixel == expected);
}

void check_robustness(EGLDisplay dpy, EGLConfig cfg, EGLSurface pb, EGLContext original) {
    const auto* ext = artlet_eglQueryString(dpy, kEglExtensions);
    const bool advertised = ext && std::strstr(ext, "EGL_EXT_create_context_robustness");
    constexpr EGLint access = 0x30bf, strategy = 0x3138, lose = 0x31bf;
    const EGLint invalid[] = {strategy, kEglTrue, kEglNone};
    CHECK(!artlet_eglCreateContext(dpy, cfg, nullptr, invalid));
    CHECK(artlet_eglGetError() == kEglBadAttribute);
    const EGLint attrs[] = {kEglContextClientVersion, 2, access, kEglTrue, strategy, lose, kEglNone};
    auto ctx = artlet_eglCreateContext(dpy, cfg, nullptr, attrs);
    if (!advertised) {
        CHECK(!ctx && artlet_eglGetError() == kEglBadAttribute);
        return;
    }
    CHECK(ctx && artlet_eglMakeCurrent(dpy, pb, pb, ctx));
    const auto& gl = HostGlesDispatch::instance().core();
    GLint actual = 0;
    gl.getIntegerv(0x8256 /* GL_RESET_NOTIFICATION_STRATEGY */, &actual);
    CHECK(gl.getError() == kGlNoError && actual == 0x8252);
    CHECK(!artlet_eglCreateContext(dpy, cfg, original, attrs));
    CHECK(artlet_eglGetError() == kEglBadMatch);
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, original));
    CHECK(artlet_eglDestroyContext(dpy, ctx));
}

#ifdef __APPLE__
void check_metal_export(EGLDisplay dpy, EGLSurface pb, EGLContext a, EGLContext b) {
    const auto& gl = HostGlesDispatch::instance().core();
    auto error = proc<GLenum (*)()>("glGetError");
    constexpr EGLint attrs[] = {kEglImagePreservedKhr, kEglTrue, kEglNone};
    auto export_image = [&](GLuint name) {
        return artlet_eglCreateImageKHR(dpy, a, kEglGlTexture2DKhr,
                reinterpret_cast<void*>(static_cast<uintptr_t>(name)), attrs);
    };
    GLuint textures[2]{};
    gl.genTextures(2, textures);
    gl.bindTexture(0x8513 /* GL_TEXTURE_CUBE_MAP */, textures[0]);
    gl.bindTexture(kGlTexture2D, textures[1]);
    uint32_t pixel = 0xff884422;
    gl.texImage2D(kGlTexture2D, 0, kGlRgba, 1, 1, 0, kGlRgba, kGlUnsignedByte, &pixel);
    CHECK(error() == kGlNoError);
    gl.bindTexture(0, 0);  // Guest GL_INVALID_ENUM.
    CHECK(!export_image(textures[0]) && artlet_eglGetError() == kEglBadParameter);
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, b) && error() == kGlNoError);
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, a));
    CHECK(error() == 0x0500 && error() == kGlNoError);
    CHECK(!export_image(textures[0]) && error() == kGlNoError);
    auto img = export_image(textures[1]);
    CHECK(img && error() == kGlNoError);
    GLint bound = 0;
    gl.getIntegerv(0x8069 /* GL_TEXTURE_BINDING_2D */, &bound);
    CHECK(static_cast<GLuint>(bound) == textures[1]);
    bind_texture(img);
    check_pixel(pixel);
    CHECK(artlet_eglDestroyImageKHR(dpy, img));
    gl.deleteTextures(2, textures);
    gl.bindFramebuffer(kGlFramebuffer, 0);
}
#endif

void benchmark(EGLDisplay dpy) {
    const auto& gl = HostGlesDispatch::instance().core();
    hb::Desc d{1280, 720, 1, 1, kSampled | kWrite, 0, 0, 0};
    hb::Buffer* b = nullptr;
    CHECK(!hb::allocate(&d, &b));
    void* data = nullptr;
    CHECK(!hb::lock(b, kWrite, -1, nullptr, &data));
    std::memset(data, 0x5a, hb::size(b));
    CHECK(!hb::unlock(b, nullptr));
    auto img = image(dpy, b);
    bind_texture(img);
    check_pixel(0x5a5a5a5a);
    std::vector<double> us;
    for (int i = 0; i < 11; ++i) {
        auto start = std::chrono::steady_clock::now();
        for (int j = 0; j < 32; ++j) artlet_glEGLImageTargetTexture2DOES(kGlTexture2D, img);
        gl.finish();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (i) us.push_back(std::chrono::duration<double, std::micro>(elapsed).count() / 32);
        check_pixel(0x5a5a5a5a);
    }
    std::sort(us.begin(), us.end());
    std::printf("1280x720 repeated EGLImage bind median %.3f us/bind\n", (us[4] + us[5]) / 2);
    CHECK(artlet_eglDestroyImageKHR(dpy, img));
    hb::release(b);
}

void share(EGLDisplay dpy, EGLSurface pb, EGLContext producer, EGLContext consumer) {
    const auto& gl = HostGlesDispatch::instance().core();
    hb::Desc d{37, 19, 1, 1, kSampled | kFramebuffer | kRead | kWrite, 0, 0, 0};
    hb::Buffer* b = nullptr;
    CHECK(hb::supported(&d) && !hb::allocate(&d, &b));
    auto source = image(dpy, b);
    // The receiver gets a new fd, but it must observe the same GPU storage.
    hb::Buffer* alias = nullptr;
    uint64_t id = 0;
    hb::describe(b, &d);
    CHECK(!hb::get_id(b, &id));
    CHECK(!hb::import_fd(hb::duplicate_fd(b), d, id, &alias));
    auto dest = image(dpy, alias);
    hb::release(alias);
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, consumer));
    bind_texture(dest);
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, producer));
    GLuint rb = 0, fb = 0;
    proc<void (*)(GLsizei, GLuint*)>("glGenRenderbuffers")(1, &rb);
    proc<void (*)(GLenum, GLuint)>("glBindRenderbuffer")(kRenderbuffer, rb);
    artlet_glEGLImageTargetRenderbufferStorageOES(kRenderbuffer, source);
    proc<void (*)(GLsizei, GLuint*)>("glGenFramebuffers")(1, &fb);
    gl.bindFramebuffer(kGlFramebuffer, fb);
    proc<void (*)(GLenum, GLenum, GLenum, GLuint)>("glFramebufferRenderbuffer")(
        kGlFramebuffer, kColorAttachment, kRenderbuffer, rb);
    CHECK(proc<GLenum (*)(GLenum)>("glCheckFramebufferStatus")(kGlFramebuffer) == kComplete);
    CHECK(artlet_eglDestroyImageKHR(dpy, source));
    CHECK(artlet_eglDestroyImageKHR(dpy, dest));
    proc<void (*)(float, float, float, float)>("glClearColor")(1, 0, 0, 1);
    proc<void (*)(GLbitfield)>("glClear")(0x4000);
    CHECK(gl.getError() == kGlNoError);
    auto fence = artlet_eglCreateSyncKHR(dpy, kFence, nullptr);
    CHECK(fence);
    gl.flush();
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, consumer));
    CHECK(artlet_eglWaitSyncKHR(dpy, fence, 0));
    CHECK(artlet_eglDestroySyncKHR(dpy, fence));
    check_pixel(0xff0000ff);
    // If a real sync_file can be exported, exercise the native acquire fence
    // with a second write. Other hosts use the completed EGL fence above.
    int acquire = -1;
    auto* extensions = artlet_eglQueryString(dpy, kEglExtensions);
    if (extensions && std::strstr(extensions, "EGL_ANDROID_native_fence_sync")) {
        CHECK(artlet_eglMakeCurrent(dpy, pb, pb, producer));
        proc<void (*)(float, float, float, float)>("glClearColor")(0, 0, 1, 1);
        proc<void (*)(GLbitfield)>("glClear")(0x4000);
        constexpr EGLenum kNativeFence = 0x3144;
        auto native = artlet_eglCreateSyncKHR(dpy, kNativeFence, nullptr);
        CHECK(native);
        gl.flush();
        acquire = proc<EGLint (*)(EGLDisplay, EGLSync)>("eglDupNativeFenceFDANDROID")(dpy, native);
        CHECK(acquire >= 0 && artlet_eglDestroySyncKHR(dpy, native));
        CHECK(artlet_eglMakeCurrent(dpy, pb, pb, consumer));
        std::puts("Native fence exported");
    }
    std::thread cpu([b, acquire] {
        void* data = nullptr;
        CHECK(!hb::lock(b, kRead | kWrite, acquire, nullptr, &data));
        auto* pixels = static_cast<uint32_t*>(data);
        const uint32_t expected = acquire < 0 ? 0xff0000ff : 0xffff0000;
        CHECK(pixels[0] == expected && pixels[37 * 19 - 1] == expected);
        pixels[0] = 0xff00ff00;
        int ready = -2;
        CHECK(!hb::unlock(b, &ready) && ready == -1);
    });
    cpu.join();
    check_pixel(0xff00ff00);
    CHECK(artlet_eglMakeCurrent(dpy, pb, pb, producer));
    check_pixel(0xff00ff00);
    // A CPU access on a guest GL thread preserves the current context and FBO.
    void* pixels = nullptr;
    CHECK(!hb::lock(b, kRead, -1, nullptr, &pixels));
    CHECK(*static_cast<uint32_t*>(pixels) == 0xff00ff00);
    CHECK(!hb::unlock(b, nullptr));
    check_pixel(0xff00ff00);
    hb::release(b);
}
}  // namespace

int main(int argc, char** argv) {
#ifdef __APPLE__
    auto* dir = std::getenv("ARTLET_TEST_ANGLE_DIR");
    if (!dir) return 77;
    HostGlesDispatch::instance().set_driver_directory(dir);
#endif
    auto dpy = artlet_eglGetDisplay(nullptr);
    if (!dpy || !artlet_eglInitialize(dpy, nullptr, nullptr)) return 77;
    const EGLint attrs[] = {kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenglEs2Bit, kEglNone};
    EGLint count = 0;
    EGLConfig cfg = nullptr;
    CHECK(artlet_eglChooseConfig(dpy, attrs, &cfg, 1, &count) && count);
    const EGLint size[] = {kEglWidth, 4, kEglHeight, 4, kEglNone};
    auto pb = artlet_eglCreatePbufferSurface(dpy, cfg, size);
    const EGLint version[] = {kEglContextClientVersion, 2, kEglNone};
    auto a = artlet_eglCreateContext(dpy, cfg, nullptr, version);
    auto b = artlet_eglCreateContext(dpy, cfg, nullptr, version);
    CHECK(pb && a && b && artlet_eglMakeCurrent(dpy, pb, pb, a));
    if (argc == 2 && std::strcmp(argv[1], "--benchmark") == 0) benchmark(dpy);
    else {
        check_robustness(dpy, cfg, pb, a);
#ifdef __APPLE__
        check_metal_export(dpy, pb, a, b);
#endif
        share(dpy, pb, a, b);
    }
    CHECK(artlet_eglMakeCurrent(dpy, nullptr, nullptr, nullptr));
    CHECK(artlet_eglDestroyContext(dpy, a));
    CHECK(artlet_eglDestroyContext(dpy, b));
    CHECK(artlet_eglDestroySurface(dpy, pb));
    CHECK(artlet_eglTerminate(dpy));
}
