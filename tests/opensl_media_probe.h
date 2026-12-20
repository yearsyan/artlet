// Included by opensl_probe.c. Only the public Android NDK ABI is used here.
#include <fcntl.h>
#include <stdio.h>

#define APP "/data/user/0/dev.artlet.factorytest/"
#define FILE_URI "file://" APP "clip%20."
static SLDataFormat_MIME mime = {SL_DATAFORMAT_MIME, NULL, SL_CONTAINERTYPE_UNSPECIFIED};
struct MediaEvents {
    atomic_uint prefetch, events, buffers, signal, error;
    int16_t samples[701];
};

static void media_queue(SLAndroidSimpleBufferQueueItf q, void* context) {
    struct MediaEvents* m = context;
    unsigned signal = 0;
    for (unsigned i = 0; i < 701; ++i)
        signal += m->samples[i] > 300 || m->samples[i] < -300;
    atomic_fetch_add(&m->signal, signal);
    atomic_fetch_add(&m->buffers, 1);
    if (CALL(q, Enqueue, m->samples, sizeof(m->samples))) atomic_store(&m->error, 1);
}

static void media_play(SLPlayItf p, void* context, SLuint32 event) {
    atomic_fetch_or(&((struct MediaEvents*)context)->events, event);
}

static void media_ready(SLPrefetchStatusItf p, void* context, SLuint32 event) {
    atomic_fetch_or(&((struct MediaEvents*)context)->prefetch, event);
}

static int wait_for(atomic_uint* bits, unsigned mask) {
    for (int i = 0; i < 3000; ++i) {
        if ((atomic_load(bits) & mask) == mask) return 1;
        usleep(1000);
    }
    return 0;
}

static const char* decode_probe(SLEngineItf engine, const char* uri, int failure) {
    struct MediaEvents m = {0};
    SLDataLocator_URI file = {SL_DATALOCATOR_URI, (SLchar*)uri};
    SLDataSource source = {&file, &mime};
    SLDataFormat_PCM pcm = {SL_DATAFORMAT_PCM, 1, SL_SAMPLINGRATE_24, 16, 16,
                            SL_SPEAKER_FRONT_CENTER, SL_BYTEORDER_LITTLEENDIAN};
    SLDataSink sink = {&queue, &pcm};
    SLInterfaceID ids[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_PREFETCHSTATUS,
                           SL_IID_SEEK, SL_IID_VOLUME};
    SLboolean required[] = {1, 1, 1, 0};
    SLObjectItf obj;
    OK(engine, CreateAudioPlayer, &obj, &source, &sink, 4, ids, required);
    OK(obj, Realize, 0);
    SLAndroidSimpleBufferQueueItf q;
    SLPrefetchStatusItf pre;
    SLPlayItf play;
    SLVolumeItf volume;
    CHECK(CALL(obj, GetInterface, SL_IID_VOLUME, &volume) == UNSUPPORTED);
    OK(obj, GetInterface, SL_IID_PLAY, &play);
    OK(obj, GetInterface, ids[0], &q);
    OK(obj, GetInterface, ids[1], &pre);
    OK(pre, RegisterCallback, media_ready, &m);
    OK(pre, SetCallbackEventsMask, 3);
    OK(play, RegisterCallback, media_play, &m);
    OK(play, SetCallbackEventsMask, SL_PLAYEVENT_HEADATEND);
    OK(q, RegisterCallback, media_queue, &m);
    OK(q, Enqueue, m.samples, sizeof(m.samples));
    OK(play, SetPlayState, SL_PLAYSTATE_PAUSED);
    CHECK(wait_for(&m.prefetch, 3) && !atomic_load(&m.buffers));
    SLuint32 state;
    SLpermille fill;
    OK(pre, GetPrefetchStatus, &state);
    OK(pre, GetFillLevel, &fill);
    if (failure) {
        CHECK(state == SL_PREFETCHSTATUS_UNDERFLOW && !fill);
        CALL(obj, Destroy);
        return NULL;
    }
    CHECK(state == SL_PREFETCHSTATUS_SUFFICIENTDATA && fill == 1000);
    OK(play, SetPlayState, SL_PLAYSTATE_PLAYING);
    CHECK(wait_for(&m.events, SL_PLAYEVENT_HEADATEND));
    CHECK(!atomic_load(&m.error) && atomic_load(&m.signal) > 6500);
    unsigned count = atomic_load(&m.buffers);
    CHECK(count >= 16 && count <= 20);
    SLmillisecond position;
    OK(play, GetPosition, &position);
    CHECK(position > 425 && position < 570);
    OK(q, Clear);
    CALL(obj, Destroy);
    return NULL;
}

