#include <jni.h>

// Host no-op implementation of Android 17 libstats_jni.so required by android.util.StatsLog.<clinit>().
extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) {
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL Java_android_util_StatsLog_writeImpl(
    JNIEnv*, jclass, jbyteArray, jint, jint) {}

}  // extern "C"
