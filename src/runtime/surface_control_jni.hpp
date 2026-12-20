#pragma once

#include <jni.h>
#include <string>

namespace artlet::runtime {
class HwuiBridge;
}

namespace artlet::runtime::art {

// Registers host JNI implementations for android.view.SurfaceControl,
// android.graphics.BLASTBufferQueue, android.view.Surface (BLAST/SurfaceTexture helpers),
// android.graphics.SurfaceTexture, android.graphics.TextureLayer,
// android.view.TextureView, and android.graphics.HardwareRenderer (TextureLayer/SyncInterface).
bool register_surface_and_texture_natives(JNIEnv* env,
                                          const HwuiBridge* hwui_bridge,
                                          std::string* error);

// Cleans up cached JNI global refs for SurfaceTexture callbacks before VM destruction.
void shutdown_surface_and_texture_natives(JavaVM* vm);

}  // namespace artlet::runtime::art
