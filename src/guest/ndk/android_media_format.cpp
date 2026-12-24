#include "guest/ndk/android_media_format.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include <sstream>
#include <type_traits>

namespace artlet::guest {
namespace {
using namespace ndk_media;

Format* create_format() { return new Format; }
int32_t delete_format(Format* f) { delete f; return ok; }
void clear_format(Format* f) { if (f) f->items.clear(); }
int32_t copy_format(Format* dst, const Format* src) {
    if (!dst || !src) return invalid_parameter;
    if (dst != src) dst->items = src->items;
    return ok;
}

template<class T>
T* find(Format* f, const char* key) {
    if (!f || !key) return nullptr;
    auto i = f->items.find(key);
    return i == f->items.end() ? nullptr : std::get_if<T>(&i->second);
}

template<class T>
bool get(Format* f, const char* key, T* out) {
    auto* p = find<T>(f, key);
    if (!p || !out) return false;
    *out = *p;
    return true;
}

template<class T>
void set(Format* f, const char* key, T value) {
    if (f && key) f->items.insert_or_assign(key, std::move(value));
}

void set_string(Format* f, const char* key, const char* value) {
    if (value) set(f, key, std::string(value));
}

bool get_string(Format* f, const char* key, const char** out) {
    auto* p = find<std::string>(f, key);
    if (!p || !out) return false;
    *out = p->c_str();
    return true;
}

void set_buffer(Format* f, const char* key, const void* data, size_t size) {
    auto* p = static_cast<const uint8_t*>(data);
    if (!f || !key || (!p && size)) return;
    set(f, key, size ? Bytes(p, p + size) : Bytes{});
}

bool get_buffer(Format* f, const char* key, void** out, size_t* size) {
    auto* p = find<Bytes>(f, key);
    if (!p || !out || !size) return false;
    *out = p->data();
    *size = p->size();
    return true;
}

void set_rect(Format* f, const char* key, int32_t l, int32_t t, int32_t r, int32_t b) {
    set(f, key, Rect{l, t, r, b});
}

bool get_rect(Format* f, const char* key, int32_t* l, int32_t* t, int32_t* r, int32_t* b) {
    auto* p = find<Rect>(f, key);
    if (!p || !l || !t || !r || !b) return false;
    *l = p->left;
    *t = p->top;
    *r = p->right;
    *b = p->bottom;
    return true;
}

const char* describe(Format* f) {
    if (!f) return nullptr;
    std::ostringstream out;
    bool first = true;
    for (const auto& [key, value] : f->items) {
        if (!first) out << ", ";
        first = false;
        out << key << ": ";
        std::visit([&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, Bytes>) out << "data(" << v.size() << ")";
            else if constexpr (std::is_same_v<T, Rect>)
                out << v.left << ", " << v.top << ", " << v.right << ", " << v.bottom;
            else out << v;
        }, value);
    }
    f->text = out.str();
    return f->text.c_str();
}

// The NDK exports each key as a const char* variable. Relocations and dlsym
// both need the address of the pointer, not the address of its first byte.
struct Key { const char* symbol; const char* name; };
Key keys[] = {
    {"AMEDIAFORMAT_KEY_AAC_PROFILE", "aac-profile"},
    {"AMEDIAFORMAT_KEY_BIT_RATE", "bitrate"},
    {"AMEDIAFORMAT_KEY_BITRATE_MODE", "bitrate-mode"},
    {"AMEDIAFORMAT_KEY_CHANNEL_COUNT", "channel-count"},
    {"AMEDIAFORMAT_KEY_COLOR_FORMAT", "color-format"},
    {"AMEDIAFORMAT_KEY_COLOR_RANGE", "color-range"},
    {"AMEDIAFORMAT_KEY_COLOR_STANDARD", "color-standard"},
    {"AMEDIAFORMAT_KEY_COLOR_TRANSFER", "color-transfer"},
    {"AMEDIAFORMAT_KEY_CSD_0", "csd-0"},
    {"AMEDIAFORMAT_KEY_CSD_1", "csd-1"},
    {"AMEDIAFORMAT_KEY_CSD_2", "csd-2"},
    {"AMEDIAFORMAT_KEY_DURATION", "durationUs"},
    {"AMEDIAFORMAT_KEY_ENCODER_DELAY", "encoder-delay"},
    {"AMEDIAFORMAT_KEY_FRAME_RATE", "frame-rate"},
    {"AMEDIAFORMAT_KEY_HEIGHT", "height"},
    {"AMEDIAFORMAT_KEY_I_FRAME_INTERVAL", "i-frame-interval"},
    {"AMEDIAFORMAT_KEY_IS_ADTS", "is-adts"},
    {"AMEDIAFORMAT_KEY_LANGUAGE", "language"},
    {"AMEDIAFORMAT_KEY_LATENCY", "latency"},
    {"AMEDIAFORMAT_KEY_LEVEL", "level"},
    {"AMEDIAFORMAT_KEY_MAX_HEIGHT", "max-height"},
    {"AMEDIAFORMAT_KEY_MAX_INPUT_SIZE", "max-input-size"},
    {"AMEDIAFORMAT_KEY_MAX_WIDTH", "max-width"},
    {"AMEDIAFORMAT_KEY_MIME", "mime"},
    {"AMEDIAFORMAT_KEY_PCM_ENCODING", "pcm-encoding"},
    {"AMEDIAFORMAT_KEY_PRIORITY", "priority"},
    {"AMEDIAFORMAT_KEY_PROFILE", "profile"},
    {"AMEDIAFORMAT_KEY_ROTATION", "rotation-degrees"},
    {"AMEDIAFORMAT_KEY_SAMPLE_RATE", "sample-rate"},
    {"AMEDIAFORMAT_KEY_SLICE_HEIGHT", "slice-height"},
    {"AMEDIAFORMAT_KEY_STRIDE", "stride"},
    {"AMEDIAFORMAT_KEY_TEMPORAL_LAYERING", "ts-schema"},
    {"AMEDIAFORMAT_KEY_WIDTH", "width"},
};
} // namespace

void register_ndk_media_format_symbols(const std::function<void(const char*, void*)>& add,
                                       const std::function<void(const char*, void*)>& data) {
    for (auto& k : keys) data(k.symbol, &k.name);
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
    reg("AMediaFormat_new", create_format);
    reg("AMediaFormat_delete", delete_format);
    reg("AMediaFormat_clear", clear_format);
    reg("AMediaFormat_copy", copy_format);
    reg("AMediaFormat_toString", describe);
    reg("AMediaFormat_getInt32", get<int32_t>);
    reg("AMediaFormat_getInt64", get<int64_t>);
    reg("AMediaFormat_getSize", get<size_t>);
    reg("AMediaFormat_getFloat", get<float>);
    reg("AMediaFormat_getDouble", get<double>);
    reg("AMediaFormat_getString", get_string);
    reg("AMediaFormat_getBuffer", get_buffer);
    reg("AMediaFormat_getRect", get_rect);
    reg("AMediaFormat_setInt32", set<int32_t>);
    reg("AMediaFormat_setInt64", set<int64_t>);
    reg("AMediaFormat_setSize", set<size_t>);
    reg("AMediaFormat_setFloat", set<float>);
    reg("AMediaFormat_setDouble", set<double>);
    reg("AMediaFormat_setString", set_string);
    reg("AMediaFormat_setBuffer", set_buffer);
    reg("AMediaFormat_setRect", set_rect);
}

} // namespace artlet::guest
