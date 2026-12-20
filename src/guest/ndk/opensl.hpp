#pragma once

#include "media/audio_decoder.hpp"
#include "guest/libdl.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace artlet::guest::sl {

// LP64 SLES ABI. The host cannot include the Bionic headers directly.
using Result = uint32_t;
constexpr Result Ok = 0, Precondition = 1, Invalid = 2, NoMemory = 3, Resource = 4,
                 Lost = 5, Io = 6, Insufficient = 7, Corrupt = 8, Content = 9, NotFound = 10,
                 Denied = 11, Unsupported = 12, Internal = 13;
constexpr uint32_t Stopped = 1, Paused = 2, Running = 3, Unknown = UINT32_MAX;
enum class Kind : uint32_t { Engine = 0x1001, Player = 0x1004, Recorder = 0x1005, Mix = 0x1009 };
enum Id : unsigned {
    Object, Engine, Mix, Play, Record, Queue, Simple, Config, Volume, MuteSolo, Rate,
    Prefetch, Dynamic, Seek, Metadata, Compressed, Count
};
struct Uuid {
    uint32_t low;
    uint16_t mid, high, sequence;
    uint8_t node[6] = {0, 2, 0xa5, 0xd5, 0xc5, 0x1b};
};
static_assert(sizeof(Uuid) == 16);
using Iid = const Uuid*;
Id identify(Iid iid);
Iid identifier(Id id);
void export_ids(const std::function<void(const char*, void*)>& data);
const std::string& sdk_extension();

struct Dispatch {
    uintptr_t tables[Count][15]{};
    AudioInvoke invoke;
};
struct AudioObject;
struct Interface {
    const uintptr_t* vtable;
    AudioObject* owner;
};
using Handle = Interface*;
struct Callback {
    uintptr_t pc = 0, context = 0;
    Handle handle = nullptr;
    dl::Lease lease;
    void send(const AudioInvoke& invoke, uint32_t event = 0) const {
        if (pc) invoke(pc, {uintptr_t(handle), context, event}, event ? 3 : 2);
    }
};

constexpr uint32_t UriLocator = 1, FdLocator = 0x800007bc, SimpleLocator = 0x800007bd;
constexpr uint32_t CompressedLocator = 0x800007be;
struct Locator { uint32_t type, count; };
struct Pcm { uint32_t type, channels, milli_hz, bits, container, mask, endianness; };
struct Data { const Locator* locator; const Pcm* pcm; };
struct Buffer {
    uint8_t* data; // Only retained for PCM sink buffers, until callback or Clear.
    uint32_t frames;
    uint32_t offset = 0;
};

// The Java object owns no native pointers. A caller may keep a Java reference
// after the OpenSL object is gone, in which case the route is disconnected.
struct Routing {
    void* ref = nullptr;
    void active(bool running);
    void release();
    ~Routing() { release(); }
};

struct EncodedBuffer {
    uintptr_t context;
    const uint8_t* data;
    uint32_t size, used = 0;
};
struct EncodedQueue {
    uint32_t capacity = 0, index = 0, mask = 1;
    bool eos = false, need_input = true;
    Callback callback;
    std::deque<EncodedBuffer> packets;
};

// The worker alone touches the codec and its current PCM block. Public API
// calls post seek requests under AudioObject::mutex, including during HTTP I/O.
struct Media {
    ~Media();
    int fd = -1;
    int64_t start = 0, length = -1;
    std::string url;
    bool decode_only = false;
    std::unique_ptr<EncodedQueue> encoded;
    Pcm sink{};
    std::unique_ptr<audio::Decoder> decoder;
    std::vector<uint8_t> pcm;
    uint32_t offset = 0, available = 0;
    bool eof = false;
    Result read(const AudioObject& a, uint32_t seek);

    uint32_t duration = Unknown, seek_to = Unknown, loop = 0;
    bool ready = false, ended = false;
};

struct AudioObject {
    explicit AudioObject(Kind k, std::shared_ptr<const Dispatch> d);
    const Kind kind;
    const std::shared_ptr<const Dispatch> dispatch;
    Interface handles[Count];
    uint32_t enabled = 0;
    bool realized = false;
    int32_t priority = 0;
    uint32_t preemptable = 0;
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<int> refs{1};
    void release() { if (--refs == 0) delete this; }
    uint32_t stream_type = 3, preset = 1, performance = 1;
    Routing routing;

    // Format and queue topology are fixed before Realize.
    uint32_t capacity = 0, hz = 0, channels = 0, frame_bytes = 0, device_bytes = 0;
    audio::Format format = audio::Format::S16;
    bool packed = false;
    std::unique_ptr<Media> media;
    std::unique_ptr<audio::Output> output;
    std::unique_ptr<audio::Input> input;
    std::vector<uint8_t> scratch;
    std::deque<Buffer> buffers;
    uint64_t pending = 0, position = 0, generation = 0;
    uint32_t index = 0, state = Stopped;
    uint32_t mask = 0, marker = Unknown, period = 1000, limit = 0;
    uint32_t prefetch_mask = 0, prefetch_events = 0;
    uint16_t fill_period = 100;
    int16_t volume = 0, pan = 0, speed = 1000;
    uint32_t mute = 0, stereo = 0, muted_channels = 0, solo_channels = 0;
    Callback queue_callback, head_callback, prefetch_callback;
    bool closing = false, lost = false, moving = false, recording = false;
    std::thread worker;

    bool recorder() const { return kind == Kind::Recorder; }
    uint32_t millis() const { return uint32_t(position * 1000 / hz); }
    bool decode_only() const { return media && media->decode_only; }
    uint16_t fill() const {
        if (media) return media->ready && !lost ? 1000 : 0;
        return uint16_t(buffers.size() * 1000 / capacity);
    }
    Result configure_media(const Data& source, const Data* sink);
    void seek(uint32_t ms);
    void changed_fill(uint16_t before);
    void enable(bool running);
    void update_gain();
    Result configure(const Data& queue);
    Result open();
    void run();
};

using Lock = std::unique_lock<std::mutex>;
void install_configuration(Dispatch& dispatch, const AudioMethod& method);
int fetch_audio(const std::string& url);
void install_encoded(Dispatch& dispatch, const AudioMethod& method);
Result feed_encoded(AudioObject& a, Lock& lock);
void install_seek(Dispatch& dispatch, const AudioMethod& method);
void install_stream(Dispatch& dispatch, const AudioMethod& method);

} // namespace artlet::guest::sl
