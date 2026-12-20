#pragma once

#include "runtime/art_backend.hpp"

#include <jni.h>
#include <memory>

namespace artlet::runtime {

namespace art {

bool register_host_natives(JNIEnv* env,
                           const HwuiBridge* hwui_bridge,
                           bool register_hro_fallback,
                           std::string* error);
using AndroidLogBufWriteFn = int (*)(int buf_id, int prio, const char* tag, const char* msg);
void set_android_log_buf_write_fn(AndroidLogBufWriteFn fn);
bool register_native_bridge(JNIEnv* env, ArtRuntimeBackend* backend, std::string* error);
void unbind_backend(ArtRuntimeBackend* backend);
uint64_t live_gpu_surface_count();
std::string to_string(JNIEnv* env, jstring value);

jint destroy_vm(JavaVM* vm);
struct DestroyVm {
    void operator()(JavaVM* vm) const { destroy_vm(vm); }
};
using VmOwner = std::unique_ptr<JavaVM, DestroyVm>;

}  // namespace art

// Pins both the VM and the bootstrap global reference for one outbound call.
// Java callbacks use mu_ independently and may run while a call blocks.
class ArtRuntimeBackend::BootstrapCall {
public:
    enum class Phase { Running, AllowStartup };
    BootstrapCall(ArtRuntimeBackend& backend, std::string* error, Phase phase = Phase::Running);
    ~BootstrapCall();
    jmethodID method(const char* name, const char* signature, std::string* error);
    bool exception(const char* message, std::string* error);

    JNIEnv* env = nullptr;
    jclass cls = nullptr;
    artlet_status_t status = ARTLET_ERR_UNSUPPORTED;

private:
    std::shared_lock<std::shared_mutex> lock_;
    JavaVM* attached_vm_ = nullptr;
};

}  // namespace artlet::runtime
