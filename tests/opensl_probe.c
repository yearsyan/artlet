// Guest integration test built with the NDK's real vtables and data locators.
#define _GNU_SOURCE
#include <jni.h>
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#define STR_(x) #x
#define STR(x) STR_(x)
#define CHECK(x) do { if (!(x)) return STR(__LINE__) " " #x; } while (0)
#define CALL(h, method, ...) (*(h))->method(h, ##__VA_ARGS__)
#define OK(h, method, ...) CHECK(CALL(h, method, ##__VA_ARGS__) == SL_RESULT_SUCCESS)
#define NEED SL_RESULT_PRECONDITIONS_VIOLATED
#define INVALID SL_RESULT_PARAMETER_INVALID
#define SHORT SL_RESULT_BUFFER_INSUFFICIENT
#define UNSUPPORTED SL_RESULT_FEATURE_UNSUPPORTED
#ifdef WITH_OBOE
#include "oboe_probe.h"
#endif

static SLDataLocator_AndroidSimpleBufferQueue queue = {
    SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2
};
static SLDataLocator_IODevice mic = {
    SL_DATALOCATOR_IODEVICE, SL_IODEVICE_AUDIOINPUT, SL_DEFAULTDEVICEID_AUDIOINPUT, NULL
};

static const char* configure(SLObjectItf obj, SLAndroidConfigurationItf* out, int input) {
    SLAndroidConfigurationItf c;
    OK(obj, GetInterface, SL_IID_ANDROIDCONFIGURATION, &c);
    *out = c;
    const SLchar* key = input ? SL_ANDROID_KEY_RECORDING_PRESET : SL_ANDROID_KEY_STREAM_TYPE;
    const SLchar* wrong = input ? SL_ANDROID_KEY_STREAM_TYPE : SL_ANDROID_KEY_RECORDING_PRESET;
    SLuint32 size = 0, v = 101;
    OK(c, GetConfiguration, key, &size, NULL);
    CHECK(size == sizeof v);
    OK(c, GetConfiguration, key, &size, &v);
    CHECK(v == (input ? SL_ANDROID_RECORDING_PRESET_GENERIC : SL_ANDROID_STREAM_MEDIA));
    size = 2;
    v = 99;
    CHECK(CALL(c, GetConfiguration, key, &size, &v) == SHORT && size == 4 && v == 99);
    CHECK(CALL(c, SetConfiguration, key, &v, 2) == SHORT);
    CHECK(CALL(c, SetConfiguration, key, &v, 4) == INVALID);
    CHECK(CALL(c, GetConfiguration, wrong, &size, &v) == INVALID);
    CHECK(CALL(c, GetConfiguration, key, NULL, &v) == INVALID);
    CHECK(CALL(c, SetConfiguration, SL_ANDROID_KEY_PERFORMANCE_MODE, &v, 4) == INVALID);
    SLuint32 desired = input ? SL_ANDROID_RECORDING_PRESET_VOICE_COMMUNICATION : SL_ANDROID_STREAM_ALARM;
    OK(c, SetConfiguration, key, &desired, 4);
    SLuint32 perf = SL_ANDROID_PERFORMANCE_POWER_SAVING;
    OK(c, SetConfiguration, SL_ANDROID_KEY_PERFORMANCE_MODE, &perf, sizeof perf);
    OK(obj, Realize, SL_BOOLEAN_FALSE);
    CHECK(CALL(c, SetConfiguration, key, &desired, 4) == NEED);
    OK(c, GetConfiguration, key, &size, &v);
    CHECK(v == desired);
    OK(c, GetConfiguration, SL_ANDROID_KEY_PERFORMANCE_MODE, &size, &v);
    CHECK(v == perf);
    return NULL;
}

