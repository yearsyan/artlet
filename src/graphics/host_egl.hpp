#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "graphics/gfx_export.hpp"
#include "graphics/graphics_policy.hpp"
#include "graphics/swap_timeline.hpp"

namespace artlet::gfx {

struct PhysEglFns;
namespace ahb { struct Buffer; struct ExternalImage; }

// Portable Khronos EGL 1.5 ABI types (exact ABI match with Android NDK & Linux libEGL).
using EGLBoolean = uint32_t;
using EGLenum = uint32_t;
using EGLint = int32_t;
using EGLAttrib = intptr_t;
using EGLTime = uint64_t;
using EGLDisplay = void*;
using EGLConfig = void*;
using EGLContext = void*;
using EGLSurface = void*;
using EGLClientBuffer = void*;
using EGLImage = void*;
using EGLSync = void*;
using EGLNativeDisplayType = void*;
using EGLNativeWindowType = void*;
using EGLNativePixmapType = void*;
using EGLProc = void (*)();

// Standard Khronos EGL constants.
constexpr EGLBoolean kEglFalse = 0;
constexpr EGLBoolean kEglTrue = 1;
constexpr EGLint kEglDontCare = -1;
constexpr EGLint kEglSuccess = 0x3000;
constexpr EGLint kEglNotInitialized = 0x3001;
constexpr EGLint kEglBadAccess = 0x3002;
constexpr EGLint kEglBadAlloc = 0x3003;
constexpr EGLint kEglBadAttribute = 0x3004;
constexpr EGLint kEglBadConfig = 0x3005;
constexpr EGLint kEglBadContext = 0x3006;
constexpr EGLint kEglBadCurrentSurface = 0x3007;
constexpr EGLint kEglBadDisplay = 0x3008;
constexpr EGLint kEglBadMatch = 0x3009;
constexpr EGLint kEglBadNativePixmap = 0x300A;
constexpr EGLint kEglBadNativeWindow = 0x300B;
constexpr EGLint kEglBadParameter = 0x300C;
constexpr EGLint kEglBadSurface = 0x300D;
constexpr EGLint kEglContextLost = 0x300E;

constexpr EGLint kEglBufferSize = 0x3020;
constexpr EGLint kEglAlphaSize = 0x3021;
constexpr EGLint kEglBlueSize = 0x3022;
constexpr EGLint kEglGreenSize = 0x3023;
constexpr EGLint kEglRedSize = 0x3024;
constexpr EGLint kEglDepthSize = 0x3025;
constexpr EGLint kEglStencilSize = 0x3026;
constexpr EGLint kEglConfigCaveat = 0x3027;
constexpr EGLint kEglConfigId = 0x3028;
constexpr EGLint kEglLevel = 0x3029;
constexpr EGLint kEglMaxPbufferHeight = 0x302A;
constexpr EGLint kEglMaxPbufferPixels = 0x302B;
constexpr EGLint kEglMaxPbufferWidth = 0x302C;
constexpr EGLint kEglNativeRenderable = 0x302D;
constexpr EGLint kEglNativeVisualId = 0x302E;
constexpr EGLint kEglNativeVisualType = 0x302F;
constexpr EGLint kEglSamples = 0x3031;
constexpr EGLint kEglSampleBuffers = 0x3032;
constexpr EGLint kEglSurfaceType = 0x3033;
constexpr EGLint kEglTransparentType = 0x3034;
constexpr EGLint kEglNone = 0x3038;
constexpr EGLint kEglBindToTextureRgb = 0x3039;
constexpr EGLint kEglBindToTextureRgba = 0x303A;
constexpr EGLint kEglMinSwapInterval = 0x303B;
constexpr EGLint kEglMaxSwapInterval = 0x303C;
constexpr EGLint kEglLuminanceSize = 0x303D;
constexpr EGLint kEglAlphaMaskSize = 0x303E;
constexpr EGLint kEglColorBufferType = 0x303F;
constexpr EGLint kEglRenderableType = 0x3040;
constexpr EGLint kEglConformant = 0x3042;
constexpr EGLint kEglSlowConfig = 0x3050;
constexpr EGLint kEglNonConformantConfig = 0x3051;
constexpr EGLint kEglVendor = 0x3053;
constexpr EGLint kEglVersion = 0x3054;
constexpr EGLint kEglExtensions = 0x3055;
constexpr EGLint kEglHeight = 0x3056;
constexpr EGLint kEglWidth = 0x3057;
constexpr EGLint kEglLargestPbuffer = 0x3058;
constexpr EGLint kEglDraw = 0x3059;
constexpr EGLint kEglRead = 0x305A;
constexpr EGLint kEglClientApis = 0x308D;
constexpr EGLint kEglRgbBuffer = 0x308E;
constexpr EGLint kEglRenderBuffer = 0x3086;
constexpr EGLint kEglBackBuffer = 0x3084;
constexpr EGLint kEglTextureFormat = 0x3080;
constexpr EGLint kEglTextureTarget = 0x3081;
constexpr EGLint kEglMipmapTexture = 0x3082;
constexpr EGLint kEglSingleBuffer = 0x3085;
constexpr EGLint kEglSwapBehavior = 0x3093;
constexpr EGLint kEglBufferPreserved = 0x3094;
constexpr EGLint kEglBufferDestroyed = 0x3095;
constexpr EGLint kEglContextClientType = 0x3097;
constexpr EGLint kEglContextClientVersion = 0x3098;
constexpr EGLint kEglOpenglEsApi = 0x30A0;
constexpr EGLint kEglOpenglEsBit = 0x0001;
constexpr EGLint kEglOpenglEs2Bit = 0x0004;
constexpr EGLint kEglOpenglEs3Bit = 0x0040;
constexpr EGLint kEglPbufferBit = 0x0001;
constexpr EGLint kEglWindowBit = 0x0004;
constexpr EGLint kEglSwapBehaviorPreservedBit = 0x0400;
constexpr EGLint kEglGlTexture2DKhr = 0x30B1;
constexpr EGLint kEglImagePreservedKhr = 0x30D2;
constexpr EGLint kEglCoverageBuffersNv = 0x30E0;
constexpr EGLint kEglCoverageSamplesNv = 0x30E1;
constexpr EGLint kEglRecordableAndroid = 0x3142;
constexpr EGLint kEglFramebufferTargetAndroid = 0x3147;
constexpr EGLint kEglPlatformSurfacelessMesa = 0x31DD;
constexpr EGLint kEglColorComponentTypeExt = 0x3339;
constexpr EGLint kEglColorComponentTypeFixedExt = 0x333A;
constexpr EGLint kEglGlColorspace = 0x309D;
constexpr EGLint kEglGlColorspaceSrgb = 0x3089;
constexpr EGLint kEglGlColorspaceLinear = 0x308A;

struct HostEglStats {
    std::string renderer;
    std::string version;
    GlesWorkarounds rules;
    uint64_t live_displays = 0;
    uint64_t live_contexts = 0;
    uint64_t live_surfaces = 0;
    uint64_t live_images = 0;
    uint64_t live_syncs = 0;
    uint64_t swap_count = 0;
};

// Single process-wide EGL virtualization layer (compiled into libartlet_gfx.so).
// Shared identically by Java EGL14, Java EGL10/EGLImpl (GLSurfaceView), Guest NDK libEGL.so,
// and HostSurfaceTexture. Pins a single physical Mesa surfaceless EGLDisplay for the lifetime
// of the process (never calling physical eglTerminate) while managing logical displays,
// Android-compatible configs, shared contexts, dynamic-resize window Pbuffers, and GL
// state-guarded eglSwapBuffers readback into HostSurfaceRegistry.
class ARTLET_GFX_API HostEglLayer {
public:
    static HostEglLayer& instance();
    void set_required_gles(int version);

