#include "graphics/physical_egl.hpp"

#include "graphics/hardware_buffer.hpp"
#include "graphics/host_gles_dispatch.hpp"

#include <cstdio>
#include <cstring>
#ifdef __APPLE__
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#endif

namespace artlet::gfx {
namespace {

constexpr GLenum kColorAttachment = 0x8ce0;
constexpr GLenum kComplete = 0x8cd5;
constexpr GLenum kColorBufferBit = 0x4000;
constexpr GLenum kNearest = 0x2600;
constexpr GLenum kRgba8 = 0x8058;

struct BlitFunctions {
    using Gen = void (*)(GLsizei, GLuint*);
    using Delete = void (*)(GLsizei, const GLuint*);
    using Attach = void (*)(GLenum, GLenum, GLenum, GLuint, GLint);
    using Check = GLenum (*)(GLenum);
    using Blit = void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);

    explicit BlitFunctions(HostGlesDispatch& driver)
        : gen(reinterpret_cast<Gen>(driver.resolve_proc("glGenFramebuffers"))),
          remove(reinterpret_cast<Delete>(driver.resolve_proc("glDeleteFramebuffers"))),
          attach(reinterpret_cast<Attach>(driver.resolve_proc("glFramebufferTexture2D"))),
          check(reinterpret_cast<Check>(driver.resolve_proc("glCheckFramebufferStatus"))),
          blit(reinterpret_cast<Blit>(driver.resolve_proc("glBlitFramebuffer"))) {}

    Gen gen;
    Delete remove;
    Attach attach;
    Check check;
    Blit blit;
};

std::shared_ptr<void> own_image(const PhysEglFns& egl, EGLDisplay display, EGLImage image) {
    if (!image) return {};
    return {image, [display, destroy = egl.destroyImageKHR](void* p) { destroy(display, p); }};
}

#ifdef __APPLE__
constexpr EGLint kDeviceExt = 0x322c;
constexpr EGLint kVulkanInstanceAngle = 0x34a9;
constexpr EGLint kVulkanDeviceAngle = 0x34ac;
constexpr EGLint kVulkanGetInstanceProcAddrAngle = 0x34d1;
constexpr EGLint kMetalTextureAngle = 0x34a7;

// The GLES 3.1 ANGLE display uses Vulkan, while HWUI owns a Metal
// display. EGLImages are display-local, so import the backing texture
// into the consumer display rather than passing a foreign handle.
struct MetalBridge {
    using Export = EGLBoolean (*)(EGLDisplay, EGLImage, void*, void*);
    using Texture = void (*)(VkImage, void**);
    Export export_image = nullptr;
    Texture texture = nullptr;
    EGLDisplay display = nullptr;

    MetalBridge(const PhysEglFns& egl, EGLDisplay guest) {
        if (!egl.getProcAddress) return;
        using Query = EGLBoolean (*)(void*, EGLint, EGLAttrib*);
        auto query_display = reinterpret_cast<Query>(egl.getProcAddress("eglQueryDisplayAttribEXT"));
        auto query_device = reinterpret_cast<Query>(egl.getProcAddress("eglQueryDeviceAttribEXT"));
        export_image = reinterpret_cast<Export>(egl.getProcAddress("eglExportVkImageANGLE"));
        if (!query_display || !query_device || !export_image || !egl.getPlatformDisplayEXT) return;
        EGLAttrib dev = 0, instance = 0, device = 0, proc = 0;
        if (!query_display(guest, kDeviceExt, &dev) || !dev ||
            !query_device(reinterpret_cast<void*>(dev), kVulkanInstanceAngle, &instance) ||
            !query_device(reinterpret_cast<void*>(dev), kVulkanDeviceAngle, &device) ||
            !query_device(reinterpret_cast<void*>(dev), kVulkanGetInstanceProcAddrAngle, &proc) ||
            !instance || !device || !proc) return;
        auto get_instance = reinterpret_cast<PFN_vkGetInstanceProcAddr>(proc);
        auto get_device = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                get_instance(reinterpret_cast<VkInstance>(instance), "vkGetDeviceProcAddr"));
        if (!get_device) return;
        // Use only a direct ICD dispatch. A loader or validation layer can
        // wrap VkImage handles, which must never be passed to a different ICD.
        auto image_fn = get_device(reinterpret_cast<VkDevice>(device), "vkGetImageMemoryRequirements");
        Dl_info lib{};
        if (!image_fn || !dladdr(reinterpret_cast<void*>(image_fn), &lib) || !lib.dli_fname) return;
        if (!std::strstr(lib.dli_fname, "MoltenVK")) return;
        auto* mvk = dlopen(lib.dli_fname, RTLD_NOLOAD | RTLD_LOCAL | RTLD_NOW);
        if (!mvk) return;
        texture = reinterpret_cast<Texture>(dlsym(mvk, "vkGetMTLTextureMVK"));
        dlclose(mvk);
        if (!texture) return;
        const EGLint attrs[] = {kPlatformTypeAngle, kPlatformTypeMetalAngle, kEglNone};
        display = egl.getPlatformDisplayEXT(kPlatformAngle, nullptr, attrs);
    }

