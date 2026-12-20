#include <dlfcn.h>
#include <media/NdkMediaCodec.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) return #condition; } while (0)

enum { width = 320, height = 240, pixels = width * height, frame = pixels * 3 / 2 };

static AMediaFormat* avc_format(void) {
    AMediaFormat* f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 19);
    AMediaFormat_setFloat(f, AMEDIAFORMAT_KEY_FRAME_RATE, 30.0f);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, 900000);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    return f;
}

#if TEST_AVC
static ssize_t output(AMediaCodec* codec, AMediaCodecBufferInfo* info) {
    for (int i = 0; i < 6; ++i) {
        ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, info, 100000);
        if (index >= 0) return index;
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* f = AMediaCodec_getOutputFormat(codec);
            int32_t w;
            int valid = f && AMediaFormat_getInt32(f, "width", &w) && w == width;
            AMediaFormat_delete(f);
            if (!valid) return -1;
        }
    }
    return -1;
}

static const char* round_trip(void) {
    AMediaCodec* enc = AMediaCodec_createEncoderByType("video/avc");
    AMediaCodec* dec = AMediaCodec_createDecoderByType("video/avc");
    CHECK(enc && dec);
    AMediaFormat* f = avc_format();
    CHECK(!AMediaCodec_configure(enc, f, NULL, NULL, AMEDIACODEC_CONFIGURE_FLAG_ENCODE));
    CHECK(!AMediaCodec_configure(dec, f, NULL, NULL, 0));
    AMediaFormat_delete(f);
    CHECK(!AMediaCodec_start(enc));
    CHECK(!AMediaCodec_start(dec));
    ssize_t index = AMediaCodec_dequeueInputBuffer(enc, 100000);
    CHECK(index >= 0);
    size_t capacity;
    uint8_t* buf = AMediaCodec_getInputBuffer(enc, index, &capacity);
    CHECK(buf && capacity >= frame);
    memset(buf, 72, pixels);
    memset(buf + pixels, 128, frame - pixels);
    CHECK(!AMediaCodec_queueInputBuffer(enc, index, 0, frame, 1000, 0));
    AMediaCodecBufferInfo info = {0};
    for (int i = 0; i < 2; ++i) {
        ssize_t n = output(enc, &info);
        CHECK(n >= 0 && info.size > 0);
        uint8_t* encoded = AMediaCodec_getOutputBuffer(enc, n, &capacity);
        CHECK(encoded && info.offset + info.size <= capacity);
        index = AMediaCodec_dequeueInputBuffer(dec, 100000);
        CHECK(index >= 0);
        buf = AMediaCodec_getInputBuffer(dec, index, &capacity);
        CHECK(buf && info.size <= capacity);
        memcpy(buf, encoded + info.offset, info.size);
        CHECK(!AMediaCodec_releaseOutputBuffer(enc, n, false));
        uint32_t flags = i ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG;
        CHECK(!AMediaCodec_queueInputBuffer(dec, index, 0, info.size, info.presentationTimeUs, flags));
    }
    index = output(dec, &info);
    CHECK(index >= 0 && info.size == frame);
    buf = AMediaCodec_getOutputBuffer(dec, index, &capacity);
    CHECK(buf && capacity >= frame && buf[0] >= 65 && buf[0] <= 79);
    CHECK(!AMediaCodec_releaseOutputBuffer(dec, index, false));
    CHECK(!AMediaCodec_flush(dec));
    CHECK(!AMediaCodec_stop(dec) && !AMediaCodec_stop(enc));
    CHECK(!AMediaCodec_delete(dec) && !AMediaCodec_delete(enc));
    return "MEDIA_OK";
}
#endif

const char* probe_codec(void) {
    void* lib = dlopen("libmediandk.so", RTLD_NOW);
    CHECK(lib);
    const char** width_key = dlsym(lib, "AMEDIAFORMAT_KEY_WIDTH");
    CHECK(width_key && !strcmp(*width_key, "width"));
    CHECK(!dlclose(lib));
    AMediaFormat* f = avc_format();
    AMediaFormat* copy = AMediaFormat_new();
    uint8_t source[] = {1, 2, 3};
    AMediaFormat_setBuffer(f, "test", source, sizeof(source));
    source[0] = 0;
    CHECK(!AMediaFormat_copy(copy, f));
    AMediaFormat_clear(f);
    CHECK(!AMediaFormat_delete(f));
    int32_t w;
    float rate;
    void* bytes;
    size_t len;
    const char* mime;
    CHECK(AMediaFormat_getInt32(copy, "width", &w) && w == width);
    CHECK(!AMediaFormat_getInt32(copy, "frame-rate", &w));
    CHECK(AMediaFormat_getFloat(copy, "frame-rate", &rate) && rate == 30.0f);
    CHECK(AMediaFormat_getString(copy, "mime", &mime) && !strcmp(mime, "video/avc"));
    CHECK(AMediaFormat_getBuffer(copy, "test", &bytes, &len) && len == 3 && *(uint8_t*)bytes == 1);
    CHECK(strstr(AMediaFormat_toString(copy), "width"));
    CHECK(!AMediaFormat_delete(copy));
    CHECK(!AMediaCodec_createDecoderByType("video/not-a-real-codec"));
#if TEST_AVC
    return round_trip();
#else
    return "MEDIA_OK";
#endif
}
