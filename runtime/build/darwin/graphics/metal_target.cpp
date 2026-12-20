#include "MetalTarget.h"
#include "HostRuntimeState.h"

#include <SkCanvas.h>
#include <SkColorSpace.h>
#include <SkPaint.h>
#include <SkSurface.h>
#include <include/gpu/ganesh/GrBackendSurface.h>
#include <include/gpu/ganesh/SkSurfaceGanesh.h>
#include <include/gpu/ganesh/gl/GrGLBackendSurface.h>
#include <include/gpu/ganesh/gl/GrGLTypes.h>
#include <log/log.h>

namespace android::uirenderer::artlet {
namespace {
// The Android 17 EGL headers predate these two ANGLE extensions.
constexpr EGLenum kMetalTexture = 0x34A7;
constexpr EGLenum kMetalSharedEvent = 0x34D8;

template <typename T>
T load(HostEglManager& egl, const char* name) {
    return reinterpret_cast<T>(egl.resolve(name));
}

struct EntryPoints {
    explicit EntryPoints(HostEglManager& egl)
          : createImage(load<PFNEGLCREATEIMAGEKHRPROC>(egl, "eglCreateImageKHR")),
            destroyImage(load<PFNEGLDESTROYIMAGEKHRPROC>(egl, "eglDestroyImageKHR")),
            createSync(load<PFNEGLCREATESYNCKHRPROC>(egl, "eglCreateSyncKHR")),
            destroySync(load<PFNEGLDESTROYSYNCKHRPROC>(egl, "eglDestroySyncKHR")),
            copyEvent(load<CopyEvent>(egl, "eglCopyMetalSharedEventANGLE")),
            bindImage(load<BindImage>(egl, "glEGLImageTargetTexture2DOES")),
            gen(load<decltype(&glGenTextures)>(egl, "glGenTextures")),
            bind(load<decltype(&glBindTexture)>(egl, "glBindTexture")),
            remove(load<decltype(&glDeleteTextures)>(egl, "glDeleteTextures")),
            flush(load<decltype(&glFlush)>(egl, "glFlush")),
            finish(load<decltype(&glFinish)>(egl, "glFinish")),
            getError(load<decltype(&glGetError)>(egl, "glGetError")) {}
    using CopyEvent = void* (*)(EGLDisplay, EGLSyncKHR);
    using BindImage = void (*)(GLenum, void*);
    PFNEGLCREATEIMAGEKHRPROC createImage;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage;
    PFNEGLCREATESYNCKHRPROC createSync;
    PFNEGLDESTROYSYNCKHRPROC destroySync;
    CopyEvent copyEvent;
    BindImage bindImage;
    decltype(&glGenTextures) gen;
    decltype(&glBindTexture) bind;
    decltype(&glDeleteTextures) remove;
    decltype(&glFlush) flush;
    decltype(&glFinish) finish;
    decltype(&glGetError) getError;
};

struct Slot {
    void* texture = nullptr;
    GLuint name = 0;
    sk_sp<SkSurface> target;
};
}  // namespace

struct MetalTarget::Impl {
    Impl(HostEglManager& egl, GrDirectContext* ctx, int w, int h)
          : api(egl), contextId(ctx->directContextID()), width(w), height(h) {
        available = api.createImage && api.destroyImage && api.bindImage && api.gen && api.bind &&
                    api.remove && api.flush && api.finish && api.getError &&
                    egl.hasExtension("EGL_ANGLE_metal_texture_client_buffer");
        events = api.createSync && api.destroySync && api.copyEvent &&
                 egl.hasExtension("EGL_ANGLE_metal_shared_event_sync");
    }

    ~Impl() {
        auto* egl = getRenderThreadEglManager();
        for (auto& slot : slots) {
            const bool current = slot.target && slot.target->recordingContext() &&
                                 !slot.target->recordingContext()->abandoned() && egl && egl->isCurrent();
            slot.target.reset();
            if (slot.name && current) api.remove(1, &slot.name);
            releaseMetalObject(slot.texture);
        }
    }