    std::shared_ptr<void> import(const PhysEglFns& egl, EGLDisplay guest, EGLImage source) const {
        if (!display || !source) return {};
        VkImage vk_image = VK_NULL_HANDLE;
        VkImageCreateInfo info{};
        if (!export_image(guest, source, &vk_image, &info) || !vk_image ||
            info.format != VK_FORMAT_R8G8B8A8_UNORM) return {};
        void* metal = nullptr;
        texture(vk_image, &metal);
        if (!metal) return {};
        return own_image(egl, display, egl.createImageKHR(display, nullptr, kMetalTextureAngle, metal, nullptr));
    }
};
#endif

std::shared_ptr<ahb::Buffer> copy_gles_frame(const PhysEglFns& egl, EGLDisplay display,
                                             EGLContext context, int width, int height) {
    auto& driver = HostGlesDispatch::instance();
    const auto& gl = driver.core();
    static const BlitFunctions fb(driver);
    if (!fb.gen || !fb.remove || !fb.attach || !fb.check || !fb.blit || !gl.bindFramebuffer ||
        !gl.genTextures || !gl.deleteTextures || !gl.bindTexture || !gl.texImage2D ||
        !gl.getError || !gl.finish || !egl.createImageKHR || !egl.destroyImageKHR) return {};

    const char* extensions = egl.queryString(display, kEglExtensions);
    if (!extensions) return {};
    std::shared_ptr<void> image, producer_image;
#ifdef __APPLE__
    if (std::strstr(extensions, "EGL_ANGLE_metal_texture_client_buffer")) {
        if (!gl.eglImageTargetTexture2DOES) return {};
        image = own_image(egl, display, ahb::create_metal_image(
                display, egl.createImageKHR, width, height, nullptr));
        if (!image) return {};
    } else if (!std::strstr(extensions, "EGL_ANGLE_vulkan_image")) {
        return {};
    }
#else
    if (!std::strstr(extensions, "EGL_KHR_gl_texture_2D_image")) return {};
#endif
    GLuint texture = 0, fbo = 0;
    gl.genTextures(1, &texture);
    gl.bindTexture(kGlTexture2D, texture);
    if (image) {
        gl.eglImageTargetTexture2DOES(kGlTexture2D, image.get());
    } else {
        gl.texImage2D(kGlTexture2D, 0, kRgba8, width, height, 0, kGlRgba, kGlUnsignedByte, nullptr);
    }
    fb.gen(1, &fbo);
    gl.bindFramebuffer(kGlDrawFramebuffer, fbo);
    fb.attach(kGlDrawFramebuffer, kColorAttachment, kGlTexture2D, texture, 0);
    bool ok = texture && fbo && fb.check(kGlDrawFramebuffer) == kComplete;
    if (ok) {
        // The guest framebuffer starts at the bottom left. HWUI, Vulkan and
        // CPU snapshots all interpret row zero as the top of the layer.
        fb.blit(0, 0, width, height, 0, height, width, 0, kColorBufferBit, kNearest);
#ifdef __APPLE__
        // Metal and Vulkan-backed ANGLE displays can use different command queues.
        // Complete writes before importing the texture into the other display.
        gl.finish();
#endif
        if (!image) {
            const EGLint attrs[] = {kEglImagePreservedKhr, kEglTrue, kEglNone};
            image = own_image(egl, display, egl.createImageKHR(display, context, kEglGlTexture2DKhr,
                    reinterpret_cast<void*>(uintptr_t(texture)), attrs));
#ifdef __APPLE__
            static const MetalBridge bridge(egl, display);
            producer_image = std::move(image);
            image = bridge.import(egl, display, producer_image.get());
#endif
        }
    }
    gl.bindFramebuffer(kGlDrawFramebuffer, 0);
    fb.remove(1, &fbo);
    gl.deleteTextures(1, &texture);
    const auto error = gl.getError();
    if (!ok || error != kGlNoError || !image) {
        std::fprintf(stderr, "[Artlet][GLES] copy failed complete=%d image=%d GL=0x%x EGL=0x%x\n",
                     ok, bool(image), error, egl.getError());
        return {};
    }
    auto* buffer = ahb::adopt_image(width, height, std::move(image), std::move(producer_image));
    if (!buffer) return {};
    return {buffer, ahb::release};
}

}  // namespace

