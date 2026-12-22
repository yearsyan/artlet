#pragma once

#include <jni.h>
#include <string>

namespace artlet::runtime::art {

void* native_window_from_java(JNIEnv* env, jobject surface);
uint64_t surface_id_from_java_surface(JNIEnv* env, jobject surface);
void set_opengl_native_window_ops(void* (*from_surface)(JNIEnv*, jobject),
                                  void (*release)(void*));

// Registers host JNI bindings for android.opengl.EGL14, android.opengl.EGLExt,
// com.google.android.gles_jni.EGLImpl, com.google.android.gles_jni.GLImpl,
// android.opengl.GLUtils, android.opengl.GLES20, and android.opengl.GLES30.
bool register_opengl_natives(JNIEnv* env, std::string* error);

// Implemented in gles20_30_jni.cpp (full Android 17 GLES20 + GLES30 native table).
bool register_gles20_and_gles30_natives(JNIEnv* env, std::string* error);

void shutdown_opengl_natives(JavaVM* vm);

}  // namespace artlet::runtime::art
