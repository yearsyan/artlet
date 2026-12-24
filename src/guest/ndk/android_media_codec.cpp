#include "guest/ndk/android_media_format.hpp"
#include "guest/ndk/ndk_apis.hpp"

#include <jni.h>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <sys/types.h>

namespace artlet::guest {
extern "C" jobject bionic_ANativeWindow_toSurface(JNIEnv*, void*);

namespace {
using namespace ndk_media;

// Use the same codec catalog, surface routing, queues and hardware sessions as
// android.media.MediaCodec. Each NDK handle owns one global reference.
using Codec = jobject;
struct BufferInfo {
    int32_t offset, size;
    int64_t presentation_time_us;
    uint32_t flags;
};
static_assert(sizeof(BufferInfo) == 24);

// Native clients may call from detached threads. Only consume exceptions raised
// by this operation, never an exception already pending in the caller.
struct Call {
    JavaVM* vm = static_cast<JavaVM*>(ndk_host_java_vm());
    JNIEnv* env = nullptr;
    bool attached = false;
    bool frame = false;

    Call() {
        if (!vm) return;
        if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED)
            attached = vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK;
        if (!env || env->ExceptionCheck()) return;
        frame = env->PushLocalFrame(48) == JNI_OK;
        if (!frame) env->ExceptionClear();
    }
    ~Call() {
        if (frame) {
            if (env->ExceptionCheck()) env->ExceptionClear();
            env->PopLocalFrame(nullptr);
        }
        if (attached) vm->DetachCurrentThread();
    }
    explicit operator bool() const { return frame && !env->ExceptionCheck(); }
    jmethodID method(jobject obj, const char* name, const char* signature) const {
        if (!obj || !*this) return nullptr;
        auto cls = env->GetObjectClass(obj);
        auto id = cls ? env->GetMethodID(cls, name, signature) : nullptr;
        if (cls) env->DeleteLocalRef(cls);
        return id;
    }
    template<typename... Args>
    int32_t run(Codec codec, const char* name, const char* signature, Args... args) const {
        auto id = method(codec, name, signature);
        if (!id) return invalid_object;
        env->CallVoidMethod(codec, id, args...);
        return *this ? ok : invalid_operation;
    }
};

Codec create(const char* key, const char* factory) {
    Call call;
    if (!call || !key) return nullptr;
    auto* e = call.env;
    auto cls = e->FindClass("android/media/MediaCodec");
    if (!cls) return nullptr;
    auto id = e->GetStaticMethodID(cls, factory, "(Ljava/lang/String;)Landroid/media/MediaCodec;");
    if (!id) return nullptr;
    auto name = e->NewStringUTF(key);
    auto local = name ? e->CallStaticObjectMethod(cls, id, name) : nullptr;
    return local && call ? e->NewGlobalRef(local) : nullptr;
}

Codec by_name(const char* key) { return create(key, "createByCodecName"); }
Codec decoder(const char* mime) { return create(mime, "createDecoderByType"); }
Codec encoder(const char* mime) { return create(mime, "createEncoderByType"); }
int32_t destroy(Codec codec) {
    Call call;
    if (!codec || !call) return invalid_object;
    auto result = call.run(codec, "release", "()V");
    call.env->DeleteGlobalRef(codec);
    return result;
}

int32_t configure(Codec codec, const Format* format, void* window, void* crypto, uint32_t flags) {
    if (!codec) return invalid_object;
    if (!format) return invalid_parameter;
    if (crypto) return unsupported;
    Call call;
    if (!call) return invalid_operation;
    auto* e = call.env;
    auto cls = e->FindClass("android/media/MediaFormat");
    if (!cls) return unsupported;
    auto fmt = e->NewObject(cls, e->GetMethodID(cls, "<init>", "()V"));
    if (!fmt) return unknown;
    for (const auto& [key, v] : format->items) {
        auto k = e->NewStringUTF(key.c_str());
        if (!k) return unknown;
        if (auto* i = std::get_if<int32_t>(&v))
            call.run(fmt, "setInteger", "(Ljava/lang/String;I)V", k, *i);
        else if (auto* l = std::get_if<int64_t>(&v))
            call.run(fmt, "setLong", "(Ljava/lang/String;J)V", k, jlong(*l));
        else if (auto* f = std::get_if<float>(&v))
            call.run(fmt, "setFloat", "(Ljava/lang/String;F)V", k, *f);
        else if (auto* s = std::get_if<std::string>(&v)) {
            auto value = e->NewStringUTF(s->c_str());
            call.run(fmt, "setString", "(Ljava/lang/String;Ljava/lang/String;)V", k, value);
            e->DeleteLocalRef(value);
        } else if (auto* b = std::get_if<Bytes>(&v)) {
            // The synchronous configure path copies codec-specific data.
            auto buf = e->NewDirectByteBuffer(const_cast<uint8_t*>(b->data()), b->size());
            call.run(fmt, "setByteBuffer", "(Ljava/lang/String;Ljava/nio/ByteBuffer;)V", k, buf);
            e->DeleteLocalRef(buf);
        }
        if (!call) return invalid_parameter;
        e->DeleteLocalRef(k);
    }
    auto surface = window ? bionic_ANativeWindow_toSurface(e, window) : nullptr;
    if (window && !surface) return invalid_parameter;
    return call.run(codec, "configure",
            "(Landroid/media/MediaFormat;Landroid/view/Surface;Landroid/media/MediaCrypto;I)V",
            fmt, surface, static_cast<jobject>(nullptr), jint(flags));
}

int32_t start(Codec c) { return Call{}.run(c, "start", "()V"); }
int32_t stop(Codec c) { return Call{}.run(c, "stop", "()V"); }
int32_t flush(Codec c) { return Call{}.run(c, "flush", "()V"); }

ssize_t dequeue_input(Codec c, int64_t timeout) {
    Call call;
    auto id = call.method(c, "dequeueInputBuffer", "(J)I");
    if (!id) return invalid_object;
    jint index = call.env->CallIntMethod(c, id, jlong(timeout));
    return call ? index : invalid_operation;
}

ssize_t dequeue_output(Codec c, BufferInfo* out, int64_t timeout) {
    if (!out) return invalid_parameter;
    Call call;
    auto id = call.method(c, "dequeueOutputBuffer", "(Landroid/media/MediaCodec$BufferInfo;J)I");
    if (!id) return invalid_object;
    auto* e = call.env;
    auto cls = e->FindClass("android/media/MediaCodec$BufferInfo");
    if (!cls) return unknown;
    auto info = e->NewObject(cls, e->GetMethodID(cls, "<init>", "()V"));
    if (!info) return unknown;
    jint index = e->CallIntMethod(c, id, info, jlong(timeout));
    if (!call) return invalid_operation;
    if (index >= 0) {
        out->offset = e->GetIntField(info, e->GetFieldID(cls, "offset", "I"));
        out->size = e->GetIntField(info, e->GetFieldID(cls, "size", "I"));
        out->presentation_time_us = e->GetLongField(info, e->GetFieldID(cls, "presentationTimeUs", "J"));
        out->flags = e->GetIntField(info, e->GetFieldID(cls, "flags", "I"));
    }
    return index;
}

template<bool Input>
uint8_t* buffer(Codec c, size_t index, size_t* size) {
    Call call;
    auto id = call.method(c, Input ? "getInputBuffer" : "getOutputBuffer", "(I)Ljava/nio/ByteBuffer;");
    if (!id || index > INT_MAX) return nullptr;
    auto* e = call.env;
    auto view = e->CallObjectMethod(c, id, jint(index));
    if (!call || !view) return nullptr;
    // The runtime slot owns the storage until queue/release, flush or stop.
    auto capacity = e->GetDirectBufferCapacity(view);
    if (capacity < 0) return nullptr;
    if (size) *size = size_t(capacity);
    return static_cast<uint8_t*>(e->GetDirectBufferAddress(view));
}

int32_t queue(Codec c, size_t index, int64_t offset, size_t size, uint64_t pts, uint32_t flags) {
    if (index > INT_MAX || offset < 0 || offset > INT_MAX || size > INT_MAX - size_t(offset))
        return invalid_parameter;
    return Call{}.run(c, "queueInputBuffer", "(IIIJI)V", jint(index), jint(offset),
                      jint(size), jlong(pts), jint(flags));
}
int32_t release(Codec c, size_t index, bool render) {
    if (index > INT_MAX) return invalid_parameter;
    return Call{}.run(c, "releaseOutputBuffer", "(IZ)V", jint(index), jboolean(render));
}
int32_t release_at(Codec c, size_t index, int64_t time_ns) {
    if (index > INT_MAX) return invalid_parameter;
    return Call{}.run(c, "releaseOutputBuffer", "(IJ)V", jint(index), jlong(time_ns));
}

// Convert the fields published by runtime/media_codec_jni.cpp. The NDK caller
// owns a snapshot independent of the Java format and the codec lifetime.
template<bool Input>
Format* get_format(Codec c) {
    Call call;
    auto id = call.method(c, Input ? "getInputFormat" : "getOutputFormat", "()Landroid/media/MediaFormat;");
    if (!id) return nullptr;
    auto* e = call.env;
    auto fmt = e->CallObjectMethod(c, id);
    if (!call || !fmt) return nullptr;
    auto result = std::make_unique<Format>();
    auto contains = call.method(fmt, "containsKey", "(Ljava/lang/String;)Z");
    auto integer = call.method(fmt, "getInteger", "(Ljava/lang/String;)I");
    auto string = call.method(fmt, "getString", "(Ljava/lang/String;)Ljava/lang/String;");
    auto bytes = call.method(fmt, "getByteBuffer", "(Ljava/lang/String;)Ljava/nio/ByteBuffer;");
    if (!call) return nullptr;
    for (const char* key : {"width", "height", "max-input-size", "color-format", "stride",
                            "slice-height", "crop-left", "crop-top", "crop-right", "crop-bottom"}) {
        auto k = e->NewStringUTF(key);
        if (e->CallBooleanMethod(fmt, contains, k)) result->items[key] = e->CallIntMethod(fmt, integer, k);
        if (!call) return nullptr;
    }
    auto mime = static_cast<jstring>(e->CallObjectMethod(fmt, string, e->NewStringUTF("mime")));
    if (mime && call) {
        auto* text = e->GetStringUTFChars(mime, nullptr);
        if (!text) return nullptr;
        result->items["mime"] = std::string(text);
        e->ReleaseStringUTFChars(mime, text);
    }
    for (const char* key : {"csd-0", "csd-1"}) {
        auto buf = e->CallObjectMethod(fmt, bytes, e->NewStringUTF(key));
        if (!call) return nullptr;
        if (!buf) continue;
        auto size = e->CallIntMethod(buf, call.method(buf, "remaining", "()I"));
        if (!call || size < 0) return nullptr;
        auto array = e->NewByteArray(size);
        if (!array) return nullptr;
        e->CallObjectMethod(buf, call.method(buf, "get", "([B)Ljava/nio/ByteBuffer;"), array);
        if (!call) return nullptr;
        Bytes data(static_cast<size_t>(size));
        e->GetByteArrayRegion(array, 0, size, reinterpret_cast<jbyte*>(data.data()));
        result->items[key] = std::move(data);
    }
    return result.release();
}
} // namespace

