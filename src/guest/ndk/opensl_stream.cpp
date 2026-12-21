#include "guest/ndk/opensl.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <utility>

namespace artlet::guest::sl {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr uint32_t Chunk = 4096;
constexpr uint32_t EndOrLimit = 1, AtMarker = 2, NewPosition = 4, Moving = 8,
                   Stalled = 16, Full = 32;
constexpr uint32_t QueueLocator = 6;

template<class T>
void attenuate(uint8_t* sample, float gain) {
    T value;
    std::memcpy(&value, sample, sizeof(value));
    value = T(double(value) * gain);
    std::memcpy(sample, &value, sizeof(value));
}

// Never modify an application's playback buffer. Keep the simple interleaved
// path zero-copy up to SDL unless a channel operation or PCM24 conversion is needed.
bool submit(AudioObject& a, const uint8_t* data, uint32_t frames) {
    if (!a.output) return true;
    const uint32_t bytes = frames * a.device_bytes;
    bool scale = a.muted_channels || a.solo_channels || (a.stereo && a.pan);
    if (!a.packed && !scale) return a.output->put(data, int(bytes));
    a.scratch.resize(bytes);
    auto* samples = a.scratch.data();
    if (a.packed) audio::unpack24(samples, data, size_t(frames) * a.channels);
    else std::memcpy(samples, data, bytes);
    if (scale) {
        auto width = a.device_bytes / a.channels;
        for (uint32_t ch = 0; ch < a.channels; ++ch) {
            float factor = 1;
            if (a.stereo && a.channels == 2)
                factor -= float(std::max(0, ch ? -int(a.pan) : int(a.pan))) / 1000;
            if ((a.muted_channels & (1u << ch)) ||
                (a.solo_channels && !(a.solo_channels & (1u << ch)))) factor = 0;
            if (factor == 1) continue;
            for (uint32_t i = 0; i < frames; ++i) {
                auto* p = samples + i * a.device_bytes + ch * width;
                switch (a.format) {
                    case audio::Format::U8: *p = uint8_t(128 + (int(*p) - 128) * factor); break;
                    case audio::Format::S16: attenuate<int16_t>(p, factor); break;
                    case audio::Format::S32: attenuate<int32_t>(p, factor); break;
                    case audio::Format::Float: attenuate<float>(p, factor); break;
                }
            }
        }
    }
    return a.output->put(samples, int(bytes));
}

// Called under the stream lock. Return true after any unlocked operation so
// the worker rechecks lifetime, state and pending callbacks before proceeding.
bool pump_media(AudioObject& a, Lock& lock) {
    auto& m = *a.media;
    if (m.seek_to != Unknown || (!m.available && !m.eof)) {
        auto requested = std::exchange(m.seek_to, Unknown);
        Result result;
        if (m.encoded) {
            result = feed_encoded(a, lock);
            if (!result && (a.closing || m.encoded->need_input || !m.decoder)) return true;
        } else {
            lock.unlock();
            result = m.read(a, requested);
            lock.lock();
        }
        if (a.closing || m.seek_to != Unknown) return true;
        if (result || (!m.ready && m.eof && requested == Unknown)) {
            if (std::getenv("ARTLET_TRACE_AUDIO"))
                std::fprintf(stderr, "[Artlet][OpenSL] prefetch failed result=%u\n",
                             result ? result : Corrupt);
            a.lost = true;
            a.state = Stopped;
            a.enable(false);
            // Android signals failure by delivering both prefetch events
            // together with UNDERFLOW and a fill level of zero.
            a.prefetch_events |= 3u & a.prefetch_mask;
        } else if (!m.ready) {
            m.duration = m.decoder->duration_ms();
            m.ready = true;
            a.changed_fill(0);
        }
        return true;
    }
    if (a.state != Running) return false;
    if (m.eof && (m.decode_only ? a.buffers.empty() || !a.buffers.front().offset : !a.pending)) {
        if (m.loop && a.position) {
            a.seek(0);
            return true;
        }
        m.ended = true;
        a.state = Paused;
        a.moving = false;
        a.enable(false);
        if ((a.mask & EndOrLimit) && a.head_callback.pc) {
            auto cb = a.head_callback;
            lock.unlock();
            cb.send(a.dispatch->invoke, EndOrLimit);
            cb = {};
            lock.lock();
        }
        return true;
    }
    if (!m.decode_only && m.available && a.pending < a.hz / 8) {
        try {
            a.buffers.push_back({nullptr, m.available});
            if (!submit(a, m.pcm.data(), m.available)) {
                a.buffers.pop_back();
                a.lost = true;
            } else {
                a.pending += m.available;
                m.available = 0;
            }
        } catch (const std::bad_alloc&) {
            a.lost = true;
        }
        if (a.lost) {
            a.state = Stopped;
            a.enable(false);
        }
        return true;
    }
    return false;
}

Result enqueue(Handle self, void* data, uint32_t size) {
    if (!data || !size) return Invalid;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    if (a.closing || a.lost) return Lost;
    if (a.buffers.size() >= a.capacity) return Insufficient;
    if (size % a.frame_bytes) return Invalid;
    uint32_t frames = size / a.frame_bytes;
    if (frames > INT32_MAX / a.device_bytes || a.pending + frames > INT32_MAX / a.device_bytes)
        return Insufficient;
    const auto before = a.fill();
    auto* bytes = static_cast<uint8_t*>(data);
    try {
        a.buffers.push_back({a.recorder() || a.decode_only() ? bytes : nullptr, frames});
    } catch (const std::bad_alloc&) {
        return NoMemory;
    }
    if (!a.recorder() && !a.decode_only()) {
        try {
            if (!submit(a, bytes, frames)) {
                a.buffers.pop_back();
                return Resource;
            }
        } catch (const std::bad_alloc&) {
            a.buffers.pop_back();
            return NoMemory;
        }
    }
    a.pending += frames;
    a.changed_fill(before);
    a.cv.notify_one();
    return Ok;
}

Result clear(Handle self) {
    auto& a = *self->owner;
    Lock lock(a.mutex);
    const auto before = a.fill();
    if (a.output) a.output->clear();
    if (a.input) {
        a.input->record(false);
        a.input->clear();
        a.recording = false;
    }
    a.buffers.clear();
    a.pending = 0;
    a.index = 0;
    a.moving = false;
    a.changed_fill(before);
    ++a.generation;
    a.cv.notify_one();
    return Ok;
}

Result queue_state(Handle self, uint32_t* out) {
    if (!out) return Invalid;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    out[0] = uint32_t(a.buffers.size());
    out[1] = a.index;
    return Ok;
}

template<Callback AudioObject::*Slot>
Result subscribe(Handle self, uintptr_t pc, uintptr_t context) {
    auto& a = *self->owner;
    // The last lease can run guest ELF finalizers. Exchange registrations
    // while locked but acquire and drop all such references outside the lock.
    Callback cb{pc, context, self, pc ? dl::retain(pc) : dl::Lease{}};
    Lock lock(a.mutex);
    if (a.closing) return Precondition;
    if constexpr (Slot == &AudioObject::queue_callback)
        if (a.state != Stopped) return Precondition;
    std::swap(a.*Slot, cb);
    return Ok;
}

Result set_state(Handle self, uint32_t state) {
    if (state < Stopped || state > Running) return Invalid;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    if (a.closing || a.lost) return Lost;
    if (a.state == state) return Ok;
    if (a.media) {
        if (a.media->encoded && a.media->ended && state == Running) return Precondition;
        if (state == Stopped || (state == Running && a.media->ended)) a.seek(0);
    } else if (state == Stopped || a.state == Stopped) a.position = 0;
    a.moving = false;
    a.state = state;
    ++a.generation;
    a.enable(state == Running);
    a.cv.notify_one();
    return Ok;
}

template<auto Field>
using FieldType = std::remove_reference_t<decltype(std::declval<AudioObject>().*Field)>;

template<auto Field>
Result get(Handle self, FieldType<Field>* value) {
    if (!value) return Invalid;
    auto& a = *self->owner;
    Lock lock(a.mutex);
    *value = a.*Field;
    if constexpr (std::is_same_v<FieldType<Field>, uint32_t>) {
        if (Field == &AudioObject::marker && *value == Unknown) return Precondition;
    }
    return Ok;
}

template<auto Field>
Result set(Handle self, uint32_t raw) {
    // AAPCS64 leaves excess register bits unspecified for narrow integers.
    // Darwin expects the caller to sign-extend SLmillibel and SLpermille.
    using T = FieldType<Field>;
    T value = static_cast<T>(raw);
    auto& a = *self->owner;
    Lock lock(a.mutex);
    if constexpr (std::is_same_v<T, uint32_t>) {
        if (Field == &AudioObject::mask && (value & ~(a.recorder() ? 63u : 31u))) return Invalid;
        if (Field == &AudioObject::prefetch_mask && (value & ~3u)) return Invalid;
        if (Field == &AudioObject::period && !value) return Invalid;
        if (Field == &AudioObject::marker && value == Unknown) return Invalid;
        if (Field == &AudioObject::mute || Field == &AudioObject::stereo) value = !!value;
    } else if constexpr (std::is_same_v<T, int16_t>) {
        if (Field == &AudioObject::volume && value > 0) return Invalid;
        if (Field == &AudioObject::pan && (value < -1000 || value > 1000)) return Invalid;
        if (Field == &AudioObject::speed) {
            if (value < 500 || value > 2000) return Invalid;
            if (a.output && !a.output->speed(float(value) / 1000)) return Unsupported;
        }
    } else if constexpr (std::is_same_v<T, uint16_t>) {
        if (!value || value > 1000) return Invalid;
    }
    a.*Field = value;
    if constexpr (std::is_same_v<T, uint32_t>) {
        if (Field == &AudioObject::mute) a.update_gain();
    } else if constexpr (std::is_same_v<T, int16_t>) {
        if (Field == &AudioObject::volume) a.update_gain();
    }
    a.cv.notify_one();
    return Ok;
}

template<uint32_t AudioObject::*Channels>
Result set_channel(Handle s, uint32_t raw, uint32_t enabled) {
    auto channel = uint8_t(raw);
    auto& a = *s->owner;
    if (channel >= a.channels) return Invalid;
    Lock lock(a.mutex);
    if (enabled) a.*Channels |= 1u << channel;
    else a.*Channels &= ~(1u << channel);
    return Ok;
}
template<uint32_t AudioObject::*Channels>
Result get_channel(Handle s, uint32_t raw, uint32_t* enabled) {
    auto channel = uint8_t(raw);
    auto& a = *s->owner;
    if (!enabled || channel >= a.channels) return Invalid;
    Lock lock(a.mutex);
    *enabled = (a.*Channels >> channel) & 1;
    return Ok;
}
} // namespace