    bool initialize(Slot& slot, HostEglManager& egl, GrDirectContext* ctx, SkSurface* source) {
        slot.texture = createMetalTexture(width, height);
        if (!slot.texture) return false;
        auto image = api.createImage(egl.display(), EGL_NO_CONTEXT, kMetalTexture, slot.texture, nullptr);
        if (!image) return false;
        api.gen(1, &slot.name);
        api.bind(GL_TEXTURE_2D, slot.name);
        api.bindImage(GL_TEXTURE_2D, image);
        api.destroyImage(egl.display(), image);
        const bool ok = api.getError() == GL_NO_ERROR;
        // The external GL calls above can invalidate Ganesh's cached bindings.
        ctx->resetContext();
        if (ok) {
            GrGLTextureInfo info{GL_TEXTURE_2D, slot.name, GL_RGBA8};
            auto texture = GrBackendTextures::MakeGL(width, height, skgpu::Mipmapped::kNo, info);
            slot.target = SkSurfaces::WrapBackendTexture(ctx, texture, kTopLeft_GrSurfaceOrigin,
                    0, kRGBA_8888_SkColorType, source->imageInfo().refColorSpace(), nullptr);
        }
        if (!slot.target && slot.name) {
            api.remove(1, &slot.name);
            slot.name = 0;
        }
        return !!slot.target;
    }

    void* signal(EGLDisplay display) {
        if (events) {
            // A fresh ANGLE event signals value 1 after the preceding GL commands.
            if (auto sync = api.createSync(display, kMetalSharedEvent, nullptr)) {
                void* event = api.copyEvent(display, sync);
                api.flush();
                api.destroySync(display, sync);
                if (event) return event;
            }
        }
        api.finish();
        return nullptr;
    }

    EntryPoints api;
    GrDirectContext::DirectContextID contextId;
    int width, height;
    bool available, events;
    // Allocate on demand. A three-drawable layer can retain three in-flight
    // frames while SDL waits for a drawable, Android holds the newest frame,
    // and RenderThread starts writing the next one.
    Slot slots[6];
};

MetalTarget::MetalTarget() = default;
MetalTarget::~MetalTarget() = default;
void MetalTarget::reset() { mImpl.reset(); }

bool MetalTarget::publish(ANativeWindow* window, GrDirectContext* ctx, SkSurface* source) {
    auto* egl = getRenderThreadEglManager();
    if (!ctx || !egl || !egl->isCurrent() || !wantsMetalFrame(window)) return false;
    const int w = source->width(), h = source->height();
    if (!mImpl || mImpl->contextId != ctx->directContextID() ||
        mImpl->width != w || mImpl->height != h) {
        mImpl = std::make_unique<Impl>(*egl, ctx, w, h);
    }
    if (!mImpl->available) return false;

    for (auto& slot : mImpl->slots) {
        if (slot.texture && metalTextureBusy(slot.texture)) continue;
        if (!slot.target && !mImpl->initialize(slot, *egl, ctx, source)) {
            ALOGW("[Artlet] Metal texture import failed, reverting to RGBA publication");
            mImpl->available = false;
            return false;
        }
        // Keep the persistent HWUI render target for partial damage. The copy
        // runs on the GPU, with no intervening readPixels or CPU staging.
        SkPaint copy;
        copy.setBlendMode(SkBlendMode::kSrc);
        source->draw(slot.target->getCanvas(), 0, 0, &copy);
        skgpu::ganesh::FlushAndSubmit(slot.target);
        void* ready = mImpl->signal(egl->display());
        const bool sent = publishMetalFrame(window, w, h, slot.texture, ready);
        releaseMetalObject(ready);
        return sent;
    }
    // A slow consumer can pin the whole ring. Never overwrite a busy buffer.
    return false;
}
}  // namespace android::uirenderer::artlet
