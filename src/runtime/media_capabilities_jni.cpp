#include "runtime/capability_jni.hpp"

#include "runtime/camera/camera_frame_router.hpp"
#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/camera/camera_metadata.hpp"
#include "runtime/media/image_reader_queue.hpp"

#include <algorithm>

namespace artlet::runtime::art::capabilities {
namespace {

// An empty capability list is a valid query result. Creation must fail before
// the framework publishes an object with a missing native peer. In particular,
// finalizers run even after the constructor threw.
template <class... Args>
void idle(JNIEnv*, jobject, Args...) {}

template <class T, class... Args>
T empty(JNIEnv*, jobject, Args...) {
    return {};
}

template <class T, class... Args>
T end(JNIEnv*, jobject, Args...) {
    return -1;
}

template <class T, class... Args>
T unavailable(JNIEnv* env, jobject, Args...) {
    env->ThrowNew(env->FindClass("java/lang/UnsupportedOperationException"),
                  "Media backend unavailable");
    return T();
}

template <class T, class... Args>
T not_open(JNIEnv* env, jobject, Args...) {
    env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "No active device or source");
    return T();
}

template <class... Args>
void no_source(JNIEnv* env, jobject, Args...) {
    env->ThrowNew(env->FindClass("java/io/IOException"), "Media extraction unavailable");
}

template <class... Args>
void invalid_source(JNIEnv* env, jobject, Args...) {
    env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"), "No metadata decoder");
}

template <class... Args>
void no_camera(JNIEnv* env, jobject, Args...) {
    env->ThrowNew(env->FindClass("java/lang/RuntimeException"), "No camera on this device");
}

jint open_camera(JNIEnv*, jobject, jobject, jint, jobject, jboolean, jobject, jint) {
    return -19;  // Android -ENODEV, interpreted by Camera.checkInitErrors
}

void no_crypto(JNIEnv* env, jobject, jobject, jobject) {
    env->ThrowNew(env->FindClass("android/media/MediaCryptoException"), "No DRM plugins installed");
}

// ImageReader and ImageWriter convert their public format before validating
// dimensions or creating a queue. HAL BLOB and the raw depth formats need
// both fields to distinguish the public formats (Android 17 PublicFormat).
constexpr int blob = 0x21, y16 = 0x20363159, depth = 0x1000;
constexpr int jfif = (2 << 16) | (3 << 22) | (1 << 27);
struct Format {
    jint image, hal, space;
};
constexpr Format formats[] = {
    {0x100, blob, jfif},         // JPEG
    {0x101, blob, depth},        // DEPTH_POINT_CLOUD
    {0x69656963, blob, 0x1002},  // DEPTH_JPEG
    {0x48454946, blob, 0x1004},  // HEIC
    {0x1005, blob, 0x1005},      // JPEG_R
    {0x1006, blob, 0x1006},      // HEIC_ULTRAHDR
    {0x44363159, y16, depth},    // DEPTH16
    {0x1002, 0x20, depth},       // RAW_DEPTH
    {0x1003, 0x25, depth},       // RAW_DEPTH10
};

jint hal_format(JNIEnv*, jclass, jint image) {
    for (auto row : formats)
        if (row.image == image) return row.hal;
    return image;
}

jint hal_space(JNIEnv*, jclass, jint image) {
    for (auto row : formats)
        if (row.image == image) return row.space;
    switch (image) {
        case 0x20:
        case 0x24:
        case 0x25:
        case 0x26: return 1;  // RAW, ARBITRARY
        case 0x23:
        case 0x11:
        case 0x32315659: return jfif;  // YUV420, NV21, YV12
        default: return 0;
    }
}

jint public_format(JNIEnv*, jclass, jint hal, jint space) {
    for (auto row : formats)
        if (row.hal == hal && row.space == space) return row.image;
    switch (hal) {
        case blob: return 0x100;
        case 1:
        case 2:
        case 3:
        case 4:
        case 0x16:
        case 0x2b:  // RGB
        case 0x10:
        case 0x11:
        case 0x14:
        case 0x20:
        case 0x22:
        case 0x23:
        case 0x24:
        case 0x25:
        case 0x26:
        case 0x2c:
        case 0x36:
        case 0x20203859:
        case 0x32315659:
        case y16: return hal;
        default: return 0;
    }
}

// Coherent CameraProfile / CamcorderProfile metadata so Android 17
// MandatoryStreamCombination.Builder and CameraX query plausible recording bounds.
constexpr jint kJpegQualities[3] = {70, 85, 95};

jint camera_profile_num_levels(JNIEnv*, jclass, jint camera_id) {
    return (camera_id >= 0 && camera_id <= 1) ? 3 : 0;
}

jint camera_profile_quality_level(JNIEnv*, jclass, jint camera_id, jint index) {
    if (camera_id < 0 || camera_id > 1 || index < 0 || index >= 3) return 0;
    return kJpegQualities[index];
}

struct CamcorderPreset {
    int32_t width;
    int32_t height;
    int32_t bitrate;
};

bool resolve_camcorder_preset(int32_t camera_id, int32_t quality, CamcorderPreset* out, int32_t* out_fps) {
    const auto cfg = camera::CameraSourceRegistry::instance().slot_config(camera_id);
    if (!cfg.enabled) return false;
    if (out_fps) *out_fps = cfg.fps > 0 ? cfg.fps : 30;
    // Standard CamcorderProfile.QUALITY_* constants:
    // LOW=0, HIGH=1, QCIF=2, CIF=3, 480P=4, 720P=5, 1080P=6, QVGA=7, VGA=9 (or 480P)
    switch (quality) {
        case 0:  // QUALITY_LOW
            *out = {std::min(640, cfg.width), std::min(480, cfg.height), 1500000};
            return true;
        case 1:  // QUALITY_HIGH
            if (cfg.width >= 1920 && cfg.height >= 1080) {
                *out = {1920, 1080, 12000000};
            } else if (cfg.width >= 1280 && cfg.height >= 720) {
                *out = {1280, 720, 6000000};
            } else {
                *out = {std::min(640, cfg.width), std::min(480, cfg.height), 2500000};
            }
            return true;
        case 4:  // QUALITY_480P
            if (cfg.width < 640 || cfg.height < 480) return false;
            *out = {640, 480, 2500000};
            return true;
        case 5:  // QUALITY_720P
            if (cfg.width < 1280 || cfg.height < 720) return false;
            *out = {1280, 720, 6000000};
            return true;
        case 6:  // QUALITY_1080P
            if (cfg.width < 1920 || cfg.height < 1080) return false;
            *out = {1920, 1080, 12000000};
            return true;
        case 7:  // QUALITY_QVGA
            *out = {320, 240, 600000};
            return true;
        default:
            return false;
    }
}

jboolean camcorder_has_profile(JNIEnv*, jclass, jint camera_id, jint quality) {
    CamcorderPreset preset{};
    return resolve_camcorder_preset(camera_id, quality, &preset, nullptr) ? JNI_TRUE : JNI_FALSE;
}

jobject camcorder_get_profile(JNIEnv* env, jclass cls, jint camera_id, jint quality) {
    CamcorderPreset preset{};
    int32_t fps = 30;
    if (!resolve_camcorder_preset(camera_id, quality, &preset, &fps)) {
        return nullptr;
    }
    jmethodID ctor = env->GetMethodID(cls, "<init>", "(IIIIIIIIIIII)V");
    if (!ctor || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return nullptr;
    }
    // duration=60, quality, fileFormat=MPEG_4(2), videoCodec=H264(2), videoBitRate,
    // videoFrameRate, videoFrameWidth, videoFrameHeight, audioCodec=AAC(3),
    // audioBitRate=128000, audioSampleRate=48000, audioChannels=1
    return env->NewObject(cls, ctor,
                          static_cast<jint>(60),
                          quality,
                          static_cast<jint>(2),
                          static_cast<jint>(2),
                          static_cast<jint>(preset.bitrate),
                          static_cast<jint>(fps),
                          static_cast<jint>(preset.width),
                          static_cast<jint>(preset.height),
                          static_cast<jint>(3),
                          static_cast<jint>(128000),
                          static_cast<jint>(48000),
                          static_cast<jint>(1));
}

}  // namespace

