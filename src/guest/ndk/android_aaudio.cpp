#include "guest/ndk/aaudio_stream.hpp"

#include <atomic>
#include <bit>
#include <new>
#include <system_error>
#include <type_traits>

namespace artlet::guest {
namespace aaudio {
namespace {

std::atomic<int32_t> mmap_policy{0};
constexpr int32_t MMapAlways = 3;

int32_t set_policy(int32_t policy) {
    if (policy < 0 || policy > MMapAlways) return IllegalArgument;
    mmap_policy.store(policy);
    return Ok;
}

template<int32_t Builder::*Field>
void set(Builder* b, int32_t v) { if (b) b->*Field = v; }

template<auto Field>
auto get(Stream* s) {
    using T = decltype(s->config.*Field);
    return s ? s->config.*Field : std::remove_reference_t<T>{};
}

void set_count(Builder* b, int32_t count) {
    if (!b) return;
    b->channel_mask = 0;
    b->channel_count = count;
}

void set_mask(Builder* b, uint32_t mask) {
    if (!b) return;
    b->channel_mask = mask;
    b->channel_count = std::popcount(mask);
}

void set_privacy(Builder* b, bool enabled) {
    if (!b) return;
    b->privacy = enabled;
    b->privacy_set = true;
}

void set_data(Builder* b, uintptr_t callback, uintptr_t user) {
    if (!b) return;
    b->data_callback = callback;
    b->data_user = user;
}

void set_error(Builder* b, uintptr_t callback, uintptr_t user) {
    if (!b) return;
    b->error_callback = callback;
    b->error_user = user;
}

int32_t open_stream(Builder* b, Stream** out) {
    if (!out) return Null;
    *out = nullptr;
    if (!b) return Null;
    if (auto error = b->validate()) return error;
    // No Android MMAP service. AUTO/NEVER use the shared PCM path.
    if (mmap_policy.load() == MMapAlways) return NoService;
    try {
        auto stream = std::make_unique<Stream>(*b);
        if (auto error = stream->initialize()) return error;
        *out = stream.release();
        return Ok;
    } catch (const std::bad_alloc&) {
        return NoMemory;
    } catch (const std::system_error&) {
        return Unavailable;
    }
}

int32_t close_stream(Stream* s) {
    if (!s) return Null;
    int32_t result = s->release();
    if (result == Ok) delete s;
    return result;
}

template<State Target>
int32_t request(Stream* s) { return s ? s->request(Target) : Null; }

int32_t hardware_format(Stream* s) {
    if (!s) return -1;
    switch (s->hardware.format) {
        case audio::Format::S16: return I16;
        case audio::Format::S32: return I32;
        case audio::Format::Float: return Float;
        default: return -1; // AAudio has no PCM_U8.
    }
}

const char* result_text(int32_t result) {
    switch (result) {
        case Ok: return "AAUDIO_OK";
        case Disconnected: return "AAUDIO_ERROR_DISCONNECTED";
        case IllegalArgument: return "AAUDIO_ERROR_ILLEGAL_ARGUMENT";
        case Internal: return "AAUDIO_ERROR_INTERNAL";
        case InvalidState: return "AAUDIO_ERROR_INVALID_STATE";
        case InvalidHandle: return "AAUDIO_ERROR_INVALID_HANDLE";
        case Unimplemented: return "AAUDIO_ERROR_UNIMPLEMENTED";
        case Unavailable: return "AAUDIO_ERROR_UNAVAILABLE";
        case NoFreeHandles: return "AAUDIO_ERROR_NO_FREE_HANDLES";
        case NoMemory: return "AAUDIO_ERROR_NO_MEMORY";
        case Null: return "AAUDIO_ERROR_NULL";
        case Timeout: return "AAUDIO_ERROR_TIMEOUT";
        case WouldBlock: return "AAUDIO_ERROR_WOULD_BLOCK";
        case InvalidFormat: return "AAUDIO_ERROR_INVALID_FORMAT";
        case OutOfRange: return "AAUDIO_ERROR_OUT_OF_RANGE";
        case NoService: return "AAUDIO_ERROR_NO_SERVICE";
        case InvalidRate: return "AAUDIO_ERROR_INVALID_RATE";
        default: return "Unrecognized";
    }
}

const char* state_text(int32_t state) {
    static constexpr const char* names[] = {
        "AAUDIO_STREAM_STATE_UNINITIALIZED", "AAUDIO_STREAM_STATE_UNKNOWN",
        "AAUDIO_STREAM_STATE_OPEN", "AAUDIO_STREAM_STATE_STARTING", "AAUDIO_STREAM_STATE_STARTED",
        "AAUDIO_STREAM_STATE_PAUSING", "AAUDIO_STREAM_STATE_PAUSED",
        "AAUDIO_STREAM_STATE_FLUSHING", "AAUDIO_STREAM_STATE_FLUSHED",
        "AAUDIO_STREAM_STATE_STOPPING", "AAUDIO_STREAM_STATE_STOPPED",
        "AAUDIO_STREAM_STATE_CLOSING", "AAUDIO_STREAM_STATE_CLOSED", "AAUDIO_STREAM_STATE_DISCONNECTED"
    };
    return state >= 0 && state <= Lost ? names[state] : "Unrecognized";
}

} // namespace

// A process can register native and translated APIs. Save the originating
// bridge on the builder so opening the second ABI cannot redirect live callbacks.
int32_t create(Builder** out, AAudioDataInvoke data, AAudioErrorInvoke error) {
    if (!out) return Null;
    *out = new (std::nothrow) Builder{};
    if (!*out) return NoMemory;
    (*out)->invoke_data = data;
    (*out)->invoke_error = error;
    return Ok;
}
} // namespace aaudio

void register_ndk_aaudio_symbols(const std::function<void(const char*, void*)>& add,
                                 int32_t (*create_builder)(aaudio::Builder**)) {
    using namespace aaudio;
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    reg("AAudio_createStreamBuilder", create_builder);
    reg("AAudio_convertResultToText", &result_text);
    reg("AAudio_convertStreamStateToText", &state_text);
    reg("AAudio_getMMapPolicy", +[] { return mmap_policy.load(); });
    reg("AAudio_setMMapPolicy", &set_policy);

    reg("AAudioStreamBuilder_delete", +[](Builder* b) -> int32_t { delete b; return Ok; });
    reg("AAudioStreamBuilder_setDeviceId", &set<&Builder::device_id>);
    reg("AAudioStreamBuilder_setSampleRate", &set<&Builder::sample_rate>);
    reg("AAudioStreamBuilder_setChannelCount", &set_count);
    reg("AAudioStreamBuilder_setSamplesPerFrame", &set_count);
    reg("AAudioStreamBuilder_setChannelMask", &set_mask);
    reg("AAudioStreamBuilder_setFormat", &set<&Builder::format>);
    reg("AAudioStreamBuilder_setSharingMode", &set<&Builder::sharing_mode>);
    reg("AAudioStreamBuilder_setDirection", &set<&Builder::direction>);
    reg("AAudioStreamBuilder_setBufferCapacityInFrames", &set<&Builder::capacity>);
    reg("AAudioStreamBuilder_setPerformanceMode", &set<&Builder::performance>);
    reg("AAudioStreamBuilder_setFramesPerDataCallback", &set<&Builder::callback_frames>);
    reg("AAudioStreamBuilder_setDataCallback", &set_data);
    reg("AAudioStreamBuilder_setErrorCallback", &set_error);
    reg("AAudioStreamBuilder_setUsage", &set<&Builder::usage>);
    reg("AAudioStreamBuilder_setContentType", &set<&Builder::content_type>);
    reg("AAudioStreamBuilder_setInputPreset", &set<&Builder::input_preset>);
    reg("AAudioStreamBuilder_setSessionId", &set<&Builder::session>);
    reg("AAudioStreamBuilder_setAllowedCapturePolicy", &set<&Builder::capture_policy>);
    reg("AAudioStreamBuilder_setPrivacySensitive", &set_privacy);
    reg("AAudioStreamBuilder_setSpatializationBehavior", &set<&Builder::spatialization>);
    reg("AAudioStreamBuilder_setIsContentSpatialized", +[](Builder* b, bool v) {
        if (b) b->spatialized = v;
    });
    reg("AAudioStreamBuilder_setPackageName", +[](Builder* b, const char* v) {
        if (b) b->package = v ? v : "";
    });
    reg("AAudioStreamBuilder_setAttributionTag", +[](Builder* b, const char* v) {
        if (b) b->attribution = v ? v : "";
    });
    reg("AAudioStreamBuilder_openStream", &open_stream);

    reg("AAudioStream_close", &close_stream);
    reg("AAudioStream_release", +[](Stream* s) { return s ? s->release() : Null; });
    reg("AAudioStream_requestStart", &request<Started>);
    reg("AAudioStream_requestPause", &request<Paused>);
    reg("AAudioStream_requestFlush", &request<Flushed>);
    reg("AAudioStream_requestStop", &request<Stopped>);
    reg("AAudioStream_waitForStateChange", +[](Stream* s, int32_t state, int32_t* next, int64_t ns) {
        return s ? s->wait(state, next, ns) : Null;
    });
    reg("AAudioStream_getState", +[](Stream* s) { return s ? s->state() : Uninitialized; });
    reg("AAudioStream_read", +[](Stream* s, void* data, int32_t frames, int64_t ns) {
        return s ? s->transfer(true, data, frames, ns) : Null;
    });
    reg("AAudioStream_write", +[](Stream* s, const void* data, int32_t frames, int64_t ns) {
        return s ? s->transfer(false, const_cast<void*>(data), frames, ns) : Null;
    });
    reg("AAudioStream_getSampleRate", &get<&Builder::sample_rate>);
    reg("AAudioStream_getChannelCount", &get<&Builder::channel_count>);
    reg("AAudioStream_getSamplesPerFrame", &get<&Builder::channel_count>);
    reg("AAudioStream_getChannelMask", &get<&Builder::channel_mask>);
    reg("AAudioStream_getFormat", &get<&Builder::format>);
    reg("AAudioStream_getDirection", &get<&Builder::direction>);
    reg("AAudioStream_getHardwareSampleRate", +[](Stream* s) { return s ? s->hardware.rate : 0; });
    reg("AAudioStream_getHardwareChannelCount", +[](Stream* s) { return s ? s->hardware.channels : 0; });
    reg("AAudioStream_getHardwareFormat", &hardware_format);
    reg("AAudioStream_getFramesPerBurst", +[](Stream* s) { return s ? s->burst : 0; });
    reg("AAudioStream_getFramesPerDataCallback", &get<&Builder::callback_frames>);
    reg("AAudioStream_getBufferSizeInFrames", +[](Stream* s) { return s ? s->size() : 0; });
    reg("AAudioStream_setBufferSizeInFrames", +[](Stream* s, int32_t n) {
        return s ? s->set_size(n) : Null;
    });
    reg("AAudioStream_getBufferCapacityInFrames", +[](Stream* s) { return s ? s->capacity : 0; });
    reg("AAudioStream_getFramesWritten", +[](Stream* s) { return s ? s->frames(true) : 0; });
    reg("AAudioStream_getFramesRead", +[](Stream* s) { return s ? s->frames(false) : 0; });
    reg("AAudioStream_getTimestamp", +[](Stream* s, int32_t id, int64_t* pos, int64_t* ns) {
        return s ? s->timestamp(id, pos, ns) : Null;
    });
    reg("AAudioStream_getXRunCount", +[](Stream* s) { return s ? s->xruns() : 0; });
    reg("AAudioStream_getSharingMode", &get<&Builder::sharing_mode>);
    reg("AAudioStream_getPerformanceMode", &get<&Builder::performance>);
    reg("AAudioStream_getDeviceId", &get<&Builder::device_id>);
    reg("AAudioStream_getSessionId", &get<&Builder::session>);
    reg("AAudioStream_getUsage", &get<&Builder::usage>);
    reg("AAudioStream_getContentType", &get<&Builder::content_type>);
    reg("AAudioStream_getInputPreset", &get<&Builder::input_preset>);
    reg("AAudioStream_getAllowedCapturePolicy", &get<&Builder::capture_policy>);
    reg("AAudioStream_getSpatializationBehavior", &get<&Builder::spatialization>);
    reg("AAudioStream_isContentSpatialized", &get<&Builder::spatialized>);
    reg("AAudioStream_isPrivacySensitive", &get<&Builder::privacy>);
    reg("AAudioStream_isMMapUsed", +[](Stream*) { return false; });
}

} // namespace artlet::guest
