#pragma once

#include <jni.h>

namespace artlet::runtime::art {

bool install_darwin_os(JNIEnv* env);
void set_file_observer_mask(JNIEnv* env, jint mask);

}  // namespace artlet::runtime::art
