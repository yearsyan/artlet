// Android WebView platform drawing ABI, compiled for the guest architecture.
// Chromium falls back to drawing a Bitmap when no SkCanvasState is available.
#include <jni.h>
#include <cstddef>
#include <cstdint>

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

// Software canvases never enqueue a RenderNode functor. Decline requests
// for hardware drawing until the host can import the guest callbacks.
const DrawFunctions functions = {
    4, [] { return 0; }, [](void*, void*) { return 0; }, [](int) {},
    [](void*, int, void*) { return 0; }, [](int, const int32_t*, size_t) {}
};
}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_com_android_webview_chromium_DrawFunctor_nativeGetFunctionTable(JNIEnv*, jclass) {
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
