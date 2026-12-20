#include "guest/ndk/ndk_apis.hpp"

#include <jni.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace artlet::guest {

namespace {

// Exact NDK r28b <android/bitmap.h> ABI constants & layout.
constexpr int kBitmapResultSuccess = 0;
constexpr int kBitmapResultBadParameter = -1;
constexpr int kBitmapResultJniException = -2;
constexpr int kBitmapResultAllocationFailed = -3;

constexpr int32_t kBitmapFormatNone = 0;
constexpr int32_t kBitmapFormatRgba8888 = 1;
constexpr int32_t kBitmapFormatRgb565 = 4;
constexpr int32_t kBitmapFormatRgba4444 = 7;
constexpr int32_t kBitmapFormatA8 = 8;
constexpr int32_t kBitmapFormatRgbaF16 = 9;
constexpr int32_t kBitmapFormatRgba1010102 = 10;

constexpr uint32_t kBitmapFlagsAlphaPremul = 0;
constexpr uint32_t kBitmapFlagsAlphaOpaque = 1;
constexpr uint32_t kBitmapFlagsAlphaUnpremul = 2;

struct ArtletAndroidBitmapInfo {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    int32_t format;
    uint32_t flags;
};

static_assert(sizeof(ArtletAndroidBitmapInfo) == 20);

struct LockedBitmapEntry {
    jobject global_bitmap = nullptr;
    void* pixels = nullptr;
    size_t byte_count = 0;
    int32_t format = kBitmapFormatNone;
    bool is_mutable = true;
    int lock_count = 0;
};

std::mutex g_bitmap_mu;
std::vector<LockedBitmapEntry> g_locked_bitmaps;

struct BitmapJniIds {
    jclass bitmap_cls = nullptr;
    jclass config_cls = nullptr;
    jmethodID create_bitmap = nullptr;
    jmethodID erase_color = nullptr;
    jmethodID recycle = nullptr;
    jmethodID get_width = nullptr;
    jmethodID get_height = nullptr;
    jmethodID get_row_bytes = nullptr;
    jmethodID get_config = nullptr;
    jmethodID has_alpha = nullptr;
    jmethodID is_premultiplied = nullptr;
    jmethodID is_mutable = nullptr;
    jmethodID is_recycled = nullptr;
    jmethodID copy_pixels_to_buffer = nullptr;
    jmethodID copy_pixels_from_buffer = nullptr;
    jclass enum_cls = nullptr;
    jmethodID enum_name = nullptr;
    bool host_n32_is_bgra = false;
};

void swizzle_rb_8888(void* pixels, size_t byte_count) {
    auto* p = static_cast<uint8_t*>(pixels);
    const size_t n = byte_count & ~size_t(3);
    for (size_t i = 0; i < n; i += 4) {
        uint8_t tmp = p[i];
        p[i] = p[i + 2];
        p[i + 2] = tmp;
    }
}

bool probe_host_n32_is_bgra(JNIEnv* env, const BitmapJniIds& ids) {
    if (!ids.config_cls || !ids.create_bitmap || !ids.erase_color) {
        return false;
    }
    jfieldID argb_fid =
        env->GetStaticFieldID(ids.config_cls, "ARGB_8888", "Landroid/graphics/Bitmap$Config;");
    if (!argb_fid || env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    jobject argb_cfg = env->GetStaticObjectField(ids.config_cls, argb_fid);
    if (!argb_cfg || env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    jobject bm = env->CallStaticObjectMethod(ids.bitmap_cls, ids.create_bitmap, 1, 1, argb_cfg);
    env->DeleteLocalRef(argb_cfg);
    if (!bm || env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    // Paint solid Red (Java ARGB 0xFFFF0000: A=255, R=255, G=0, B=0) and read raw Skia bytes.
    env->CallVoidMethod(bm, ids.erase_color, static_cast<jint>(0xFFFF0000u));
    uint8_t px[4] = {0, 0, 0, 0};
    jobject dbuf = env->NewDirectByteBuffer(px, 4);
    if (dbuf && !env->ExceptionCheck()) {
        env->CallVoidMethod(bm, ids.copy_pixels_to_buffer, dbuf);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    if (dbuf) env->DeleteLocalRef(dbuf);
    if (ids.recycle) {
        env->CallVoidMethod(bm, ids.recycle);
        env->ExceptionClear();
    }
    env->DeleteLocalRef(bm);
    // If byte[0]==0 && byte[2]==255, Host Skia kN32 is BGRA_8888 (needs R<->B swizzle for NDK RGBA_8888).
    return (px[0] == 0 && px[2] == 255);
}

bool ensure_bitmap_jni(JNIEnv* env, BitmapJniIds* out) {
    static std::mutex mu;
    static BitmapJniIds cached{};
    static bool initialized = false;

    std::lock_guard<std::mutex> lock(mu);
    if (initialized) {
        *out = cached;
        return cached.bitmap_cls != nullptr;
    }

    jclass local_bm = env->FindClass("android/graphics/Bitmap");
    jclass local_cfg = env->FindClass("android/graphics/Bitmap$Config");
    jclass local_enum = env->FindClass("java/lang/Enum");
    if (!local_bm || !local_cfg || !local_enum) {
        env->ExceptionClear();
        return false;
    }

    cached.bitmap_cls = static_cast<jclass>(env->NewGlobalRef(local_bm));
    cached.config_cls = static_cast<jclass>(env->NewGlobalRef(local_cfg));
    cached.enum_cls = static_cast<jclass>(env->NewGlobalRef(local_enum));
    env->DeleteLocalRef(local_bm);
    env->DeleteLocalRef(local_cfg);
    env->DeleteLocalRef(local_enum);

    cached.create_bitmap = env->GetStaticMethodID(
        cached.bitmap_cls, "createBitmap",
        "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;");
    cached.erase_color = env->GetMethodID(cached.bitmap_cls, "eraseColor", "(I)V");
    cached.recycle = env->GetMethodID(cached.bitmap_cls, "recycle", "()V");
    cached.get_width = env->GetMethodID(cached.bitmap_cls, "getWidth", "()I");
    cached.get_height = env->GetMethodID(cached.bitmap_cls, "getHeight", "()I");
    cached.get_row_bytes = env->GetMethodID(cached.bitmap_cls, "getRowBytes", "()I");
    cached.get_config =
        env->GetMethodID(cached.bitmap_cls, "getConfig", "()Landroid/graphics/Bitmap$Config;");
    cached.has_alpha = env->GetMethodID(cached.bitmap_cls, "hasAlpha", "()Z");
    cached.is_premultiplied = env->GetMethodID(cached.bitmap_cls, "isPremultiplied", "()Z");
    cached.is_mutable = env->GetMethodID(cached.bitmap_cls, "isMutable", "()Z");
    cached.is_recycled = env->GetMethodID(cached.bitmap_cls, "isRecycled", "()Z");
    cached.copy_pixels_to_buffer =
        env->GetMethodID(cached.bitmap_cls, "copyPixelsToBuffer", "(Ljava/nio/Buffer;)V");
    cached.copy_pixels_from_buffer =
        env->GetMethodID(cached.bitmap_cls, "copyPixelsFromBuffer", "(Ljava/nio/Buffer;)V");
    cached.enum_name = env->GetMethodID(cached.enum_cls, "name", "()Ljava/lang/String;");

    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }

    cached.host_n32_is_bgra = probe_host_n32_is_bgra(env, cached);
    initialized = true;
    *out = cached;
    return true;
}

int32_t parse_bitmap_format(const char* config_name) {
    if (!config_name) return kBitmapFormatNone;
    if (std::strcmp(config_name, "ARGB_8888") == 0) return kBitmapFormatRgba8888;
    if (std::strcmp(config_name, "RGB_565") == 0) return kBitmapFormatRgb565;
    if (std::strcmp(config_name, "ARGB_4444") == 0) return kBitmapFormatRgba4444;
    if (std::strcmp(config_name, "ALPHA_8") == 0) return kBitmapFormatA8;
    if (std::strcmp(config_name, "RGBA_F16") == 0) return kBitmapFormatRgbaF16;
    if (std::strcmp(config_name, "RGBA_1010102") == 0) return kBitmapFormatRgba1010102;
    return kBitmapFormatNone;
}

extern "C" int bionic_AndroidBitmap_getInfo(JNIEnv* env,
                                            jobject jbitmap,
                                            ArtletAndroidBitmapInfo* info) {
    if (!env || !jbitmap || !info) {
        return kBitmapResultBadParameter;
    }
    BitmapJniIds ids{};
    if (!ensure_bitmap_jni(env, &ids)) {
        return kBitmapResultJniException;
    }

    jboolean recycled = env->CallBooleanMethod(jbitmap, ids.is_recycled);
    if (env->ExceptionCheck()) return kBitmapResultJniException;
    if (recycled) return kBitmapResultBadParameter;

    jint width = env->CallIntMethod(jbitmap, ids.get_width);
    jint height = env->CallIntMethod(jbitmap, ids.get_height);
    jint stride = env->CallIntMethod(jbitmap, ids.get_row_bytes);
    jboolean has_alpha = env->CallBooleanMethod(jbitmap, ids.has_alpha);
    jboolean premul = env->CallBooleanMethod(jbitmap, ids.is_premultiplied);
    jobject cfg_obj = env->CallObjectMethod(jbitmap, ids.get_config);
    if (env->ExceptionCheck()) {
        if (cfg_obj) env->DeleteLocalRef(cfg_obj);
        return kBitmapResultJniException;
    }

    int32_t fmt = kBitmapFormatNone;
    if (cfg_obj) {
        auto jname = static_cast<jstring>(env->CallObjectMethod(cfg_obj, ids.enum_name));
        if (!env->ExceptionCheck() && jname) {
            const char* utf = env->GetStringUTFChars(jname, nullptr);
            if (utf) {
                fmt = parse_bitmap_format(utf);
                env->ReleaseStringUTFChars(jname, utf);
            }
            env->DeleteLocalRef(jname);
        } else {
            env->ExceptionClear();
        }
        env->DeleteLocalRef(cfg_obj);
    }

    info->width = width > 0 ? static_cast<uint32_t>(width) : 0u;
    info->height = height > 0 ? static_cast<uint32_t>(height) : 0u;
    info->stride = stride > 0 ? static_cast<uint32_t>(stride) : 0u;
    info->format = fmt;
    if (!has_alpha) {
        info->flags = kBitmapFlagsAlphaOpaque;
    } else {
        info->flags = premul ? kBitmapFlagsAlphaPremul : kBitmapFlagsAlphaUnpremul;
    }
    return kBitmapResultSuccess;
}

extern "C" int bionic_AndroidBitmap_lockPixels(JNIEnv* env, jobject jbitmap, void** addrPtr) {
    if (!env || !jbitmap || !addrPtr) {
        return kBitmapResultBadParameter;
    }
    *addrPtr = nullptr;

    BitmapJniIds ids{};
    if (!ensure_bitmap_jni(env, &ids)) {
        return kBitmapResultJniException;
    }

    // Re-entrant lock on the same Java Bitmap returns the existing staging buffer.
    {
        std::lock_guard<std::mutex> lock(g_bitmap_mu);
        for (auto& entry : g_locked_bitmaps) {
            if (env->IsSameObject(entry.global_bitmap, jbitmap)) {
                ++entry.lock_count;
                *addrPtr = entry.pixels;
                return kBitmapResultSuccess;
            }
        }
    }

    ArtletAndroidBitmapInfo info{};
    int rc = bionic_AndroidBitmap_getInfo(env, jbitmap, &info);
    if (rc != kBitmapResultSuccess) {
        return rc;
    }
    jboolean is_mutable = env->CallBooleanMethod(jbitmap, ids.is_mutable);
    if (env->ExceptionCheck()) {
        return kBitmapResultJniException;
    }

    const size_t byte_count =
        static_cast<size_t>(info.stride) * static_cast<size_t>(info.height);
    const size_t alloc_size = byte_count > 0 ? byte_count : 1u;
    void* buf = std::malloc(alloc_size);
    if (!buf) {
        return kBitmapResultAllocationFailed;
    }

    if (byte_count > 0) {
        jobject direct_buf = env->NewDirectByteBuffer(buf, static_cast<jlong>(byte_count));
        if (!direct_buf || env->ExceptionCheck()) {
            if (direct_buf) env->DeleteLocalRef(direct_buf);
            std::free(buf);
            return kBitmapResultJniException;
        }
        env->CallVoidMethod(jbitmap, ids.copy_pixels_to_buffer, direct_buf);
        env->DeleteLocalRef(direct_buf);
        if (env->ExceptionCheck()) {
            std::free(buf);
            return kBitmapResultJniException;
        }
        if (ids.host_n32_is_bgra && info.format == kBitmapFormatRgba8888) {
            swizzle_rb_8888(buf, byte_count);
        }
    }

    jobject gref = env->NewGlobalRef(jbitmap);
    if (!gref) {
        std::free(buf);
        return kBitmapResultAllocationFailed;
    }

    {
        std::lock_guard<std::mutex> lock(g_bitmap_mu);
        // Re-check after JNI copyPixelsToBuffer to eliminate concurrent lockPixels TOCTOU races.
        for (auto& existing : g_locked_bitmaps) {
            if (env->IsSameObject(existing.global_bitmap, jbitmap)) {
                ++existing.lock_count;
                *addrPtr = existing.pixels;
                std::free(buf);
                env->DeleteGlobalRef(gref);
                return kBitmapResultSuccess;
            }
        }
        g_locked_bitmaps.push_back(LockedBitmapEntry{
            gref,
            buf,
            byte_count,
            info.format,
            is_mutable != JNI_FALSE,
            1,
        });
    }

    *addrPtr = buf;
    return kBitmapResultSuccess;
}

extern "C" int bionic_AndroidBitmap_unlockPixels(JNIEnv* env, jobject jbitmap) {
    if (!env || !jbitmap) {
        return kBitmapResultBadParameter;
    }
    BitmapJniIds ids{};
    if (!ensure_bitmap_jni(env, &ids)) {
        return kBitmapResultJniException;
    }

    LockedBitmapEntry entry{};
    bool should_release = false;
    {
        std::lock_guard<std::mutex> lock(g_bitmap_mu);
        for (size_t i = 0; i < g_locked_bitmaps.size(); ++i) {
            if (env->IsSameObject(g_locked_bitmaps[i].global_bitmap, jbitmap)) {
                if (g_locked_bitmaps[i].lock_count > 1) {
                    --g_locked_bitmaps[i].lock_count;
                    return kBitmapResultSuccess;
                }
                entry = g_locked_bitmaps[i];
                g_locked_bitmaps.erase(g_locked_bitmaps.begin() + static_cast<ptrdiff_t>(i));
                should_release = true;
                break;
            }
        }
    }

    if (!should_release) {
        return kBitmapResultBadParameter;
    }

    int rc = kBitmapResultSuccess;
    if (entry.is_mutable && entry.byte_count > 0 && entry.pixels) {
        if (ids.host_n32_is_bgra && entry.format == kBitmapFormatRgba8888) {
            swizzle_rb_8888(entry.pixels, entry.byte_count);
        }
        jobject direct_buf =
            env->NewDirectByteBuffer(entry.pixels, static_cast<jlong>(entry.byte_count));
        if (direct_buf && !env->ExceptionCheck()) {
            env->CallVoidMethod(jbitmap, ids.copy_pixels_from_buffer, direct_buf);
            if (env->ExceptionCheck()) {
                rc = kBitmapResultJniException;
            }
        } else {
            rc = kBitmapResultJniException;
        }
        if (direct_buf) {
            env->DeleteLocalRef(direct_buf);
        }
    }

    std::free(entry.pixels);
    if (entry.global_bitmap) {
        env->DeleteGlobalRef(entry.global_bitmap);
    }
    return rc;
}

constexpr int32_t kDataSpaceSrgb = 142671872;  // ADATASPACE_SRGB
constexpr int32_t kCompressFormatPng = 1;

uint32_t png_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void append_png_chunk(std::vector<uint8_t>& out, const char type[4],
                      const uint8_t* data, size_t len) {
    append_be32(out, static_cast<uint32_t>(len));
    const size_t type_pos = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0 && data) {
        out.insert(out.end(), data, data + len);
    }
    const uint32_t crc = png_crc32(out.data() + type_pos, 4 + len);
    append_be32(out, crc);
}

bool encode_png_rgba(uint32_t w, uint32_t h, const uint8_t* rgba, uint32_t stride,
                     std::vector<uint8_t>* out) {
    if (!out || w == 0 || h == 0 || !rgba || stride < w * 4u) return false;
    // Build raw filtered scanlines (filter byte 0 = None per row).
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    const size_t raw_size = static_cast<size_t>(h) * (1u + row_bytes);
    if (raw_size > 128u * 1024u * 1024u) return false;

    std::vector<uint8_t> raw;
    raw.reserve(raw_size);
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0u);
        const uint8_t* row = rgba + static_cast<size_t>(y) * stride;
        raw.insert(raw.end(), row, row + row_bytes);
    }

    // Wrap raw scanlines in RFC 1950 zlib stream with stored DEFLATE blocks (RFC 1951).
    std::vector<uint8_t> zstream;
    zstream.reserve(raw.size() + (raw.size() / 65535u + 2u) * 5u + 6u);
    zstream.push_back(0x78u);
    zstream.push_back(0x01u);
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t chunk = std::min<size_t>(65535u, raw.size() - pos);
        const bool final_block = (pos + chunk == raw.size());
        zstream.push_back(final_block ? 0x01u : 0x00u);
        const uint16_t len16 = static_cast<uint16_t>(chunk);
        const uint16_t nlen16 = static_cast<uint16_t>(~len16);
        zstream.push_back(static_cast<uint8_t>(len16 & 0xFFu));
        zstream.push_back(static_cast<uint8_t>((len16 >> 8) & 0xFFu));
        zstream.push_back(static_cast<uint8_t>(nlen16 & 0xFFu));
        zstream.push_back(static_cast<uint8_t>((nlen16 >> 8) & 0xFFu));
        const uint8_t* src = raw.data() + pos;
        zstream.insert(zstream.end(), src, src + chunk);
        for (size_t i = 0; i < chunk; ++i) {
            s1 = (s1 + src[i]) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        pos += chunk;
    }
    append_be32(zstream, (s2 << 16) | s1);

    out->clear();
    static constexpr uint8_t kPngSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out->insert(out->end(), kPngSig, kPngSig + 8);
    uint8_t ihdr[13]{};
    ihdr[0] = static_cast<uint8_t>((w >> 24) & 0xFFu);
    ihdr[1] = static_cast<uint8_t>((w >> 16) & 0xFFu);
    ihdr[2] = static_cast<uint8_t>((w >> 8) & 0xFFu);
    ihdr[3] = static_cast<uint8_t>(w & 0xFFu);
    ihdr[4] = static_cast<uint8_t>((h >> 24) & 0xFFu);
    ihdr[5] = static_cast<uint8_t>((h >> 16) & 0xFFu);
    ihdr[6] = static_cast<uint8_t>((h >> 8) & 0xFFu);
    ihdr[7] = static_cast<uint8_t>(h & 0xFFu);
    ihdr[8] = 8u;  // bit depth
    ihdr[9] = 6u;  // color type: RGBA
    append_png_chunk(*out, "IHDR", ihdr, sizeof(ihdr));
    append_png_chunk(*out, "IDAT", zstream.data(), zstream.size());
    append_png_chunk(*out, "IEND", nullptr, 0);
    return true;
}

int32_t bionic_AndroidBitmap_getDataSpace(JNIEnv* env, jobject jbitmap) {
    if (!env || !jbitmap) return 0;  // ADATASPACE_UNKNOWN
    ArtletAndroidBitmapInfo info{};
    if (bionic_AndroidBitmap_getInfo(env, jbitmap, &info) != kBitmapResultSuccess) {
        return 0;
    }
    return kDataSpaceSrgb;
}

int bionic_AndroidBitmap_getHardwareBuffer(JNIEnv* env, jobject bitmap, void** out_buffer) {
    if (!env || !bitmap || !out_buffer) return kBitmapResultBadParameter;
    *out_buffer = nullptr;
    // Software/CPU bitmaps have no backing AHardwareBuffer; per NDK contract return BAD_PARAMETER.
    return kBitmapResultBadParameter;
}

using CompressWriteFn = bool (*)(void* user_context, const void* data, size_t size);

int bionic_AndroidBitmap_compress(const ArtletAndroidBitmapInfo* info,
                                  int32_t /*dataspace*/,
                                  const void* pixels,
                                  int32_t format,
                                  int32_t quality,
                                  void* user_context,
                                  CompressWriteFn fn) {
    if (!info || !pixels || !fn || info->width == 0 || info->height == 0 ||
        quality < 0 || quality > 100) {
        return kBitmapResultBadParameter;
    }
    if (format != kCompressFormatPng) {
        return kBitmapResultBadParameter;
    }
    std::vector<uint8_t> rgba_tmp;
    const uint8_t* rgba_ptr = nullptr;
    uint32_t rgba_stride = info->width * 4u;
    if (info->format == kBitmapFormatRgba8888) {
        if (info->stride < rgba_stride) return kBitmapResultBadParameter;
        rgba_ptr = static_cast<const uint8_t*>(pixels);
        rgba_stride = info->stride;
    } else if (info->format == kBitmapFormatRgb565) {
        if (info->stride < info->width * 2u) return kBitmapResultBadParameter;
        rgba_tmp.resize(static_cast<size_t>(info->width) * info->height * 4u);
        const auto* base = static_cast<const uint8_t*>(pixels);
        for (uint32_t y = 0; y < info->height; ++y) {
            const auto* row = reinterpret_cast<const uint16_t*>(base + static_cast<size_t>(y) * info->stride);
            uint8_t* dst = rgba_tmp.data() + static_cast<size_t>(y) * info->width * 4u;
            for (uint32_t x = 0; x < info->width; ++x) {
                uint16_t p = row[x];
                dst[x * 4 + 0] = static_cast<uint8_t>(((p >> 11) & 0x1Fu) * 255u / 31u);
                dst[x * 4 + 1] = static_cast<uint8_t>(((p >> 5) & 0x3Fu) * 255u / 63u);
                dst[x * 4 + 2] = static_cast<uint8_t>((p & 0x1Fu) * 255u / 31u);
                dst[x * 4 + 3] = 255u;
            }
        }
        rgba_ptr = rgba_tmp.data();
    } else if (info->format == kBitmapFormatA8) {
        if (info->stride < info->width) return kBitmapResultBadParameter;
        rgba_tmp.resize(static_cast<size_t>(info->width) * info->height * 4u);
        const auto* base = static_cast<const uint8_t*>(pixels);
        for (uint32_t y = 0; y < info->height; ++y) {
            const uint8_t* row = base + static_cast<size_t>(y) * info->stride;
            uint8_t* dst = rgba_tmp.data() + static_cast<size_t>(y) * info->width * 4u;
            for (uint32_t x = 0; x < info->width; ++x) {
                dst[x * 4 + 0] = 0u;
                dst[x * 4 + 1] = 0u;
                dst[x * 4 + 2] = 0u;
                dst[x * 4 + 3] = row[x];
            }
        }
        rgba_ptr = rgba_tmp.data();
    } else {
        return kBitmapResultBadParameter;
    }

    std::vector<uint8_t> png;
    if (!encode_png_rgba(info->width, info->height, rgba_ptr, rgba_stride, &png)) {
        return kBitmapResultAllocationFailed;
    }
    return fn(user_context, png.data(), png.size()) ? kBitmapResultSuccess : kBitmapResultBadParameter;
}

}  // namespace

void register_ndk_bitmap_symbols(const std::function<void(const char*, void*)>& add) {
    auto reg = [&](const char* name, auto ptr) {
        add(name, reinterpret_cast<void*>(ptr));
    };
    reg("AndroidBitmap_getInfo", &bionic_AndroidBitmap_getInfo);
    reg("AndroidBitmap_getDataSpace", &bionic_AndroidBitmap_getDataSpace);
    reg("AndroidBitmap_lockPixels", &bionic_AndroidBitmap_lockPixels);
    reg("AndroidBitmap_unlockPixels", &bionic_AndroidBitmap_unlockPixels);
    reg("AndroidBitmap_compress", &bionic_AndroidBitmap_compress);
    reg("AndroidBitmap_getHardwareBuffer", &bionic_AndroidBitmap_getHardwareBuffer);
}

}  // namespace artlet::guest