    EGLint egl_get_error();
    EGLDisplay egl_get_display(EGLNativeDisplayType display_id);
    EGLDisplay egl_get_platform_display(EGLenum platform,
                                        void* native_display,
                                        const EGLAttrib* attrib_list);
    EGLBoolean egl_initialize(EGLDisplay dpy, EGLint* major, EGLint* minor);
    EGLBoolean egl_terminate(EGLDisplay dpy);
    EGLint get_init_count(EGLDisplay dpy);
    const char* egl_query_string(EGLDisplay dpy, EGLint name);
    EGLBoolean egl_get_configs(EGLDisplay dpy,
                               EGLConfig* configs,
                               EGLint config_size,
                               EGLint* num_config);
    EGLBoolean egl_choose_config(EGLDisplay dpy,
                                 const EGLint* attrib_list,
                                 EGLConfig* configs,
                                 EGLint config_size,
                                 EGLint* num_config);
    EGLBoolean egl_get_config_attrib(EGLDisplay dpy,
                                     EGLConfig config,
                                     EGLint attribute,
                                     EGLint* value);
    EGLSurface egl_create_window_surface(EGLDisplay dpy,
                                         EGLConfig config,
                                         EGLNativeWindowType win,
                                         const EGLint* attrib_list);
    EGLSurface egl_create_pbuffer_surface(EGLDisplay dpy,
                                          EGLConfig config,
                                          const EGLint* attrib_list);
    EGLBoolean egl_destroy_surface(EGLDisplay dpy, EGLSurface surface);
    EGLBoolean egl_query_surface(EGLDisplay dpy,
                                 EGLSurface surface,
                                 EGLint attribute,
                                 EGLint* value);
    EGLBoolean egl_surface_attrib(EGLDisplay dpy,
                                  EGLSurface surface,
                                  EGLint attribute,
                                  EGLint value);
    EGLBoolean egl_bind_api(EGLenum api);
    EGLBoolean egl_tex_image(EGLDisplay dpy, EGLSurface surface, EGLint buffer, bool bind);
    EGLenum egl_query_api();
    EGLBoolean egl_wait_client();
    EGLBoolean egl_wait_gl();
    EGLBoolean egl_wait_native(EGLint engine);
    EGLBoolean egl_release_thread();
    EGLBoolean egl_swap_interval(EGLDisplay dpy, EGLint interval);
    EGLContext egl_create_context(EGLDisplay dpy,
                                  EGLConfig config,
                                  EGLContext share_context,
                                  const EGLint* attrib_list);
    EGLBoolean egl_destroy_context(EGLDisplay dpy, EGLContext ctx);
    EGLBoolean egl_make_current(EGLDisplay dpy,
                                EGLSurface draw,
                                EGLSurface read,
                                EGLContext ctx);
    EGLContext egl_get_current_context();
    EGLSurface egl_get_current_surface(EGLint readdraw);
    EGLDisplay egl_get_current_display();
    EGLBoolean egl_query_context(EGLDisplay dpy,
                                 EGLContext ctx,
                                 EGLint attribute,
                                 EGLint* value);
    EGLBoolean egl_swap_buffers(EGLDisplay dpy, EGLSurface surface);
    EGLBoolean egl_swap_buffers_with_damage(EGLDisplay dpy,
                                            EGLSurface surface,
                                            const EGLint* rects,
                                            EGLint n_rects);
    EGLBoolean egl_set_damage_region(EGLDisplay dpy,
                                     EGLSurface surface,
                                     EGLint* rects,
                                     EGLint n_rects);
    EGLBoolean egl_presentation_time_android(EGLDisplay dpy, EGLSurface surface, int64_t time_ns);