static const char* routing(JNIEnv* env, SLAndroidConfigurationItf c, int input) {
    jobject proxy = NULL, other = NULL;
    CHECK(CALL(c, AcquireJavaProxy, 99, &proxy) == INVALID);
    OK(c, AcquireJavaProxy, SL_ANDROID_JAVA_PROXY_ROUTING, &proxy);
    CHECK(CALL(c, AcquireJavaProxy, SL_ANDROID_JAVA_PROXY_ROUTING, &other) == NEED);
    jclass cls = (*env)->FindClass(env, "android/media/AudioRouting");
    CHECK(proxy && cls && (*env)->IsInstanceOf(env, proxy, cls));
    jmethodID routed = (*env)->GetMethodID(env, cls, "getRoutedDevice", "()Landroid/media/AudioDeviceInfo;");
    jmethodID prefer = (*env)->GetMethodID(env, cls, "setPreferredDevice", "(Landroid/media/AudioDeviceInfo;)Z");
    jmethodID get = (*env)->GetMethodID(env, cls, "getPreferredDevice", "()Landroid/media/AudioDeviceInfo;");
    CHECK(routed && prefer && get);
    jobject dev = (*env)->CallObjectMethod(env, proxy, routed);
    CHECK(dev);
    jclass info = (*env)->GetObjectClass(env, dev);
    jmethodID type = (*env)->GetMethodID(env, info, "getType", "()I");
    CHECK(type && (*env)->CallIntMethod(env, dev, type) == (input ? 15 : 2));
    CHECK((*env)->CallBooleanMethod(env, proxy, prefer, dev));
    jobject preferred = (*env)->CallObjectMethod(env, proxy, get);
    CHECK((*env)->IsSameObject(env, preferred, dev));
    jobject copy = (*env)->NewLocalRef(env, proxy);
    OK(c, ReleaseJavaProxy, SL_ANDROID_JAVA_PROXY_ROUTING);
    CHECK(!(*env)->CallObjectMethod(env, copy, routed));
    CHECK(CALL(c, ReleaseJavaProxy, SL_ANDROID_JAVA_PROXY_ROUTING) == INVALID);
    CHECK(!(*env)->ExceptionCheck(env));
    return NULL;
}

enum { FRAMES = 960 };
struct Events {
    atomic_int complete, bad;
    atomic_uint flags;
    int from_file;
    int16_t samples[2][FRAMES];
};

static void recorded(SLAndroidSimpleBufferQueueItf q, void* ctx) {
    struct Events* e = ctx;
    int n = atomic_load(&e->complete);
    int16_t* data = e->samples[n % 2];
    // Clock and dummy devices return zeros. The disk device reads 0x2121.
    // Ignore resampling transients at the ends, but reject untouched sentinels.
    for (int i = 0; i < FRAMES; ++i) {
        if (data[i] == 0x5a5a || (!e->from_file && data[i])) atomic_store(&e->bad, 1);
        if (e->from_file && i >= 32 && i < FRAMES - 32 &&
            (data[i] < 8400 || data[i] > 8560)) atomic_store(&e->bad, 1);
    }
    if (n < 2) {
        memset(data, 0x5a, sizeof(e->samples[0]));
        if (CALL(q, Enqueue, data, sizeof(e->samples[0]))) atomic_store(&e->bad, 1);
    }
    atomic_fetch_add(&e->complete, 1);
}

static void record_event(SLRecordItf r, void* ctx, SLuint32 event) {
    (void)r;
    atomic_fetch_or(&((struct Events*)ctx)->flags, event);
}

static void play_event(SLPlayItf p, void* ctx, SLuint32 event) {
    (void)p;
    atomic_fetch_or((atomic_uint*)ctx, event);
}

struct CloseContext {
    SLObjectItf object;
    atomic_int result;
};

static void close_from_callback(SLBufferQueueItf q, void* ctx) {
    struct CloseContext* c = ctx;
    SLBufferQueueState state;
    int ok = CALL(q, Clear) == 0 && CALL(q, GetState, &state) == 0 &&
             state.count == 0 && state.playIndex == 0;
    CALL(c->object, Destroy);
    atomic_store(&c->result, ok ? 1 : -1);
}