Result AudioObject::configure(const Data& queue) {
    const auto& loc = *queue.locator;
    if (loc.type != SimpleLocator && (recorder() || loc.type != QueueLocator)) return Unsupported;
    if (!queue.pcm || !loc.count || loc.count > 255) return Invalid;
    const auto& pcm = *queue.pcm;
    if (pcm.type != 2 && pcm.type != 4) return Content;
    if (!pcm.channels || pcm.channels > 8 || pcm.milli_hz < 8000000 ||
        pcm.milli_hz > 192000000 || pcm.milli_hz % 1000) return Content;
    if (pcm.endianness != 2 && pcm.container > 8) return Content;
    if (pcm.bits != pcm.container && !(pcm.bits == 24 && pcm.container == 32)) return Content;
    // Android PCM_EX appends the representation to the standard PCM layout.
    uint32_t rep = pcm.container == 8 ? 2 : 1;
    if (pcm.type == 4) std::memcpy(&rep, queue.pcm + 1, sizeof(rep));
    if (rep == 2 && pcm.container == 8) format = audio::Format::U8;
    else if (rep == 1 && pcm.container == 16) format = audio::Format::S16;
    else if (rep == 1 && (pcm.container == 24 || pcm.container == 32)) format = audio::Format::S32;
    else if (rep == 3 && pcm.container == 32 && pcm.bits == 32) format = audio::Format::Float;
    else return Content;
    packed = pcm.container == 24;
    capacity = loc.count;
    hz = pcm.milli_hz / 1000;
    channels = pcm.channels;
    frame_bytes = channels * (pcm.container / 8);
    device_bytes = packed ? channels * 4 : frame_bytes;
    return Ok;
}