    EGLImage egl_create_image_khr(EGLDisplay dpy,
                                  EGLContext ctx,
                                  EGLenum target,
                                  EGLClientBuffer buffer,
                                  const EGLint* attrib_list);
    EGLBoolean egl_destroy_image_khr(EGLDisplay dpy, EGLImage image);

    EGLSync egl_create_sync_khr(EGLDisplay dpy, EGLenum type, const EGLint* attrib_list);
    EGLBoolean egl_destroy_sync_khr(EGLDisplay dpy, EGLSync sync);
    EGLint egl_client_wait_sync_khr(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout);
    EGLBoolean egl_get_sync_attrib_khr(EGLDisplay dpy,
                                       EGLSync sync,
                                       EGLint attribute,
                                       EGLint* value);
    EGLint egl_wait_sync_khr(EGLDisplay dpy, EGLSync sync, EGLint flags);
    EGLint egl_dup_native_fence_fd(EGLDisplay dpy, EGLSync sync);

    EGLProc egl_get_proc_address(const char* procname);

    // Internal helpers for HostSurfaceTexture (shares physical Mesa display/context).
    void* create_physical_gl_texture_image(uint32_t gl_tex_2d);
    void destroy_physical_image(void* phys_image);
    void* resolve_physical_image(EGLImage image) const;
    std::shared_ptr<ahb::Buffer> native_buffer(EGLImage image) const;
    bool use_window_display(EGLDisplay display);
    std::shared_ptr<ahb::Buffer> adopt_window_image(EGLDisplay display, EGLImage image, EGLSync sync,
                                                    uint32_t width, uint32_t height);
    std::shared_ptr<void> import_buffer_image(const ahb::ExternalImage&);
    // One isolated context for CPU access, including threads without a guest context.
#ifdef __APPLE__
    bool wait_image_fence(EGLDisplay display, EGLSync fence);
#endif
    bool transfer_buffer(std::shared_ptr<void>& image, int width, int height,
                         void* pixels, bool upload);
    int32_t current_context_client_version() const;
    void* current_logical_context() const;
    void prefer_pixel_swaps();
    static GlesWorkarounds current_workarounds();
    static uint32_t guest_gl_error();