static const char* recorder(JNIEnv* env, SLEngineItf engine) {
    SLDataFormat_PCM pcm = {SL_DATAFORMAT_PCM, 1, SL_SAMPLINGRATE_48, 16, 16,
                             SL_SPEAKER_FRONT_CENTER, SL_BYTEORDER_LITTLEENDIAN};
    SLDataSource source = {&mic, NULL};
    SLDataSink sink = {&queue, &pcm};
    SLInterfaceID ids[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_ANDROIDCONFIGURATION,
                           SL_IID_ANDROIDACOUSTICECHOCANCELLATION};
    SLboolean required[] = {1, 1, 1};
    SLObjectItf obj;
    CHECK(CALL(engine, CreateAudioRecorder, &obj, &source, &sink, 3, ids, required) == UNSUPPORTED && !obj);
    required[2] = 0;
    OK(engine, CreateAudioRecorder, &obj, &source, &sink, 3, ids, required);
    SLRecordItf rec;
    CHECK(CALL(obj, GetInterface, SL_IID_RECORD, &rec) == NEED && !rec);
    SLAndroidConfigurationItf c;
    const char* error = configure(obj, &c, 1);
    if (error) return error;
    SLAndroidAcousticEchoCancellationItf aec;
    CHECK(CALL(obj, GetInterface, ids[2], &aec) == UNSUPPORTED && !aec);
    struct SLInterfaceID_ copied = *SL_IID_RECORD;
    OK(obj, GetInterface, &copied, &rec);
    SLAndroidSimpleBufferQueueItf q;
    OK(obj, GetInterface, ids[0], &q);
    struct Events e = {0};
    e.from_file = access("/data/user/0/dev.artlet.factorytest/input.pcm", F_OK) == 0;
    memset(e.samples, 0x5a, sizeof e.samples);
    SLuint32 size = sizeof(e.samples[0]), state, ms;
    OK(q, RegisterCallback, recorded, &e);
    OK(rec, RegisterCallback, record_event, &e);
    CHECK(CALL(rec, SetPositionUpdatePeriod, 0) == INVALID);
    CHECK(CALL(rec, GetMarkerPosition, &ms) == NEED);
    OK(rec, SetMarkerPosition, 25);
    OK(rec, SetPositionUpdatePeriod, 10);
    OK(rec, SetDurationLimit, 80);
    const SLuint32 mask = SL_RECORDEVENT_HEADATLIMIT | SL_RECORDEVENT_HEADATMARKER |
                          SL_RECORDEVENT_HEADATNEWPOS | SL_RECORDEVENT_BUFFER_FULL;
    OK(rec, SetCallbackEventsMask, mask);
    CHECK(CALL(q, Enqueue, e.samples[0], size - 1) == INVALID);
    OK(q, Enqueue, e.samples[0], size);
    OK(q, Enqueue, e.samples[1], size);
    CHECK(CALL(q, Enqueue, e.samples[0], size) == SHORT);
    OK(rec, SetRecordState, SL_RECORDSTATE_PAUSED);
    CHECK(CALL(q, RegisterCallback, NULL, NULL) == NEED);
    OK(q, Clear);
    CHECK(!atomic_load(&e.complete) && e.samples[0][0] == 0x5a5a);
    OK(q, Enqueue, e.samples[0], size);
    OK(q, Enqueue, e.samples[1], size);
    OK(rec, SetRecordState, SL_RECORDSTATE_RECORDING);
    for (int n = 0; n < 1500 && !(atomic_load(&e.flags) & SL_RECORDEVENT_HEADATLIMIT); ++n)
        usleep(1000);
    CHECK(atomic_load(&e.complete) == 4 && !atomic_load(&e.bad));
    CHECK((atomic_load(&e.flags) & mask) == mask);
    OK(rec, GetRecordState, &state);
    CHECK(state == SL_RECORDSTATE_STOPPED);
    OK(rec, GetPosition, &ms);
    CHECK(ms == 80);
    SLAndroidSimpleBufferQueueState qs;
    OK(q, GetState, &qs);
    CHECK(qs.count == 0 && qs.index == 4);
    OK(q, Clear);
    OK(q, GetState, &qs);
    CHECK(!qs.count && !qs.index);
    OK(rec, ClearMarkerPosition);
    OK(rec, SetDurationLimit, 0);
    OK(rec, SetRecordState, SL_RECORDSTATE_RECORDING);
    error = routing(env, c, 1);
    if (error) return error;
    OK(rec, SetRecordState, SL_RECORDSTATE_STOPPED);
    CALL(obj, Destroy);
    return NULL;
}

