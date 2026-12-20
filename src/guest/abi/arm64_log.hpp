#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace artlet::guest {

// Exact Android Bionic / NDK API 30+ <android/log.h> struct __android_log_message layout (LP64).
struct BionicAndroidLogMessage {
    size_t struct_size;
    int32_t buffer_id;
    int32_t priority;
    const char* tag;
    const char* file;
    uint32_t line;
    const char* message;
};

static_assert(sizeof(BionicAndroidLogMessage) == 48);
static_assert(offsetof(BionicAndroidLogMessage, tag) == 16);
static_assert(offsetof(BionicAndroidLogMessage, message) == 40);

inline std::atomic<int32_t>& arm64_log_min_priority() {
    static std::atomic<int32_t> min_prio{2};  // ANDROID_LOG_VERBOSE
    return min_prio;
}

inline std::string& arm64_log_default_tag_storage() {
    static std::string tag;
    return tag;
}

inline std::mutex& arm64_log_mu() {
    static std::mutex mu;
    return mu;
}

inline const char* arm64_log_effective_tag(const char* tag) {
    if (tag && tag[0] != '\0') return tag;
    std::lock_guard<std::mutex> lock(arm64_log_mu());
    const auto& def = arm64_log_default_tag_storage();
    return def.empty() ? "Android" : def.c_str();
}

inline int arm64_log_emit_stderr(int32_t buf_id, int32_t prio, const char* tag, const char* text) {
    const char* effective_tag = arm64_log_effective_tag(tag);
    const char* msg = text ? text : "";
    if (buf_id == 0) {
        std::fprintf(stderr, "[Android][%d/%s] %s\n", prio, effective_tag, msg);
    } else {
        std::fprintf(stderr, "[Android][buf=%d/%d/%s] %s\n", buf_id, prio, effective_tag, msg);
    }
    return static_cast<int>(std::strlen(msg));
}

inline void arm64_log_stderr_logger(const BionicAndroidLogMessage* msg) {
    if (!msg) return;
    arm64_log_emit_stderr(msg->buffer_id, msg->priority, msg->tag, msg->message);
}

[[noreturn]] inline void arm64_log_default_aborter(const char* abort_message) {
    std::fprintf(stderr, "[Android][ABORT] %s\n", abort_message ? abort_message : "(null)");
    std::abort();
}

// Complete non-variadic NDK API 35 liblog.so family (14 symbols).
// Variadic/va_list symbols (__android_log_print, __android_log_vprint, __android_log_buf_print,
// __android_log_assert) are registered by each backend using format_aapcs64_string().
template<class Add>
void register_arm64_log(Add add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };

    reg("__android_log_write", +[](int prio, const char* tag, const char* text) -> int {
        return arm64_log_emit_stderr(0, prio, tag, text);
    });
    reg("__android_log_buf_write", +[](int buf_id, int prio, const char* tag, const char* text) -> int {
        return arm64_log_emit_stderr(buf_id, prio, tag, text);
    });
    reg("__android_log_is_loggable", +[](int prio, const char* /*tag*/, int default_prio) -> int {
        const int32_t min_p = arm64_log_min_priority().load(std::memory_order_relaxed);
        const int threshold = default_prio > min_p ? default_prio : min_p;
        return prio >= threshold ? 1 : 0;
    });
    reg("__android_log_is_loggable_len",
        +[](int prio, const char* /*tag*/, size_t /*len*/, int default_prio) -> int {
            const int32_t min_p = arm64_log_min_priority().load(std::memory_order_relaxed);
            const int threshold = default_prio > min_p ? default_prio : min_p;
            return prio >= threshold ? 1 : 0;
        });
    reg("__android_log_set_minimum_priority", +[](int32_t prio) -> int32_t {
        return arm64_log_min_priority().exchange(prio, std::memory_order_relaxed);
    });
    reg("__android_log_get_minimum_priority", +[]() -> int32_t {
        return arm64_log_min_priority().load(std::memory_order_relaxed);
    });
    reg("__android_log_set_default_tag", +[](const char* tag) {
        std::lock_guard<std::mutex> lock(arm64_log_mu());
        arm64_log_default_tag_storage() = tag ? tag : "";
    });
    reg("__android_log_stderr_logger", &arm64_log_stderr_logger);
    reg("__android_log_logd_logger", &arm64_log_stderr_logger);
    reg("__android_log_write_log_message", +[](BionicAndroidLogMessage* msg) {
        if (!msg) return;
        arm64_log_stderr_logger(msg);
    });
    // Custom guest logger/aborter function pointers are intentionally accepted as no-ops
    // rather than jumping directly to a guest PC from host code.
    reg("__android_log_set_logger", +[](void*) {});
    reg("__android_log_default_aborter", &arm64_log_default_aborter);
    reg("__android_log_call_aborter", &arm64_log_default_aborter);
    reg("__android_log_set_aborter", +[](void*) {});
}

}  // namespace artlet::guest
