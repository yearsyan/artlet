#pragma once

#include <jni.h>
#include <string>

namespace artlet::runtime::art {
jint load_framework_paths(JNIEnv* env, JavaVM* vm, jint (*on_load)(JavaVM*, void*));
bool register_nio_paths(JNIEnv* env, void* handle);
bool register_virtual_files(JNIEnv* env, const std::string& plugins, std::string* error);
}  // namespace artlet::runtime::art
