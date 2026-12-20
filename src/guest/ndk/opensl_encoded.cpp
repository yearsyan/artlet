#include "guest/ndk/opensl.hpp"

#include <cstring>
#include <utility>

namespace artlet::guest::sl {
namespace {
struct Item { uint32_t key, size; };

uint32_t frame_length(const uint8_t* p, uint32_t size) {
    if (size < 7 || p[0] != 0xff || (p[1] & 0xf6) != 0xf0) return 0;
    uint32_t bytes = ((p[3] & 3u) << 11) | (p[4] << 3) | (p[5] >> 5);
    return bytes > ((p[1] & 1) ? 7u : 9u) && bytes <= size ? bytes : 0;
}

Result enqueue(Handle self, uintptr_t context, const uint8_t* data, uint32_t size,
               const Item* item, uint32_t length) {
    if (length && (!item || length != sizeof(Item) || item->key != 1 || item->size)) return Invalid;
    if (length ? (data || size) : (!data || !size)) return Invalid;
    // Each buffer must contain whole ADTS frames. The application owns the
    // storage until the processed callback, exactly like a PCM buffer queue.
    for (uint32_t offset = 0; offset < size;) {
        auto n = frame_length(data + offset, size - offset);
        if (!n) return Corrupt;
        offset += n;
    }
    auto& a = *self->owner;
    Lock lock(a.mutex);
    auto& q = *a.media->encoded;
    if (a.closing || a.lost) return Lost;
    if (q.eos) return Precondition;
    if (q.packets.size() >= q.capacity) return Insufficient;
    try {
        q.packets.push_back({context, data, size});
    } catch (const std::bad_alloc&) {
        return NoMemory;
    }
    q.eos = length != 0;
    a.cv.notify_one();
    return Ok;
}

Result clear(Handle self) {
    auto& a = *self->owner;
    Lock lock(a.mutex);
    auto& m = *a.media;
    auto& q = *m.encoded;
    auto before = a.fill();
    q.packets.clear();
    q.index = 0;
    q.eos = false;
    q.need_input = true;
    m.decoder.reset();
    m.available = 0;
    m.eof = m.ready = false;
    a.seek(0);
    a.changed_fill(before);
    return Ok;
}

Result subscribe(Handle self, uintptr_t pc, uintptr_t context) {
    Callback cb{pc, context, self, pc ? dl::retain(pc) : dl::Lease{}};
    auto& a = *self->owner;
    Lock lock(a.mutex);
    if (a.closing || a.state != Stopped) return Precondition;
    std::swap(a.media->encoded->callback, cb);
    return Ok;
}

constexpr const char* keys[] = {
    "AndroidPcmFormatNumChannels", "AndroidPcmFormatSampleRate", "AndroidPcmFormatBitsPerSample",
    "AndroidPcmFormatContainerSize", "AndroidPcmFormatChannelMask", "AndroidPcmFormatEndianness"
};

struct Info { uint32_t size, encoding; char language[16]; uint8_t data[1]; };
static_assert(sizeof(Info) == 28);

template<bool Key>
Result info_size(Handle, uint32_t i, uint32_t* size) {
    if (!size || i >= std::size(keys)) return Invalid;
    *size = uint32_t(sizeof(Info) + (Key ? std::strlen(keys[i]) + 1 : sizeof(uint32_t)));
    return Ok;
}

template<bool Key>
Result info(Handle h, uint32_t i, uint32_t size, Info* item) {
    uint32_t required;
    if (!item || info_size<Key>(h, i, &required) || size < required) return Invalid;
    std::memset(item, 0, required);
    item->size = required - sizeof(Info);
    item->encoding = Key ? 0x1d : 1; // UTF-8 key, binary SLuint32 value
    std::memcpy(item->language, "en", 3);
    auto* dst = reinterpret_cast<uint8_t*>(item) + offsetof(Info, data);
    if constexpr (Key) {
        std::memcpy(dst, keys[i], item->size);
    } else {
        const auto& pcm = h->owner->media->sink;
        const uint32_t values[] = {pcm.channels, pcm.milli_hz / 1000, pcm.bits,
                                   pcm.container, pcm.mask, pcm.endianness};
        std::memcpy(dst, &values[i], sizeof(uint32_t));
    }
    return Ok;
}
} // namespace

// Process one complete frame before returning its input buffer to the app.
// The application may immediately overwrite that buffer in the callback.
Result feed_encoded(AudioObject& a, Lock& lock) {
    auto& m = *a.media;
    auto& q = *m.encoded;
    try {
        if (q.need_input) {
            if (q.packets.empty()) {
                a.cv.wait(lock);
                return Ok;
            }
            if (!m.decoder) {
                m.decoder = audio::Decoder::adts(a.hz, a.channels, a.format);
                if (!m.decoder) return Content;
                m.pcm.resize(4096 * a.device_bytes);
            }
            auto& b = q.packets.front();
            const auto* ptr = b.data ? b.data + b.used : nullptr;
            uint32_t bytes = ptr ? frame_length(ptr, b.size - b.used) : 0;
            if ((ptr && !bytes) || !m.decoder->push(ptr, int(bytes))) return Corrupt;
            b.used += bytes;
            q.need_input = false;
            if (b.used == b.size) {
                auto done = b;
                q.packets.pop_front();
                ++q.index;
                if (q.mask && q.callback.pc) {
                    auto cb = q.callback;
                    uint32_t processed[] = {3, 4, 1}; // ITEMKEY_BUFFERQUEUEEVENT, PROCESSED
                    lock.unlock();
                    a.dispatch->invoke(cb.pc, {uintptr_t(cb.handle), cb.context, done.context,
                            uintptr_t(done.data), done.size, done.used, uintptr_t(processed),
                            sizeof(processed)}, 8);
                    cb = {};
                    lock.lock();
                    if (a.closing || !m.decoder) return Ok;
                }
            }
        }
        int n = m.decoder->read(m.pcm.data(), 4096);
        if (n == audio::Decoder::NeedInput) {
            q.need_input = true;
            return Ok;
        }
        if (n < 0) return Corrupt;
        m.available = uint32_t(n);
        m.offset = 0;
        m.eof = !n;
        return Ok;
    } catch (const std::bad_alloc&) {
        return NoMemory;
    }
}

void install_encoded(Dispatch& dispatch, const AudioMethod& method) {
    auto token = [&](auto fn) { return method(reinterpret_cast<void*>(fn)); };
    auto& q = dispatch.tables[Compressed];
    q[0] = token(&subscribe);
    q[1] = token(&clear);
    q[2] = token(&enqueue);
    q[3] = token(+[](Handle s, uint32_t* state) {
        if (!state) return Invalid;
        Lock lock(s->owner->mutex);
        auto& queue = *s->owner->media->encoded;
        state[0] = uint32_t(queue.packets.size());
        state[1] = queue.index;
        return Ok;
    });
    q[4] = token(+[](Handle s, uint32_t mask) {
        if (mask > 1) return Invalid;
        Lock lock(s->owner->mutex);
        s->owner->media->encoded->mask = mask;
        return Ok;
    });
    q[5] = token(+[](Handle s, uint32_t* mask) {
        if (!mask) return Invalid;
        Lock lock(s->owner->mutex);
        *mask = s->owner->media->encoded->mask;
        return Ok;
    });

    auto& meta = dispatch.tables[Metadata];
    meta[0] = token(+[](Handle, uint32_t* count) {
        if (!count) return Invalid;
        *count = std::size(keys);
        return Ok;
    });
    meta[1] = token(&info_size<true>);
    meta[2] = token(&info<true>);
    meta[3] = token(&info_size<false>);
    meta[4] = token(&info<false>);
}
} // namespace artlet::guest::sl