    HostEglStats stats() const;
    void notify_shutdown();
    void on_vsync(int64_t intended_ns, int64_t period_ns);
    SwapTimeline display_timeline();
    using RefreshCallback = void (*)(int64_t period_ns);
    void set_refresh_callback(RefreshCallback callback);

    // FIFO producers share the display clock, with independent release slots.
    struct SwapState {
        int64_t last_release_ns = 0;
        bool cancelled = false;
    };
    void pace_swap(SwapState& state, int interval);
    void cancel_swap(const std::shared_ptr<SwapState>& state);
    static EGLBoolean set_error(EGLint err, EGLBoolean ret = kEglFalse);

private:
    HostEglLayer() = default;

    struct VirtualConfig;
    struct ContextRecord;
    struct SurfaceRecord;
    struct DisplayRecord;
    struct ThreadEglState;

    static ThreadEglState& tls();
    bool ensure_physical_display_locked();
    bool ensure_transfer_context_locked(EGLConfig config);
    void load_virtual_configs_locked();
    bool validate_display_locked(EGLDisplay dpy, bool require_init) const;
    const VirtualConfig* find_config_locked(EGLConfig cfg) const;
    bool recreate_window_pbuffer_locked(SurfaceRecord& surf, int32_t w, int32_t h);
    void reap_context_if_unreferenced_locked(ContextRecord* rec);
    void reap_surface_if_unreferenced_locked(SurfaceRecord* rec);
    mutable std::mutex mu_;

    // The Looper must never acquire the driver lock to deliver a pulse.
    std::mutex pace_mu_;
    std::condition_variable pace_cv_;
    SwapTimeline timeline_;
    RefreshCallback refresh_callback_ = nullptr;
    bool shutting_down_ = false;

    int required_gles_ = 0;
    bool phys_loaded_ = false;
    bool phys_ready_ = false;
#ifdef __APPLE__
    bool metal_texture_export_ = false;
#endif
    void* phys_display_ = nullptr;
    EGLint phys_major_ = 1;
    EGLint phys_minor_ = 5;
    bool no_config_context_ = false;
    enum class Robustness { None, Ext, Core };
    Robustness robustness_ = Robustness::None;
    std::string phys_vendor_;
    std::string phys_version_;
    std::string advertised_extensions_;
    std::unique_ptr<PhysEglFns> fns_;
    std::mutex transfer_mu_;
    EGLContext transfer_context_ = nullptr;
    EGLSurface transfer_surface_ = nullptr;

    std::vector<VirtualConfig> configs_;
    std::unique_ptr<DisplayRecord> default_display_;

    uint64_t next_handle_id_ = 1;
    uint64_t swap_count_ = 0;
    std::string renderer_;
    std::string version_;
    GlesWorkarounds rules_;

