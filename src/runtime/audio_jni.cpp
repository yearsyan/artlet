#include <jni.h>

#include "audio/pcm.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace artlet::runtime::art {
namespace {

// Use the same primary output characteristics as native PCM players.
constexpr jint kRate = 48000;
constexpr jint kLatencyMs = 20;
constexpr jint kDeviceOutSpeaker = 0x2;
constexpr jint kDeviceInBuiltinMic = static_cast<jint>(0x80000004u);

std::atomic<jint> g_next_session_id{1};

jint attributes(JNIEnv* env, jclass, jint stream, jobject builder) {
    auto cls = env->GetObjectClass(builder);
    auto set = env->GetMethodID(cls, "setUsage", "(I)Landroid/media/AudioAttributes$Builder;");
    constexpr jint usages[] = {2, 13, 6, 1, 4, 5, 2, 13, 3, 11, 11, 16};
    if (!set || stream < 0 || stream >= jint(std::size(usages))) return -1;
    env->CallObjectMethod(builder, set, usages[stream]);
    return 0;
}
jint legacy_stream(JNIEnv* env, jclass, jobject attr) {
    if (!attr) return audio::Music;
    auto get = env->GetMethodID(env->GetObjectClass(attr), "getUsage", "()I");
    return get ? audio::stream_for_usage(env->CallIntMethod(attr, get)) : audio::Music;
}

void set_stream_gain(JNIEnv*, jclass, jint stream, jfloat value) {
    if (stream < 0 || stream >= audio::StreamCount || !std::isfinite(value)) return;
    float gain = std::clamp(value, 0.f, 1.f);
    float old = audio::stream_gains[stream].exchange(gain, std::memory_order_relaxed);
    if (old != gain && std::getenv("ARTLET_TRACE_AUDIO"))
        std::fprintf(stderr, "[Artlet][Audio] stream=%d gain=%.4f\n", stream, gain);
}
jint channels(JNIEnv*, jclass) { return 2; }
jint max_rate(JNIEnv*, jclass) { return kRate; }
jint primary_frames(JNIEnv*, jclass) { return kRate / 100; } // 10 ms at the mixer rate
jint min_rate(JNIEnv*, jclass) { return 4000; }
jint output_rate(JNIEnv*, jclass, jint) { return kRate; }
jint new_session_id(JNIEnv*, jclass) { return g_next_session_id.fetch_add(1); }
jint output_latency(JNIEnv*, jclass, jint) { return kLatencyMs; }
jint device_connection_state(JNIEnv*, jclass, jint device, jstring) {
    return (device == kDeviceOutSpeaker || device == kDeviceInBuiltinMic) ? 1 : 0;
}
jfloat stream_volume_db(JNIEnv*, jclass, jint stream, jint index, jint) {
    const float max_idx = (stream == 3 || stream == 6 || stream >= 8) ? 15.0f : 7.0f;
    if (index <= 0) return -60.0f;
    const float norm = std::clamp(static_cast<float>(index) / max_idx, 0.001f, 1.0f);
    return 20.0f * std::log10(norm);
}

jint sample_size(jint format) {
    switch (format) {
        case 2: return 2; // PCM 16
        case 3: return 1; // PCM 8
        case 4: case 22: return 4; // float / PCM 32
        case 21: return 3;
        default: return 0;
    }
}
bool to_audio_format(jint format, audio::Format* out) {
    switch (format) {
        case 2: *out = audio::Format::S16; return true;
        case 3: *out = audio::Format::U8; return true;
        case 4: *out = audio::Format::Float; return true;
        case 22: *out = audio::Format::S32; return true;
        default: return false;
    }
}
jint min_size(JNIEnv*, jclass, jint hz, jint count, jint format) {
    if (hz <= 0 || count <= 0 || !sample_size(format)) return -2;
    return std::max(hz / 50, 1) * count * sample_size(format);
}

int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- AudioTrack ----
// Java stores a token, never a pointer. A concurrent release drops ownership
// without invalidating a write already in progress.
struct Track {
    std::mutex mu;
    std::unique_ptr<audio::Output> output;
    int rate = 0, frame_size = 0, capacity = 0;
    int buffer_frames = 0;
    int marker_pos = 0, pos_update_period = 0;
    uint64_t submitted = 0;
    bool playing = false, released = false;