Result AudioObject::open() {
    try {
        if (recorder()) {
            if (packed) scratch.resize(size_t(Chunk) * device_bytes);
            input = audio::open_input(int(hz), int(channels), format);
            if (audio::input_factory && !input) return Resource;
        } else if (!decode_only()) {
            output = audio::open(int(hz), int(channels), format);
            if (audio::factory && !output) return Resource;
            if (output) output->set_stream_type(int(stream_type));
        }
        if (std::getenv("ARTLET_TRACE_AUDIO"))
            std::fprintf(stderr, "[Artlet][OpenSL] %s backend=%s rate=%u channels=%u "
                         "stream=%u preset=%u performance=%u source=%s\n",
                         recorder() ? "input" : decode_only() ? "decode" : "output",
                         decode_only() ? "pcm" : input || output ? "device" : "clock",
                         hz, channels, stream_type, preset, performance,
                         recorder() ? "mic" : !media ? "pcm" : media->encoded ? "adts" : "media");
        worker = std::thread([this] { run(); release(); });
        ++refs; // Realize holds mutex until both references are established.
        return Ok;
    } catch (const std::bad_alloc&) {
        return NoMemory;
    } catch (const std::system_error&) {
        return Resource;
    }
}

void AudioObject::changed_fill(uint16_t before) {
    if (!prefetch_callback.pc) return;
    const uint16_t after = fill();
    if ((before == 0) != (after == 0)) prefetch_events |= 1;
    if (before / fill_period != after / fill_period) prefetch_events |= 2;
    prefetch_events &= prefetch_mask;
}

