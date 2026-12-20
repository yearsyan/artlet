// SPDX-License-Identifier: Apache-2.0
// Standalone Host ART entry point. No JavaVM creation or Android system_server here.
#include <android_runtime/AndroidRuntime.h>
#include <binder/Parcel.h>
#include <pthread.h>

namespace android::binder::os {
// Same host tracing contract as libbinder's OS_non_android_linux.cpp.
void trace_begin(uint64_t, const char*) {}
void trace_end(uint64_t) {}
void trace_int(uint64_t, const char*, int32_t) {}
uint64_t get_trace_enabled_tags() { return 0; }
bool report_sysprop_change() { return false; }
uint64_t GetThreadId() {
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    return tid;
}
}  // namespace android::binder::os

namespace android {
static JavaVM* vm;
JNIEnv* AndroidRuntime::getJNIEnv() {
    JNIEnv* env = nullptr;
    if (vm) vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    return env;
}

// No ashmem objects or kernel binder driver in this process.
size_t Parcel::getOpenAshmemSize() const { return 0; }

#define REGISTRATIONS(X) \
    X(core_jni_helpers) \
    X(android_os_SystemProperties) \
    X(android_os_SystemClock) \
    X(android_util_Log) \
    X(android_util_EventLog) \
    X(android_os_Binder) \
    X(android_os_Parcel) \
    X(android_os_MessageQueue) \
    X(com_android_internal_os_ApplicationSharedMemory) \
    X(android_app_PropertyInvalidatedCache) \
    X(com_android_internal_util_VirtualRefBasePtr) \
    X(android_content_res_ApkAssets) \
    X(android_content_AssetManager) \
    X(android_content_StringBlock) \
    X(android_content_XmlBlock) \
    X(android_text_AndroidCharacter) \
    X(android_text_Hyphenator) \
    X(android_animation_PropertyValuesHolder) \
    X(android_database_CursorWindow) \
    X(android_database_SQLiteConnection) \
    X(android_database_SQLiteGlobal) \
    X(android_database_SQLiteDebug) \
    X(android_database_SQLiteRawStatement) \
    X(android_view_KeyEvent) \
    X(android_view_InputQueue) \
    X(android_view_KeyCharacterMap) \
    X(android_view_MotionEvent) \
    X(android_view_VelocityTracker) \
    X(raster_graphics)
#define DECLARE(name) int register_##name(JNIEnv*);
REGISTRATIONS(DECLARE)
#undef DECLARE
}  // namespace android

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    android::vm = vm;
    auto* env = android::AndroidRuntime::getJNIEnv();
    if (!env) return JNI_ERR;
#define REGISTER(name) if (android::register_##name(env) < 0 || env->ExceptionCheck()) return JNI_ERR;
    REGISTRATIONS(REGISTER)
#undef REGISTER
    return JNI_VERSION_1_6;
}
