// SPDX-License-Identifier: Apache-2.0
#include "GraphicsJNI.h"

#define GRAPHICS_GLOBAL(fn, name) int register_##fn(JNIEnv*);
#define GRAPHICS_JNI(fn, name) namespace android { int register_##fn(JNIEnv*); }
#include "registrations.inc"
#undef GRAPHICS_JNI
#undef GRAPHICS_GLOBAL

namespace android {
int register_raster_graphics(JNIEnv* env) {
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) return JNI_ERR;
    GraphicsJNI::setJavaVM(vm);
#define GRAPHICS_GLOBAL GRAPHICS_JNI
#define GRAPHICS_JNI(fn, name) \
    if (register_##fn(env) < 0 || env->ExceptionCheck()) return JNI_ERR;
#include "registrations.inc"
#undef GRAPHICS_JNI
#undef GRAPHICS_GLOBAL
    return JNI_OK;
}
}  // namespace android