bool register_media(JNIEnv* env, std::string* error) {
    const JNINativeMethod conversions[] = {
        method("nativeGetHalFormat", "(I)I", hal_format),
        method("nativeGetHalDataspace", "(I)I", hal_space),
        method("nativeGetPublicFormat", "(II)I", public_format),
    };
    if (!install(env, error, "android/media/PublicFormatUtils", conversions)) return false;

    if (!register_hardware_buffer(env, error)) return false;
    const JNINativeMethod Camera[] = {
        method("_addCallbackBuffer", "([BI)V", not_open<void, jobject, jint>),
        method("_enableShutterSound", "(Z)Z", not_open<jboolean, jboolean>),
        method("_getCameraInfo",
               "(ILandroid/content/res/CameraCompatibilityInfo;Landroid/os/Parcel;ILandroid/"
               "hardware/Camera$CameraInfo;)V",
               no_camera<jint, jobject, jobject, jint, jobject>),
        method("_getNumberOfCameras", "(Landroid/os/Parcel;I)I", empty<jint, jobject, jint>),
        method("_startFaceDetection", "(I)V", not_open<void, jint>),
        method("_stopFaceDetection", "()V", idle<>),
        method("_stopPreview", "()V", idle<>),
        method("enableFocusMoveCallback", "(I)V", not_open<void, jint>),
        method("native_autoFocus", "()V", not_open<void>),
        method("native_cancelAutoFocus", "()V", idle<>),
        method("native_getParameters", "()Ljava/lang/String;", not_open<jobject>),
        method("native_release", "()V", idle<>),
        method("native_setParameters", "(Ljava/lang/String;)V", not_open<void, jobject>),
        method("native_setup",
               "(Ljava/lang/Object;ILandroid/content/res/CameraCompatibilityInfo;ZLandroid/os/"
               "Parcel;I)I",
               open_camera),
        method("native_takePicture", "(I)V", not_open<void, jint>),
        method("setHasPreviewCallback", "(ZZZ)V", not_open<void, jboolean, jboolean, jboolean>),
        method("setPreviewCallbackSurface", "(Landroid/view/Surface;)V", not_open<void, jobject>),
        method("getAudioRestriction", "()I", not_open<jint>),
        method("lock", "()V", not_open<void>),
        method("previewEnabled", "()Z", empty<jboolean>),
        method(
            "reconnect", "()V",
            +[](JNIEnv* env, jobject) {
                env->ThrowNew(env->FindClass("java/io/IOException"), "No camera on this device");
            }),
        method("setAudioRestriction", "(I)V", not_open<void, jint>),
        method("setDisplayOrientation", "(I)V", not_open<void, jint>),
        method("setPreviewSurface", "(Landroid/view/Surface;)V", not_open<void, jobject>),
        method("setPreviewTexture", "(Landroid/graphics/SurfaceTexture;)V",
               not_open<void, jobject>),
        method("startPreview", "()V", not_open<void>),
        method("startSmoothZoom", "(I)V", not_open<void, jint>),
        method("stopSmoothZoom", "()V", not_open<void>),
        method("unlock", "()V", not_open<void>),
    };
    if (!install(env, error, "android/hardware/Camera", Camera)) return false;

    const JNINativeMethod CameraProfile[] = {
        method("native_get_image_encoding_quality_level", "(II)I", camera_profile_quality_level),
        method("native_get_num_image_encoding_quality_levels", "(I)I", camera_profile_num_levels),
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/CameraProfile", CameraProfile)) return false;

    const JNINativeMethod CamcorderProfile[] = {
        method("native_get_camcorder_profile", "(II)Landroid/media/CamcorderProfile;",
               camcorder_get_profile),
        method("native_get_camcorder_profiles", "(IIZ)Landroid/media/EncoderProfiles;",
               empty<jobject, jint, jint, jboolean>),
        method("native_has_camcorder_profile", "(II)Z", camcorder_has_profile),
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/CamcorderProfile", CamcorderProfile)) return false;

    if (!camera::register_camera_metadata_jni(env, error)) return false;
    if (!camera::register_camera_surface_and_device_jni(env, error)) return false;

    const JNINativeMethod DngCreator[] = {
        method("nativeClassInit", "()V", idle<>),
        method("nativeDestroy", "()V", idle<>),
        method("nativeInit",
               "(Landroid/hardware/camera2/impl/CameraMetadataNative;Landroid/hardware/camera2/"
               "impl/CameraMetadataNative;Ljava/lang/String;)V",
               unavailable<void, jobject, jobject, jobject>),
        method("nativeSetDescription", "(Ljava/lang/String;)V", not_open<void, jobject>),
        method("nativeSetGpsTags",
               "([ILjava/lang/String;[ILjava/lang/String;Ljava/lang/String;[I)V",
               not_open<void, jobject, jobject, jobject, jobject, jobject, jobject>),
        method("nativeSetOrientation", "(I)V", not_open<void, jint>),
        method("nativeSetThumbnail", "(Ljava/nio/ByteBuffer;II)V",
               not_open<void, jobject, jint, jint>),
        method("nativeWriteImage", "(Ljava/io/OutputStream;IILjava/nio/ByteBuffer;IIJZ)V",
               not_open<void, jobject, jint, jint, jobject, jint, jint, jlong, jboolean>),
        method("nativeWriteInputStream", "(Ljava/io/OutputStream;Ljava/io/InputStream;IIJ)V",
               not_open<void, jobject, jobject, jint, jint, jlong>),
    };
    if (!install(env, error, "android/hardware/camera2/DngCreator", DngCreator)) return false;

    const JNINativeMethod DecoderCapabilities[] = {
        method("native_get_audio_decoder_type", "(I)I", empty<jint, jint>),
        method("native_get_num_audio_decoders", "()I", empty<jint>),
        method("native_get_num_video_decoders", "()I", empty<jint>),
        method("native_get_video_decoder_type", "(I)I", empty<jint, jint>),
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/DecoderCapabilities", DecoderCapabilities))
        return false;

    const JNINativeMethod EncoderCapabilities[] = {
        method("native_get_audio_encoder_cap",
               "(I)Landroid/media/EncoderCapabilities$AudioEncoderCap;", empty<jobject, jint>),
        method("native_get_file_format", "(I)I", empty<jint, jint>),
        method("native_get_num_audio_encoders", "()I", empty<jint>),
        method("native_get_num_file_formats", "()I", empty<jint>),
        method("native_get_num_video_encoders", "()I", empty<jint>),
        method("native_get_video_encoder_cap",
               "(I)Landroid/media/EncoderCapabilities$VideoEncoderCap;", empty<jobject, jint>),
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/EncoderCapabilities", EncoderCapabilities))
        return false;

    const JNINativeMethod MediaCrypto[] = {
        method("isCryptoSchemeSupportedNative", "([B)Z", empty<jboolean, jobject>),
        method("native_finalize", "()V", idle<>),
        method("native_init", "()V", idle<>),
        method("native_setup", "([B[B)V", no_crypto),
        method("release", "()V", idle<>),
        method("requiresSecureDecoderComponent", "(Ljava/lang/String;)Z",
               not_open<jboolean, jobject>),
        method("setMediaDrmSession", "([B)V", not_open<void, jobject>),
    };
    if (!install(env, error, "android/media/MediaCrypto", MediaCrypto)) return false;

    if (!register_video_codecs(env, error)) return false;
    const JNINativeMethod MediaCodec[] = {
        method("native_closeMediaImage", "(J)V", idle<jlong>),
        method("native_createPersistentInputSurface",
               "()Landroid/media/MediaCodec$PersistentSurface;", unavailable<jobject>),
        method("native_mapHardwareBuffer",
               "(Landroid/hardware/HardwareBuffer;)Landroid/media/Image;", empty<jobject, jobject>),
        method("native_releasePersistentInputSurface", "(Landroid/view/Surface;)V", idle<jobject>),
    };
    if (!install(env, error, "android/media/MediaCodec", MediaCodec)) return false;

    const JNINativeMethod MediaCodec_LinearBlock[] = {
        method("native_checkCompatible", "([Ljava/lang/String;)Z", empty<jboolean, jobject>),
        method("native_map", "()Ljava/nio/ByteBuffer;", not_open<jobject>),
        method("native_obtain", "(I[Ljava/lang/String;)V", unavailable<void, jint, jobject>),
        method("native_recycle", "()V", idle<>),
    };
    if (!install(env, error, "android/media/MediaCodec$LinearBlock", MediaCodec_LinearBlock))
        return false;

    const JNINativeMethod MediaCodecInfo_AudioCapabilities_AudioCapsNativeImpl[] = {
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/MediaCodecInfo$AudioCapabilities$AudioCapsNativeImpl",
                 MediaCodecInfo_AudioCapabilities_AudioCapsNativeImpl))
        return false;

    const JNINativeMethod MediaCodecInfo_CodecCapabilities_CodecCapsNativeImpl[] = {
        method("native_createFromProfileLevel",
               "(Ljava/lang/String;II)Landroid/media/"
               "MediaCodecInfo$CodecCapabilities$CodecCapsNativeImpl;",
               empty<jobject, jobject, jint, jint>),
        method("native_finalize", "()V", idle<>),
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/MediaCodecInfo$CodecCapabilities$CodecCapsNativeImpl",
                 MediaCodecInfo_CodecCapabilities_CodecCapsNativeImpl))
        return false;

    const JNINativeMethod MediaCodecInfo_EncoderCapabilities_EncoderCapsNativeImpl[] = {
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error,
                 "android/media/MediaCodecInfo$EncoderCapabilities$EncoderCapsNativeImpl",
                 MediaCodecInfo_EncoderCapabilities_EncoderCapsNativeImpl))
        return false;

    const JNINativeMethod MediaCodecInfo_VideoCapabilities_VideoCapsNativeImpl[] = {
        method("native_init", "()V", idle<>),
    };
    if (!install(env, error, "android/media/MediaCodecInfo$VideoCapabilities$VideoCapsNativeImpl",
                 MediaCodecInfo_VideoCapabilities_VideoCapsNativeImpl))
        return false;

    if (!media::register_image_reader_jni(env, error)) return false;

    const JNINativeMethod ImageWriter[] = {
        method("nativeClassInit", "()V", idle<>),
        method("nativeClose", "(J)V", idle<jlong>),
        method("nativeInit", "(Ljava/lang/Object;Landroid/view/Surface;IIIZIIJ)J",
               unavailable<jlong, jobject, jobject, jint, jint, jint, jboolean, jint, jint, jlong>),
    };
    if (!install(env, error, "android/media/ImageWriter", ImageWriter)) return false;

    const JNINativeMethod MediaSync[] = {
        method("native_finalize", "()V", idle<>),
        method("native_init", "()V", idle<>),
        method("native_release", "()V", idle<>),
        method("native_setup", "()V", unavailable<void>),
    };
    if (!install(env, error, "android/media/MediaSync", MediaSync)) return false;

    const JNINativeMethod MediaDescrambler[] = {
        method("native_descramble", "(BBI[I[ILjava/nio/ByteBuffer;IILjava/nio/ByteBuffer;II)I",
               not_open<jint, jbyte, jbyte, jint, jobject, jobject, jobject, jint, jint, jobject,
                        jint, jint>),
        method("native_init", "()V", idle<>),
        method("native_release", "()V", idle<>),
        method("native_setup", "(Landroid/os/IHwBinder;)V", unavailable<void, jobject>),
    };
    if (!install(env, error, "android/media/MediaDescrambler", MediaDescrambler)) return false;

    const JNINativeMethod MediaHTTPConnection[] = {
        method("native_finalize", "()V", idle<>),
        method("native_getIMemory", "()Landroid/os/IBinder;", empty<jobject>),
        method("native_init", "()V", idle<>),
        method("native_readAt", "(JI)I", end<jint, jlong, jint>),
        method("native_setup", "()V", idle<>),
    };
    if (!install(env, error, "android/media/MediaHTTPConnection", MediaHTTPConnection))
        return false;

    const JNINativeMethod MediaExtractor[] = {
        method("getFileFormatNative", "()Ljava/util/Map;", not_open<jobject>),
        method("getTrackFormatNative", "(I)Ljava/util/Map;", not_open<jobject, jint>),
        method("nativeSetDataSource",
               "(Landroid/os/IBinder;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V",
               no_source<jobject, jobject, jobject, jobject>),
        method("nativeSetMediaCas", "(Landroid/os/IHwBinder;)V", not_open<void, jobject>),
        method("native_finalize", "()V", idle<>),
        method("native_getAudioPresentations", "(I)Ljava/util/List;", not_open<jobject, jint>),
        method("native_getMetrics", "()Landroid/os/PersistableBundle;", not_open<jobject>),
        method("native_init", "()V", idle<>),
        method("native_setLogSessionId", "(Ljava/lang/String;)V", idle<jobject>),
        method("native_setup", "()V", idle<>),
        method("advance", "()Z", empty<jboolean>),
        method("getCachedDuration", "()J", end<jlong>),
        method("getSampleCryptoInfo", "(Landroid/media/MediaCodec$CryptoInfo;)Z",
               empty<jboolean, jobject>),
        method("getSampleFlags", "()I", end<jint>),
        method("getSampleSize", "()J", end<jlong>),
        method("getSampleTime", "()J", end<jlong>),
        method("getSampleTrackIndex", "()I", end<jint>),
        method("getTrackCount", "()I", empty<jint>),
        method("hasCacheReachedEndOfStream", "()Z", not_open<jboolean>),
        method("readSampleData", "(Ljava/nio/ByteBuffer;I)I", end<jint, jobject, jint>),
        method("release", "()V", idle<>),
        method("seekTo", "(JI)V", not_open<void, jlong, jint>),
        method("selectTrack", "(I)V", not_open<void, jint>),
        method("setDataSource", "(Landroid/media/MediaDataSource;)V", no_source<jobject>),
        method("setDataSource", "(Ljava/io/FileDescriptor;JJ)V", no_source<jobject, jlong, jlong>),
        method("unselectTrack", "(I)V", not_open<void, jint>),
    };
    if (!install(env, error, "android/media/MediaExtractor", MediaExtractor)) return false;

    const JNINativeMethod MediaMetadataRetriever[] = {
        method("_getFrameAtIndex",
               "(IILandroid/media/MediaMetadataRetriever$BitmapParams;)Ljava/util/List;",
               empty<jobject, jint, jint, jobject>),
        method("_getFrameAtTime",
               "(JIIILandroid/media/MediaMetadataRetriever$BitmapParams;)Landroid/graphics/Bitmap;",
               empty<jobject, jlong, jint, jint, jint, jobject>),
        method("_getImageAtIndex",
               "(ILandroid/media/MediaMetadataRetriever$BitmapParams;)Landroid/graphics/Bitmap;",
               empty<jobject, jint, jobject>),
        method("_setDataSource", "(Landroid/media/MediaDataSource;)V", invalid_source<jobject>),
        method("_setDataSource",
               "(Landroid/os/IBinder;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V",
               invalid_source<jobject, jobject, jobject, jobject>),
        method("_setDataSource", "(Ljava/io/FileDescriptor;JJ)V",
               invalid_source<jobject, jlong, jlong>),
        method("getEmbeddedPicture", "(I)[B", empty<jobject, jint>),
        method("nativeExtractMetadata", "(I)Ljava/lang/String;", empty<jobject, jint>),
        method("native_finalize", "()V", idle<>),
        method("native_init", "()V", idle<>),
        method("native_setup", "()V", idle<>),
        method("getThumbnailImageAtIndex",
               "(ILandroid/media/MediaMetadataRetriever$BitmapParams;II)Landroid/graphics/Bitmap;",
               empty<jobject, jint, jobject, jint, jint>),
        method("release", "()V", idle<>),
    };
    if (!install(env, error, "android/media/MediaMetadataRetriever", MediaMetadataRetriever))
        return false;

    return true;
}

}  // namespace artlet::runtime::art::capabilities
