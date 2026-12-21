#include "media/audio_decoder.hpp"

#include <jni.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace {
namespace audio = artlet::audio;
constexpr int kRate = 48000;
constexpr int kFrames = kRate / 100; // 10 ms of stereo output
constexpr size_t kMaxSamples = (1024 * 1024) / sizeof(int16_t);
using Pcm = std::vector<int16_t>;
using Sample = std::shared_ptr<const Pcm>;

JavaVM* vm;
jfieldID context_field, descriptor_field;
jmethodID post_event;

// SoundPool.load(Context, ...) closes the APK descriptor as soon as _load
// returns. Keep a private fd and never seek the caller's open file description.
struct Load {
    int fd = -1;
    jlong offset, length;
    jint id;
    ~Load() { if (fd >= 0) close(fd); }

    Sample decode() const {
        auto decoder = audio::Decoder::open(fd, offset, length, kRate, 2, audio::Format::S16);
        if (!decoder) return {};
        auto pcm = std::make_shared<Pcm>();
        std::array<int16_t, 8192> chunk;
        while (pcm->size() < kMaxSamples) {
            const int frames = decoder->read(reinterpret_cast<uint8_t*>(chunk.data()),
                    std::min(chunk.size(), kMaxSamples - pcm->size()) / 2);
            if (frames < 0) return {};
            if (!frames) break;
            pcm->insert(pcm->end(), chunk.begin(), chunk.begin() + 2 * frames);
        }
        return pcm->empty() ? nullptr : pcm;
    }
};

float volume(float v) { return std::isfinite(v) ? std::clamp(v, 0.f, 1.f) : 0.f; }
float speed(float v) { return std::isfinite(v) ? std::clamp(v, .5f, 2.f) : 1.f; }

struct Stream {
    Sample sample;
    int priority, loops;
    float left, right, rate;
    double position = 0;
    bool paused = false, auto_paused = false;

    bool mix(float* out, bool muted) {
        if (paused) return true;
        const auto& pcm = *sample;
        const size_t frames = pcm.size() / 2;
        for (int i = 0; i < kFrames; ++i) {
            size_t index = size_t(position);
            size_t next = index + 1 < frames ? index + 1 : (loops ? 0 : index);
            float fraction = float(position - index);
            if (!muted) {
                for (int ch = 0; ch < 2; ++ch) {
                    float a = pcm[2 * index + ch], b = pcm[2 * next + ch];
                    out[2 * i + ch] += (a + fraction * (b - a)) * (ch ? right : left) / 32768.f;
                }
            }
            position += rate;
            while (position >= frames) {
                if (!loops) return false;
                if (loops > 0) --loops;
                position -= frames;
            }
        }
        return true;
    }
};

struct Pool {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread loader, mixer;
    jweak owner = nullptr;
    bool closing = false, muted = false;
    size_t limit;
    jint next_sound = 0, next_stream = 0;
    std::deque<std::unique_ptr<Load>> queue;
    std::map<jint, Sample> sounds;
    std::map<jint, Stream> streams;
    audio::Factory output;
    int stream_type = audio::Music;

    void shutdown(JNIEnv* env) {
        {
            std::lock_guard lock(mutex);
            closing = true;
            queue.clear();
            wake.notify_all();
        }
        if (loader.joinable()) loader.join();
        if (mixer.joinable()) mixer.join();
        env->DeleteWeakGlobalRef(owner);
    }

    void load_loop() {
        JNIEnv* env = nullptr;
        if (vm->AttachCurrentThreadAsDaemon(reinterpret_cast<void**>(&env), nullptr) != JNI_OK) return;
        for (;;) {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return closing || !queue.empty(); });
            if (closing) break;
            auto job = std::move(queue.front());
            queue.pop_front();
            if (!sounds.contains(job->id)) continue;
            lock.unlock();
            Sample pcm = job->decode();
            lock.lock();
            auto it = sounds.find(job->id);
            if (closing || it == sounds.end()) continue;
            if (pcm) it->second = pcm;
            else sounds.erase(it);
            lock.unlock();
            // Framework code posts to the listener's Handler. Never enter
            // Java under a pool lock or hold the pool alive through its owner.
            if (jobject self = env->NewLocalRef(owner)) {
                env->CallVoidMethod(self, post_event, 1 /* SAMPLE_LOADED */, job->id,
                                    pcm ? 0 : -1, nullptr);
                env->DeleteLocalRef(self);
            }
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
        }
        vm->DetachCurrentThread();
    }

    bool playing() const {
        return std::any_of(streams.begin(), streams.end(),
                           [](const auto& entry) { return !entry.second.paused; });
    }

    void mix_loop() {
        std::unique_ptr<audio::Output> sink(output ? output(kRate, 2, audio::Format::Float) : nullptr);
        if (sink) {
            sink->set_stream_type(stream_type);
            sink->play(true);
        }
        std::unique_lock lock(mutex);
        while (!closing) {
            wake.wait(lock, [&] { return closing || playing(); });
            if (closing) break;
            std::array<float, kFrames * 2> block{};
            if (sink && !sink->connected()) sink.reset();
            if (sink && sink->queued() >= int(2 * sizeof(block))) {
                wake.wait_for(lock, std::chrono::milliseconds(4));
                continue;
            }
            for (auto it = streams.begin(); it != streams.end();) {
                if (it->second.mix(block.data(), muted)) ++it;
                else it = streams.erase(it);
            }
            bool drain = !playing();
            lock.unlock();
            if (sink) {
                for (auto& value : block) value = std::clamp(value, -1.f, 1.f);
                if (!sink->put(block.data(), sizeof(block))) sink.reset();
                else if (drain) sink->drain();
            }
            // The headless backend still needs a clock for stream expiry.
            if (!sink) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            lock.lock();
        }
    }
};

