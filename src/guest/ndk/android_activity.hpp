#pragma once
#include <jni.h>
#include <cstdint>
#include <string>

namespace artlet::guest {
// Both engines use the LP64 NDK layout. Only the engines can construct guest
// JNI tables or invoke guest PCs, including calls from an ALooper thread.
struct ActivityBridge {
    uintptr_t (*load)(const char*, const char*, std::string&);
    uintptr_t (*call)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, std::string&);
    void (*wrap)(JNIEnv*, JavaVM*, void**, void**);
};
bool register_native_activity(JNIEnv*, ActivityBridge);
} // namespace artlet::guest