    // Without an audio device the player still needs a bounded queue and a
    // real-time playback head. Keep fractions across frequent nonblocking writes.
    static constexpr int64_t scale = 1'000'000'000;
    int64_t pending = 0;  // frames * scale
    int64_t last_tick = 0;

    int queued_bytes() {
        const int64_t now = steady_now_ns();
        const int64_t elapsed = now - last_tick;
        last_tick = now;
        if (output) {
            int bytes = output->connected() ? output->queued() : -1;
            if (bytes >= 0) {
                pending = (bytes / frame_size) * scale;
                return bytes;
            }
            output.reset();
        }
        if (playing && pending > 0 && elapsed > 0) {
            pending = elapsed > pending / rate ? 0 : pending - elapsed * rate;
        }
        return static_cast<int>((pending + scale - 1) / scale) * frame_size;
    }
};
std::mutex tracks_mu;
std::unordered_map<jlong, std::shared_ptr<Track>> tracks;
jfieldID track_handle = nullptr;

jboolean is_stream_active(JNIEnv*, jclass, jint, jint) {
    std::lock_guard guard(tracks_mu);
    for (const auto& [_, t] : tracks) {
        std::lock_guard tg(t->mu);
        if (t->playing && !t->released) return JNI_TRUE;
    }
    return JNI_FALSE;
}
jboolean is_stream_active_remotely(JNIEnv*, jclass, jint, jint) { return JNI_FALSE; }

std::shared_ptr<Track> lookup_track(JNIEnv* env, jobject obj) {
    if (!track_handle) return nullptr;
    std::lock_guard guard(tracks_mu);
    auto it = tracks.find(env->GetLongField(obj, track_handle));
    return it == tracks.end() ? nullptr : it->second;
}

jint track_setup(JNIEnv* env, jobject obj, jobject, jobject attr, jintArray rate, jobject masks, jint format,
                 jint capacity, jint mode, jintArray session, jobject, jlong, jboolean offload, jint, jobject,
                 jstring, jstring) {
    if (offload || !sample_size(format) || !rate || !session || !masks) return -20;
    jint id = 0, hz = 0;
    env->GetIntArrayRegion(rate, 0, 1, &hz);
    env->GetIntArrayRegion(session, 0, 1, &id);
    if (!hz) {
        hz = kRate;
        env->SetIntArrayRegion(rate, 0, 1, &hz);
    }
    if (!id) {
        id = g_next_session_id.fetch_add(1);
        env->SetIntArrayRegion(session, 0, 1, &id);
    }
    auto count = env->GetMethodID(env->GetObjectClass(masks), "getChannelCount", "()I");
    if (!count) return -20;
    int ch = env->CallIntMethod(masks, count);
    if (ch <= 0 || ch > 32 || hz <= 0 || env->ExceptionCheck()) return -20;
    auto track = std::make_shared<Track>();
    track->frame_size = ch * sample_size(format);
    track->capacity = std::max(capacity / track->frame_size, 1) * track->frame_size;
    track->buffer_frames = track->capacity / track->frame_size;
    track->rate = hz;
    audio::Format fmt;
    if (to_audio_format(format, &fmt)) {
        track->output = audio::open(hz, ch, fmt);
    }
    if (track->output) {
        const int stream = legacy_stream(env, nullptr, attr);
        if (env->ExceptionCheck()) return -20;
        track->output->set_stream_type(stream);
        // SDL pulls complete device periods. Keep one in flight and two in
        // reserve for the producer, in source frames even when resampling.
        const auto device = track->output->device();
        if (mode == 1 /* MODE_STREAM */ && device.rate > 0 && device.burst_frames > 0) {
            int64_t burst = (int64_t(device.burst_frames) * hz + device.rate - 1) / device.rate;
            if (burst <= INT32_MAX / track->frame_size / 3) {
                track->buffer_frames = std::max(track->buffer_frames, int(3 * burst));
                track->capacity = track->buffer_frames * track->frame_size;
            }
        }
        if (std::getenv("ARTLET_TRACE_AUDIO"))
            std::fprintf(stderr, "[Artlet][AudioTrack] stream=%d rate=%d deviceRate=%d burst=%d "
                         "requested=%d capacity=%d\n", stream, hz, device.rate, device.burst_frames,
                         capacity / track->frame_size, track->buffer_frames);
    }
    std::lock_guard guard(tracks_mu);
    static jlong next_handle = 1;
    tracks.emplace(next_handle, track);
    env->SetLongField(obj, track_handle, next_handle++);
    return 0;
}

void noop_void(JNIEnv*, jobject) {}
void noop_int(JNIEnv*, jobject, jint) {}
void noop_string(JNIEnv*, jobject, jstring) {}

void track_release(JNIEnv* env, jobject obj) {
    if (!track_handle) return;
    std::shared_ptr<Track> track;
    {
        std::lock_guard guard(tracks_mu);
        auto token = env->GetLongField(obj, track_handle);
        auto it = tracks.find(token);
        if (it == tracks.end()) return;
        track = std::move(it->second);
        tracks.erase(it);
        env->SetLongField(obj, track_handle, 0);
    }
    std::lock_guard guard(track->mu);
    track->released = true;
    track->playing = false;
    track->output.reset();
}

template<bool play, bool clear>
void track_control(JNIEnv* env, jobject obj) {
    if (auto t = lookup_track(env, obj)) {
        std::lock_guard guard(t->mu);
        t->queued_bytes();
        t->playing = play;
        if (clear) {
            t->submitted = 0;
            t->pending = 0;
        }
        if (t->output) {
            t->output->play(play);
            if (clear) t->output->clear();
        }
    }
}
void track_volume(JNIEnv* env, jobject obj, jfloat left, jfloat right) {
    if (auto t = lookup_track(env, obj)) {
        std::lock_guard guard(t->mu);
        if (t->output) t->output->gain((left + right) * 0.5f);
    }
}
uint64_t played_frames_locked(Track& t) {
    int queued = t.queued_bytes();
    return (t.submitted - std::min<uint64_t>(queued, t.submitted)) / t.frame_size;
}
jint track_position(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return 0;
    std::lock_guard guard(t->mu);
    return static_cast<jint>(played_frames_locked(*t));
}
jint track_timestamp(JNIEnv* env, jobject obj, jlongArray out) {
    auto t = lookup_track(env, obj);
    if (!t || !out || env->GetArrayLength(out) < 2) return -2;
    std::lock_guard guard(t->mu);
    jlong vals[2] = {static_cast<jlong>(played_frames_locked(*t)), static_cast<jlong>(steady_now_ns())};
    env->SetLongArrayRegion(out, 0, 2, vals);
    return 0; // AudioTrack.SUCCESS
}
jint track_buffer_size_frames(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return 0;
    std::lock_guard guard(t->mu);
    return t->buffer_frames;
}
jint track_set_buffer_size_frames(JNIEnv* env, jobject obj, jint frames) {
    auto t = lookup_track(env, obj);
    if (!t) return -3;
    std::lock_guard guard(t->mu);
    const int cap_frames = t->capacity / t->frame_size;
    t->buffer_frames = std::clamp<int>(frames, 1, cap_frames);
    return t->buffer_frames;
}
jint track_buffer_capacity_frames(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return 0;
    std::lock_guard guard(t->mu);
    return t->capacity / t->frame_size;
}
jint track_underrun_count(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return 0;
    std::lock_guard guard(t->mu);
    return t->output ? t->output->underruns() : 0;
}
jint track_latency(JNIEnv*, jobject) { return kLatencyMs; }
jint track_get_playback_rate(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return kRate;
    std::lock_guard guard(t->mu);
    return t->rate;
}
jint track_set_playback_rate(JNIEnv* env, jobject obj, jint rate) {
    auto t = lookup_track(env, obj);
    if (!t || rate <= 0) return -2;
    std::lock_guard guard(t->mu);
    t->queued_bytes();
    t->rate = rate;
    return 0;
}
jint track_set_marker(JNIEnv* env, jobject obj, jint marker) {
    auto t = lookup_track(env, obj);
    if (!t) return -3;
    std::lock_guard guard(t->mu);
    t->marker_pos = marker;
    return 0;
}
jint track_get_marker(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return 0;
    std::lock_guard guard(t->mu);
    return t->marker_pos;
}
jint track_set_period(JNIEnv* env, jobject obj, jint period) {
    auto t = lookup_track(env, obj);
    if (!t) return -3;
    std::lock_guard guard(t->mu);
    t->pos_update_period = period;
    return 0;
}
jint track_get_period(JNIEnv* env, jobject obj) {
    auto t = lookup_track(env, obj);
    if (!t) return 0;
    std::lock_guard guard(t->mu);
    return t->pos_update_period;
}

jint write_pcm(JNIEnv* env, jobject obj, const void* data, int bytes, bool block) {
    auto t = lookup_track(env, obj);
    if (!t) return -3;
    if (!data || bytes < 0) return -2;
    bytes -= bytes % t->frame_size;
    int written = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (written < bytes) {
        std::unique_lock lock(t->mu);
        if (t->released) return written ? written : -3;
        int queued = t->queued_bytes();
        auto available = std::max(t->buffer_frames * t->frame_size - queued, 0);
        auto n = std::min(bytes - written, available - available % t->frame_size);
        if (n > 0) {
            if (t->output && !t->output->put(static_cast<const uint8_t*>(data) + written, n))
                return written ? written : -6;
            t->pending += (n / t->frame_size) * Track::scale;
            t->submitted += n;
            written += n;
            deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        } else {
            if (!block || !t->playing || std::chrono::steady_clock::now() >= deadline) break;
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return written;
}

template<class Array, class T>
jint write_array(JNIEnv* env, jobject obj, Array data, jint offset, jint count, jint, jboolean block) {
    if (!data || offset < 0 || count < 0 || count > INT32_MAX / int(sizeof(T)) ||
        offset > env->GetArrayLength(data) - count) return -2;
    if (!count) return 0;
    std::vector<T> buffer(count);
    if constexpr (std::is_same_v<T, jbyte>) env->GetByteArrayRegion(data, offset, count, buffer.data());
    if constexpr (std::is_same_v<T, jshort>) env->GetShortArrayRegion(data, offset, count, buffer.data());
    if constexpr (std::is_same_v<T, jfloat>) env->GetFloatArrayRegion(data, offset, count, buffer.data());
    if (env->ExceptionCheck()) return -2;
    auto n = write_pcm(env, obj, buffer.data(), count * sizeof(T), block);
    return n < 0 ? n : n / int(sizeof(T));
}
jint write_direct(JNIEnv* env, jobject obj, jobject data, jint offset, jint bytes, jint, jboolean block) {
    if (!data || offset < 0 || bytes < 0 || env->GetDirectBufferCapacity(data) < jlong(offset) + bytes)
        return -2;
    auto* p = static_cast<uint8_t*>(env->GetDirectBufferAddress(data));
    return p ? write_pcm(env, obj, p + offset, bytes, block) : -2;
}

// ---- AudioRecord ----
struct Recorder {
    std::mutex mu;
    std::unique_ptr<audio::Input> input;
    int rate = 0, frame_size = 0, capacity = 0;
    int marker_pos = 0, pos_update_period = 0;
    int port_id = 0;
    uint64_t captured_frames = 0;
    bool recording = false, released = false;
};
std::mutex recorders_mu;
std::unordered_map<jlong, std::shared_ptr<Recorder>> recorders;
jfieldID record_handle = nullptr;

std::shared_ptr<Recorder> lookup_recorder(JNIEnv* env, jobject obj) {
    if (!record_handle) return nullptr;
    std::lock_guard guard(recorders_mu);
    auto it = recorders.find(env->GetLongField(obj, record_handle));
    return it == recorders.end() ? nullptr : it->second;
}

jint record_setup(JNIEnv* env, jobject obj, jobject, jobject, jintArray rate, jobject masks, jint format,
                  jint capacity, jintArray session, jobject, jlong, jint, jint) {
    if (!sample_size(format) || !rate || !session || !masks) return -20;
    jint id = 0, hz = 0;
    env->GetIntArrayRegion(rate, 0, 1, &hz);
    env->GetIntArrayRegion(session, 0, 1, &id);
    if (!hz) {
        hz = kRate;
        env->SetIntArrayRegion(rate, 0, 1, &hz);
    }
    if (!id) {
        id = g_next_session_id.fetch_add(1);
        env->SetIntArrayRegion(session, 0, 1, &id);
    }
    auto count_mid = env->GetMethodID(env->GetObjectClass(masks), "getChannelCount", "()I");
    if (!count_mid) return -20;
    int ch = env->CallIntMethod(masks, count_mid);
    if (ch <= 0 || ch > 32 || hz <= 0 || env->ExceptionCheck()) return -20;

    auto rec = std::make_shared<Recorder>();
    rec->frame_size = ch * sample_size(format);
    rec->capacity = std::max(capacity / rec->frame_size, 1) * rec->frame_size;
    rec->rate = hz;
    static std::atomic<int> next_port{100};
    rec->port_id = next_port.fetch_add(1);
    audio::Format fmt;
    if (to_audio_format(format, &fmt)) {
        rec->input = audio::open_input(hz, ch, fmt);
    }
    std::lock_guard guard(recorders_mu);
    static jlong next_rec_handle = 1;
    recorders.emplace(next_rec_handle, rec);
    env->SetLongField(obj, record_handle, next_rec_handle++);
    return 0;
}

void record_release(JNIEnv* env, jobject obj) {
    if (!record_handle) return;
    std::shared_ptr<Recorder> rec;
    {
        std::lock_guard guard(recorders_mu);
        auto token = env->GetLongField(obj, record_handle);
        auto it = recorders.find(token);
        if (it == recorders.end()) return;
        rec = std::move(it->second);
        recorders.erase(it);
        env->SetLongField(obj, record_handle, 0);
    }
    std::lock_guard guard(rec->mu);
    rec->released = true;
    rec->recording = false;
    rec->input.reset();
}

jint record_start(JNIEnv* env, jobject obj, jint, jint) {
    auto r = lookup_recorder(env, obj);
    if (!r) return -3;
    std::lock_guard guard(r->mu);
    r->recording = true;
    if (r->input) r->input->record(true);
    return 0;
}

void record_stop(JNIEnv* env, jobject obj) {
    auto r = lookup_recorder(env, obj);
    if (!r) return;
    std::lock_guard guard(r->mu);
    r->recording = false;
    if (r->input) {
        r->input->record(false);
        r->input->clear();
    }
}

jint read_pcm(JNIEnv* env, jobject obj, void* dst, int bytes, bool block) {
    auto r = lookup_recorder(env, obj);
    if (!r) return -3;
    if (!dst || bytes < 0) return -2;
    bytes -= bytes % r->frame_size;
    if (bytes == 0) return 0;

    int total = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (total < bytes) {
        std::unique_lock lock(r->mu);
        if (r->released || !r->recording) return total > 0 ? total : 0;
        if (!r->input) {
            // Silent capture clock fallback for headless / mic-less hosts.
            const int rem = bytes - total;
            std::memset(static_cast<uint8_t*>(dst) + total, 0, static_cast<size_t>(rem));
            r->captured_frames += static_cast<uint64_t>(rem / r->frame_size);
            const int rate = r->rate;
            const int fsz = r->frame_size;
            lock.unlock();
            if (block) {
                const auto ns = std::min<int64_t>(
                        1000000000LL * (rem / fsz) / std::max(rate, 1), 100000000LL);
                std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
            }
            return bytes;
        }
        int avail = r->input->available();
        if (avail < 0) {
            r->input.reset();
            continue;
        }
        int want = bytes - total;
        int take = std::min(want, avail - avail % r->frame_size);
        if (take > 0) {
            int got = r->input->read(static_cast<uint8_t*>(dst) + total, take);
            if (got < 0) {
                r->input.reset();
                continue;
            }
            total += got;
            r->captured_frames += static_cast<uint64_t>(got / r->frame_size);
            if (!block) break;
        } else {
            if (!block || std::chrono::steady_clock::now() >= deadline) break;
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return total;
}

template<class Array, class T>
jint read_array(JNIEnv* env, jobject obj, Array data, jint offset, jint count, jboolean block) {
    if (!data || offset < 0 || count < 0 || count > INT32_MAX / int(sizeof(T)) ||
        offset > env->GetArrayLength(data) - count) return -2;
    if (!count) return 0;
    std::vector<T> buffer(count);
    auto n = read_pcm(env, obj, buffer.data(), count * int(sizeof(T)), block);
    if (n <= 0) return n;
    const int elems = n / int(sizeof(T));
    if constexpr (std::is_same_v<T, jbyte>) env->SetByteArrayRegion(data, offset, elems, buffer.data());
    if constexpr (std::is_same_v<T, jshort>) env->SetShortArrayRegion(data, offset, elems, buffer.data());
    if constexpr (std::is_same_v<T, jfloat>) env->SetFloatArrayRegion(data, offset, elems, buffer.data());
    return env->ExceptionCheck() ? -2 : elems;
}

jint read_direct(JNIEnv* env, jobject obj, jobject buf, jint size_bytes, jboolean block) {
    if (!buf || size_bytes < 0 || env->GetDirectBufferCapacity(buf) < size_bytes) return -2;
    auto* p = static_cast<uint8_t*>(env->GetDirectBufferAddress(buf));
    return p ? read_pcm(env, obj, p, size_bytes, block) : -2;
}

jint record_buffer_frames(JNIEnv* env, jobject obj) {
    auto r = lookup_recorder(env, obj);
    if (!r) return 0;
    std::lock_guard guard(r->mu);
    return r->capacity / r->frame_size;
}
jint record_set_marker(JNIEnv* env, jobject obj, jint marker) {
    auto r = lookup_recorder(env, obj);
    if (!r) return -3;
    std::lock_guard guard(r->mu);
    r->marker_pos = marker;
    return 0;
}
jint record_get_marker(JNIEnv* env, jobject obj) {
    auto r = lookup_recorder(env, obj);
    if (!r) return 0;
    std::lock_guard guard(r->mu);
    return r->marker_pos;
}
jint record_set_period(JNIEnv* env, jobject obj, jint period) {
    auto r = lookup_recorder(env, obj);
    if (!r) return -3;
    std::lock_guard guard(r->mu);
    r->pos_update_period = period;
    return 0;
}
jint record_get_period(JNIEnv* env, jobject obj) {
    auto r = lookup_recorder(env, obj);
    if (!r) return 0;
    std::lock_guard guard(r->mu);
    return r->pos_update_period;
}
jint record_timestamp(JNIEnv* env, jobject obj, jobject ts, jint) {
    auto r = lookup_recorder(env, obj);
    if (!r || !ts) return -2;
    jclass cls = env->GetObjectClass(ts);
    jfieldID fp = env->GetFieldID(cls, "framePosition", "J");
    jfieldID nt = env->GetFieldID(cls, "nanoTime", "J");
    if (!fp || !nt) return -2;
    std::lock_guard guard(r->mu);
    env->SetLongField(ts, fp, static_cast<jlong>(r->captured_frames));
    env->SetLongField(ts, nt, static_cast<jlong>(steady_now_ns()));
    return 0;
}
jboolean record_set_input_device(JNIEnv*, jobject, jint) { return JNI_TRUE; }
jintArray record_routed_devices(JNIEnv* env, jobject) {
    jintArray arr = env->NewIntArray(0);
    return arr;
}
jint record_port_id(JNIEnv* env, jobject obj) {
    auto r = lookup_recorder(env, obj);
    if (!r) return 0;
    std::lock_guard guard(r->mu);
    return r->port_id;
}

// Output uses a fixed host mixer. There are no independently routable
// Android audio ports or patches, and both snapshots have one generation.
jint audio_patches(JNIEnv* env, jclass, jobject list, jintArray generation) {
    if (!list || !generation || env->GetArrayLength(generation) != 1) return -2;
    const jint value = 1;
    env->SetIntArrayRegion(generation, 0, 1, &value);
    return 0;
}
jint audio_ports(JNIEnv* env, jclass cls, jobject list, jintArray generation, jint) {
    return audio_patches(env, cls, list, generation);
}
jint setup_port_handler(JNIEnv*, jobject, jobject weak) { return weak ? 0 : -2; }

#define METHOD(name, sig, fn) {const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(fn)}
const JNINativeMethod port_handler_methods[] = {
    METHOD("native_setup", "(Ljava/lang/Object;)I", setup_port_handler),
    METHOD("native_finalize", "()V", noop_void),
};
const JNINativeMethod policy_methods[] = {
    METHOD("native_get_audio_attributes_for_legacy_stream",
           "(ILandroid/media/AudioAttributes$Builder;)I", attributes),
    METHOD("native_get_legacy_stream_for_audio_attributes",
           "(Landroid/media/AudioAttributes;)I", legacy_stream),
};
const JNINativeMethod service_methods[] = {
    METHOD("nativeSetStreamGain", "(IF)V", set_stream_gain),
};
const JNINativeMethod system_methods[] = {
    METHOD("listAudioPorts", "(Ljava/util/ArrayList;[II)I", audio_ports),
    METHOD("listAudioPatches", "(Ljava/util/ArrayList;[I)I", audio_patches),
    METHOD("getPrimaryOutputSamplingRate", "()I", max_rate),
    METHOD("getPrimaryOutputFrameCount", "()I", primary_frames),
    METHOD("native_getMaxChannelCount", "()I", channels),
    METHOD("native_getMaxSampleRate", "()I", max_rate),
    METHOD("native_getMinSampleRate", "()I", min_rate),
    METHOD("newAudioSessionId", "()I", new_session_id),
    METHOD("getDeviceConnectionState", "(ILjava/lang/String;)I", device_connection_state),
    METHOD("isStreamActive", "(II)Z", is_stream_active),
    METHOD("isStreamActiveRemotely", "(II)Z", is_stream_active_remotely),
    METHOD("getOutputLatency", "(I)I", output_latency),
    METHOD("getStreamVolumeDB", "(III)F", stream_volume_db),
};
const JNINativeMethod track_methods[] = {
    METHOD("native_get_output_sample_rate", "(I)I", output_rate),
    METHOD("native_get_min_buff_size", "(III)I", min_size),
    METHOD("native_setup", "(Ljava/lang/Object;Ljava/lang/Object;[ILjava/lang/Object;III[I"
           "Landroid/os/Parcel;JZILjava/lang/Object;Ljava/lang/String;Ljava/lang/String;)I", track_setup),
    METHOD("native_enableDeviceCallback", "()V", noop_void),
    METHOD("native_disableDeviceCallback", "()V", noop_void),
    METHOD("native_start", "()V", (track_control<true, false>)),
    METHOD("native_pause", "()V", (track_control<false, false>)),
    METHOD("native_stop", "()V", (track_control<false, true>)),
    METHOD("native_flush", "()V", (track_control<false, true>)),
    METHOD("native_release", "()V", track_release),
    METHOD("native_finalize", "()V", track_release),
    METHOD("native_setPlayerIId", "(I)V", noop_int),
    METHOD("native_setVolume", "(FF)V", track_volume),
    METHOD("native_get_position", "()I", track_position),
    METHOD("native_get_timestamp", "([J)I", track_timestamp),
    METHOD("native_get_buffer_size_frames", "()I", track_buffer_size_frames),
    METHOD("native_set_buffer_size_frames", "(I)I", track_set_buffer_size_frames),
    METHOD("native_get_buffer_capacity_frames", "()I", track_buffer_capacity_frames),
    METHOD("native_get_underrun_count", "()I", track_underrun_count),
    METHOD("native_get_latency", "()I", track_latency),
    METHOD("native_set_playback_rate", "(I)I", track_set_playback_rate),
    METHOD("native_get_playback_rate", "()I", track_get_playback_rate),
    METHOD("native_set_marker_pos", "(I)I", track_set_marker),
    METHOD("native_get_marker_pos", "()I", track_get_marker),
    METHOD("native_set_pos_update_period", "(I)I", track_set_period),
    METHOD("native_get_pos_update_period", "()I", track_get_period),
    METHOD("native_write_byte", "([BIIIZ)I", (write_array<jbyteArray, jbyte>)),
    METHOD("native_write_short", "([SIIIZ)I", (write_array<jshortArray, jshort>)),
    METHOD("native_write_float", "([FIIIZ)I", (write_array<jfloatArray, jfloat>)),
    METHOD("native_write_native_bytes", "(Ljava/nio/ByteBuffer;IIIZ)I", write_direct),
};
void noop_static(JNIEnv*, jclass) {}
const JNINativeMethod media_recorder_methods[] = {
    METHOD("native_init", "()V", noop_static),
};
const JNINativeMethod record_methods[] = {
    METHOD("native_get_min_buff_size", "(III)I", min_size),
    METHOD("native_setup", "(Ljava/lang/Object;Ljava/lang/Object;[ILjava/lang/Object;II[I"
           "Landroid/os/Parcel;JII)I", record_setup),
    METHOD("native_start", "(II)I", record_start),
    METHOD("native_stop", "()V", record_stop),
    METHOD("native_release", "()V", record_release),
    METHOD("native_finalize", "()V", record_release),
    METHOD("native_read_in_byte_array", "([BIIZ)I", (read_array<jbyteArray, jbyte>)),
    METHOD("native_read_in_short_array", "([SIIZ)I", (read_array<jshortArray, jshort>)),
    METHOD("native_read_in_float_array", "([FIIZ)I", (read_array<jfloatArray, jfloat>)),
    METHOD("native_read_in_direct_buffer", "(Ljava/lang/Object;IZ)I", read_direct),
    METHOD("native_get_buffer_size_in_frames", "()I", record_buffer_frames),
    METHOD("native_set_marker_pos", "(I)I", record_set_marker),
    METHOD("native_get_marker_pos", "()I", record_get_marker),
    METHOD("native_set_pos_update_period", "(I)I", record_set_period),
    METHOD("native_get_pos_update_period", "()I", record_get_period),
    METHOD("native_get_timestamp", "(Landroid/media/AudioTimestamp;I)I", record_timestamp),
    METHOD("native_enableDeviceCallback", "()V", noop_void),
    METHOD("native_disableDeviceCallback", "()V", noop_void),
    METHOD("native_setInputDevice", "(I)Z", record_set_input_device),
    METHOD("native_getRoutedDeviceIds", "()[I", record_routed_devices),
    METHOD("native_getPortId", "()I", record_port_id),
    METHOD("native_setLogSessionId", "(Ljava/lang/String;)V", noop_string),
};
#undef METHOD

} // namespace

bool register_audio_natives(JNIEnv* env, std::string* error) {
    auto bind = [&](const char* name, auto& methods) {
        auto cls = env->FindClass(name);
        if (!cls) { env->ExceptionClear(); return true; }
        if (std::string_view(name) == "android/media/AudioTrack") {
            track_handle = env->GetFieldID(cls, "mNativeTrackInJavaObj", "J");
            if (!track_handle) {
                env->ExceptionClear();
                env->DeleteLocalRef(cls);
                return false;
            }
        } else if (std::string_view(name) == "android/media/AudioRecord") {
            record_handle = env->GetFieldID(cls, "mNativeAudioRecordHandle", "J");
            if (!record_handle) {
                env->ExceptionClear();
                env->DeleteLocalRef(cls);
                return false;
            }
        }
        int rc = env->RegisterNatives(cls, methods, std::size(methods));
        env->DeleteLocalRef(cls);
        if (rc == JNI_OK) return true;
        env->ExceptionDescribe();
        env->ExceptionClear();
        if (error) *error = std::string("RegisterNatives failed for ") + name;
        return false;
    };
    return bind("dev/artlet/services/HostAudioService", service_methods) &&
           bind("android/media/AudioSystem", system_methods) &&
           bind("android/media/AudioPortEventHandler", port_handler_methods) &&
           bind("android/media/audiopolicy/AudioProductStrategy", policy_methods) &&
           bind("android/media/MediaRecorder", media_recorder_methods) &&
           bind("android/media/AudioTrack", track_methods) &&
           bind("android/media/AudioRecord", record_methods);
}

} // namespace artlet::runtime::art
