#include "guest/ndk/opensl.hpp"

#include <jni.h>
#include <cstring>

namespace artlet::guest::sl {
namespace {
// Initialized by ArtRuntimeBackend before any app library is loaded.
JavaVM* vm = nullptr;
jclass routing_class = nullptr, source_class = nullptr;
jmethodID fetch = nullptr;
jmethodID constructor = nullptr, update = nullptr;
std::string extension_name = "ANDROID_SDK_LEVEL_37";

struct Env {
    JNIEnv* env = nullptr;
    bool attached = false;
    Env() {
        if (vm && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED)
            attached = vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK;
    }
    ~Env() { if (attached) vm->DetachCurrentThread(); }
};

uint32_t* property(AudioObject& a, const char* key) {
    if (!std::strcmp(key, "androidPerformanceMode")) return &a.performance;
    if (a.recorder()) {
        if (!std::strcmp(key, "androidRecordingPreset")) return &a.preset;
    } else if (!std::strcmp(key, "androidPlaybackStreamType")) return &a.stream_type;
    return nullptr;
}

Result set_config(Handle s, const char* key, const void* data, uint32_t size) {
    if (!key || !data || !size) return Invalid;
    auto& a = *s->owner;
    Lock lock(a.mutex);
    auto* field = property(a, key);
    if (!field) return Invalid;
    if (size < sizeof(*field)) return Insufficient;
    if (a.realized) return Precondition;
    uint32_t value;
    std::memcpy(&value, data, sizeof(value));
    if (value > 5 || (field == &a.performance && value > 3) ||
        (field == &a.preset && !value)) return Invalid;
    *field = value;
    return Ok;
}

Result get_config(Handle s, const char* key, uint32_t* size, void* data) {
    if (!key || !size) return Invalid;
    auto& a = *s->owner;
    Lock lock(a.mutex);
    auto* field = property(a, key);
    if (!field) return Invalid;
    const bool small = data && *size < sizeof(*field);
    *size = sizeof(*field);
    if (small) return Insufficient;
    if (data) std::memcpy(data, field, sizeof(*field));
    return Ok;
}

Result acquire(Handle s, uint32_t type, jobject* out) {
    if (!out || type != 1) return Invalid;
    auto& a = *s->owner;
    Lock lock(a.mutex);
    if (a.routing.ref) return Precondition;
    *out = nullptr;
    if (!routing_class) return Unsupported;
    Env thread;
    auto* env = thread.env;
    if (!env || env->ExceptionCheck()) return Internal;
    jobject obj = env->NewObject(routing_class, constructor, jboolean(a.recorder()),
                                 jboolean(a.state == Running));
    if (obj) {
        *out = env->NewGlobalRef(obj);
        env->DeleteLocalRef(obj);
    }
    if (!*out) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return Internal;
    }
    a.routing.ref = *out;
    return Ok;
}

Result release(Handle s, uint32_t type) {
    auto& a = *s->owner;
    Lock lock(a.mutex);
    if (type != 1 || !a.routing.ref) return Invalid;
    a.routing.release();
    return Ok;
}
} // namespace

extern "C" __attribute__((visibility("default"))) void artlet_nb_register_audio_routing(JNIEnv* env) {
    if (env->GetJavaVM(&vm) != JNI_OK) return;
    auto version = env->FindClass("android/os/Build$VERSION");
    if (version) {
        auto field = env->GetStaticFieldID(version, "SDK_INT", "I");
        if (field) extension_name = "ANDROID_SDK_LEVEL_" +
                                    std::to_string(env->GetStaticIntField(version, field));
        env->DeleteLocalRef(version);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    auto source = env->FindClass("dev/artlet/services/HostAudioSource");
    if (source) {
        fetch = env->GetStaticMethodID(source, "fetch", "(Ljava/lang/String;)I");
        if (fetch) source_class = static_cast<jclass>(env->NewGlobalRef(source));
        env->DeleteLocalRef(source);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    auto cls = env->FindClass("dev/artlet/services/HostAudioRouting");
    if (cls) {
        constructor = env->GetMethodID(cls, "<init>", "(ZZ)V");
        if (constructor) update = env->GetMethodID(cls, "update", "(ZZ)V");
        if (update) routing_class = static_cast<jclass>(env->NewGlobalRef(cls));
        env->DeleteLocalRef(cls);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
}

const std::string& sdk_extension() { return extension_name; }

int fetch_audio(const std::string& url) {
    if (!source_class) return -1;
    Env thread;
    auto* env = thread.env;
    if (!env || env->ExceptionCheck()) return -1;
    auto address = env->NewStringUTF(url.c_str());
    int fd = -1;
    if (address) {
        fd = env->CallStaticIntMethod(source_class, fetch, address);
        env->DeleteLocalRef(address);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return -1;
    }
    return fd;
}

void Routing::active(bool running) {
    if (!ref) return;
    Env thread;
    if (auto* env = thread.env; env && !env->ExceptionCheck()) {
        env->CallVoidMethod(static_cast<jobject>(ref), update, jboolean(running), JNI_FALSE);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
}

void Routing::release() {
    if (!ref) return;
    Env thread;
    if (auto* env = thread.env) {
        auto obj = static_cast<jobject>(ref);
        if (!env->ExceptionCheck()) {
            env->CallVoidMethod(obj, update, JNI_FALSE, JNI_TRUE);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        env->DeleteGlobalRef(obj);
    }
    ref = nullptr;
}

void install_configuration(Dispatch& dispatch, const AudioMethod& method) {
    auto& table = dispatch.tables[Config];
    table[0] = method(reinterpret_cast<void*>(&set_config));
    table[1] = method(reinterpret_cast<void*>(&get_config));
    table[2] = method(reinterpret_cast<void*>(&acquire));
    table[3] = method(reinterpret_cast<void*>(&release));
}
} // namespace artlet::guest::sl
