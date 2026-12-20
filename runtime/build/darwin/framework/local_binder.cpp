// SPDX-License-Identifier: Apache-2.0
// Java Binder.transact dispatches directly to onTransact for local objects.
// Retain a Java reference only while a Parcel actually owns the object.
#include <android_runtime/AndroidRuntime.h>
#include <binder/Binder.h>
#include <nativehelper/JNIHelp.h>
#include <unistd.h>

#include "android_util_Binder.h"

namespace android {
namespace {
class LocalBinder final : public BBinder {
public:
    LocalBinder(JNIEnv* env, jobject obj) : object(env->NewGlobalRef(obj)) {}
    ~LocalBinder() override {
        if (auto* env = AndroidRuntime::getJNIEnv()) env->DeleteGlobalRef(object);
    }
    const jobject object;
};

struct ThreadState {
    bool explicitIdentity = false;
    jint strictMode = 0;
    jint workSource = -1;
};
thread_local ThreadState state;

jint callingPid() { return getpid(); }
jint callingUid() { return getuid(); }
jboolean handlingTransaction() { return false; }
jboolean hasIdentity() { return state.explicitIdentity; }
jlong clearIdentity() {
    bool old = state.explicitIdentity;
    state.explicitIdentity = true;
    return old;
}
void restoreIdentity(jlong token) { state.explicitIdentity = token != 0; }
void setPolicy(jint policy) { state.strictMode = policy; }
jint getPolicy() { return state.strictMode; }
jlong setWorkSource(jint uid) {
    jint old = state.workSource;
    state.workSource = uid;
    return old;
}
jint getWorkSource() { return state.workSource; }
jlong clearWorkSource() { return setWorkSource(-1); }
void restoreWorkSource(jlong token) { setWorkSource(static_cast<jint>(token)); }

using Holder = sp<BBinder>;
jlong createHolder() { return reinterpret_cast<jlong>(new Holder(sp<BBinder>::make())); }
void destroyHolder(void* holder) { delete static_cast<Holder*>(holder); }
jlong getFinalizer(JNIEnv*, jclass) { return reinterpret_cast<jlong>(destroyHolder); }
// Local calls are synchronous. There is no command buffer or RT inheritance.
void flush(JNIEnv*, jclass) {}
void setGlobalInheritRt(jboolean) {}
}  // namespace

sp<IBinder> ibinderForJavaObject(JNIEnv* env, jobject obj) {
    if (!obj) return nullptr;
    return sp<LocalBinder>::make(env, obj);
}

jobject javaObjectForIBinder(JNIEnv* env, const sp<IBinder>& binder) {
    if (!binder) return nullptr;
    auto* local = dynamic_cast<LocalBinder*>(binder.get());
    if (local) return env->NewLocalRef(local->object);
    jniThrowException(env, "java/lang/UnsupportedOperationException", "Remote Binder");
    return nullptr;
}

void signalExceptionForError(JNIEnv* env, jobject, status_t status, bool, int) {
    if (status == OK || env->ExceptionCheck()) return;
    const char* type = "android/os/BadParcelableException";
    if (status == NO_MEMORY) type = "java/lang/OutOfMemoryError";
    if (status == PERMISSION_DENIED) type = "java/lang/SecurityException";
    if (status == INVALID_OPERATION) type = "java/lang/UnsupportedOperationException";
    jniThrowExceptionFmt(env, type, "Host Parcel operation failed (%d)", status);
}

int register_android_os_Binder(JNIEnv* env) {
    auto cls = env->FindClass("android/os/Binder");
    if (!cls) return JNI_ERR;
#define BIND(name, sig, fn) {#name, sig, reinterpret_cast<void*>(fn)}
    const JNINativeMethod methods[] = {
        BIND(getNativeFinalizer, "()J", getFinalizer),
        BIND(getNativeBBinderHolder, "()J", createHolder),
        BIND(getCallingPid, "()I", callingPid),
        BIND(getCallingUid, "()I", callingUid),
        BIND(isDirectlyHandlingTransactionNative, "()Z", handlingTransaction),
        BIND(hasExplicitIdentity, "()Z", hasIdentity),
        BIND(clearCallingIdentity, "()J", clearIdentity),
        BIND(restoreCallingIdentity, "(J)V", restoreIdentity),
        BIND(setThreadStrictModePolicy, "(I)V", setPolicy),
        BIND(getThreadStrictModePolicy, "()I", getPolicy),
        BIND(setCallingWorkSourceUid, "(I)J", setWorkSource),
        BIND(getCallingWorkSourceUid, "()I", getWorkSource),
        BIND(clearCallingWorkSource, "()J", clearWorkSource),
        BIND(restoreCallingWorkSource, "(J)V", restoreWorkSource),
        BIND(flushPendingCommands, "()V", flush),
        BIND(setGlobalInheritRt, "(Z)V", setGlobalInheritRt),
    };
#undef BIND
    int status = env->RegisterNatives(cls, methods, sizeof(methods) / sizeof(*methods));
    env->DeleteLocalRef(cls);
    return status;
}
}  // namespace android
