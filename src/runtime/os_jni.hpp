#pragma once

#include <jni.h>

namespace artlet::runtime::art {

bool register_debug_process(JNIEnv* env);
bool register_shared_memory(JNIEnv* env);
void throw_os_error(JNIEnv* env, const char* op, int code);

}  // namespace artlet::runtime::art
