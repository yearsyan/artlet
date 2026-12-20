#pragma once

#include <jni.h>

#include <string>

namespace artlet::runtime::art::capabilities {

bool register_display(JNIEnv* env, std::string* error);
int duplicate_fence(jlong handle);
bool register_video_codecs(JNIEnv* env, std::string* error);
bool register_media(JNIEnv* env, std::string* error);
bool register_hardware_buffer(JNIEnv* env, std::string* error);

template <class Fn>
JNINativeMethod method(const char* name, const char* signature, Fn fn) {
    return {const_cast<char*>(name), const_cast<char*>(signature), reinterpret_cast<void*>(fn)};
}

// Bind only methods present in the Android 17 framework. A changed signature
// should give a useful startup error rather than a delayed failure in an SDK.
template <size_t N>
bool install(JNIEnv* env, std::string* error, const char* name, const JNINativeMethod (&table)[N]) {
    auto type = env->FindClass(name);
    bool ok = type && env->RegisterNatives(type, table, N) == JNI_OK;
    if (type) env->DeleteLocalRef(type);
    if (!ok) {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (error) *error = std::string("Failed to register device capabilities for ") + name;
    }
    return ok;
}

}  // namespace artlet::runtime::art::capabilities