static const char* playback_probe(SLEngineItf engine, SLObjectItf mix, int asset) {
    struct MediaEvents m = {0};
    SLDataLocator_OutputMix out = {SL_DATALOCATOR_OUTPUTMIX, mix};
    SLDataSink sink = {&out, NULL};
    SLDataLocator_URI file = {SL_DATALOCATOR_URI, (SLchar*)FILE_URI "mp3"};
    SLDataLocator_AndroidFD slice = {SL_DATALOCATOR_ANDROIDFD, -1, 37, -1};
    SLDataSource source = {&file, &mime};
    SLInterfaceID ids[] = {SL_IID_SEEK, SL_IID_PREFETCHSTATUS, SL_IID_VOLUME};
    SLboolean required[] = {1, 1, 1};
    SLObjectItf obj;
    int fd = -1;
    if (asset) {
        slice.fd = fd = open(asset == 1 ? APP "asset.bin" : APP "clip .flac", O_RDONLY);
        CHECK(fd >= 0);
        source.pLocator = &slice;
        slice.length = lseek(fd, 0, SEEK_END);
        CHECK(slice.length > 90 && lseek(fd, 11, SEEK_SET) == 11);
        CHECK(CALL(engine, CreateAudioPlayer, &obj, &source, &sink, 3, ids, required) == INVALID && !obj);
        if (asset == 2) {
            slice.offset = 0;
            slice.length = SL_DATALOCATOR_ANDROIDFD_USE_FILE_SIZE;
        } else slice.length -= 90;
    }
    OK(engine, CreateAudioPlayer, &obj, &source, &sink, 3, ids, required);
    int other = -1;
    if (asset) {
        other = dup(fd);
        CHECK(other >= 0 && !close(fd));
    }
    OK(obj, Realize, 0);
    SLPlayItf play;
    SLSeekItf seek;
    SLPrefetchStatusItf pre;
    OK(obj, GetInterface, SL_IID_PLAY, &play);
    OK(obj, GetInterface, ids[0], &seek);
    OK(obj, GetInterface, ids[1], &pre);
    OK(pre, RegisterCallback, media_ready, &m);
    OK(pre, SetCallbackEventsMask, 3);
    OK(play, RegisterCallback, media_play, &m);
    OK(play, SetMarkerPosition, 305);
    OK(play, SetCallbackEventsMask, SL_PLAYEVENT_HEADATEND | SL_PLAYEVENT_HEADATMARKER);
    if (asset == 2) OK(seek, SetPosition, 225, SL_SEEKMODE_FAST);
    OK(play, SetPlayState, SL_PLAYSTATE_PAUSED);
    CHECK(wait_for(&m.prefetch, 3));
    SLmillisecond pos, duration;
    OK(play, GetDuration, &duration);
    CHECK(duration >= 450 && duration < 570);
    CHECK(CALL(seek, SetPosition, 0, 3) == INVALID);
    if (asset != 2) OK(seek, SetPosition, 225, SL_SEEKMODE_ACCURATE);
    OK(play, GetPosition, &pos);
    CHECK(pos == 225);
    if (asset == 1) {
        SLboolean loop;
        SLmillisecond first, last;
        CHECK(CALL(seek, SetLoop, 1, 12, 200) == UNSUPPORTED);
        OK(seek, SetLoop, 1, 0, SL_TIME_UNKNOWN);
        OK(seek, GetLoop, &loop, &first, &last);
        CHECK(loop && first == 0 && last == SL_TIME_UNKNOWN);
    }
    OK(play, SetPlayState, SL_PLAYSTATE_PLAYING);
    CHECK(wait_for(&m.events, SL_PLAYEVENT_HEADATMARKER));
    if (asset == 1) {
        atomic_store(&m.events, 0);
        CHECK(wait_for(&m.events, SL_PLAYEVENT_HEADATMARKER));
        CHECK(!(atomic_load(&m.events) & SL_PLAYEVENT_HEADATEND));
        OK(seek, SetLoop, 0, 0, SL_TIME_UNKNOWN);
    }
    CHECK(wait_for(&m.events, SL_PLAYEVENT_HEADATEND));
    OK(play, GetPosition, &pos);
    CHECK(pos > 420 && pos < 570);
    OK(play, SetPlayState, SL_PLAYSTATE_STOPPED);
    OK(play, GetPosition, &pos);
    CHECK(!pos);
    CALL(obj, Destroy);
    if (asset) CHECK(lseek(other, 0, SEEK_CUR) == 11 && !close(other));
    return NULL;
}

