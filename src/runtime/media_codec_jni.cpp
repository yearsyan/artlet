#include "runtime/capability_jni.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>

#include "graphics/host_surface_registry.hpp"
#include "media/video_codec.hpp"
#include "runtime/opengl_jni.hpp"

namespace artlet::runtime::art::capabilities {
namespace {
using gfx::HostSurfaceRegistry;
using media::PixelFormat;
using Bytes = std::vector<uint8_t>;

constexpr jint kPlanar = 19, kSemiPlanar = 21, kFlexible = 0x7f420888;
constexpr jint kKey = 1, kConfig = 2, kEos = 4;
constexpr int kSlots = 4;

void error(JNIEnv* e, const char* message, const char* type = "java/lang/IllegalStateException") {
    if (!e->ExceptionCheck()) e->ThrowNew(e->FindClass(type), message);
}

void invalid(JNIEnv* e, const char* message) {
    error(e, message, "java/lang/IllegalArgumentException");
}

std::string utf(JNIEnv* e, jstring value) {
    if (!value) return {};
    const char* chars = e->GetStringUTFChars(value, nullptr);
    if (!chars) return {};
    std::string result(chars);
    e->ReleaseStringUTFChars(value, chars);
    return result;
}

jobject new_map(JNIEnv* e) {
    auto c = e->FindClass("java/util/HashMap");
    return e->NewObject(c, e->GetMethodID(c, "<init>", "()V"));
}

void put(JNIEnv* e, jobject map, const char* key, jobject value) {
    auto c = e->GetObjectClass(map);
    auto id = e->GetMethodID(c, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    e->CallObjectMethod(map, id, e->NewStringUTF(key), value);
}

void put_int(JNIEnv* e, jobject map, const char* key, int value) {
    auto c = e->FindClass("java/lang/Integer");
    auto box = e->GetStaticMethodID(c, "valueOf", "(I)Ljava/lang/Integer;");
    put(e, map, key, e->CallStaticObjectMethod(c, box, value));
}

void put_bytes(JNIEnv* e, jobject map, const char* key, std::span<const uint8_t> data) {
    auto array = e->NewByteArray(static_cast<jsize>(data.size()));
    e->SetByteArrayRegion(array, 0, static_cast<jsize>(data.size()),
                          reinterpret_cast<const jbyte*>(data.data()));
    auto c = e->FindClass("java/nio/ByteBuffer");
    put(e, map, key, e->CallStaticObjectMethod(c, e->GetStaticMethodID(
            c, "wrap", "([B)Ljava/nio/ByteBuffer;"), array));
}

struct Component {
    const char* name;
    const char* mime;
    bool encoder;
    bool hevc;
};

const std::vector<Component>& catalog() {
    static const auto entries = [] {
        std::vector<Component> list;
        const auto& hw = media::hardware();
        if (hw.avc_decode) list.push_back({"OMX.artlet.video.decoder.avc", "video/avc", false, false});
        if (hw.hevc_decode) list.push_back({"OMX.artlet.video.decoder.hevc", "video/hevc", false, true});
        if (hw.avc_encode) list.push_back({"OMX.artlet.video.encoder.avc", "video/avc", true, false});
        if (hw.hevc_encode) list.push_back({"OMX.artlet.video.encoder.hevc", "video/hevc", true, true});
        return list;
    }();
    return entries;
}

const Component* entry(JNIEnv* e, jint index) {
    if (index < 0 || static_cast<size_t>(index) >= catalog().size()) {
        invalid(e, "Invalid codec index");
        return nullptr;
    }
    return &catalog()[index];
}

jint count(JNIEnv*, jclass) { return static_cast<jint>(catalog().size()); }

jint find(JNIEnv* e, jclass, jstring value) {
    auto name = utf(e, value);
    for (size_t i = 0; i < catalog().size(); ++i)
        if (name == catalog()[i].name) return static_cast<jint>(i);
    return -1;
}

jstring codec_name(JNIEnv* e, jclass, jint index) {
    auto* c = entry(e, index);
    return c ? e->NewStringUTF(c->name) : nullptr;
}

jint attributes(JNIEnv* e, jclass, jint index) {
    auto* c = entry(e, index);
    return c ? 8 | 2 | int(c->encoder) : 0;  // hardware accelerated, vendor, encoder
}

jobjectArray types(JNIEnv* e, jclass, jint index) {
    auto* c = entry(e, index);
    return c ? e->NewObjectArray(1, e->FindClass("java/lang/String"), e->NewStringUTF(c->mime)) : nullptr;
}

jobject capabilities(JNIEnv* e, jclass, jint index, jstring mime) {
    auto* c = entry(e, index);
    if (!c || utf(e, mime) != c->mime) {
        invalid(e, "Unsupported codec type");
        return nullptr;
    }
    // Let the framework compute ranges, feature queries, regular codec filtering and
    // isFormatSupported using its own implementation, just as with media_codecs.xml.
    auto level = e->FindClass("android/media/MediaCodecInfo$CodecProfileLevel");
    constexpr int avc_profiles[] = {1, 2, 8}; // Baseline, Main, High
    int n = c->hevc || c->encoder ? 1 : 3;
    auto levels = e->NewObjectArray(n, level, nullptr);
    for (int i = 0; i < n; ++i) {
        auto value = e->NewObject(level, e->GetMethodID(level, "<init>", "()V"));
        e->SetIntField(value, e->GetFieldID(level, "profile", "I"), c->encoder && !c->hevc ? 8 : avc_profiles[i]);
        // AVCLevel52 and HEVCMainTierLevel51 share the same Android constant.
        e->SetIntField(value, e->GetFieldID(level, "level", "I"), 0x10000);
        e->SetObjectArrayElement(levels, i, value);
    }
    constexpr jint formats[] = {kPlanar, kSemiPlanar, kFlexible, 0x7f000789};
    auto colors = e->NewIntArray(c->encoder ? 3 : 4);
    e->SetIntArrayRegion(colors, 0, c->encoder ? 3 : 4, formats);
    auto defaults = new_map(e);
    put(e, defaults, "mime", mime);
    auto limits = new_map(e);
    put(e, limits, "size-range", e->NewStringUTF("64x64-4096x4096"));
    put(e, limits, "alignment", e->NewStringUTF("2x2"));
    put(e, limits, "frame-rate-range", e->NewStringUTF("1-120"));
    put(e, limits, "max-concurrent-instances", e->NewStringUTF("4"));
    auto impl = e->FindClass("android/media/MediaCodecInfo$CodecCapabilities$CodecCapsLegacyImpl");
    if (!impl) return nullptr;
    auto ctor = e->GetMethodID(impl, "<init>",
        "([Landroid/media/MediaCodecInfo$CodecProfileLevel;[IZLjava/util/Map;Ljava/util/Map;)V");
    if (!ctor) return nullptr;
    auto caps = e->NewObject(impl, ctor, levels, colors, c->encoder, defaults, limits);
    if (!caps || e->ExceptionCheck()) return nullptr;
    auto info = e->FindClass("android/media/MediaCodecInfo$CodecCapabilities");
    auto wrap = e->GetMethodID(info, "<init>",
            "(Landroid/media/MediaCodecInfo$CodecCapabilities$CodecCapsIntf;)V");
    return wrap ? e->NewObject(info, wrap, caps) : nullptr;
}

// A legacy getBuffers() view and individual getBuffer() views have independent
// accessible flags. Keep the actual non-moving allocation reachable from *each*
// view, including Java slices that outlive the codec.
struct Slot {
    jobject owner = nullptr;
    uint8_t* ptr = nullptr;
    int capacity = 0;
    bool owned = false;

    void clear(JNIEnv* e) {
        if (owner) e->DeleteGlobalRef(owner);
        *this = {};
    }

    bool allocate(JNIEnv* e, int bytes) {
        if (capacity >= bytes) return true;
        auto c = e->FindClass("java/nio/ByteBuffer");
        auto alloc = e->GetStaticMethodID(c, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
        auto buf = e->CallStaticObjectMethod(c, alloc, bytes);
        if (!buf || e->ExceptionCheck()) return false;
        auto addr = static_cast<uint8_t*>(e->GetDirectBufferAddress(buf));
        if (!addr) return false;
        if (owner) e->DeleteGlobalRef(owner);
        owner = e->NewGlobalRef(buf);
        capacity = bytes;
        ptr = addr;
        return owner != nullptr;
    }

    jobject view(JNIEnv* e, bool input, int size) const {
        auto ref = e->FindClass("java/nio/DirectByteBuffer$MemoryRef");
        auto init = e->GetMethodID(ref, "<init>", "(JLjava/lang/Object;)V");
        if (!init) return nullptr;
        auto memory = e->NewObject(ref, init, reinterpret_cast<jlong>(ptr), owner);
        auto c = e->FindClass("java/nio/DirectByteBuffer");
        auto ctor = e->GetMethodID(c, "<init>", "(ILjava/nio/DirectByteBuffer$MemoryRef;)V");
        if (!ctor) return nullptr;
        auto buf = e->NewObject(c, ctor, capacity, memory);
        if (input) return buf;
        if (size >= 0)
            e->CallObjectMethod(buf, e->GetMethodID(c, "limit", "(I)Ljava/nio/Buffer;"), size);
        return e->CallObjectMethod(buf, e->GetMethodID(c, "asReadOnlyBuffer", "()Ljava/nio/ByteBuffer;"));
    }
};

struct Output {
    Bytes data;
    int64_t pts = 0;
    int flags = 0;
    int width = 0;
    int height = 0;
};

struct Codec {
    explicit Codec(Component c) : component(c) {}
    const Component component;
    std::mutex mutex;
    std::condition_variable changed;
    bool configured = false, running = false, eos = false, format_changed = false;
    bool new_config = false;
    int legacy_output_capacity = 0;
    unsigned generation = 0, rendered = 0;
    media::Format format{};
    int color = kPlanar, input_capacity = 0, out_w = 0, out_h = 0;
    uint64_t surface = 0;
    Bytes config;
    std::unique_ptr<media::Decoder> decoder;
    std::unique_ptr<media::Encoder> encoder;
    std::array<Slot, kSlots> inputs, outputs;
    std::deque<Output> pending;
    std::array<Output, kSlots> ready;

    PixelFormat pixels() const {
        return surface ? PixelFormat::Rgba : color == kSemiPlanar ? PixelFormat::Nv12 : PixelFormat::I420;
    }
    int capacity(bool input) const {
        if (input) return input_capacity;
        if (component.encoder) return std::max(1 << 20, format.width * format.height * 2);
        return out_w * out_h + 2 * ((out_w + 1) / 2) * ((out_h + 1) / 2);
    }

    void reset_queue() {
        ++generation;
        running = eos = format_changed = new_config = false;
        decoder.reset();
        encoder.reset();
        pending.clear();
        ready = {};
        for (auto& slot : inputs) slot.owned = false;
        for (auto& slot : outputs) slot.owned = false;
        changed.notify_all();
    }

    void close(JNIEnv* e) {
        reset_queue();
        for (auto& slot : inputs) slot.clear(e);
        for (auto& slot : outputs) slot.clear(e);
        legacy_output_capacity = 0;
        configured = false;
        config.clear();
        surface = 0;
    }

    template<class Ready>
    bool wait(std::unique_lock<std::mutex>& lock, jlong us, Ready available) {
        auto current = generation;
        auto done = [&] { return current != generation || available(); };
        if (us < 0) changed.wait(lock, done);
        else if (us > 0) changed.wait_for(lock, std::chrono::microseconds(
                std::min<jlong>(us, 86'400'000'000)), done);
        return current == generation && available();
    }
};

std::mutex handles_mutex;
std::unordered_map<jlong, std::shared_ptr<Codec>> handles;
jlong next_handle = 1;

jfieldID context(JNIEnv* e, jobject self) {
    return e->GetFieldID(e->GetObjectClass(self), "mNativeContext", "J");
}

std::shared_ptr<Codec> lookup(JNIEnv* e, jobject self) {
    auto field = context(e, self);
    std::lock_guard lock(handles_mutex);
    auto it = handles.find(e->GetLongField(self, field));
    if (it != handles.end()) return it->second;
    error(e, "Codec released");
    return nullptr;
}

void setup(JNIEnv* e, jobject self, jstring name, jboolean by_type, jboolean encode, jint, jint) {
    auto key = utf(e, name);
    for (const auto& c : catalog()) {
        if (by_type ? (key != c.mime || c.encoder != bool(encode)) : (key != c.name)) continue;
        if (media::trace_enabled()) std::fprintf(stderr, "[media] setup %s\n", c.name);
        auto field = context(e, self);
        std::lock_guard lock(handles_mutex);
        jlong token = next_handle++;
        handles.emplace(token, std::make_shared<Codec>(c));
        e->SetLongField(self, field, token);
        return;
    }
    error(e, "Codec unavailable", "java/io/IOException");
}

void release(JNIEnv* e, jobject self) {
    auto field = context(e, self);
    std::shared_ptr<Codec> c;
    {
        std::lock_guard lock(handles_mutex);
        auto it = handles.find(e->GetLongField(self, field));
        if (it == handles.end()) return;
        c = it->second;
        handles.erase(it);
        e->SetLongField(self, field, 0);
    }
    std::lock_guard lock(c->mutex);
    c->close(e);
}

jstring canonical(JNIEnv* e, jobject self) {
    auto c = lookup(e, self);
    return c ? e->NewStringUTF(c->component.name) : nullptr;
}

jobject own_info(JNIEnv*, jobject) { return nullptr; } // MediaCodec.getCodecInfo uses the catalog.

uint64_t surface_id(JNIEnv* e, jobject surface) {
    if (!surface) return 0;
    auto window = native_window_from_java(e, surface);
    return window ? HostSurfaceRegistry::instance().find_surface_id_by_window(window) : 0;
}

bool read_bytes(JNIEnv* e, jobject buf, Bytes& dst) {
    auto c = e->FindClass("java/nio/ByteBuffer");
    if (!e->IsInstanceOf(buf, c)) return false;
    auto len = e->CallIntMethod(buf, e->GetMethodID(c, "remaining", "()I"));
    if (len < 0 || len > (1 << 20)) return false;
    auto copy = e->CallObjectMethod(buf, e->GetMethodID(c, "duplicate", "()Ljava/nio/ByteBuffer;"));
    auto data = e->NewByteArray(len);
    e->CallObjectMethod(copy, e->GetMethodID(c, "get", "([B)Ljava/nio/ByteBuffer;"), data);
    if (e->ExceptionCheck()) return false;
    dst.resize(len);
    e->GetByteArrayRegion(data, 0, len, reinterpret_cast<jbyte*>(dst.data()));
    return !e->ExceptionCheck();
}

void configure(JNIEnv* e, jobject self, jobjectArray keys, jobjectArray values, jobject surface,
               jobject crypto, jobject descrambler, jint flags) {
    auto c = lookup(e, self);
    if (!c) return;
    if (!keys || !values || e->GetArrayLength(keys) != e->GetArrayLength(values) ||
        crypto || descrambler || flags != int(c->component.encoder) || (surface && flags))
        return invalid(e, "Expected a synchronous, non-secure video format");
    media::Format f{};
    int color = kPlanar, max_size = 0;
    std::string mime;
    Bytes csd[2];
    auto number = e->FindClass("java/lang/Number");
    auto as_int = e->GetMethodID(number, "intValue", "()I");
    auto count = e->GetArrayLength(keys);
    for (int i = 0; i < count; ++i) {
        auto k = static_cast<jstring>(e->GetObjectArrayElement(keys, i));
        auto value = e->GetObjectArrayElement(values, i);
        auto key = utf(e, k);
        if (value && key == "mime" && e->IsInstanceOf(value, e->FindClass("java/lang/String"))) {
            mime = utf(e, static_cast<jstring>(value));
        } else if (value && (key == "csd-0" || key == "csd-1")) {
            if (!read_bytes(e, value, csd[key.back() - '0'])) return invalid(e, "Invalid codec data");
        } else if (value && e->IsInstanceOf(value, number)) {
            int n = e->CallIntMethod(value, as_int);
            if (key == "width") f.width = n;
            if (key == "height") f.height = n;
            if (key == "color-format") color = n;
            if (key == "bitrate") f.bitrate = n;
            if (key == "i-frame-interval") f.key_interval = n < 0 ? 3600 : n;
            if (key == "frame-rate" && n > 0) f.fps = n;
            if (key == "max-input-size") max_size = n;
        }
        e->DeleteLocalRef(k);
        e->DeleteLocalRef(value);
    }
    if (mime != c->component.mime || f.width < 64 || f.height < 64 ||
        f.width > 4096 || f.height > 4096 || f.width * f.height > 4096 * 2304 ||
        ((f.width | f.height) & 1) || max_size > (16 << 20) ||
        (!surface && color != kPlanar && color != kSemiPlanar && color != kFlexible))
        return invalid(e, "Unsupported video format");
    uint64_t id = surface_id(e, surface);
    if (media::trace_enabled())
        std::fprintf(stderr, "[media] configure %s size=%dx%d surface=%llu csd=%zu+%zu\n",
                     c->component.name, f.width, f.height, static_cast<unsigned long long>(id),
                     csd[0].size(), csd[1].size());
    if (surface && !id) return invalid(e, "Unknown output surface");
    std::lock_guard lock(c->mutex);
    if (c->configured) return error(e, "Already configured");
    c->rendered = 0;
    f.hevc = c->component.hevc;
    c->format = f;
    c->color = color;
    c->out_w = f.width;
    c->out_h = f.height;
    c->surface = id;
    c->input_capacity = c->component.encoder ? f.width * f.height * 3 / 2 :
        std::max({max_size, 1 << 20, f.width * f.height * 3 / 4});
    c->config = std::move(csd[0]);
    c->config.insert(c->config.end(), csd[1].begin(), csd[1].end());
    c->configured = true;
}

void run(JNIEnv* e, jobject self, bool flush) {
    auto c = lookup(e, self);
    if (!c) return;
    std::lock_guard lock(c->mutex);
    if (!c->configured || c->running != flush) return error(e, "Invalid codec state");
    c->reset_queue();
    if (c->component.encoder) {
        c->config.clear();
        c->encoder = media::Encoder::open(c->format);
        if (!c->encoder) return error(e, "Hardware encoder unavailable");
    } else {
        c->decoder = media::Decoder::open(c->component.hevc, c->config);
        if (!c->decoder) return error(e, "Hardware decoder unavailable");
    }
    c->running = true;
}

void start(JNIEnv* e, jobject self) { run(e, self, false); }
void flush(JNIEnv* e, jobject self) { run(e, self, true); }

void reset(JNIEnv* e, jobject self) {
    auto c = lookup(e, self);
    if (!c) return;
    std::lock_guard lock(c->mutex);
    c->close(e);
}

void change_surface(JNIEnv* e, jobject self, jobject surface) {
    auto c = lookup(e, self);
    if (!c) return;
    auto id = surface_id(e, surface);
    std::lock_guard lock(c->mutex);
    if (!c->surface || !id) return invalid(e, "Invalid output surface");
    c->surface = id;
}

jobjectArray buffers(JNIEnv* e, jobject self, jboolean input) {
    auto c = lookup(e, self);
    if (!c) return nullptr;
    std::lock_guard lock(c->mutex);
    if (!c->running) {
        error(e, "Codec not running");
        return nullptr;
    }
    auto result = e->NewObjectArray(kSlots, e->FindClass("java/nio/ByteBuffer"), nullptr);
    if (!input && c->surface) return result;
    if (!input) c->legacy_output_capacity = c->capacity(false);
    auto& slots = input ? c->inputs : c->outputs;
    for (int i = 0; i < kSlots; ++i) {
        const int size = input ? c->input_capacity : c->legacy_output_capacity;
        if (!slots[i].allocate(e, size)) return nullptr;
        e->SetObjectArrayElement(result, i, slots[i].view(e, input, -1));
    }
    return result;
}

jobject buffer(JNIEnv* e, jobject self, jboolean input, jint index) {
    auto c = lookup(e, self);
    if (!c) return nullptr;
    std::lock_guard lock(c->mutex);
    auto& slots = input ? c->inputs : c->outputs;
    if (!c->running || index < 0 || index >= kSlots || !slots[index].owned) {
        error(e, "Buffer not dequeued");
        return nullptr;
    }
    if (!input && c->surface) return nullptr;
    return slots[index].view(e, input, input ? -1 : static_cast<int>(c->ready[index].data.size()));
}

int available(const std::array<Slot, kSlots>& slots) {
    for (int i = 0; i < kSlots; ++i) if (!slots[i].owned) return i;
    return -1;
}

jint dequeue_input(JNIEnv* e, jobject self, jlong timeout) {
    auto c = lookup(e, self);
    if (!c) return -1;
    std::unique_lock lock(c->mutex);
    if (!c->running) {
        error(e, "Codec not running");
        return -1;
    }
    if (!c->wait(lock, timeout, [&] {
            return c->eos || (available(c->inputs) >= 0 && c->pending.size() < kSlots);
        }) || c->eos) return -1;
    int index = available(c->inputs);
    auto& slot = c->inputs[index];
    if (!slot.allocate(e, c->input_capacity)) return -1;
    slot.owned = true;
    return index;
}

bool process(Codec& c, std::span<const uint8_t> data, int64_t pts, int flags) {
    if (c.encoder) {
        if (!data.empty()) {
            media::Packet packet;
            auto f = c.format;
            if (!c.encoder->encode(data, c.pixels(), f.width, f.height, f.width, pts, packet))
                return false;
            if (c.config.empty()) {
                if (packet.config.empty()) return false;
                c.config = packet.config;
                c.pending.push_back({std::move(packet.config), 0, kConfig});
                if (media::trace_enabled())
                    std::fprintf(stderr, "[media] encoded backend=%s width=%d height=%d bytes=%zu\n",
                                 c.encoder->name(), f.width, f.height, packet.data.size());
            }
            c.pending.push_back({std::move(packet.data), pts, packet.key ? kKey : 0});
        }
    } else {
        std::vector<media::Picture> frames;
        if ((flags & kConfig) && !data.empty()) {
            // Android also permits SPS and PPS in consecutive codec-config buffers.
            if (!c.new_config) c.config.clear();
            if (c.config.size() + data.size() > (1 << 20)) return false;
            c.config.insert(c.config.end(), data.begin(), data.end());
            c.new_config = true;
        } else if (!data.empty()) {
            if (c.new_config) {
                c.decoder.reset();
                c.decoder = media::Decoder::open(c.component.hevc, c.config);
                if (!c.decoder) return false;
                c.new_config = false;
            }
            if (!c.decoder->decode(data, pts, c.pixels(), frames)) return false;
        }
        if ((flags & kEos) && !c.decoder->decode({}, pts, c.pixels(), frames)) return false;
        for (auto& frame : frames) {
            c.pending.push_back({std::move(frame.pixels), frame.pts_us, 0, frame.width, frame.height});
        }
    }
    if (flags & kEos) {
        c.eos = true;
        c.pending.push_back({{}, pts, kEos});
    }
    return true;
}

void queue_input(JNIEnv* e, jobject self, jint index, jint offset, jint size, jlong pts, jint flags) {
    auto c = lookup(e, self);
    if (!c) return;
    std::lock_guard lock(c->mutex);
    if (!c->running || c->eos || index < 0 || index >= kSlots || !c->inputs[index].owned)
        return error(e, "Buffer not dequeued");
    auto& slot = c->inputs[index];
    if (offset < 0 || size < 0 || offset > slot.capacity - size)
        return invalid(e, "Invalid input range");
    if (!process(*c, {slot.ptr + offset, static_cast<size_t>(size)}, pts, flags)) {
        c->reset_queue();
        return error(e, "Hardware codec failed processing access unit");
    }
    slot.owned = false;
    c->changed.notify_all();
}

jint dequeue_output(JNIEnv* e, jobject self, jobject info, jlong timeout) {
    auto c = lookup(e, self);
    if (!c) return -1;
    std::unique_lock lock(c->mutex);
    if (!c->running || !info) {
        error(e, "Invalid dequeueOutputBuffer");
        return -1;
    }
    if (!c->wait(lock, timeout, [&] { return !c->pending.empty() && available(c->outputs) >= 0; }))
        return -1;
    auto& front = c->pending.front();
    if (!c->format_changed || (front.width &&
            (front.width != c->out_w || front.height != c->out_h))) {
        if (front.width) {
            c->out_w = front.width;
            c->out_h = front.height;
        }
        c->format_changed = true;
        return -2; // INFO_OUTPUT_FORMAT_CHANGED
    }
    if (c->legacy_output_capacity && c->capacity(false) > c->legacy_output_capacity) {
        // Notify getOutputBuffers() users before replacing their backing storage.
        c->legacy_output_capacity = 0;
        return -3; // INFO_OUTPUT_BUFFERS_CHANGED
    }
    int index = available(c->outputs);
    auto& slot = c->outputs[index];
    int size = static_cast<int>(front.data.size());
    if (!c->surface) {
        if (!slot.allocate(e, std::max(size, c->capacity(false)))) return -1;
        if (size) std::memcpy(slot.ptr, front.data.data(), size);
    }
    auto set = e->GetMethodID(e->GetObjectClass(info), "set", "(IIJI)V");
    e->CallVoidMethod(info, set, 0, size, static_cast<jlong>(front.pts), front.flags);
    slot.owned = true;
    c->ready[index] = std::move(front);
    c->pending.pop_front();
    c->changed.notify_all();
    return index;
}

void release_output(JNIEnv* e, jobject self, jint index, jboolean render, jboolean timed, jlong ns) {
    auto c = lookup(e, self);
    if (!c) return;
    std::unique_lock lock(c->mutex);
    if (!c->running || index < 0 || index >= kSlots || !c->outputs[index].owned)
        return error(e, "Output not dequeued");
    c->outputs[index].owned = false;
    auto out = std::move(c->ready[index]);
    c->changed.notify_all();
    if (!render || !c->surface || !out.width || out.data.empty()) return;
    auto surface = c->surface;
    auto frame = ++c->rendered;
    lock.unlock(); // SurfaceTexture callbacks may synchronously re-enter the codec.
    const int64_t timestamp = timed ? ns : static_cast<int64_t>(uint64_t(out.pts) * 1000);
    const bool ok = HostSurfaceRegistry::instance().publish_rgba(
        surface, out.data.data(), out.width, out.height, out.width * 4, timestamp);
    if (media::trace_enabled() && (frame == 1 || frame % 60 == 0 || !ok))
        std::fprintf(stderr, "[media] surface frame=%u size=%dx%d published=%d pts=%lld\n",
                     frame, out.width, out.height, ok, static_cast<long long>(out.pts));
}

jobject get_format(JNIEnv* e, jobject self, jboolean input) {
    auto c = lookup(e, self);
    if (!c) return nullptr;
    std::lock_guard lock(c->mutex);
    if (!c->configured) {
        error(e, "Codec not configured");
        return nullptr;
    }
    auto map = new_map(e);
    const bool raw = c->component.encoder == bool(input);
    auto w = input ? c->format.width : c->out_w;
    auto h = input ? c->format.height : c->out_h;
    put(e, map, "mime", e->NewStringUTF(raw ? "video/raw" : c->component.mime));
    put_int(e, map, "width", w);
    put_int(e, map, "height", h);
    if (input) put_int(e, map, "max-input-size", c->input_capacity);
    if (raw) {
        put_int(e, map, "color-format", c->surface ? 0x7f000789 : c->color);
        put_int(e, map, "stride", w);
        put_int(e, map, "slice-height", h);
        put_int(e, map, "crop-left", 0);
        put_int(e, map, "crop-top", 0);
        put_int(e, map, "crop-right", w - 1);
        put_int(e, map, "crop-bottom", h - 1);
    } else if (!c->config.empty()) {
        std::span<const uint8_t> bytes(c->config);
        size_t split = bytes.size();
        if (!c->component.hevc) {
            for (size_t i = 1; i + 4 < bytes.size(); ++i) {
                if (!bytes[i] && !bytes[i+1] && !bytes[i+2] && bytes[i+3] == 1 &&
                    (bytes[i+4] & 31) == 8) { split = i; break; }
            }
        }
        put_bytes(e, map, "csd-0", bytes.first(split));
        if (split < bytes.size()) put_bytes(e, map, "csd-1", bytes.subspan(split));
    }
    return map;
}

jobject output_format(JNIEnv* e, jobject self, jint) { return get_format(e, self, false); }

jobject image(JNIEnv*, jobject, jboolean, jint) {
    // Only linear byte buffers and decoder surfaces are exposed.
    return nullptr;
}

void scaling(JNIEnv* e, jobject, jint mode) {
    if (mode != 1 && mode != 2) invalid(e, "Unknown video scaling mode");
}

void callback(JNIEnv* e, jobject, jobject cb) {
    if (cb) error(e, "Use synchronous dequeue", "java/lang/UnsupportedOperationException");
}

}  // namespace

bool register_video_codecs(JNIEnv* e, std::string* message) {
    const JNINativeMethod list[] = {
        method("native_getCodecCount", "()I", count),
        method("getCodecName", "(I)Ljava/lang/String;", codec_name),
        method("getCanonicalName", "(I)Ljava/lang/String;", codec_name),
        method("getSupportedTypes", "(I)[Ljava/lang/String;", types),
        method("findCodecByName", "(Ljava/lang/String;)I", find),
        method("getAttributes", "(I)I", attributes),
        method("getCodecCapabilities", "(ILjava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;",
               capabilities),
    };
    const JNINativeMethod codec[] = {
        method("native_setup", "(Ljava/lang/String;ZZII)V", setup),
        method("getCanonicalName", "()Ljava/lang/String;", canonical),
        method("getOwnCodecInfo", "()Landroid/media/MediaCodecInfo;", own_info),
        method("native_configure", "([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;"
               "Landroid/media/MediaCrypto;Landroid/os/IHwBinder;I)V", configure),
        method("native_start", "()V", start),
        method("native_flush", "()V", flush),
        method("native_stop", "()V", reset),
        method("native_reset", "()V", reset),
        method("native_release", "()V", release),
        method("native_finalize", "()V", release),
        method("getBuffer", "(ZI)Ljava/nio/ByteBuffer;", buffer),
        method("getImage", "(ZI)Landroid/media/Image;", image),
        method("getBuffers", "(Z)[Ljava/nio/ByteBuffer;", buffers),
        method("native_dequeueInputBuffer", "(J)I", dequeue_input),
        method("native_queueInputBuffer", "(IIIJI)V", queue_input),
        method("native_dequeueOutputBuffer", "(Landroid/media/MediaCodec$BufferInfo;J)I", dequeue_output),
        method("releaseOutputBuffer", "(IZZJ)V", release_output),
        method("native_setSurface", "(Landroid/view/Surface;)V", change_surface),
        method("native_setCallback", "(Landroid/media/MediaCodec$Callback;)V", callback),
        method("setVideoScalingMode", "(I)V", scaling),
        method("getFormatNative", "(Z)Ljava/util/Map;", get_format),
        method("getOutputFormatNative", "(I)Ljava/util/Map;", output_format),
    };
    return install(e, message, "android/media/MediaCodecList", list) &&
           install(e, message, "android/media/MediaCodec", codec);
}

}  // namespace artlet::runtime::art::capabilities
