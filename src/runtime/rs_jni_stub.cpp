#include <jni.h>

// Lightweight host stub for librs_jni loaded by android.renderscript.RenderScript.<clinit>().
// Let static initialization succeed so apps never crash with ExceptionInInitializerError,
// while returning 0 from rsnContextCreate so AOSP raises RSDriverException (a subclass of
// RSRuntimeException) and callers cleanly take their non-RenderScript fallback path.
extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { return JNI_VERSION_1_6; }

JNIEXPORT void JNICALL Java_android_renderscript_RenderScript__1nInit(JNIEnv*, jclass) {}
JNIEXPORT jint JNICALL Java_android_renderscript_RenderScript_rsnSystemGetPointerSize(
    JNIEnv*, jclass) {
    return static_cast<jint>(sizeof(void*));
}

JNIEXPORT jlong JNICALL Java_android_renderscript_RenderScript_nDeviceCreate(JNIEnv*, jobject) {
    return 0;
}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_nDeviceDestroy(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_nDeviceSetConfig(
    JNIEnv*, jobject, jlong, jint, jint) {}

JNIEXPORT jlong JNICALL Java_android_renderscript_RenderScript_rsnContextCreate(
    JNIEnv*, jobject, jlong, jint, jint, jint) {
    return 0;
}
JNIEXPORT jlong JNICALL Java_android_renderscript_RenderScript_rsnContextCreateGL(
    JNIEnv*, jobject, jlong, jint, jint, jint, jint, jint, jint, jint, jint, jint, jint, jint,
    jint, jfloat, jint) {
    return 0;
}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextDestroy(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextFinish(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextSetCacheDir(
    JNIEnv*, jobject, jlong, jstring) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextSetPriority(
    JNIEnv*, jobject, jlong, jint) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextPause(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextResume(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextDump(
    JNIEnv*, jobject, jlong, jint) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextSendMessage(
    JNIEnv*, jobject, jlong, jint, jintArray) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextSetSurface(
    JNIEnv*, jobject, jlong, jint, jint, jobject) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnContextSetSurfaceTexture(
    JNIEnv*, jobject, jlong, jint, jint, jobject) {}

JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_nContextInitToClient(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_nContextDeinitToClient(
    JNIEnv*, jobject, jlong) {}
JNIEXPORT jint JNICALL Java_android_renderscript_RenderScript_nContextPeekMessage(
    JNIEnv*, jobject, jlong, jintArray) {
    return 0;
}
JNIEXPORT jint JNICALL Java_android_renderscript_RenderScript_nContextGetUserMessage(
    JNIEnv*, jobject, jlong, jintArray) {
    return 0;
}
JNIEXPORT jstring JNICALL Java_android_renderscript_RenderScript_nContextGetErrorMessage(
    JNIEnv*, jobject, jlong) {
    return nullptr;
}
JNIEXPORT void JNICALL Java_android_renderscript_RenderScript_rsnObjDestroy(
    JNIEnv*, jobject, jlong, jlong) {}
}