std::mutex registry_mutex;
std::map<jlong, std::shared_ptr<Pool>> pools;
jlong next_pool = 0;
audio::Factory factory;
bool shutting_down = false;

std::shared_ptr<Pool> lookup(JNIEnv* env, jobject self) {
    std::lock_guard lock(registry_mutex);
    auto it = pools.find(env->GetLongField(self, context_field));
    return it == pools.end() ? nullptr : it->second;
}

jint setup(JNIEnv* env, jobject self, jint max_streams, jobject attributes, jstring) {
    int stream_type = audio::Music;
    if (attributes) {
        auto usage = env->GetMethodID(env->GetObjectClass(attributes), "getUsage", "()I");
        if (!usage) return -1;
        stream_type = audio::stream_for_usage(env->CallIntMethod(attributes, usage));
        if (env->ExceptionCheck()) return -1;
    }
    std::lock_guard lock(registry_mutex);
    if (shutting_down || env->GetLongField(self, context_field)) return -1;
    auto pool = std::make_shared<Pool>();
    pool->limit = std::clamp(max_streams, 1, 32);
    pool->output = factory;
    pool->stream_type = stream_type;
    pool->owner = env->NewWeakGlobalRef(self);
    if (!pool->owner) return -1;
    pools.emplace(++next_pool, pool);
    env->SetLongField(self, context_field, next_pool);
    return 0;
}

void release(JNIEnv* env, jobject self) {
    std::shared_ptr<Pool> pool;
    {
        std::lock_guard lock(registry_mutex);
        auto entry = pools.extract(env->GetLongField(self, context_field));
        env->SetLongField(self, context_field, 0);
        if (entry.empty()) return;
        pool = std::move(entry.mapped());
    }
    pool->shutdown(env);
}

jint load(JNIEnv* env, jobject self, jobject descriptor, jlong offset, jlong length, jint) {
    auto pool = lookup(env, self);
    if (!pool || !descriptor || offset < 0 || length <= 0) return 0;
    auto job = std::make_unique<Load>();
    job->fd = fcntl(env->GetIntField(descriptor, descriptor_field), F_DUPFD_CLOEXEC, 0);
    struct stat st{};
    if (job->fd < 0 || fstat(job->fd, &st) || !S_ISREG(st.st_mode) ||
        offset > st.st_size || length > st.st_size - offset) return 0;
    job->offset = offset;
    job->length = length;
    std::lock_guard lock(pool->mutex);
    if (pool->closing || pool->next_sound == INT32_MAX) return 0;
    if (!pool->loader.joinable()) {
        try { pool->loader = std::thread(&Pool::load_loop, pool.get()); }
        catch (const std::system_error&) { return 0; }
    }
    jint id = job->id = ++pool->next_sound;
    pool->sounds.emplace(id, nullptr);
    pool->queue.push_back(std::move(job));
    pool->wake.notify_all();
    return id;
}

jboolean unload(JNIEnv* env, jobject self, jint id) {
    auto pool = lookup(env, self);
    if (!pool) return JNI_FALSE;
    std::lock_guard lock(pool->mutex);
    return pool->sounds.erase(id) != 0;
}

jint play(JNIEnv* env, jobject self, jint sound, jfloat left, jfloat right,
          jint priority, jint loops, jfloat rate, jint) {
    auto pool = lookup(env, self);
    if (!pool) return 0;
    std::lock_guard lock(pool->mutex);
    auto it = pool->sounds.find(sound);
    if (pool->closing || it == pool->sounds.end() || !it->second || pool->next_stream == INT32_MAX)
        return 0;
    auto& streams = pool->streams;
    if (streams.size() >= pool->limit) {
        // std::map iteration breaks priority ties by oldest stream ID.
        auto victim = std::min_element(streams.begin(), streams.end(), [](auto& a, auto& b) {
            return a.second.priority < b.second.priority;
        });
        if (victim->second.priority > priority) return 0;
        streams.erase(victim);
    }
    if (!pool->mixer.joinable()) {
        try { pool->mixer = std::thread(&Pool::mix_loop, pool.get()); }
        catch (const std::system_error&) { return 0; }
    }
    jint stream = ++pool->next_stream;
    streams.emplace(stream, Stream{it->second, priority, loops, volume(left), volume(right), speed(rate)});
    pool->wake.notify_all();
    return stream;
}