    std::unordered_map<EGLContext, std::unique_ptr<ContextRecord>> contexts_;
    std::unordered_map<EGLSurface, std::unique_ptr<SurfaceRecord>> surfaces_;
    std::unordered_map<EGLImage, void*> images_;
    std::unordered_map<EGLImage, std::shared_ptr<ahb::Buffer>> buffer_images_;
    std::unordered_map<EGLSync, void*> syncs_;
};

// Direct C entry points exported from libartlet_gfx.so (for eglGetProcAddress and NDK libEGL.so).
extern "C" {
ARTLET_GFX_API EGLint artlet_eglGetError(void);
ARTLET_GFX_API EGLDisplay artlet_eglGetDisplay(EGLNativeDisplayType display_id);
ARTLET_GFX_API EGLDisplay artlet_eglGetPlatformDisplay(EGLenum platform,
                                                       void* native_display,
                                                       const EGLAttrib* attrib_list);
ARTLET_GFX_API EGLDisplay artlet_eglGetPlatformDisplayEXT(EGLenum platform,
                                                          void* native_display,
                                                          const EGLint* attrib_list);
ARTLET_GFX_API EGLBoolean artlet_eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor);
ARTLET_GFX_API EGLBoolean artlet_eglTerminate(EGLDisplay dpy);
ARTLET_GFX_API const char* artlet_eglQueryString(EGLDisplay dpy, EGLint name);
ARTLET_GFX_API EGLBoolean artlet_eglGetConfigs(EGLDisplay dpy,
                                               EGLConfig* configs,
                                               EGLint config_size,
                                               EGLint* num_config);
ARTLET_GFX_API EGLBoolean artlet_eglChooseConfig(EGLDisplay dpy,
                                                 const EGLint* attrib_list,
                                                 EGLConfig* configs,
                                                 EGLint config_size,
                                                 EGLint* num_config);
ARTLET_GFX_API EGLBoolean artlet_eglGetConfigAttrib(EGLDisplay dpy,
                                                    EGLConfig config,
                                                    EGLint attribute,
                                                    EGLint* value);
ARTLET_GFX_API EGLSurface artlet_eglCreateWindowSurface(EGLDisplay dpy,
                                                        EGLConfig config,
                                                        EGLNativeWindowType win,
                                                        const EGLint* attrib_list);
ARTLET_GFX_API EGLSurface artlet_eglCreatePlatformWindowSurface(EGLDisplay dpy,
                                                                EGLConfig config,
                                                                void* native_window,
                                                                const EGLAttrib* attrib_list);
ARTLET_GFX_API EGLSurface artlet_eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy,
                                                                   EGLConfig config,
                                                                   void* native_window,
                                                                   const EGLint* attrib_list);
ARTLET_GFX_API EGLSurface artlet_eglCreatePbufferSurface(EGLDisplay dpy,
                                                         EGLConfig config,
                                                         const EGLint* attrib_list);
ARTLET_GFX_API EGLBoolean artlet_eglBindTexImage(EGLDisplay, EGLSurface, EGLint);
ARTLET_GFX_API EGLBoolean artlet_eglReleaseTexImage(EGLDisplay, EGLSurface, EGLint);
ARTLET_GFX_API EGLBoolean artlet_eglCopyBuffers(EGLDisplay, EGLSurface, EGLNativePixmapType);
ARTLET_GFX_API EGLSurface artlet_eglCreatePixmapSurface(EGLDisplay, EGLConfig, EGLNativePixmapType, const EGLint*);
ARTLET_GFX_API EGLSurface artlet_eglCreatePlatformPixmapSurface(EGLDisplay, EGLConfig, void*, const EGLAttrib*);
ARTLET_GFX_API EGLSurface artlet_eglCreatePbufferFromClientBuffer(EGLDisplay, EGLenum, EGLClientBuffer, EGLConfig, const EGLint*);
ARTLET_GFX_API EGLBoolean artlet_eglDestroySurface(EGLDisplay dpy, EGLSurface surface);
ARTLET_GFX_API EGLBoolean artlet_eglQuerySurface(EGLDisplay dpy,
                                                 EGLSurface surface,
                                                 EGLint attribute,
                                                 EGLint* value);
ARTLET_GFX_API EGLBoolean artlet_eglSurfaceAttrib(EGLDisplay dpy,
                                                  EGLSurface surface,
                                                  EGLint attribute,
                                                  EGLint value);
ARTLET_GFX_API EGLBoolean artlet_eglBindAPI(EGLenum api);
ARTLET_GFX_API EGLenum artlet_eglQueryAPI(void);
ARTLET_GFX_API EGLBoolean artlet_eglWaitClient(void);
ARTLET_GFX_API EGLBoolean artlet_eglWaitGL(void);
ARTLET_GFX_API EGLBoolean artlet_eglWaitNative(EGLint engine);
ARTLET_GFX_API EGLBoolean artlet_eglReleaseThread(void);
ARTLET_GFX_API EGLBoolean artlet_eglSwapInterval(EGLDisplay dpy, EGLint interval);
ARTLET_GFX_API EGLContext artlet_eglCreateContext(EGLDisplay dpy,
                                                  EGLConfig config,
                                                  EGLContext share_context,
                                                  const EGLint* attrib_list);
