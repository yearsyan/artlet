#pragma once

#include <jni.h>
#include <string>

namespace artlet::runtime::art {

bool register_file_observer_natives(JNIEnv* env, std::string* error);
// Use -1 during VM teardown to retire the process singleton unconditionally.
bool wake_file_observer(int fd);
bool record_file_event(int fd, jint mask);
void finish_file_close();

}  // namespace artlet::runtime::art
