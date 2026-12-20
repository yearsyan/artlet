#include <jni.h>

// AOSP initializes MediaPlayer even when clients only enumerate their optional
// playback facilities. Keep idle players constructible, but fail preparation
// explicitly until a decoder and playback clock are available.
extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { return JNI_VERSION_1_6; }
// This runtime has no installed DRM plugins. Let clients query capabilities
// and handle UnsupportedSchemeException without poisoning MediaDrm.<clinit>.
JNIEXPORT void JNICALL Java_android_media_MediaDrm_native_1init(JNIEnv*, jclass) {}
JNIEXPORT jbyteArray JNICALL Java_android_media_MediaDrm_getSupportedCryptoSchemesNative(
    JNIEnv* env, jclass) {
    return env->NewByteArray(0);
}
JNIEXPORT jboolean JNICALL Java_android_media_MediaDrm_isCryptoSchemeSupportedNative(
    JNIEnv*, jclass, jbyteArray, jstring, jint) {
    return JNI_FALSE;
}
JNIEXPORT void JNICALL Java_android_media_MediaDrm_native_1setup(
    JNIEnv* env, jobject, jobject, jbyteArray, jstring) {
    env->ThrowNew(env->FindClass("android/media/UnsupportedSchemeException"), "No DRM plugins installed");
}
JNIEXPORT void JNICALL Java_android_media_MediaDrm_native_1release(JNIEnv*, jobject) {}

JNIEXPORT void JNICALL Java_android_media_MediaPlayer_native_1init(JNIEnv*, jclass) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_native_1setup(
    JNIEnv*, jobject, jobject, jobject, jint) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_native_1finalize(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1release(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1reset(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1setVideoSurface(JNIEnv*, jobject, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1setVolume(JNIEnv*, jobject, jfloat, jfloat) {}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_getAudioSessionId(JNIEnv*, jobject) { return 0; }
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_native_1setAudioSessionId(JNIEnv*, jobject, jint) {}
JNIEXPORT jboolean JNICALL Java_android_media_MediaPlayer_isPlaying(JNIEnv*, jobject) {
    return JNI_FALSE;
}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_getCurrentPosition(JNIEnv*, jobject) { return 0; }
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_getDuration(JNIEnv*, jobject) { return -1; }
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_getVideoWidth(JNIEnv*, jobject) { return 0; }
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_getVideoHeight(JNIEnv*, jobject) { return 0; }
JNIEXPORT jboolean JNICALL Java_android_media_MediaPlayer_isLooping(JNIEnv*, jobject) { return JNI_FALSE; }
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_setLooping(JNIEnv*, jobject, jboolean) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1start(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1stop(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1pause(JNIEnv*, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1seekTo(JNIEnv*, jobject, jlong, jint) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1notifyAt(JNIEnv*, jobject, jlong) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1setAudioStreamType(JNIEnv*, jobject, jint) {}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer__1getAudioStreamType(JNIEnv*, jobject) { return 3; }
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_attachAuxEffect(JNIEnv*, jobject, jint) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1setAuxEffectSendLevel(JNIEnv*, jobject, jfloat) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_setNextMediaPlayer(JNIEnv*, jobject, jobject) {}
JNIEXPORT jboolean JNICALL Java_android_media_MediaPlayer_setParameter(JNIEnv*, jobject, jint, jobject) {
    return JNI_FALSE;
}
JNIEXPORT jboolean JNICALL Java_android_media_MediaPlayer_native_1setOutputDevice(JNIEnv*, jobject, jint) {
    return JNI_FALSE;
}
JNIEXPORT jintArray JNICALL Java_android_media_MediaPlayer_native_1getRoutedDeviceIds(JNIEnv* env, jobject) {
    return env->NewIntArray(0);
}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_native_1enableDeviceCallback(JNIEnv*, jobject, jboolean) {}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_native_1invoke(JNIEnv*, jobject, jobject, jobject) {
    return -1;
}
JNIEXPORT jboolean JNICALL Java_android_media_MediaPlayer_native_1getMetadata(
    JNIEnv*, jobject, jboolean, jboolean, jobject) {
    return JNI_FALSE;
}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer_native_1setMetadataFilter(JNIEnv*, jobject, jobject) {
    return 0;
}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer_nativeSetDataSource(
    JNIEnv*, jobject, jobject, jstring, jobjectArray, jobjectArray) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1setDataSource__Ljava_io_FileDescriptor_2JJ(
    JNIEnv*, jobject, jobject, jlong, jlong) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1setDataSource__Landroid_media_MediaDataSource_2(
    JNIEnv*, jobject, jobject) {}
JNIEXPORT void JNICALL Java_android_media_MediaPlayer__1releaseDrm(JNIEnv*, jobject) {}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer__1prepare(JNIEnv* env, jobject, jobject) {
    env->ThrowNew(env->FindClass("java/io/IOException"), "Media playback is unavailable");
    return -1;
}
JNIEXPORT jint JNICALL Java_android_media_MediaPlayer__1prepareAsync(JNIEnv* env, jobject, jobject) {
    env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "Media playback is unavailable");
    return -1;
}

// The host registers the synchronous codec and catalog methods in media_codec_jni.cpp.
JNIEXPORT void JNICALL Java_android_media_MediaCodecList_native_1init(JNIEnv*, jclass) {}
JNIEXPORT jobject JNICALL Java_android_media_MediaCodecList_native_1getGlobalSettings(
    JNIEnv* env, jclass) {
    jclass map_cls = env->FindClass("java/util/HashMap");
    if (!map_cls) return nullptr;
    jmethodID ctor = env->GetMethodID(map_cls, "<init>", "()V");
    return ctor ? env->NewObject(map_cls, ctor) : nullptr;
}
JNIEXPORT jint JNICALL Java_android_media_MediaCodecList_getSecurityModel(JNIEnv*, jclass, jint) {
    return 0;
}
JNIEXPORT void JNICALL Java_android_media_MediaCodec_native_1init(JNIEnv*, jclass) {}
JNIEXPORT jobject JNICALL Java_android_media_MediaCodec_native_1getGloballyAvailableResources(
    JNIEnv* env, jclass) {
    jclass list_cls = env->FindClass("java/util/ArrayList");
    if (!list_cls) return nullptr;
    jmethodID ctor = env->GetMethodID(list_cls, "<init>", "()V");
    return ctor ? env->NewObject(list_cls, ctor) : nullptr;
}
}