void AudioObject::enable(bool running) {
    if (output) output->play(running);
    if (input) {
        recording = running && !buffers.empty();
        input->record(recording);
        if (!running) input->clear();
    }
    routing.active(running);
}

void AudioObject::update_gain() {
    if (output) output->gain(mute ? 0.f : std::pow(10.f, volume / 2000.f));
}

void AudioObject::run() {
    Lock lock(mutex);
    const auto poll = performance == 3 ? 5ms : performance == 0 ? 2ms : 1ms;
    auto drain_delay = 50ms;
    if (output) {
        const auto device = output->device();
        if (device.rate > 0)
            drain_delay = std::max(drain_delay, std::chrono::milliseconds(
                    2000LL * device.burst_frames / device.rate));
    }
    auto last = Clock::now();
    auto progress = last;
    bool flushed = false;
    uint64_t epoch = 0, credit = 0;
    while (!closing) {
        if (prefetch_events) {
            auto events = std::exchange(prefetch_events, 0u);
            auto cb = prefetch_callback;
            lock.unlock();
            cb.send(dispatch->invoke, events);
            cb = {};
            lock.lock();
            continue;
        }
        if (media && state != Stopped && !lost && pump_media(*this, lock)) continue;
        if (state != Running || buffers.empty() || lost) {
            // Never accumulate unbounded input or give stale microphone data
            // to a buffer enqueued after an overrun.
            if (recording) {
                input->record(false);
                input->clear();
                recording = false;
            }
            cv.wait(lock);
            progress = last = Clock::now();
            flushed = false;
            credit = 0;
            continue;
        }
        const auto now = Clock::now();
        if (generation != epoch) {
            progress = last = now;
            flushed = false;
            credit = 0;
            epoch = generation;
        }
        auto& b = buffers.front();
        const uint32_t remaining = b.frames - b.offset;
        uint32_t frames = remaining;
        const uint64_t max_frames = recorder() && limit && limit != Unknown
                ? (uint64_t(limit) * hz + 999) / 1000 : UINT64_MAX;
        if (max_frames <= position) frames = 0;
        else frames = uint32_t(std::min<uint64_t>(frames, max_frames - position));
        if (decode_only()) {
            auto* dst = b.data + b.offset * frame_bytes;
            auto& m = *media;
            frames = std::min(frames, m.available);
            if (m.eof) {
                // SimpleBufferQueue has no short-buffer length argument. Pad
                // only the last buffer and keep the play head at the true EOF.
                std::memset(dst, format == audio::Format::U8 ? 128 : 0, size_t(remaining) * frame_bytes);
                pending -= remaining;
                b.offset = b.frames;
            } else {
                auto* src = m.pcm.data() + m.offset * device_bytes;
                if (packed) audio::pack24(dst, src, size_t(frames) * channels);
                else std::memcpy(dst, src, size_t(frames) * frame_bytes);
                m.offset += frames;
                m.available -= frames;
            }
        } else if (output) {
            const int queued = output->queued();
            if (queued < 0 || !output->connected()) lost = true;
            else {
                const uint64_t left = uint32_t(queued) / device_bytes;
                frames = uint32_t(std::min<uint64_t>(frames, pending > left ? pending - left : 0));
                // SDL may retain a few look-ahead frames at non-native rates.
                // Several tiny buffers can be shorter than the resampler's
                // filter. Drain only after at least two idle device bursts.
                if (frames) {
                    progress = now;
                    flushed = false;
                } else if (!flushed && now - progress > drain_delay) {
                    flushed = true;
                    if (!output->drain()) lost = true;
                } else if (now - progress > drain_delay + 1s) lost = true;
            }
        } else if (input) {
            if (!recording) {
                input->record(true);
                recording = true;
            }
            const int available = input->available();
            if (available < 0 || !input->connected()) lost = true;
            else {
                frames = std::min({frames, Chunk, uint32_t(available) / device_bytes});
                if (frames) {
                    auto* dst = b.data + b.offset * frame_bytes;
                    int got = input->read(packed ? scratch.data() : dst, int(frames * device_bytes));
                    if (got < 0) lost = true;
                    else {
                        frames = uint32_t(got) / device_bytes;
                        if (packed) audio::pack24(dst, scratch.data(), size_t(frames) * channels);
                    }
                }
            }
        } else {
            // Carry fractional frames across wake-ups. Queue callbacks run
            // against one clock even when the app varies its buffer sizes.
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - last);
            credit += uint64_t(std::min(elapsed, 5000000us).count()) * hz * uint32_t(speed);
            last = now;
            frames = uint32_t(std::min<uint64_t>(frames, credit / 1000000000));
            credit -= uint64_t(frames) * 1000000000;
            if (recorder() && frames)
                std::memset(b.data + b.offset * frame_bytes, format == audio::Format::U8 ? 128 : 0,
                            size_t(frames) * frame_bytes);
        }
        if (lost) {
            state = Stopped;
            enable(false);
            continue;
        }
        if (!frames && b.offset < b.frames && position < max_frames) {
            cv.wait_for(lock, poll);
            continue;
        }
        const auto before = millis();
        position += frames;
        b.offset += frames;
        pending -= frames;
        const auto after = millis();
        uint32_t events = !moving && frames ? Moving : 0;
        moving = true;
        if (marker != Unknown && ((before < marker && after >= marker) ||
            (!marker && position == frames))) events |= AtMarker;
        if (before / period != after / period) events |= NewPosition;
        const bool done = b.offset == b.frames;
        if (done) {
            const auto old_fill = fill();
            buffers.pop_front();
            ++index;
            changed_fill(old_fill);
            if (!media && buffers.empty()) {
                events |= Stalled | (recorder() ? Full : EndOrLimit);
                moving = false;
            }
        }
        if (position >= max_frames) {
            events |= EndOrLimit;
            state = Stopped;
            enable(false);
        }
        events &= mask;
        // Retain each callback across the unlocked call. Clear/Stop/Destroy
        // from the buffer callback cancels pending events for that generation.
        if (done && queue_callback.pc) {
            auto queue = queue_callback;
            lock.unlock();
            queue.send(dispatch->invoke);
            queue = {};
            lock.lock();
            if (closing || epoch != generation) continue;
            // Refill from the callback is the normal streaming path. Only
            // report starvation when the client actually left the queue empty.
            if (!media && !buffers.empty() && !moving) {
                moving = true;
                events &= ~(Stalled | (recorder() ? Full : EndOrLimit));
            }
        }
        if (events && head_callback.pc) {
            auto head = head_callback;
            lock.unlock();
            head.send(dispatch->invoke, events);
            head = {};
            lock.lock();
        }
    }
}

