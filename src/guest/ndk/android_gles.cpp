#include "guest/ndk/ndk_apis.hpp"

#include <cstring>

#include "graphics/host_egl.hpp"
#include "graphics/host_gles_dispatch.hpp"

namespace artlet::guest {

#if defined(__APPLE__)
namespace {
void bind_guest_framebuffer(gfx::GLenum target, gfx::GLuint framebuffer) {
    const auto& gl = gfx::HostGlesDispatch::instance().core();
    if (!framebuffer && (target == gfx::kGlFramebuffer || target == gfx::kGlDrawFramebuffer) &&
        gfx::HostEglLayer::current_workarounds().finish_offscreen_pass) {
        // On ANGLE Metal an offscreen pass followed by a draw to the window
        // Pbuffer can leave stale pixels even after the final swap readback.
        // Finish only on the transition back from a non-default draw FBO.
        gfx::GLint previous = 0;
        gl.getIntegerv(gfx::kGlFramebufferBinding, &previous);
        if (previous) gl.finish();
    }
    gl.bindFramebuffer(target, framebuffer);
}
}  // namespace
#endif

void* resolve_ndk_gles_symbol(const char* name) {
    if (!name || std::strncmp(name, "gl", 2) != 0 || name[2] < 'A' || name[2] > 'Z') {
        return nullptr;
    }
#if defined(__APPLE__)
    if (std::strcmp(name, "glBindFramebuffer") == 0) {
        const auto& gl = gfx::HostGlesDispatch::instance().core();
        if (gl.bindFramebuffer && gl.getIntegerv && gl.finish) {
            return reinterpret_cast<void*>(&bind_guest_framebuffer);
        }
    }
#endif
    if (std::strcmp(name, "glEGLImageTargetTexture2DOES") == 0) {
        return reinterpret_cast<void*>(&artlet::gfx::artlet_glEGLImageTargetTexture2DOES);
    }
    if (std::strcmp(name, "glEGLImageTargetRenderbufferStorageOES") == 0) {
        return reinterpret_cast<void*>(&artlet::gfx::artlet_glEGLImageTargetRenderbufferStorageOES);
    }
    return artlet::gfx::HostGlesDispatch::instance().resolve_proc(name);
}

}  // namespace artlet::guest
