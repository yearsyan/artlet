#include "graphics/physical_egl.hpp"

#include "graphics/hardware_buffer.hpp"
#include "graphics/host_gles_dispatch.hpp"

#include <algorithm>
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
constexpr EGLint kSatisfied = 0x30f6;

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
constexpr EGLint kVulkanQueueAngle = 0x34af;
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
    using QueueLock = void (*)(EGLDisplay);
    QueueLock lock = nullptr;
    QueueLock unlock = nullptr;
    void* metal_queue = nullptr;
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
        // The size-negotiated MVKConfiguration prefix is append-only. Only
        // use a native queue marker when vkQueueSubmit enqueues its Metal
        // work before returning. Async ICD submission needs the EGL fence.
        struct Configuration { VkBool32 debug, flip_y, synchronous; } config{};
        using Config = VkResult (*)(VkInstance, Configuration*, size_t*);
        using Queue = void (*)(VkQueue, void**);
        auto get_config = reinterpret_cast<Config>(dlsym(mvk, "vkGetMoltenVKConfigurationMVK"));
        auto get_queue = reinterpret_cast<Queue>(dlsym(mvk, "vkGetMTLCommandQueueMVK"));
        lock = reinterpret_cast<QueueLock>(egl.getProcAddress("eglLockVulkanQueueANGLE"));
        unlock = reinterpret_cast<QueueLock>(egl.getProcAddress("eglUnlockVulkanQueueANGLE"));
        size_t size = sizeof(config);
        EGLAttrib queue = 0;
        if (get_config && get_queue && lock && unlock &&
            get_config(VK_NULL_HANDLE, &config, &size) >= VK_SUCCESS &&
            size >= sizeof(config) && config.synchronous &&
            query_device(reinterpret_cast<void*>(dev), kVulkanQueueAngle, &queue) && queue)
            get_queue(reinterpret_cast<VkQueue>(queue), &metal_queue);
        dlclose(mvk);
        if (!texture) return;
        const EGLint attrs[] = {kPlatformTypeAngle, kPlatformTypeMetalAngle, kEglNone};
        display = egl.getPlatformDisplayEXT(kPlatformAngle, nullptr, attrs);
    }

    static const MetalBridge& get(const PhysEglFns& egl, EGLDisplay guest) {
        static const MetalBridge bridge(egl, guest);
        return bridge;
    }

    std::shared_ptr<void> signal(EGLDisplay guest) const {
        if (!metal_queue) return {};
        lock(guest);
        auto event = ahb::signal_metal_queue(metal_queue);
        unlock(guest);
        return event;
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

bool wait_metal_event(const PhysEglFns& egl, EGLDisplay display, void* event) {
    // EGL 1.5 attribute lists carry native pointers. EGLint truncates them.
    using CreateSync = EGLSync (*)(EGLDisplay, EGLenum, const EGLAttrib*);
    static auto create = reinterpret_cast<CreateSync>(egl.getProcAddress("eglCreateSync"));
    constexpr EGLenum kMetalSharedEvent = 0x34d8;
    constexpr EGLAttrib kObject = 0x34d9, kValueLo = 0x34da, kValueHi = 0x34db;
    constexpr EGLAttrib kCondition = 0x30f8, kSignaled = 0x34dc;
    if (!create || !display || !egl.waitSyncKHR) return false;
    const auto* exts = egl.queryString(display, kEglExtensions);
    if (!exts || !std::strstr(exts, "EGL_ANGLE_metal_shared_event_sync")) return false;
    const EGLAttrib attrs[] = {kObject, reinterpret_cast<EGLAttrib>(event), kValueLo, 1,
                                kValueHi, 0, kCondition, kSignaled, kEglNone};
    auto sync = create(display, kMetalSharedEvent, attrs);
    if (!sync) return false;
    bool queued = egl.waitSyncKHR(display, sync, 0);
    egl.destroySyncKHR(display, sync);
    return queued;
}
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
        if (!image) {
            const EGLint attrs[] = {kEglImagePreservedKhr, kEglTrue, kEglNone};
            image = own_image(egl, display, egl.createImageKHR(display, context, kEglGlTexture2DKhr,
                    reinterpret_cast<void*>(uintptr_t(texture)), attrs));
#ifdef __APPLE__
            const auto& bridge = MetalBridge::get(egl, display);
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

#ifdef __APPLE__
EGLImage export_metal_texture(const PhysEglFns& egl, EGLDisplay display, EGLClientBuffer buffer,
                              const EGLint* attributes, std::vector<uint32_t>& saved, EGLint& error) {
    constexpr EGLint kTextureLevel = 0x30bc;
    constexpr GLenum kWidth = 0x1000, kHeight = 0x1001, kInternalFormat = 0x1003;
    bool preserve = false;
    for (auto* a = attributes; a && *a != kEglNone; a += 2) {
        if (*a == kTextureLevel) {
            if (a[1] != 0) return nullptr;
        } else if (*a == kEglImagePreservedKhr && (a[1] == kEglTrue || a[1] == kEglFalse)) {
            preserve = a[1] == kEglTrue;
        } else {
            error = kEglBadAttribute;
            return nullptr;
        }
    }

    auto& driver = HostGlesDispatch::instance();
    const auto& gl = driver.core();
    static const BlitFunctions fb(driver);
    using Level = void (*)(GLenum, GLint, GLenum, GLint*);
    using Copy = void (*)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
    using IsTexture = GLboolean (*)(GLuint);
    static auto level = reinterpret_cast<Level>(egl.getProcAddress("glGetTexLevelParameterivANGLE"));
    static auto copy = reinterpret_cast<Copy>(egl.getProcAddress("glCopyTexSubImage2D"));
    static auto valid = reinterpret_cast<IsTexture>(egl.getProcAddress("glIsTexture"));
    const auto name = reinterpret_cast<uintptr_t>(buffer);
    if (!level || !valid || !gl.eglImageTargetTexture2DOES || !gl.getIntegerv || !gl.bindTexture ||
        !gl.getError || !name || name > UINT32_MAX) return nullptr;
    if (preserve && (!copy || !fb.gen || !fb.attach || !fb.check || !fb.remove ||
                     !gl.genTextures || !gl.deleteTextures || !gl.bindFramebuffer)) return nullptr;

    // Save the application's error flags on this context before issuing GL
    // commands on its behalf. Bound the drain in case the context is lost.
    auto drain = [&](bool save = false) {
        for (int i = 0; i < 16; ++i) {
            const auto code = gl.getError();
            if (code == kGlNoError) return save || i == 0;
            if (save && std::find(saved.begin(), saved.end(), code) == saved.end()) {
                saved.push_back(code);
            }
        }
        return false;
    };
    if (!drain(true)) return nullptr;
    const bool texture = valid(name);
    if (!drain() || !texture) return nullptr;
    GLint old = 0, bound = 0, width = 0, height = 0, format = 0;
    gl.getIntegerv(kGlTextureBinding2D, &old);
    if (!drain()) return nullptr;
    gl.bindTexture(kGlTexture2D, name);
    gl.getIntegerv(kGlTextureBinding2D, &bound);
    if (!drain() || static_cast<GLuint>(bound) != name) {
        gl.bindTexture(kGlTexture2D, old);
        drain();
        return nullptr;
    }
    level(kGlTexture2D, 0, kWidth, &width);
    level(kGlTexture2D, 0, kHeight, &height);
    level(kGlTexture2D, 0, kInternalFormat, &format);
    const bool compatible = drain() && width > 0 && height > 0 &&
                            (format == kRgba8 || format == kGlRgba);
    auto image = compatible
            ? ahb::create_metal_image(display, egl.createImageKHR, width, height, nullptr)
            : nullptr;
    bool ok = image != nullptr;
    error = compatible ? kEglBadAlloc : kEglBadMatch;

    // Preserve initial pixels via a temporary name. Do not re-target the
    // source until the temporary import and the copy have both succeeded.
    if (ok && preserve) {
        GLint read = 0;
        GLuint fbo = 0, temp = 0;
        gl.getIntegerv(kGlReadFramebufferBinding, &read);
        fb.gen(1, &fbo);
        gl.genTextures(1, &temp);
        auto preserve_pixels = [&] {
            gl.bindFramebuffer(kGlReadFramebuffer, fbo);
            if (!drain()) return false;
            fb.attach(kGlReadFramebuffer, kColorAttachment, kGlTexture2D, name, 0);
            if (!drain() || fb.check(kGlReadFramebuffer) != kComplete) return false;
            gl.bindTexture(kGlTexture2D, temp);
            if (!drain()) return false;
            gl.eglImageTargetTexture2DOES(kGlTexture2D, image);
            if (!drain()) return false;
            copy(kGlTexture2D, 0, 0, 0, 0, 0, width, height);
            return drain();
        };
        ok = drain() && fbo && temp;
        if (ok) {
            ok = preserve_pixels();
            gl.bindTexture(kGlTexture2D, name);
            gl.bindFramebuffer(kGlReadFramebuffer, read);
        }
        if (fbo) fb.remove(1, &fbo);
        if (temp) gl.deleteTextures(1, &temp);
        ok = drain() && ok;
    }
    if (ok) gl.eglImageTargetTexture2DOES(kGlTexture2D, image);
    gl.bindTexture(kGlTexture2D, old);
    if (!drain() || !ok) {
        if (image) egl.destroyImageKHR(display, image);
        return nullptr;
    }
    return image;
}
#endif

void attach_image_fence(ahb::Buffer* buffer, const PhysEglFns& egl, EGLDisplay display,
                        const std::shared_ptr<void>& fence, std::shared_ptr<void> event) {
    ahb::set_acquire_wait(buffer, [display, fence, &egl, event = std::move(event)](bool gpu) {
#ifdef __APPLE__
        if (gpu && event && wait_metal_event(egl, egl.getCurrentDisplay(), event.get()))
            return ahb::AcquireResult::Queued;
#endif
        if (gpu && egl.waitSyncKHR && egl.getCurrentDisplay() == display &&
            egl.waitSyncKHR(display, fence.get(), 0)) return ahb::AcquireResult::Queued;
#ifdef __APPLE__
        if (egl.getCurrentDisplay() != display || !egl.getCurrentContext())
            return HostEglLayer::instance().wait_image_fence(display, fence.get())
                    ? ahb::AcquireResult::Ready : ahb::AcquireResult::Failed;
#endif
        return egl.clientWaitSyncKHR(display, fence.get(), 0, ~EGLTime{0}) == kSatisfied
                ? ahb::AcquireResult::Ready : ahb::AcquireResult::Failed;
    });
}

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
#ifdef __APPLE__
        cross_display_ = extensions && !std::strstr(extensions, "EGL_ANGLE_metal_texture_client_buffer");
#endif
        use_fence_ = extensions && std::strstr(extensions, "EGL_KHR_fence_sync") &&
                     std::strstr(extensions, "EGL_KHR_wait_sync") && gl.flush &&
                     egl_.createSyncKHR && egl_.destroySyncKHR && egl_.waitSyncKHR;
        if (!use_fence_)
            std::fprintf(stderr, "[Artlet][GLES] EGL fence waits unavailable, using glFinish\n");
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
    // Queue the reverse dependency too. The application can start submitting
    // its next frame while the copy is in flight, but cannot overwrite its
    // pbuffer until the blit finishes. HWUI waits on its own queue at sampling.
    auto done = frame && use_fence_ && egl_.clientWaitSyncKHR
            ? egl_.createSyncKHR(display_, kFence, nullptr) : nullptr;
    if (done) gl.flush();
    else if (ready) gl.finish();
    std::shared_ptr<void> event;
#ifdef __APPLE__
    if (done && cross_display_) event = MetalBridge::get(egl_, display_).signal(display_);
#endif
    const bool restored = !bound || egl_.makeCurrent(display_, pbuffer, read, guest);
    if (done) {
        auto sync = std::shared_ptr<void>(done, [d = display_, destroy = egl_.destroySyncKHR](void* s) {
            destroy(d, s);
        });
        if (!restored) return false;
        if (egl_.waitSyncKHR(display_, done, 0)) {
            attach_image_fence(frame.get(), egl_, display_, sync, std::move(event));
        } else if (egl_.clientWaitSyncKHR(display_, done, 0, ~EGLTime{0}) != kSatisfied) {
            return false;
        }
    }
    if (!restored) return false;
    if (!frame) {
        failed_ = true;
        std::fprintf(stderr, "[Artlet][GLES] shared image unavailable, using readback\n");
    }
    return true;
}

}  // namespace artlet::gfx