GlesFrameCopier::~GlesFrameCopier() {
    if (context_) egl_.destroyContext(display_, context_);
}

bool GlesFrameCopier::capture(EGLSurface pbuffer, int width, int height,
                              std::shared_ptr<ahb::Buffer>& frame) {
    if (failed_) return true;
    const auto& gl = HostGlesDispatch::instance().core();
    if (!context_) {
        const EGLint attrs[] = {kEglContextClientVersion, 3, kEglNone};
        context_ = egl_.createContext(display_, config_, nullptr, attrs);
        if (!context_ || !gl.finish) {
            failed_ = true;
            return true;
        }
        const auto* extensions = egl_.queryString(display_, kEglExtensions);
        use_fence_ = extensions && std::strstr(extensions, "EGL_KHR_fence_sync") &&
                     std::strstr(extensions, "EGL_KHR_wait_sync") && gl.flush &&
                     egl_.createSyncKHR && egl_.destroySyncKHR && egl_.waitSyncKHR;
    }

    // Order guest writes before reading the default framebuffer in the copy context.
    constexpr EGLenum kFence = 0x30f9;
    auto fence = use_fence_ ? egl_.createSyncKHR(display_, kFence, nullptr) : nullptr;
    if (fence) gl.flush();
    else gl.finish();

    const auto guest = egl_.getCurrentContext();
    const auto read = egl_.getCurrentSurface(kEglRead);
    bool bound = egl_.makeCurrent(display_, pbuffer, pbuffer, context_);
    bool ready = bound && (!fence || egl_.waitSyncKHR(display_, fence, 0));
    if (fence) egl_.destroySyncKHR(display_, fence);
    if (ready) frame = copy_gles_frame(egl_, display_, context_, width, height);
#ifndef __APPLE__
    // Queue the reverse dependency too. The application can start submitting
    // its next frame while the copy is in flight, but cannot overwrite its
    // pbuffer until the blit finishes. Only a latched image needs a client wait.
    auto done = frame && use_fence_ && egl_.clientWaitSyncKHR
            ? egl_.createSyncKHR(display_, kFence, nullptr) : nullptr;
    if (done) gl.flush();
    else if (ready) gl.finish();
#endif
    const bool restored = !bound || egl_.makeCurrent(display_, pbuffer, read, guest);
#ifndef __APPLE__
    if (done) {
        auto sync = std::shared_ptr<void>(done, [d = display_, destroy = egl_.destroySyncKHR](void* s) {
            destroy(d, s);
        });
        auto wait = [d = display_, sync, client = egl_.clientWaitSyncKHR]() {
            constexpr EGLint kSatisfied = 0x30f6;
            return client(d, sync.get(), 0, ~EGLTime{0}) == kSatisfied;
        };
        if (restored && egl_.waitSyncKHR(display_, done, 0)) {
            ahb::set_acquire_wait(frame.get(), std::move(wait));
        } else if (!wait()) {
            return false;
        }
    }
#endif
    if (!restored) return false;
    if (!frame) {
        failed_ = true;
        std::fprintf(stderr, "[Artlet][GLES] shared image unavailable, using readback\n");
    }
    return true;
}

}  // namespace artlet::gfx