static const char* player(JNIEnv* env, SLEngineItf engine, SLObjectItf mix) {
    SLDataLocator_BufferQueue loc = {SL_DATALOCATOR_BUFFERQUEUE, 2};
    SLAndroidDataFormat_PCM_EX pcm = {SL_ANDROID_DATAFORMAT_PCM_EX, 2, SL_SAMPLINGRATE_48,
        24, 24, SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT,
        SL_BYTEORDER_LITTLEENDIAN, SL_ANDROID_PCM_REPRESENTATION_SIGNED_INT};
    SLDataSource source = {&loc, &pcm};
    SLDataLocator_OutputMix output = {SL_DATALOCATOR_OUTPUTMIX, mix};
    SLDataSink sink = {&output, NULL};
    SLInterfaceID ids[] = {SL_IID_BUFFERQUEUE, SL_IID_ANDROIDCONFIGURATION, SL_IID_VOLUME,
                           SL_IID_MUTESOLO, SL_IID_PLAYBACKRATE, SL_IID_PREFETCHSTATUS};
    SLboolean required[] = {1, 1, 1, 1, 1, 1};
    SLObjectItf obj;
    OK(engine, CreateAudioPlayer, &obj, &source, &sink, 6, ids, required);
    SLAndroidConfigurationItf c;
    const char* error = configure(obj, &c, 0);
    if (error) return error;
    SLBufferQueueItf q;
    SLPlayItf p;
    SLVolumeItf volume;
    SLMuteSoloItf ms;
    SLPlaybackRateItf rate;
    SLPrefetchStatusItf pre;
    OK(obj, GetInterface, SL_IID_PLAY, &p);
    OK(obj, GetInterface, ids[0], &q);
    OK(obj, GetInterface, ids[2], &volume);
    OK(obj, GetInterface, ids[3], &ms);
    OK(obj, GetInterface, ids[4], &rate);
    OK(obj, GetInterface, ids[5], &pre);
    SLuint8 channels;
    OK(ms, GetNumChannels, &channels);
    CHECK(channels == 2);
    OK(ms, SetChannelMute, 0, 1);
    CHECK(CALL(ms, SetChannelSolo, 2, 0) == INVALID);
    OK(volume, SetVolumeLevel, -300);
    SLmillibel level;
    OK(volume, GetVolumeLevel, &level);
    CHECK(level == -300 && CALL(volume, SetVolumeLevel, 1) == INVALID);
    OK(volume, EnableStereoPosition, 1);
    OK(volume, SetStereoPosition, 200);
    SLpermille n;
    OK(rate, SetRate, 900);
    OK(rate, GetRate, &n);
    CHECK(n == 900);
    SLmillisecond t;
    OK(p, GetDuration, &t);
    CHECK(t == SL_TIME_UNKNOWN);
    atomic_uint flags = 0;
    OK(p, RegisterCallback, play_event, &flags);
    OK(p, SetCallbackEventsMask, SL_PLAYEVENT_HEADATEND | SL_PLAYEVENT_HEADATMARKER);
    OK(p, SetMarkerPosition, 5);
    void* lib = dlopen("/data/user/0/dev.artlet.factorytest/libaudio_callback.so", RTLD_NOW);
    CHECK(lib);
    slBufferQueueCallback cb = dlsym(lib, "once");
    CHECK(cb);
    atomic_int calls = 0;
    OK(q, RegisterCallback, cb, &calls);
    Dl_info info;
    CHECK(!dlclose(lib) && dladdr(cb, &info));
    unsigned char samples[4800 * 6];
    memset(samples, 37, sizeof samples);
    OK(q, Enqueue, samples, sizeof samples);
    OK(pre, GetFillLevel, &n);
    CHECK(n == 500);
    OK(p, SetPlayState, SL_PLAYSTATE_PLAYING);
    error = routing(env, c, 0);
    if (error) return error;
    for (int i = 0; i < 1500 && !(atomic_load(&flags) & SL_PLAYEVENT_HEADATEND); ++i)
        usleep(1000);
    CHECK(atomic_load(&flags) & SL_PLAYEVENT_HEADATMARKER);
    CHECK(atomic_load(&calls) == 1);
    OK(p, GetPosition, &t);
    CHECK(t == 100);
    CHECK(samples[0] == 37 && samples[1] == 37);
    OK(p, SetPlayState, SL_PLAYSTATE_PAUSED);
    OK(p, SetPlayState, SL_PLAYSTATE_STOPPED);
    OK(q, RegisterCallback, NULL, NULL);
    CHECK(!dladdr(cb, &info));
    struct CloseContext close = { .object = obj };
    OK(q, RegisterCallback, close_from_callback, &close);
    OK(q, Enqueue, samples, sizeof samples);
    OK(q, Enqueue, samples, sizeof samples);
    OK(p, SetPlayState, SL_PLAYSTATE_PLAYING);
    for (int i = 0; i < 1500 && !atomic_load(&close.result); ++i) usleep(1000);
    CHECK(atomic_load(&close.result) == 1);
    return NULL;
}