static SLresult encoded_cb(SLAndroidBufferQueueItf self, void* context, void* token,
                           void* data, SLuint32 size, SLuint32 used,
                           const SLAndroidBufferItem* items, SLuint32 length) {
    atomic_uint* received = context;
    SLAndroidBufferQueueState state;
    if (CALL(self, GetState, &state) || length != 12 || !items ||
        items->itemKey != SL_ANDROID_ITEMKEY_BUFFERQUEUEEVENT || items->itemSize != 4 ||
        items->itemData[0] != SL_ANDROIDBUFFERQUEUEEVENT_PROCESSED ||
        size != used || (size ? token != data : (data || token != context))) return INVALID;
    atomic_fetch_add(received, 1);
    return SL_RESULT_SUCCESS;
}

static const char* streaming_probe(SLEngineItf engine) {
    unsigned char packets[32768];
    int fd = open(APP "clip .aac", O_RDONLY);
    CHECK(fd >= 0);
    int bytes = read(fd, packets, sizeof packets);
    CHECK(bytes > 9 && bytes < sizeof packets && !close(fd));
    SLDataLocator_AndroidBufferQueue loc = {SL_DATALOCATOR_ANDROIDBUFFERQUEUE, 3};
    SLDataFormat_MIME type = {SL_DATAFORMAT_MIME, SL_ANDROID_MIME_AACADTS, SL_CONTAINERTYPE_RAW};
    SLDataSource source = {&loc, &type};
    SLDataFormat_PCM pcm = {SL_DATAFORMAT_PCM, 1, SL_SAMPLINGRATE_24, 16, 16,
                            SL_SPEAKER_FRONT_CENTER, SL_BYTEORDER_LITTLEENDIAN};
    SLDataSink sink = {&queue, &pcm};
    SLInterfaceID ids[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_ANDROIDBUFFERQUEUESOURCE,
                           SL_IID_METADATAEXTRACTION};
    SLboolean required[] = {1, 1, 1};
    SLObjectItf obj;
    OK(engine, CreateAudioPlayer, &obj, &source, &sink, 3, ids, required);
    OK(obj, Realize, 0);
    SLAndroidSimpleBufferQueueItf q;
    SLAndroidBufferQueueItf in;
    SLMetadataExtractionItf meta;
    SLPlayItf play;
    OK(obj, GetInterface, SL_IID_PLAY, &play);
    OK(obj, GetInterface, ids[0], &q);
    OK(obj, GetInterface, ids[1], &in);
    OK(obj, GetInterface, ids[2], &meta);
    SLuint32 count;
    OK(meta, GetItemCount, &count);
    CHECK(count == 6);
    const unsigned values[] = {1, 24000, 16, 16, SL_SPEAKER_FRONT_CENTER, SL_BYTEORDER_LITTLEENDIAN};
    for (unsigned i = 0; i < count; ++i) {
        SLuint32 key, value, word;
        unsigned buf[32];
        SLMetadataInfo* item = (SLMetadataInfo*)buf;
        OK(meta, GetKeySize, i, &key);
        CHECK(key < sizeof buf && CALL(meta, GetKey, i, key - 1, item) == INVALID);
        OK(meta, GetKey, i, key, item);
        CHECK(!strncmp((char*)item->data, "AndroidPcmFormat", 16));
        OK(meta, GetValueSize, i, &value);
        CHECK(value < sizeof buf);
        OK(meta, GetValue, i, value, item);
        memcpy(&word, item->data, 4);
        CHECK(item->size == 4 && word == values[i]);
    }
    struct MediaEvents m = {0};
    atomic_uint received = 0;
    OK(in, RegisterCallback, encoded_cb, &received);
    OK(q, RegisterCallback, media_queue, &m);
    OK(play, RegisterCallback, media_play, &m);
    OK(play, SetCallbackEventsMask, SL_PLAYEVENT_HEADATEND);
    CHECK(CALL(in, Enqueue, NULL, packets, bytes - 1, NULL, 0) == SL_RESULT_CONTENT_CORRUPTED);
    int split = ((packets[3] & 3) << 11) | (packets[4] << 3) | (packets[5] >> 5);
    CHECK(split > 0 && split < bytes);
    SLAndroidBufferItem eos = {SL_ANDROID_ITEMKEY_EOS, 0};
    for (int pass = 0; pass < 2; ++pass) {
        OK(q, Enqueue, m.samples, sizeof(m.samples));
        OK(play, SetPlayState, SL_PLAYSTATE_PLAYING);
        OK(in, Enqueue, packets, packets, split, NULL, 0);
        CHECK(wait_for(&received, 1));
        OK(in, Enqueue, packets + split, packets + split, bytes - split, NULL, 0);
        OK(in, Enqueue, &received, NULL, 0, &eos, sizeof eos);
        CHECK(CALL(in, Enqueue, NULL, packets, split, NULL, 0) == NEED);
        CHECK(wait_for(&m.events, SL_PLAYEVENT_HEADATEND));
        CHECK(atomic_load(&received) == 3 && !atomic_load(&m.error) && atomic_load(&m.signal) > 6500);
        SLAndroidBufferQueueState state;
        OK(in, GetState, &state);
        CHECK(!state.count && state.index == 3);
        OK(play, SetPlayState, SL_PLAYSTATE_STOPPED);
        OK(in, Clear);
        OK(q, Clear);
        atomic_store(&m.events, 0);
        atomic_store(&m.signal, 0);
        atomic_store(&received, 0);
    }
    CALL(obj, Destroy);
    return NULL;
}