void register_ndk_media_codec_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
    reg("AMediaCodec_createCodecByName", by_name);
    reg("AMediaCodec_createDecoderByType", decoder);
    reg("AMediaCodec_createEncoderByType", encoder);
    reg("AMediaCodec_delete", destroy);
    reg("AMediaCodec_configure", configure);
    reg("AMediaCodec_start", start);
    reg("AMediaCodec_stop", stop);
    reg("AMediaCodec_flush", flush);
    reg("AMediaCodec_dequeueInputBuffer", dequeue_input);
    reg("AMediaCodec_dequeueOutputBuffer", dequeue_output);
    reg("AMediaCodec_getInputBuffer", buffer<true>);
    reg("AMediaCodec_getOutputBuffer", buffer<false>);
    reg("AMediaCodec_queueInputBuffer", queue);
    reg("AMediaCodec_releaseOutputBuffer", release);
    reg("AMediaCodec_releaseOutputBufferAtTime", release_at);
    reg("AMediaCodec_getInputFormat", get_format<true>);
    reg("AMediaCodec_getOutputFormat", get_format<false>);
    reg("AMediaCodec_getName", +[](Codec codec, char** out) {
        if (!out) return invalid_parameter;
        *out = nullptr;
        Call call;
        if (!codec || !call) return invalid_object;
        auto method = call.method(codec, "getName", "()Ljava/lang/String;");
        if (!method) return invalid_operation;
        auto name = static_cast<jstring>(call.env->CallObjectMethod(codec, method));
        if (!call || !name) return invalid_operation;
        const char* bytes = call.env->GetStringUTFChars(name, nullptr);
        if (!bytes) return unknown;
        *out = ::strdup(bytes);
        call.env->ReleaseStringUTFChars(name, bytes);
        return *out ? ok : unknown;
    });
    reg("AMediaCodec_releaseName", +[](Codec, char* name) { std::free(name); });
    // Only synchronous queues are supported. Never retain a guest callback.
    reg("AMediaCodec_setAsyncNotifyCallback", +[](Codec codec) {
        return codec ? unsupported : invalid_object;
    });
    reg("AMediaCodec_setParameters", +[](Codec codec, Format* params) {
        return codec && params ? unsupported : invalid_parameter;
    });

    // Match the unopened android.media.MediaExtractor state. The host codec
    // consumes elementary streams and has no container demuxer. Never open a
    // guest-supplied path directly or report a successful data source.
    struct Extractor {};
    reg("AMediaExtractor_new", +[]() { return new (std::nothrow) Extractor; });
    reg("AMediaExtractor_delete", +[](Extractor* e) {
        if (!e) return invalid_object;
        delete e;
        return ok;
    });
    reg("AMediaExtractor_setDataSource", +[](Extractor* e, const char* url) {
        return !e ? invalid_object : !url ? invalid_parameter : unsupported;
    });
    reg("AMediaExtractor_setDataSourceFd", +[](Extractor* e, int fd, int64_t off, int64_t len) {
        if (!e) return invalid_object;
        return fd < 0 || off < 0 || len < 0 ? invalid_parameter : unsupported;
    });
    reg("AMediaExtractor_getTrackCount", +[](Extractor*) -> size_t { return 0; });
    reg("AMediaExtractor_getTrackFormat", +[](Extractor*, size_t) -> Format* { return nullptr; });
    auto track = +[](Extractor* e, size_t) { return e ? invalid_operation : invalid_object; };
    reg("AMediaExtractor_selectTrack", track);
    reg("AMediaExtractor_unselectTrack", track);
    reg("AMediaExtractor_readSampleData", +[](Extractor*, uint8_t*, size_t) -> ssize_t { return -1; });
    reg("AMediaExtractor_getSampleTime", +[](Extractor*) -> int64_t { return -1; });
    reg("AMediaExtractor_getSampleTrackIndex", +[](Extractor*) -> int { return -1; });
    reg("AMediaExtractor_advance", +[](Extractor*) { return false; });
    reg("AMediaExtractor_seekTo", +[](Extractor* e, int64_t, int) {
        return e ? invalid_operation : invalid_object;
    });

    // The NDK image queue is optional. Reject creation explicitly so a client
    // can choose its bitmap path without a dangling window or acquire fence.
    reg("AImageReader_newWithUsage", +[](int32_t, int32_t, int32_t, uint64_t, int32_t, void** out) {
        if (!out) return invalid_parameter;
        *out = nullptr;
        return unsupported;
    });
    auto invalid_image = +[](void*, void*) { return invalid_object; };
    auto acquire = +[](void*, void** image, int* fence) {
        if (image) *image = nullptr;
        if (fence) *fence = -1;
        return invalid_object;
    };
    reg("AImageReader_acquireLatestImageAsync", acquire);
    reg("AImageReader_acquireNextImageAsync", acquire);
    reg("AImageReader_setImageListener", invalid_image);
    reg("AImageReader_getWindow", invalid_image);
    reg("AImage_getCropRect", invalid_image);
    reg("AImage_getHardwareBuffer", invalid_image);
    reg("AImage_getWidth", invalid_image);
    reg("AImage_getHeight", invalid_image);
    reg("AImageReader_delete", +[](void*) {});
    reg("AImage_delete", +[](void*) {});
    reg("AImage_deleteAsync", +[](void*, int) {});
}

} // namespace artlet::guest