#ifdef WITH_MEDIA
#include "opensl_media_probe.h"
#endif

static const char* probe(JNIEnv* env) {
    static const char* names[] = {
#include "opensl_exports.inc"
    };
    void* lib = dlopen("libOpenSLES.so", RTLD_NOW);
    CHECK(lib);
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) {
        void* symbol = dlsym(lib, names[i]);
        if (!symbol || (!strncmp(names[i], "SL_IID_", 7) && !*(SLInterfaceID*)symbol)) return names[i];
    }
    CHECK(!dlclose(lib));
    SLuint32 n, seen = 0;
    CHECK(!slQueryNumSupportedEngineInterfaces(&n) && n);
    SLInterfaceID id;
    for (unsigned i = 0; i < n; ++i) {
        CHECK(!slQuerySupportedEngineInterfaces(i, &id) && id);
        seen |= !memcmp(id, SL_IID_ENGINE, sizeof *id);
    }
    CHECK(seen && slQuerySupportedEngineInterfaces(n, &id) == INVALID);
    SLObjectItf obj, mix;
    SLEngineItf engine;
    SLEngineOption option = {SL_ENGINEOPTION_THREADSAFE, 1};
    CHECK(slCreateEngine(&obj, 1, NULL, 0, NULL, NULL) == INVALID);
    CHECK(!slCreateEngine(&obj, 1, &option, 0, NULL, NULL));
    OK(obj, Realize, 0);
    OK(obj, GetInterface, SL_IID_ENGINE, &engine);
    OK(engine, QueryNumSupportedInterfaces, SL_OBJECTID_AUDIORECORDER, &n);
    CHECK(n >= 4);
    for (unsigned i = 0; i < n; ++i) {
        OK(engine, QuerySupportedInterfaces, SL_OBJECTID_AUDIORECORDER, i, &id);
        CHECK(id);
    }
    SLint16 len = 0;
    OK(engine, QuerySupportedExtension, 0, NULL, &len);
    SLchar ext[64];
    CHECK(len > 1 && len <= sizeof ext);
    OK(engine, QuerySupportedExtension, 0, ext, &len);
    OK(engine, IsExtensionSupported, ext, &seen);
    CHECK(seen && !strncmp((char*)ext, "ANDROID_SDK_LEVEL_", 18));
    OK(engine, CreateOutputMix, &mix, 0, NULL, NULL);
    OK(mix, Realize, 0);
    const char* issue = recorder(env, engine);
    if (!issue) issue = player(env, engine, mix);
#ifdef WITH_MEDIA
    if (!issue) issue = media_probe(engine, mix);
#endif
    CALL(mix, Destroy);
    CALL(obj, Destroy);
#ifdef WITH_OBOE
    if (!issue) issue = oboe_probe();
#endif
    return issue;
}

JNIEXPORT jstring JNICALL
Java_dev_artlet_factorytest_MainActivity_nativeRunAbiFamiliesProbe(JNIEnv* env, jclass cls) {
    (void)cls;
    const char* issue = probe(env);
    int file = access("/data/user/0/dev.artlet.factorytest/input.pcm", F_OK) == 0;
    return (*env)->NewStringUTF(env, issue ? issue : (file ? "OPENSL_DISK_OK" : "OPENSL_OK"));
}