template<class F>
void update(JNIEnv* env, jobject self, F fn) {
    if (auto pool = lookup(env, self)) {
        std::lock_guard lock(pool->mutex);
        if (pool->closing) return;
        fn(*pool);
        pool->wake.notify_all();
    }
}

template<class F>
void change(JNIEnv* env, jobject self, jint id, F fn) {
    update(env, self, [&](Pool& pool) {
        auto it = pool.streams.find(id);
        if (it != pool.streams.end()) fn(it->second);
    });
}

void pause_stream(JNIEnv* e, jobject p, jint id) {
    change(e, p, id, [](Stream& s) { s.paused = true; s.auto_paused = false; });
}
void resume_stream(JNIEnv* e, jobject p, jint id) {
    change(e, p, id, [](Stream& s) { s.paused = s.auto_paused = false; });
}
void auto_pause(JNIEnv* e, jobject p) {
    update(e, p, [](Pool& pool) {
        for (auto& [id, s] : pool.streams) if (!s.paused) s.paused = s.auto_paused = true;
    });
}
void auto_resume(JNIEnv* e, jobject p) {
    update(e, p, [](Pool& pool) {
        for (auto& [id, s] : pool.streams) if (s.auto_paused) s.paused = s.auto_paused = false;
    });
}
void stop(JNIEnv* e, jobject p, jint id) {
    update(e, p, [&](Pool& pool) { pool.streams.erase(id); });
}
void mute(JNIEnv* e, jobject p, jboolean muted) {
    update(e, p, [&](Pool& pool) { pool.muted = muted; });
}
void set_volume(JNIEnv* e, jobject p, jint id, jfloat l, jfloat r) {
    change(e, p, id, [&](Stream& s) { s.left = volume(l); s.right = volume(r); });
}
void set_priority(JNIEnv* e, jobject p, jint id, jint priority) {
    change(e, p, id, [&](Stream& s) { s.priority = priority; });
}
void set_loop(JNIEnv* e, jobject p, jint id, jint loops) {
    change(e, p, id, [&](Stream& s) { s.loops = loops; });
}
void set_rate(JNIEnv* e, jobject p, jint id, jfloat rate) {
    change(e, p, id, [&](Stream& s) { s.rate = speed(rate); });
}

#define METHOD(name, sig, fn) {const_cast<char*>(name), const_cast<char*>(sig), reinterpret_cast<void*>(fn)}
const JNINativeMethod methods[] = {
    METHOD("native_setup", "(ILjava/lang/Object;Ljava/lang/String;)I", setup),
    METHOD("native_release", "()V", release),
    METHOD("_load", "(Ljava/io/FileDescriptor;JJI)I", load),
    METHOD("unload", "(I)Z", unload),
    METHOD("_play", "(IFFIIFI)I", play),
    METHOD("pause", "(I)V", pause_stream),
    METHOD("resume", "(I)V", resume_stream),
    METHOD("autoPause", "()V", auto_pause),
    METHOD("autoResume", "()V", auto_resume),
    METHOD("stop", "(I)V", stop),
    METHOD("_mute", "(Z)V", mute),
    METHOD("_setVolume", "(IFF)V", set_volume),
    METHOD("setPriority", "(II)V", set_priority),
    METHOD("setLoop", "(II)V", set_loop),
    METHOD("setRate", "(IF)V", set_rate),
};
#undef METHOD
} // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* java_vm, void*) {
    vm = java_vm;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    jclass cls = env->FindClass("android/media/SoundPool");
    if (!cls) return JNI_ERR;
    context_field = env->GetFieldID(cls, "mNativeContext", "J");
    if (!context_field) return JNI_ERR;
    post_event = env->GetMethodID(cls, "postEventFromNative", "(IIILjava/lang/Object;)V");
    if (!post_event) return JNI_ERR;
    jclass fd = env->FindClass("java/io/FileDescriptor");
    if (!fd) return JNI_ERR;
    descriptor_field = env->GetFieldID(fd, "descriptor", "I");
    if (!descriptor_field || env->RegisterNatives(cls, methods, std::size(methods)) != JNI_OK)
        return JNI_ERR;
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void artlet_soundpool_configure(audio::Factory output) {
    std::lock_guard lock(registry_mutex);
    factory = output;
    shutting_down = false;
}

extern "C" JNIEXPORT void artlet_soundpool_shutdown(JNIEnv* env) {
    decltype(pools) remaining;
    {
        std::lock_guard lock(registry_mutex);
        shutting_down = true;
        remaining.swap(pools);
    }
    for (auto& [id, pool] : remaining) pool->shutdown(env);
}
