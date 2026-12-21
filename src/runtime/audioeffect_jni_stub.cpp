#include <jni.h>

// The host has no Android effects engine. WebRTC enumerates these effects
// before choosing between platform and software audio processing.
namespace {
jobjectArray no_effects(JNIEnv* env) {
    jclass descriptor = env->FindClass("android/media/audiofx/AudioEffect$Descriptor");
    return descriptor ? env->NewObjectArray(0, descriptor, nullptr) : nullptr;
}
}  // namespace

extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { return JNI_VERSION_1_6; }
JNIEXPORT void JNICALL Java_android_media_audiofx_AudioEffect_native_1init(JNIEnv*, jclass) {}
JNIEXPORT jobjectArray JNICALL Java_android_media_audiofx_AudioEffect_native_1query_1effects(
        JNIEnv* env, jclass) {
    return no_effects(env);
}
JNIEXPORT jobjectArray JNICALL Java_android_media_audiofx_AudioEffect_native_1query_1pre_1processing(
        JNIEnv* env, jclass, jint) {
    return no_effects(env);
}
JNIEXPORT jint JNICALL Java_android_media_audiofx_AudioEffect_native_1setup(
        JNIEnv*, jobject, jobject, jstring, jstring, jint, jint, jint, jstring, jintArray,
        jobjectArray, jobject, jboolean) {
    return -4;  // AudioEffect.ERROR_BAD_VALUE: unsupported effect type.
}
JNIEXPORT void JNICALL Java_android_media_audiofx_AudioEffect_native_1release(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_audiofx_AudioEffect_native_1finalize(JNIEnv*, jobject) {}
}
