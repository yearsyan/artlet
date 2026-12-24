#include "guest/ndk/ndk_apis.hpp"

#include "graphics/host_egl.hpp"

namespace artlet::guest {

void register_ndk_egl_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };

    reg("eglGetError", &artlet::gfx::artlet_eglGetError);
    reg("eglGetDisplay", &artlet::gfx::artlet_eglGetDisplay);
    reg("eglGetPlatformDisplay", &artlet::gfx::artlet_eglGetPlatformDisplay);
    reg("eglGetPlatformDisplayEXT", &artlet::gfx::artlet_eglGetPlatformDisplayEXT);
    reg("eglInitialize", &artlet::gfx::artlet_eglInitialize);
    reg("eglTerminate", &artlet::gfx::artlet_eglTerminate);
    reg("eglQueryString", &artlet::gfx::artlet_eglQueryString);
    reg("eglGetConfigs", &artlet::gfx::artlet_eglGetConfigs);
    reg("eglChooseConfig", &artlet::gfx::artlet_eglChooseConfig);
    reg("eglGetConfigAttrib", &artlet::gfx::artlet_eglGetConfigAttrib);
    reg("eglCreateWindowSurface", &artlet::gfx::artlet_eglCreateWindowSurface);
    reg("eglCreatePlatformWindowSurface", &artlet::gfx::artlet_eglCreatePlatformWindowSurface);
    reg("eglCreatePlatformWindowSurfaceEXT", &artlet::gfx::artlet_eglCreatePlatformWindowSurfaceEXT);
    reg("eglCreatePbufferSurface", &artlet::gfx::artlet_eglCreatePbufferSurface);
    reg("eglDestroySurface", &artlet::gfx::artlet_eglDestroySurface);
    reg("eglQuerySurface", &artlet::gfx::artlet_eglQuerySurface);
    reg("eglBindTexImage", &artlet::gfx::artlet_eglBindTexImage);
    reg("eglReleaseTexImage", &artlet::gfx::artlet_eglReleaseTexImage);
    reg("eglCopyBuffers", &artlet::gfx::artlet_eglCopyBuffers);
    reg("eglCreatePixmapSurface", &artlet::gfx::artlet_eglCreatePixmapSurface);
    reg("eglCreatePlatformPixmapSurface", &artlet::gfx::artlet_eglCreatePlatformPixmapSurface);
    reg("eglCreatePbufferFromClientBuffer", &artlet::gfx::artlet_eglCreatePbufferFromClientBuffer);
    reg("eglSurfaceAttrib", &artlet::gfx::artlet_eglSurfaceAttrib);
    reg("eglBindAPI", &artlet::gfx::artlet_eglBindAPI);
    reg("eglQueryAPI", &artlet::gfx::artlet_eglQueryAPI);
    reg("eglWaitClient", &artlet::gfx::artlet_eglWaitClient);
    reg("eglWaitGL", &artlet::gfx::artlet_eglWaitGL);
    reg("eglWaitNative", &artlet::gfx::artlet_eglWaitNative);
    reg("eglReleaseThread", &artlet::gfx::artlet_eglReleaseThread);
    reg("eglSwapInterval", &artlet::gfx::artlet_eglSwapInterval);
    reg("eglCreateContext", &artlet::gfx::artlet_eglCreateContext);
    reg("eglDestroyContext", &artlet::gfx::artlet_eglDestroyContext);
    reg("eglMakeCurrent", &artlet::gfx::artlet_eglMakeCurrent);
    reg("eglGetCurrentContext", &artlet::gfx::artlet_eglGetCurrentContext);
    reg("eglGetCurrentSurface", &artlet::gfx::artlet_eglGetCurrentSurface);
    reg("eglGetCurrentDisplay", &artlet::gfx::artlet_eglGetCurrentDisplay);
    reg("eglQueryContext", &artlet::gfx::artlet_eglQueryContext);
    reg("eglSwapBuffers", &artlet::gfx::artlet_eglSwapBuffers);
    reg("eglSwapBuffersWithDamageKHR", &artlet::gfx::artlet_eglSwapBuffersWithDamageKHR);
    reg("eglSwapBuffersWithDamageEXT", &artlet::gfx::artlet_eglSwapBuffersWithDamageKHR);
    reg("eglSetDamageRegionKHR", &artlet::gfx::artlet_eglSetDamageRegionKHR);
    reg("eglPresentationTimeANDROID", &artlet::gfx::artlet_eglPresentationTimeANDROID);
    reg("eglCreateImageKHR", &artlet::gfx::artlet_eglCreateImageKHR);
    reg("eglDestroyImageKHR", &artlet::gfx::artlet_eglDestroyImageKHR);
    reg("eglCreateImage", &artlet::gfx::artlet_eglCreateImage);
    reg("eglDestroyImage", &artlet::gfx::artlet_eglDestroyImageKHR);
    reg("eglCreateSyncKHR", &artlet::gfx::artlet_eglCreateSyncKHR);
    reg("eglDestroySyncKHR", &artlet::gfx::artlet_eglDestroySyncKHR);
    reg("eglClientWaitSyncKHR", &artlet::gfx::artlet_eglClientWaitSyncKHR);
    reg("eglGetSyncAttribKHR", &artlet::gfx::artlet_eglGetSyncAttribKHR);
    reg("eglWaitSyncKHR", &artlet::gfx::artlet_eglWaitSyncKHR);
    reg("eglDupNativeFenceFDANDROID", &artlet::gfx::artlet_eglDupNativeFenceFDANDROID);
    reg("eglCreateSync", &artlet::gfx::artlet_eglCreateSync);
    reg("eglDestroySync", &artlet::gfx::artlet_eglDestroySyncKHR);
    reg("eglClientWaitSync", &artlet::gfx::artlet_eglClientWaitSyncKHR);
    reg("eglGetSyncAttrib", &artlet::gfx::artlet_eglGetSyncAttrib);
    reg("eglWaitSync", &artlet::gfx::artlet_eglWaitSyncKHR);
    reg("eglGetNativeClientBufferANDROID", &artlet::gfx::artlet_eglGetNativeClientBufferANDROID);
    reg("eglGetProcAddress", &artlet::gfx::artlet_eglGetProcAddress);
}

}  // namespace artlet::guest