void install_stream(Dispatch& dispatch, const AudioMethod& method) {
    auto token = [&](auto fn) { return method(reinterpret_cast<void*>(fn)); };
    auto& table = dispatch.tables;
    for (auto q : {Queue, Simple}) {
        table[q][0] = token(&enqueue);
        table[q][1] = token(&clear);
        table[q][2] = token(&queue_state);
        table[q][3] = token(&subscribe<&AudioObject::queue_callback>);
    }
    for (auto id : {Play, Record}) {
        auto& t = table[id];
        t[0] = token(&set_state);
        t[1] = token(&get<&AudioObject::state>);
        t[3] = token(+[](Handle s, uint32_t* out) {
            if (!out) return Invalid;
            Lock lock(s->owner->mutex);
            *out = s->owner->millis();
            return Ok;
        });
        t[4] = token(&subscribe<&AudioObject::head_callback>);
        t[5] = token(&set<&AudioObject::mask>);
        t[6] = token(&get<&AudioObject::mask>);
        t[7] = token(&set<&AudioObject::marker>);
        t[8] = token(+[](Handle s) {
            Lock lock(s->owner->mutex);
            s->owner->marker = Unknown;
            return Ok;
        });
        t[9] = token(&get<&AudioObject::marker>);
        t[10] = token(&set<&AudioObject::period>);
        t[11] = token(&get<&AudioObject::period>);
    }
    table[Play][2] = token(+[](Handle s, uint32_t* out) {
        if (!out) return Invalid;
        Lock lock(s->owner->mutex);
        *out = s->owner->media ? s->owner->media->duration : Unknown;
        return Ok;
    });
    table[Record][2] = token(&set<&AudioObject::limit>);

    auto& vol = table[Volume];
    vol[0] = token(&set<&AudioObject::volume>);
    vol[1] = token(&get<&AudioObject::volume>);
    vol[2] = token(+[](Handle, int16_t* out) {
        if (!out) return Invalid;
        *out = 0;
        return Ok;
    });
    vol[3] = token(&set<&AudioObject::mute>);
    vol[4] = token(&get<&AudioObject::mute>);
    vol[5] = token(&set<&AudioObject::stereo>);
    vol[6] = token(&get<&AudioObject::stereo>);
    vol[7] = token(&set<&AudioObject::pan>);
    vol[8] = token(&get<&AudioObject::pan>);

    auto& ms = table[MuteSolo];
    ms[0] = token(&set_channel<&AudioObject::muted_channels>);
    ms[1] = token(&get_channel<&AudioObject::muted_channels>);
    ms[2] = token(&set_channel<&AudioObject::solo_channels>);
    ms[3] = token(&get_channel<&AudioObject::solo_channels>);
    ms[4] = token(+[](Handle s, uint8_t* out) {
        if (!out) return Invalid;
        *out = uint8_t(s->owner->channels);
        return Ok;
    });

    constexpr uint32_t NoPitchCorrection = 0x400;
    auto& rate = table[Rate];
    rate[0] = token(&set<&AudioObject::speed>);
    rate[1] = token(&get<&AudioObject::speed>);
    rate[2] = token(+[](Handle, uint32_t flags) {
        return (flags & ~NoPitchCorrection) ? Unsupported : Ok;
    });
    rate[3] = token(+[](Handle, uint32_t* out) {
        if (!out) return Invalid;
        *out = NoPitchCorrection;
        return Ok;
    });
    rate[4] = token(+[](Handle, uint32_t raw, uint32_t* out) {
        auto speed = int16_t(raw);
        if (!out || speed < 500 || speed > 2000) return Invalid;
        *out = NoPitchCorrection;
        return Ok;
    });
    rate[5] = token(+[](Handle, uint32_t index, int16_t* low, int16_t* high, int16_t* step,
                       uint32_t* caps) {
        if (uint8_t(index) || !low || !high || !step || !caps) return Invalid;
        *low = 500;
        *high = 2000;
        *step = 1;
        *caps = NoPitchCorrection;
        return Ok;
    });

    auto& prefetch = table[Prefetch];
    prefetch[0] = token(+[](Handle s, uint32_t* out) {
        if (!out) return Invalid;
        Lock lock(s->owner->mutex);
        *out = s->owner->fill() ? 2 : 1;
        return Ok;
    });
    prefetch[1] = token(+[](Handle s, int16_t* out) {
        if (!out) return Invalid;
        Lock lock(s->owner->mutex);
        *out = int16_t(s->owner->fill());
        return Ok;
    });
    prefetch[2] = token(&subscribe<&AudioObject::prefetch_callback>);
    prefetch[3] = token(&set<&AudioObject::prefetch_mask>);
    prefetch[4] = token(&get<&AudioObject::prefetch_mask>);
    prefetch[5] = token(&set<&AudioObject::fill_period>);
    prefetch[6] = token(&get<&AudioObject::fill_period>);
}

} // namespace artlet::guest::sl