static const char* media_probe(SLEngineItf engine, SLObjectItf mix) {
    SLDataLocator_OutputMix output = {SL_DATALOCATOR_OUTPUTMIX, mix};
    SLDataSink sink = {&output, NULL};
    SLDataLocator_URI uri = {SL_DATALOCATOR_URI, NULL};
    SLDataSource source = {&uri, &mime};
    SLObjectItf bad;
    const char* reject[] = {"file:///etc/passwd", "file://host/a.mp3", FILE_URI "mp3%00",
                             FILE_URI "mp3%2", "content://example/a", "file:relative"};
    for (unsigned i = 0; i < sizeof reject / sizeof *reject; ++i) {
        uri.URI = (SLchar*)reject[i];
        CHECK(CALL(engine, CreateAudioPlayer, &bad, &source, &sink, 0, NULL, NULL) && !bad);
    }
    const char* formats[] = {FILE_URI "mp3", FILE_URI "m4a", FILE_URI "aac", FILE_URI "ogg",
                             FILE_URI "flac", APP "clip .opus", FILE_URI "wav", FILE_URI "webm"};
    for (unsigned i = 0; i < sizeof formats / sizeof *formats; ++i) {
        const char* issue = decode_probe(engine, formats[i], 0);
        if (issue) {
            static char message[192];
            snprintf(message, sizeof message, "%s %s", formats[i], issue);
            return message;
        }
    }
    const char* issue = decode_probe(engine, APP "bad.bin", 1);
    if (!issue) issue = streaming_probe(engine);
    if (!issue) issue = playback_probe(engine, mix, 0);
    if (!issue) issue = playback_probe(engine, mix, 1);
    // The second source uses the rest of the file and an initial seek.
    if (!issue) issue = playback_probe(engine, mix, 2);
    char base[64] = {0}, url[96];
    int fd = open(APP "http.txt", O_RDONLY);
    CHECK(fd >= 0 && read(fd, base, sizeof(base) - 1) > 0 && !close(fd));
    snprintf(url, sizeof url, "%s/redirect", base);
    if (!issue) issue = decode_probe(engine, url, 0);
    snprintf(url, sizeof url, "%s/blocked", base);
    if (!issue) issue = decode_probe(engine, url, 1);
    return issue;
}
