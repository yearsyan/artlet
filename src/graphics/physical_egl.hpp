#pragma once

#include "graphics/host_egl.hpp"

namespace artlet::gfx {

#ifdef __APPLE__
constexpr EGLenum kPlatformAngle = 0x3202;
constexpr EGLint kPlatformTypeAngle = 0x3203;
constexpr EGLint kPlatformTypeVulkanAngle = 0x3450;
constexpr EGLint kPlatformTypeMetalAngle = 0x3489;
#endif

// Raw driver entry points. Only physical EGL handles cross this boundary.
struct PhysEglFns {
    EGLProc (*getProcAddress)(const char*) = nullptr;
    const char* (*queryString)(void*, EGLint) = nullptr;
    void* (*getDisplay)(void*) = nullptr;
    void* (*getPlatformDisplayEXT)(EGLenum, void*, const EGLint*) = nullptr;
    EGLBoolean (*initialize)(void*, EGLint*, EGLint*) = nullptr;
    EGLBoolean (*bindAPI)(EGLenum) = nullptr;
    EGLenum (*queryAPI)() = nullptr;
    EGLBoolean (*getConfigs)(void*, void**, EGLint, EGLint*) = nullptr;
    EGLBoolean (*getConfigAttrib)(void*, void*, EGLint, EGLint*) = nullptr;
    void* (*createPbufferSurface)(void*, void*, const EGLint*) = nullptr;
    EGLBoolean (*bindTexImage)(void*, void*, EGLint) = nullptr;
    EGLBoolean (*releaseTexImage)(void*, void*, EGLint) = nullptr;
    EGLBoolean (*destroySurface)(void*, void*) = nullptr;
    void* (*createContext)(void*, void*, void*, const EGLint*) = nullptr;
    EGLBoolean (*destroyContext)(void*, void*) = nullptr;
    EGLBoolean (*makeCurrent)(void*, void*, void*, void*) = nullptr;
    EGLDisplay (*getCurrentDisplay)() = nullptr;
    EGLContext (*getCurrentContext)() = nullptr;
    EGLSurface (*getCurrentSurface)(EGLint) = nullptr;
    EGLBoolean (*releaseThread)(void) = nullptr;
    EGLBoolean (*waitClient)(void) = nullptr;
    EGLint (*getError)(void) = nullptr;
    void* (*createImageKHR)(void*, void*, EGLenum, void*, const EGLint*) = nullptr;
    EGLBoolean (*destroyImageKHR)(void*, void*) = nullptr;
    void* (*createSyncKHR)(void*, EGLenum, const EGLint*) = nullptr;
    EGLBoolean (*destroySyncKHR)(void*, void*) = nullptr;
    EGLint (*clientWaitSyncKHR)(void*, void*, EGLint, EGLTime) = nullptr;
    EGLBoolean (*getSyncAttribKHR)(void*, void*, EGLint, EGLint*) = nullptr;
    EGLint (*waitSyncKHR)(void*, void*, EGLint) = nullptr;
    EGLint (*dupNativeFenceFDANDROID)(void*, void*) = nullptr;
};

#ifdef __APPLE__
// Give a level-zero GL texture and its EGLImage the same Metal storage.
EGLImage export_metal_texture(const PhysEglFns& egl, EGLDisplay display, EGLClientBuffer texture,
                              const EGLint* attributes, std::vector<uint32_t>& saved, EGLint& error);
#endif

// Attach a physical EGL fence to an immutable buffer. RenderThread and SDL
// can enqueue a display-local wait. CPU access uses a client wait.
void attach_image_fence(ahb::Buffer* buffer, const PhysEglFns& egl, EGLDisplay display,
                        const std::shared_ptr<void>& fence,
                        std::shared_ptr<void> event = {});

// One per window. Only the current EGL owner may swap its pbuffer.
// The private context isolates all GL state and errors from the application.
class GlesFrameCopier {
public:
    GlesFrameCopier(const PhysEglFns& egl, EGLDisplay display, EGLConfig config)
        : egl_(egl), display_(display), config_(config) {}
    ~GlesFrameCopier();
    GlesFrameCopier(const GlesFrameCopier&) = delete;
    GlesFrameCopier& operator=(const GlesFrameCopier&) = delete;

    // On an unsupported path return true with an empty frame for normal
    // readback. A false return means the guest binding could not be restored.
    bool capture(EGLSurface pbuffer, int width, int height, std::shared_ptr<ahb::Buffer>& frame);

private:
    const PhysEglFns& egl_;
    EGLDisplay display_;
    EGLConfig config_;
    EGLContext context_ = nullptr;
    bool failed_ = false;
    bool use_fence_ = false;
#ifdef __APPLE__
    bool cross_display_ = false;
#endif
};

}  // namespace artlet::gfx