ARTLET_GFX_API EGLBoolean artlet_eglDestroyContext(EGLDisplay dpy, EGLContext ctx);
ARTLET_GFX_API EGLBoolean artlet_eglMakeCurrent(EGLDisplay dpy,
                                                EGLSurface draw,
                                                EGLSurface read,
                                                EGLContext ctx);
ARTLET_GFX_API EGLContext artlet_eglGetCurrentContext(void);
ARTLET_GFX_API EGLSurface artlet_eglGetCurrentSurface(EGLint readdraw);
ARTLET_GFX_API EGLDisplay artlet_eglGetCurrentDisplay(void);
ARTLET_GFX_API EGLBoolean artlet_eglQueryContext(EGLDisplay dpy,
                                                 EGLContext ctx,
                                                 EGLint attribute,
                                                 EGLint* value);
ARTLET_GFX_API EGLBoolean artlet_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);
ARTLET_GFX_API EGLBoolean artlet_eglSwapBuffersWithDamageKHR(EGLDisplay dpy,
                                                             EGLSurface surface,
                                                             const EGLint* rects,
                                                             EGLint n_rects);
ARTLET_GFX_API EGLBoolean artlet_eglSetDamageRegionKHR(EGLDisplay dpy,
                                                       EGLSurface surface,
                                                       EGLint* rects,
                                                       EGLint n_rects);
ARTLET_GFX_API EGLBoolean artlet_eglPresentationTimeANDROID(EGLDisplay dpy,
                                                            EGLSurface surface,
                                                            int64_t time_ns);
ARTLET_GFX_API EGLImage artlet_eglCreateImage(EGLDisplay dpy,
                                              EGLContext ctx,
                                              EGLenum target,
                                              EGLClientBuffer buffer,
                                              const EGLAttrib* attrib_list);
ARTLET_GFX_API EGLImage artlet_eglCreateImageKHR(EGLDisplay dpy,
                                                 EGLContext ctx,
                                                 EGLenum target,
                                                 EGLClientBuffer buffer,
                                                 const EGLint* attrib_list);
ARTLET_GFX_API EGLBoolean artlet_eglDestroyImageKHR(EGLDisplay dpy, EGLImage image);
ARTLET_GFX_API EGLSync artlet_eglCreateSync(EGLDisplay dpy,
                                            EGLenum type,
                                            const EGLAttrib* attrib_list);
ARTLET_GFX_API EGLSync artlet_eglCreateSyncKHR(EGLDisplay dpy,
                                               EGLenum type,
                                               const EGLint* attrib_list);
ARTLET_GFX_API EGLBoolean artlet_eglDestroySyncKHR(EGLDisplay dpy, EGLSync sync);
ARTLET_GFX_API EGLint artlet_eglClientWaitSyncKHR(EGLDisplay dpy,
                                                  EGLSync sync,
                                                  EGLint flags,
                                                  EGLTime timeout);
ARTLET_GFX_API EGLBoolean artlet_eglGetSyncAttrib(EGLDisplay dpy,
                                                  EGLSync sync,
                                                  EGLint attribute,
                                                  EGLAttrib* value);
ARTLET_GFX_API EGLBoolean artlet_eglGetSyncAttribKHR(EGLDisplay dpy,
                                                     EGLSync sync,
                                                     EGLint attribute,
                                                     EGLint* value);
ARTLET_GFX_API EGLint artlet_eglWaitSyncKHR(EGLDisplay dpy, EGLSync sync, EGLint flags);
ARTLET_GFX_API EGLint artlet_eglDupNativeFenceFDANDROID(EGLDisplay dpy, EGLSync sync);
ARTLET_GFX_API EGLClientBuffer artlet_eglGetNativeClientBufferANDROID(const void* buffer);
ARTLET_GFX_API EGLProc artlet_eglGetProcAddress(const char* procname);
ARTLET_GFX_API void artlet_glEGLImageTargetTexture2DOES(uint32_t target, void* image);
ARTLET_GFX_API void artlet_glEGLImageTargetRenderbufferStorageOES(uint32_t target, void* image);
}

}  // namespace artlet::gfx
