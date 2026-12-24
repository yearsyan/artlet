// Android WebView platform drawing ABI, compiled for the guest architecture.
// Chromium falls back to drawing a Bitmap when no SkCanvasState is available.
#include <jni.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

// Optional private import from the guest loader. A previous engine can
// continue using the same NDK library for the bitmap path.
extern "C" int artlet_webview_functor_v1(int, uintptr_t, uintptr_t) __attribute__((weak));

namespace {
struct SoftwareDraw {
    int version;
    void* (*access)(JNIEnv*, jobject);
    void (*release)(void*);
};

struct DrawFunctions {
    int version;
    int (*render_mode)();
    int (*create)(void*, void*);
    void (*release)(int);
    int (*create_versioned)(void*, int, void*);
    void (*report_threads)(int, const int32_t*, size_t);
};

const SoftwareDraw software = {
    1, [](JNIEnv*, jobject) -> void* { return nullptr; }, [](void*) {}
};

// OpenGL ES subset of the public Android WebView draw_fn.h v4 ABI.
// Only copy the common prefix. Older providers lack the overlay callbacks.
constexpr int kVersion = 4;
struct Sync {
    int version;
    bool apply_force_dark;
};
struct Draw {
    int version;
    int left, top, right, bottom;
    int width, height;
    bool deprecated;
    float transform[16];
    float transfer[7];
    float to_xyz_d50[9];
    int overlays_mode;
    void* get_surface_control;
    void* merge_transaction;
};
struct Callbacks {
    void (*sync)(int, void*, Sync*);
    void (*context_destroyed)(int, void*);
    void (*destroyed)(int, void*);
    void (*draw_gl)(int, void*, Draw*);
};
struct State {
    void* data;
    Callbacks callbacks;
};
struct Frame {
    int width, height;
    float transform[16];
};
static_assert(offsetof(Draw, transform) == 32 && offsetof(Draw, overlays_mode) == 160);
static_assert(sizeof(Frame) == 72);

// Wire values shared with artlet_hwui_webview_functor_v1 in the Runtime Pack.
enum Event { kSync = 1, kDrawGL = 2, kContextDestroyed = 3, kDestroyed = 4 };

void dispatch(uintptr_t opaque, int id, int event, const void* params) {
    auto* state = reinterpret_cast<State*>(opaque);
    switch (event) {
        case kSync: {
            Sync sync{kVersion, *static_cast<const bool*>(params)};
            state->callbacks.sync(id, state->data, &sync);
            break;
        }
        case kDrawGL: {
            const auto& f = *static_cast<const Frame*>(params);
            // HWUI supplies a clip-sized sRGB FBO. Hardware overlays are
            // disabled since Artlet composites the entire texture in Skia.
            Draw draw{kVersion, 0, 0, f.width, f.height, f.width, f.height, false, {},
                      {2.4f, 1.f / 1.055f, .055f / 1.055f, 1.f / 12.92f, .04045f, 0.f, 0.f},
                      {.436066f, .385147f, .143066f, .222488f, .716873f, .060608f,
                       .013916f, .097076f, .714096f}, 0, nullptr, nullptr};
            std::memcpy(draw.transform, f.transform, sizeof(draw.transform));
            state->callbacks.draw_gl(id, state->data, &draw);
            break;
        }
        case kContextDestroyed:
            state->callbacks.context_destroyed(id, state->data);
            break;
        case kDestroyed:
            state->callbacks.destroyed(id, state->data);
            std::free(state);
            break;
    }
}

int create(void* data, int, void* callbacks) {
    if (!artlet_webview_functor_v1 || !callbacks) return 0;
    Callbacks cb;
    std::memcpy(&cb, callbacks, sizeof(cb));
    if (!cb.sync || !cb.context_destroyed || !cb.destroyed || !cb.draw_gl) return 0;
    auto* state = static_cast<State*>(std::malloc(sizeof(State)));
    if (!state) return 0;
    *state = {data, cb};
    int id = artlet_webview_functor_v1(0, reinterpret_cast<uintptr_t>(&dispatch),
                                     reinterpret_cast<uintptr_t>(state));
    if (!id) std::free(state);
    return id;
}

void release(int id) {
    if (artlet_webview_functor_v1 && id > 0) artlet_webview_functor_v1(id, 0, 0);
}

const DrawFunctions functions = {
    kVersion, [] { return 0; }, [](void* data, void* cb) { return create(data, 2, cb); },
    release, create, [](int, const int32_t*, size_t) {}
};
}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_com_android_webview_chromium_DrawFunctor_nativeGetFunctionTable(JNIEnv*, jclass) {
    if (artlet_webview_functor_v1) artlet_webview_functor_v1(-1, 0, 0);
    return reinterpret_cast<jlong>(&functions);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_android_webview_chromium_GraphicsUtils_nativeGetDrawSWFunctionTable(JNIEnv*, jclass) {
    return reinterpret_cast<jlong>(&software);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_android_webview_chromium_GraphicsUtils_nativeGetDrawGLFunctionTable(JNIEnv*, jclass) {
    return 0;
}

// Legacy providers register this even for software-only windows.
extern "C" JNIEXPORT void JNICALL
Java_com_android_webview_chromium_DrawGLFunctor_nativeSetChromiumAwDrawGLFunction(
        JNIEnv*, jclass, jlong) {}

extern "C" JNIEXPORT jlong JNICALL
Java_com_android_webview_chromium_DrawGLFunctor_nativeCreateGLFunctor(JNIEnv*, jclass, jlong) {
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_android_webview_chromium_DrawGLFunctor_nativeDestroyGLFunctor(JNIEnv*, jclass, jlong) {}
