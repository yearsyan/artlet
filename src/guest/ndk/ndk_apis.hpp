#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace artlet::guest {

void register_ndk_activity_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_media_drm_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_media_format_symbols(const std::function<void(const char*, void*)>& add,
                                       const std::function<void(const char*, void*)>& data);
void register_ndk_media_codec_symbols(const std::function<void(const char*, void*)>& add);
using AudioMethod = std::function<uintptr_t(void*)>;
enum class AudioAbi { Native, Arm64 };
// OpenSL callbacks use 2, 3 or 8 integer/pointer arguments.
using AudioArgs = std::array<uint64_t, 8>;
using AudioInvoke = std::function<void(uintptr_t, const AudioArgs&, unsigned)>;
using AAudioDataInvoke = int32_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, int32_t);
using AAudioErrorInvoke = void (*)(uintptr_t, uintptr_t, uintptr_t, int32_t);
namespace aaudio {
struct Builder;
int32_t create(Builder** out, AAudioDataInvoke data, AAudioErrorInvoke error);
}
void register_ndk_audio_symbols(const std::function<void(const char*, void*)>& add,
                                const std::function<void(const char*, void*)>& data,
                                AudioAbi abi, const AudioMethod& method, AudioInvoke call);
void register_ndk_aaudio_symbols(const std::function<void(const char*, void*)>& add,
                                 int32_t (*create_builder)(aaudio::Builder**));

// A desktop without exposed Android sensors has a valid, empty device list.
void register_ndk_sensor_symbols(const std::function<void(const char*, void*)>& add);

// Registers JNI-backed libjnigraphics.so (AndroidBitmap_*) symbols.
void register_ndk_bitmap_symbols(const std::function<void(const char*, void*)>& add);

// AOSP libandroid entry points share the VM's Runtime Pack and Looper TLS.
void configure_ndk_android(const std::string& lib64);
void register_ndk_android_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_network_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_storage_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_input_receiver_symbols(const std::function<void(const char*, void*)>& add);
void* ndk_android_symbol(std::string_view name);

// AOSP Runtime Pack libicu.so / libicu.dylib stable NDK C ABI (306 symbols).
void configure_ndk_icu(const std::string& lib64);
void register_ndk_icu_symbols(const std::function<void(const char*, void*)>& add);

// libsync.so (3/3) and libnativehelper.so (6/6).
void configure_ndk_host_java_vm(void* host_vm);
void* ndk_host_java_vm();
void register_ndk_sync_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_nativehelper_symbols(const std::function<void(const char*, void*)>& add,
                                       void* (*wrap_java_vm)(void*) = nullptr);

// libandroid.so system APIs: ATrace, AThermal, APerformanceHint/AWorkDuration, AFont, APermissionManager.
void configure_ndk_fonts_dir(const std::string& runtime_pack_lib64);
void register_ndk_system_api_symbols(const std::function<void(const char*, void*)>& add);

inline bool ndk_uses_jni(std::string_view name) {
    if (name == "ASharedMemory_dupFromJava" || name == "AInputTransferToken_toJava" ||
        name == "AInputTransferToken_fromJava") return true;
    return name == "ANativeWindow_fromSurface" || name == "AAssetManager_fromJava" ||
           name == "ASurfaceControl_fromJava" || name == "ASurfaceTransaction_fromJava" ||
           name == "ANativeWindow_toSurface" || name == "ASurfaceTexture_fromSurfaceTexture" ||
           name == "AHardwareBuffer_fromHardwareBuffer" || name == "AHardwareBuffer_toHardwareBuffer" ||
           name == "AKeyEvent_fromJava" || name == "AMotionEvent_fromJava" ||
           name == "AInputQueue_fromJava" || name == "AInputEvent_toJava" ||
           name.starts_with("AFileDescriptor_") ||
           (name.starts_with("AndroidBitmap_") && name != "AndroidBitmap_compress");
}

// Single guest callback argument slot + HostClosurePool shorty descriptor (slot < 0 if none).
struct NdkCallbackSpec {
    int slot = -1;
    const char* shorty = nullptr;
};

inline NdkCallbackSpec ndk_simple_callback_spec(std::string_view name) {
    if (name == "AInputReceiverCallbacks_setKeyEventCallback" ||
        name == "AInputReceiverCallbacks_setMotionEventCallback") return {1, "ZLL"};
    if (name == "AStorageManager_mountObb" || name == "AStorageManager_unmountObb")
        return {3, "VLIL"};
    if (name == "ASurfaceTransaction_setOnComplete" || name == "ASurfaceTransaction_setOnCommit")
        return {2, "VLL"};
    if (name == "AndroidBitmap_compress") return {6, "ZLLJ"};
    if (name == "u_enumCharNames") return {2, "BLIILI"};
    if (name == "u_enumCharTypes") return {0, "BLIII"};
    return {};
}

// Both APIs take an ALooper_callbackFunc, in different argument slots.
inline int ndk_looper_callback_slot(std::string_view name) {
    if (name == "ALooper_addFd") return 4;
    if (name == "AInputQueue_attachLooper") return 3;
    return -1;
}

// Registers memfd-backed libandroid.so (ASharedMemory_*) symbols.
void register_ndk_shared_memory_symbols(const std::function<void(const char*, void*)>& add);

// Registers single-instance libartlet_gfx.so EGL 1.5 + KHR/ANDROID symbols (libEGL.so).
void register_ndk_egl_symbols(const std::function<void(const char*, void*)>& add);

// Core Vulkan has scalar arguments, pointers and up to three float registers.
// Translate the AAPCS64 call once for both native execution backends.
struct VulkanArgs {
    uint64_t x[8];
    uint32_t fp[3];
    const uint64_t* stack;
};
struct VulkanSymbol {
    const char* name;
    void* native;
    uint64_t (*invoke)(const VulkanArgs&);
    bool proc_address;
};
void register_ndk_vulkan_symbols(const std::function<void(const VulkanSymbol&)>& add);
namespace vk {
void shutdown_presenters();
}

// Resolves OpenGL ES 2.0/3.0/OES symbols dynamically from libartlet_gfx.so HostGlesDispatch.
void* resolve_ndk_gles_symbol(const char* name);

// Configures the libandroid_runtime_artlet ANativeWindow bridge.
void configure_ndk_runtime_pack_lib64(const std::string& runtime_pack_lib64);

// Registers libandroid.so ANativeWindow_* symbols backed by ArtletHostSurface.
void register_ndk_native_window_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_surface_control_symbols(const std::function<void(const char*, void*)>& add);
void register_ndk_graphics_symbols(const std::function<void(const char*, void*)>& add,
                                   void (*acquire_window)(void*));

inline bool choreographer_callback(std::string_view name) {
    return name.starts_with("AChoreographer_post") ||
           name == "AChoreographer_registerRefreshRateCallback" ||
           name == "AChoreographer_unregisterRefreshRateCallback";
}

}  // namespace artlet::guest
