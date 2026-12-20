// Full Android 17 android.opengl.GLES20 and android.opengl.GLES30 host JNI bindings.
// Routes directly through single-instance libartlet_gfx HostGlesDispatch.
#include "runtime/opengl_jni.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "graphics/host_gles_dispatch.hpp"

namespace artlet::runtime::art {
namespace {

using namespace artlet::gfx;

template <typename Fn>
Fn resolve_gl(const char* name) {
    return reinterpret_cast<Fn>(HostGlesDispatch::instance().resolve_proc(name));
}

void throw_iae(JNIEnv* env, const char* msg) {
    if (!env || env->ExceptionCheck()) return;
    if (jclass ex = env->FindClass("java/lang/IllegalArgumentException")) {
        env->ThrowNew(ex, msg);
        env->DeleteLocalRef(ex);
    }
}

std::string jstr_to_utf8(JNIEnv* env, jstring s) {
    if (!env || !s) return {};
    const char* utf = env->GetStringUTFChars(s, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(s, utf);
    return out;
}

struct NioCache {
    jclass buffer_cls = nullptr;
    jmethodID position_mid = nullptr;
    jmethodID remaining_mid = nullptr;
    jmethodID has_array_mid = nullptr;
    jmethodID array_mid = nullptr;
    jmethodID array_offset_mid = nullptr;
    jclass byte_buf_cls = nullptr;
    jclass short_buf_cls = nullptr;
    jclass int_buf_cls = nullptr;
    jclass float_buf_cls = nullptr;
    jclass long_buf_cls = nullptr;
    jclass double_buf_cls = nullptr;
};

NioCache g_nio;

void init_nio_cache(JNIEnv* env) {
    if (g_nio.buffer_cls) return;
    auto cache = [&](const char* name, jclass* out) {
        jclass c = env->FindClass(name);
        if (!c) { env->ExceptionClear(); return; }
        *out = static_cast<jclass>(env->NewGlobalRef(c));
        env->DeleteLocalRef(c);
    };
    cache("java/nio/Buffer", &g_nio.buffer_cls);
    cache("java/nio/ByteBuffer", &g_nio.byte_buf_cls);
    cache("java/nio/ShortBuffer", &g_nio.short_buf_cls);
    cache("java/nio/IntBuffer", &g_nio.int_buf_cls);
    cache("java/nio/FloatBuffer", &g_nio.float_buf_cls);
    cache("java/nio/LongBuffer", &g_nio.long_buf_cls);
    cache("java/nio/DoubleBuffer", &g_nio.double_buf_cls);
    if (g_nio.buffer_cls) {
        g_nio.position_mid = env->GetMethodID(g_nio.buffer_cls, "position", "()I");
        g_nio.remaining_mid = env->GetMethodID(g_nio.buffer_cls, "remaining", "()I");
        g_nio.has_array_mid = env->GetMethodID(g_nio.buffer_cls, "hasArray", "()Z");
        g_nio.array_mid = env->GetMethodID(g_nio.buffer_cls, "array", "()Ljava/lang/Object;");
        g_nio.array_offset_mid = env->GetMethodID(g_nio.buffer_cls, "arrayOffset", "()I");
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
}

enum class NioBufKind { Byte, Short, Int, Float, Long, Double };

NioBufKind classify_buffer(JNIEnv* env, jobject buf, size_t* out_elem_sz) {
    if (buf) {
        if (g_nio.byte_buf_cls && env->IsInstanceOf(buf, g_nio.byte_buf_cls)) {
            *out_elem_sz = 1;
            return NioBufKind::Byte;
        }
        if (g_nio.short_buf_cls && env->IsInstanceOf(buf, g_nio.short_buf_cls)) {
            *out_elem_sz = 2;
            return NioBufKind::Short;
        }
        if (g_nio.int_buf_cls && env->IsInstanceOf(buf, g_nio.int_buf_cls)) {
            *out_elem_sz = 4;
            return NioBufKind::Int;
        }
        if (g_nio.float_buf_cls && env->IsInstanceOf(buf, g_nio.float_buf_cls)) {
            *out_elem_sz = 4;
            return NioBufKind::Float;
        }
        if (g_nio.long_buf_cls && env->IsInstanceOf(buf, g_nio.long_buf_cls)) {
            *out_elem_sz = 8;
            return NioBufKind::Long;
        }
        if (g_nio.double_buf_cls && env->IsInstanceOf(buf, g_nio.double_buf_cls)) {
            *out_elem_sz = 8;
            return NioBufKind::Double;
        }
    }
    *out_elem_sz = 1;
    return NioBufKind::Byte;
}

bool resolve_direct_buffer_pointer(JNIEnv* env, jobject buf, void** out_ptr) {
    *out_ptr = nullptr;
    if (!buf) return true;
    void* direct = env->GetDirectBufferAddress(buf);
    if (!direct) {
        throw_iae(env, "Must use a native order direct Buffer");
        return false;
    }
    size_t elem_sz = 1;
    classify_buffer(env, buf, &elem_sz);
    const jint pos = g_nio.position_mid ? env->CallIntMethod(buf, g_nio.position_mid) : 0;
    if (env->ExceptionCheck()) return false;
    if (pos < 0) {
        throw_iae(env, "Buffer position < 0");
        return false;
    }
    *out_ptr = static_cast<uint8_t*>(direct) + static_cast<size_t>(pos) * elem_sz;
    return true;
}

// Non-critical JNI array traits: completely avoids GetPrimitiveArrayCritical so
// concurrent pins and JNI calls (e.g. GetArrayLength / NewStringUTF) remain CheckJNI-safe.
template <typename ElemT, typename ArrT>
struct ArrayTraits;

template <>
struct ArrayTraits<jboolean, jbooleanArray> {
    static jboolean* get(JNIEnv* env, jbooleanArray a) { return env->GetBooleanArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jbooleanArray a, jboolean* p, jint m) { env->ReleaseBooleanArrayElements(a, p, m); }
};
template <>
struct ArrayTraits<jbyte, jbyteArray> {
    static jbyte* get(JNIEnv* env, jbyteArray a) { return env->GetByteArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jbyteArray a, jbyte* p, jint m) { env->ReleaseByteArrayElements(a, p, m); }
};
template <>
struct ArrayTraits<jshort, jshortArray> {
    static jshort* get(JNIEnv* env, jshortArray a) { return env->GetShortArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jshortArray a, jshort* p, jint m) { env->ReleaseShortArrayElements(a, p, m); }
};
template <>
struct ArrayTraits<jint, jintArray> {
    static jint* get(JNIEnv* env, jintArray a) { return env->GetIntArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jintArray a, jint* p, jint m) { env->ReleaseIntArrayElements(a, p, m); }
};
template <>
struct ArrayTraits<jlong, jlongArray> {
    static jlong* get(JNIEnv* env, jlongArray a) { return env->GetLongArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jlongArray a, jlong* p, jint m) { env->ReleaseLongArrayElements(a, p, m); }
};
template <>
struct ArrayTraits<jfloat, jfloatArray> {
    static jfloat* get(JNIEnv* env, jfloatArray a) { return env->GetFloatArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jfloatArray a, jfloat* p, jint m) { env->ReleaseFloatArrayElements(a, p, m); }
};
template <>
struct ArrayTraits<jdouble, jdoubleArray> {
    static jdouble* get(JNIEnv* env, jdoubleArray a) { return env->GetDoubleArrayElements(a, nullptr); }
    static void release(JNIEnv* env, jdoubleArray a, jdouble* p, jint m) { env->ReleaseDoubleArrayElements(a, p, m); }
};

class NioBufferPin {
public:
    NioBufferPin(JNIEnv* env, jobject buf, bool read_only)
        : env_(env), has_buf_(buf != nullptr), read_only_(read_only) {
        if (!env || !buf) return;
        kind_ = classify_buffer(env, buf, &elem_sz_);
        const jint pos = g_nio.position_mid ? env->CallIntMethod(buf, g_nio.position_mid) : 0;
        const jint rem = g_nio.remaining_mid ? env->CallIntMethod(buf, g_nio.remaining_mid) : 0;
        if (env->ExceptionCheck()) {
            failed_ = true;
            return;
        }
        if (pos < 0 || rem < 0) {
            throw_iae(env, "Invalid Buffer position/remaining");
            failed_ = true;
            return;
        }
        remaining_elems_ = static_cast<size_t>(rem);

        if (void* direct = env->GetDirectBufferAddress(buf)) {
            const jlong cap_bytes = env->GetDirectBufferCapacity(buf);
            const size_t byte_off = static_cast<size_t>(pos) * elem_sz_;
            if (cap_bytes >= 0) {
                const size_t cap_sz = static_cast<size_t>(cap_bytes);
                if (byte_off > cap_sz) {
                    throw_iae(env, "Buffer position exceeds capacity");
                    failed_ = true;
                    return;
                }
                remaining_elems_ = std::min(remaining_elems_, (cap_sz - byte_off) / elem_sz_);
            }
            ptr_ = static_cast<uint8_t*>(direct) + byte_off;
            return;
        }
        if (g_nio.has_array_mid && env->CallBooleanMethod(buf, g_nio.has_array_mid) == JNI_TRUE) {
            const jint aoff = g_nio.array_offset_mid ? env->CallIntMethod(buf, g_nio.array_offset_mid) : 0;
            jobject arr = g_nio.array_mid ? env->CallObjectMethod(buf, g_nio.array_mid) : nullptr;
            if (env->ExceptionCheck()) {
                failed_ = true;
                return;
            }
            if (!arr) return;
            array_ = static_cast<jarray>(arr);
            const jsize alen = env->GetArrayLength(array_);
            const int64_t total_off = static_cast<int64_t>(pos) + static_cast<int64_t>(aoff);
            if (total_off < 0 || total_off > alen) {
                throw_iae(env, "Buffer backing array offset out of range");
                failed_ = true;
                return;
            }
            remaining_elems_ =
                std::min(remaining_elems_, static_cast<size_t>(alen - static_cast<jsize>(total_off)));
            switch (kind_) {
                case NioBufKind::Byte:
                    raw_elems_ = env->GetByteArrayElements(static_cast<jbyteArray>(array_), nullptr);
                    break;
                case NioBufKind::Short:
                    raw_elems_ = env->GetShortArrayElements(static_cast<jshortArray>(array_), nullptr);
                    break;
                case NioBufKind::Int:
                    raw_elems_ = env->GetIntArrayElements(static_cast<jintArray>(array_), nullptr);
                    break;
                case NioBufKind::Float:
                    raw_elems_ = env->GetFloatArrayElements(static_cast<jfloatArray>(array_), nullptr);
                    break;
                case NioBufKind::Long:
                    raw_elems_ = env->GetLongArrayElements(static_cast<jlongArray>(array_), nullptr);
                    break;
                case NioBufKind::Double:
                    raw_elems_ = env->GetDoubleArrayElements(static_cast<jdoubleArray>(array_), nullptr);
                    break;
            }
            if (raw_elems_) {
                ptr_ = static_cast<uint8_t*>(raw_elems_) + static_cast<size_t>(total_off) * elem_sz_;
            }
        }
    }
    ~NioBufferPin() {
        if (array_ && raw_elems_) {
            const jint mode = read_only_ ? JNI_ABORT : 0;
            switch (kind_) {
                case NioBufKind::Byte:
                    env_->ReleaseByteArrayElements(static_cast<jbyteArray>(array_),
                                                   static_cast<jbyte*>(raw_elems_), mode);
                    break;
                case NioBufKind::Short:
                    env_->ReleaseShortArrayElements(static_cast<jshortArray>(array_),
                                                    static_cast<jshort*>(raw_elems_), mode);
                    break;
                case NioBufKind::Int:
                    env_->ReleaseIntArrayElements(static_cast<jintArray>(array_),
                                                  static_cast<jint*>(raw_elems_), mode);
                    break;
                case NioBufKind::Float:
                    env_->ReleaseFloatArrayElements(static_cast<jfloatArray>(array_),
                                                    static_cast<jfloat*>(raw_elems_), mode);
                    break;
                case NioBufKind::Long:
                    env_->ReleaseLongArrayElements(static_cast<jlongArray>(array_),
                                                   static_cast<jlong*>(raw_elems_), mode);
                    break;
                case NioBufKind::Double:
                    env_->ReleaseDoubleArrayElements(static_cast<jdoubleArray>(array_),
                                                     static_cast<jdouble*>(raw_elems_), mode);
                    break;
            }
        }
        if (array_) env_->DeleteLocalRef(array_);
    }

    void* ptr() const { return ptr_; }
    bool failed() const { return failed_; }
    size_t remaining_elems() const { return remaining_elems_; }
    size_t remaining_bytes() const { return remaining_elems_ * elem_sz_; }

    bool check_remaining_elems(size_t need) const {
        if (failed_) return false;
        if (!has_buf_) return true;
        if (!ptr_ || remaining_elems_ < need) {
            throw_iae(env_, "Buffer remaining() < needed");
            return false;
        }
        return true;
    }
    bool check_remaining_bytes(size_t need) const {
        if (failed_) return false;
        if (!has_buf_) return true;
        if (!ptr_ || remaining_bytes() < need) {
            throw_iae(env_, "Buffer remaining bytes < needed");
            return false;
        }
        return true;
    }

private:
    JNIEnv* env_ = nullptr;
    bool has_buf_ = false;
    bool read_only_ = false;
    bool failed_ = false;
    NioBufKind kind_ = NioBufKind::Byte;
    size_t elem_sz_ = 1;
    size_t remaining_elems_ = 0;
    jarray array_ = nullptr;
    void* raw_elems_ = nullptr;
    void* ptr_ = nullptr;
};

template <typename ElemT, typename ArrT>
class ArrayPin {
public:
    ArrayPin(JNIEnv* env, ArrT arr, jint offset, bool read_only)
        : env_(env), arr_(arr), read_only_(read_only) {
        if (!env || !arr) return;
        const jsize len = env->GetArrayLength(arr);
        if (offset < 0 || offset > len) {
            throw_iae(env, "offset < 0 or offset > length");
            failed_ = true;
            return;
        }
        remaining_elems_ = static_cast<size_t>(len - offset);
        raw_ = ArrayTraits<ElemT, ArrT>::get(env, arr);
        if (raw_) {
            ptr_ = raw_ + offset;
        } else {
            failed_ = true;
        }
    }
    ~ArrayPin() {
        if (arr_ && raw_) {
            ArrayTraits<ElemT, ArrT>::release(env_, arr_, raw_, read_only_ ? JNI_ABORT : 0);
        }
    }

    ElemT* ptr() const { return ptr_; }
    bool failed() const { return failed_; }
    size_t remaining_elems() const { return remaining_elems_; }

    bool check_remaining(size_t need) const { return check_remaining_elems(need); }
    bool check_remaining_elems(size_t need) const {
        if (failed_) return false;
        if (!arr_) return true;
        if (!ptr_ || remaining_elems_ < need) {
            throw_iae(env_, "length - offset < needed");
            return false;
        }
        return true;
    }

private:
    JNIEnv* env_ = nullptr;
    ArrT arr_ = nullptr;
    bool read_only_ = false;
    bool failed_ = false;
    size_t remaining_elems_ = 0;
    ElemT* raw_ = nullptr;
    ElemT* ptr_ = nullptr;
};

size_t gl_get_pname_min_count(GLenum pname) {
    switch (pname) {
        case 0x0BA2:  // GL_VIEWPORT
        case 0x0C10:  // GL_SCISSOR_BOX
        case 0x0C22:  // GL_COLOR_CLEAR_VALUE
        case 0x0C23:  // GL_COLOR_WRITEMASK
        case 0x8005:  // GL_BLEND_COLOR
            return 4u;
        case 0x0B70:  // GL_DEPTH_RANGE
        case 0x0D3A:  // GL_MAX_VIEWPORT_DIMS
        case 0x846D:  // GL_ALIASED_POINT_SIZE_RANGE
        case 0x846E:  // GL_ALIASED_LINE_WIDTH_RANGE
            return 2u;
        default:
            return 1u;
    }
}

size_t gles_pixel_bytes(GLenum format, GLenum type) {
    switch (type) {
        case 0x8363:  // GL_UNSIGNED_SHORT_5_6_5
        case 0x8033:  // GL_UNSIGNED_SHORT_4_4_4_4
        case 0x8034:  // GL_UNSIGNED_SHORT_5_5_5_1
            return 2u;
        case 0x8368:  // GL_UNSIGNED_INT_2_10_10_10_REV
        case 0x8C3B:  // GL_UNSIGNED_INT_10F_11F_11F_REV
        case 0x8C3E:  // GL_UNSIGNED_INT_5_9_9_9_REV
        case 0x84FA:  // GL_UNSIGNED_INT_24_8
            return 4u;
        default:
            break;
    }
    size_t comps = 4u;
    switch (format) {
        case 0x1903:  // GL_RED
        case 0x8D94:  // GL_RED_INTEGER
        case 0x1906:  // GL_ALPHA
        case 0x1909:  // GL_LUMINANCE
        case 0x1902:  // GL_DEPTH_COMPONENT
        case 0x1901:  // GL_STENCIL_INDEX
            comps = 1u;
            break;
        case 0x8227:  // GL_RG
        case 0x8228:  // GL_RG_INTEGER
        case 0x190A:  // GL_LUMINANCE_ALPHA
            comps = 2u;
            break;
        case 0x1907:  // GL_RGB
        case 0x8D98:  // GL_RGB_INTEGER
            comps = 3u;
            break;
        case 0x1908:  // GL_RGBA
        case 0x8D99:  // GL_RGBA_INTEGER
        case 0x80E1:  // GL_BGRA_EXT
            comps = 4u;
            break;
        default:
            comps = 4u;
            break;
    }
    size_t comp_bytes = 1u;
    switch (type) {
        case 0x1400:  // GL_BYTE
        case 0x1401:  // GL_UNSIGNED_BYTE
            comp_bytes = 1u;
            break;
        case 0x1402:  // GL_SHORT
        case 0x1403:  // GL_UNSIGNED_SHORT
        case 0x140B:  // GL_HALF_FLOAT
        case 0x8D61:  // GL_HALF_FLOAT_OES
            comp_bytes = 2u;
            break;
        case 0x1404:  // GL_INT
        case 0x1405:  // GL_UNSIGNED_INT
        case 0x1406:  // GL_FLOAT
            comp_bytes = 4u;
            break;
        default:
            comp_bytes = 1u;
            break;
    }
    return comps * comp_bytes;
}

size_t gles_read_pixels_required_bytes(GLsizei w, GLsizei h, GLenum format, GLenum type) {
    if (w <= 0 || h <= 0) return 0u;
    GLint align = 4;
    if (auto* get_iv = HostGlesDispatch::instance().core().getIntegerv) {
        get_iv(kGlPackAlignment, &align);
        if (align != 1 && align != 2 && align != 4 && align != 8) align = 4;
    }
    const uint64_t bpp = gles_pixel_bytes(format, type);
    const uint64_t uw = static_cast<uint64_t>(w);
    const uint64_t uh = static_cast<uint64_t>(h);
    if (uw > (std::numeric_limits<uint64_t>::max() - 8u) / bpp) return SIZE_MAX;
    const uint64_t unaligned_row = uw * bpp;
    const uint64_t ua = static_cast<uint64_t>(align);
    const uint64_t row_stride = ((unaligned_row + ua - 1u) / ua) * ua;
    if (uh > 1u && (uh - 1u) > (std::numeric_limits<uint64_t>::max() - unaligned_row) / row_stride) {
        return SIZE_MAX;
    }
    const uint64_t total = (uh - 1u) * row_stride + unaligned_row;
    if (total > std::numeric_limits<size_t>::max()) return SIZE_MAX;
    return static_cast<size_t>(total);
}

JNINativeMethod make_gl_method(const char* name, const char* sig, void* fn) {
    return JNINativeMethod{const_cast<char*>(name), const_cast<char*>(sig), fn};
}

void g20_0__nativeClassInit(JNIEnv* env, jclass) { (void)env; }

void g20_1_glActiveTexture(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glActiveTexture");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_2_glAttachShader(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glAttachShader");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_3_glBindAttribLocation(JNIEnv* env, jclass, jint p0, jint p1, jstring p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLchar*)>("glBindAttribLocation");
    if (!fn) return;
    std::string s2 = jstr_to_utf8(env, p2);
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), s2.c_str());
}

void g20_4_glBindBuffer(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBindBuffer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_5_glBindFramebuffer(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBindFramebuffer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_6_glBindRenderbuffer(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBindRenderbuffer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_7_glBindTexture(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBindTexture");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_8_glBlendColor(JNIEnv* env, jclass, jfloat p0, jfloat p1, jfloat p2, jfloat p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat, GLfloat, GLfloat, GLfloat)>("glBlendColor");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2), static_cast<GLfloat>(p3));
}

void g20_9_glBlendEquation(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glBlendEquation");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_10_glBlendEquationSeparate(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBlendEquationSeparate");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_11_glBlendFunc(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBlendFunc");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_12_glBlendFuncSeparate(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glBlendFuncSeparate");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_13_glBufferData(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLsizeiptr, const void*, GLint)>("glBufferData");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p2 && p1 > 0 && !pin2.check_remaining_bytes(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLsizeiptr>(p1), static_cast<const void*>(pin2.ptr()), static_cast<GLint>(p3));
}

void g20_14_glBufferSubData(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLintptr, GLsizeiptr, const void*)>("glBufferSubData");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p3 && p2 > 0 && !pin3.check_remaining_bytes(static_cast<size_t>(p2))) return;
    fn(static_cast<GLint>(p0), static_cast<GLintptr>(p1), static_cast<GLsizeiptr>(p2), static_cast<const void*>(pin3.ptr()));
}

jint g20_15_glCheckFramebufferStatus(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLint (*)(GLint)>("glCheckFramebufferStatus");
    if (!fn) return 0;
    return static_cast<jint>(fn(static_cast<GLint>(p0)));
}

void g20_16_glClear(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glClear");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_17_glClearColor(JNIEnv* env, jclass, jfloat p0, jfloat p1, jfloat p2, jfloat p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat, GLfloat, GLfloat, GLfloat)>("glClearColor");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2), static_cast<GLfloat>(p3));
}

void g20_18_glClearDepthf(JNIEnv* env, jclass, jfloat p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat)>("glClearDepthf");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0));
}

void g20_19_glClearStencil(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glClearStencil");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_20_glColorMask(JNIEnv* env, jclass, jboolean p0, jboolean p1, jboolean p2, jboolean p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLboolean, GLboolean, GLboolean, GLboolean)>("glColorMask");
    if (!fn) return;
    fn(static_cast<GLboolean>(p0 ? 1 : 0), static_cast<GLboolean>(p1 ? 1 : 0), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<GLboolean>(p3 ? 1 : 0));
}

void g20_21_glCompileShader(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glCompileShader");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_22_glCompressedTexImage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jobject p7) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glCompressedTexImage2D");
    if (!fn) return;
    NioBufferPin pin7(env, p7, true);
    if (pin7.failed()) return;
    if (p7 && p6 > 0 && !pin7.check_remaining_bytes(static_cast<size_t>(p6))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<const void*>(pin7.ptr()));
}

void g20_23_glCompressedTexSubImage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jobject p8) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glCompressedTexSubImage2D");
    if (!fn) return;
    NioBufferPin pin8(env, p8, true);
    if (pin8.failed()) return;
    if (p8 && p7 > 0 && !pin8.check_remaining_bytes(static_cast<size_t>(p7))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<const void*>(pin8.ptr()));
}

void g20_24_glCopyTexImage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint)>("glCopyTexImage2D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7));
}

void g20_25_glCopyTexSubImage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint)>("glCopyTexSubImage2D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7));
}

jint g20_26_glCreateProgram(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<GLint (*)()>("glCreateProgram");
    if (!fn) return 0;
    return static_cast<jint>(fn());
}

jint g20_27_glCreateShader(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLint (*)(GLint)>("glCreateShader");
    if (!fn) return 0;
    return static_cast<jint>(fn(static_cast<GLint>(p0)));
}

void g20_28_glCullFace(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glCullFace");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_29_glDeleteBuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteBuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g20_30_glDeleteBuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteBuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_31_glDeleteFramebuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteFramebuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g20_32_glDeleteFramebuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteFramebuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_33_glDeleteProgram(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glDeleteProgram");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_34_glDeleteRenderbuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteRenderbuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g20_35_glDeleteRenderbuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteRenderbuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_36_glDeleteShader(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glDeleteShader");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_37_glDeleteTextures(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteTextures");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g20_38_glDeleteTextures(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteTextures");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_39_glDepthFunc(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glDepthFunc");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_40_glDepthMask(JNIEnv* env, jclass, jboolean p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLboolean)>("glDepthMask");
    if (!fn) return;
    fn(static_cast<GLboolean>(p0 ? 1 : 0));
}

void g20_41_glDepthRangef(JNIEnv* env, jclass, jfloat p0, jfloat p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat, GLfloat)>("glDepthRangef");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0), static_cast<GLfloat>(p1));
}

void g20_42_glDetachShader(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glDetachShader");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_43_glDisable(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glDisable");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_44_glDisableVertexAttribArray(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glDisableVertexAttribArray");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_45_glDrawArrays(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glDrawArrays");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g20_46_glDrawElements(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, const void*)>("glDrawElements");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p3))));
}

void g20_47_glDrawElements(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, const void*)>("glDrawElements");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<const void*>(pin3.ptr()));
}

void g20_48_glEnable(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glEnable");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_49_glEnableVertexAttribArray(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glEnableVertexAttribArray");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_50_glFinish(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<void (*)()>("glFinish");
    if (!fn) return;
    fn();
}

void g20_51_glFlush(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<void (*)()>("glFlush");
    if (!fn) return;
    fn();
}

void g20_52_glFramebufferRenderbuffer(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glFramebufferRenderbuffer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_53_glFramebufferTexture2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glFramebufferTexture2D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g20_54_glFrontFace(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glFrontFace");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_55_glGenBuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenBuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g20_56_glGenBuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenBuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g20_57_glGenerateMipmap(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glGenerateMipmap");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_58_glGenFramebuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenFramebuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g20_59_glGenFramebuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenFramebuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g20_60_glGenRenderbuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenRenderbuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g20_61_glGenRenderbuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenRenderbuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g20_62_glGenTextures(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenTextures");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g20_63_glGenTextures(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenTextures");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g20_64_glGetActiveAttrib(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jintArray p3, jint p4, jintArray p5, jint p6, jintArray p7, jint p8, jbyteArray p9, jint p10) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetActiveAttrib");
    if (!fn) return;
    ArrayPin<jint, jintArray> lpin(env, p3, p4, false);
    ArrayPin<jint, jintArray> spin(env, p5, p6, false);
    ArrayPin<jint, jintArray> tpin(env, p7, p8, false);
    ArrayPin<jbyte, jbyteArray> npin(env, p9, p10, false);
    if (lpin.failed() || spin.failed() || tpin.failed() || npin.failed()) return;
    if (p3 && !lpin.check_remaining_elems(1u)) return;
    if (p5 && !spin.check_remaining_elems(1u)) return;
    if (p7 && !tpin.check_remaining_elems(1u)) return;
    if (p2 > 0 && !npin.check_remaining_elems(static_cast<size_t>(p2))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), static_cast<GLsizei>(p2),
       reinterpret_cast<GLsizei*>(lpin.ptr()), reinterpret_cast<GLint*>(spin.ptr()),
       reinterpret_cast<GLenum*>(tpin.ptr()), reinterpret_cast<GLchar*>(npin.ptr()));
}

void g20_65_glGetActiveAttrib(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3, jobject p4, jobject p5, jbyte p6) { (void)env; }

jstring g20_66_glGetActiveAttrib(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jintArray p4, jint p5) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetActiveAttrib");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    {
        ArrayPin<jint, jintArray> spin(env, p2, p3, false);
        ArrayPin<jint, jintArray> tpin(env, p4, p5, false);
        if (spin.failed() || tpin.failed()) return nullptr;
        if (p2 && !spin.check_remaining_elems(1u)) return nullptr;
        if (p4 && !tpin.check_remaining_elems(1u)) return nullptr;
        GLsizei out_len = 0;
        fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len,
           reinterpret_cast<GLint*>(spin.ptr()), reinterpret_cast<GLenum*>(tpin.ptr()), buf);
    }
    return env->NewStringUTF(buf);
}

jstring g20_67_glGetActiveAttrib(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetActiveAttrib");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    {
        NioBufferPin spin(env, p2, false);
        NioBufferPin tpin(env, p3, false);
        if (spin.failed() || tpin.failed()) return nullptr;
        if (p2 && !spin.check_remaining_elems(1u)) return nullptr;
        if (p3 && !tpin.check_remaining_elems(1u)) return nullptr;
        GLsizei out_len = 0;
        fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len,
           static_cast<GLint*>(spin.ptr()), static_cast<GLenum*>(tpin.ptr()), buf);
    }
    return env->NewStringUTF(buf);
}

void g20_68_glGetActiveUniform(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jintArray p3, jint p4, jintArray p5, jint p6, jintArray p7, jint p8, jbyteArray p9, jint p10) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetActiveUniform");
    if (!fn) return;
    ArrayPin<jint, jintArray> lpin(env, p3, p4, false);
    ArrayPin<jint, jintArray> spin(env, p5, p6, false);
    ArrayPin<jint, jintArray> tpin(env, p7, p8, false);
    ArrayPin<jbyte, jbyteArray> npin(env, p9, p10, false);
    if (lpin.failed() || spin.failed() || tpin.failed() || npin.failed()) return;
    if (p3 && !lpin.check_remaining_elems(1u)) return;
    if (p5 && !spin.check_remaining_elems(1u)) return;
    if (p7 && !tpin.check_remaining_elems(1u)) return;
    if (p2 > 0 && !npin.check_remaining_elems(static_cast<size_t>(p2))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), static_cast<GLsizei>(p2),
       reinterpret_cast<GLsizei*>(lpin.ptr()), reinterpret_cast<GLint*>(spin.ptr()),
       reinterpret_cast<GLenum*>(tpin.ptr()), reinterpret_cast<GLchar*>(npin.ptr()));
}

void g20_69_glGetActiveUniform(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3, jobject p4, jobject p5, jbyte p6) { (void)env; }

jstring g20_70_glGetActiveUniform(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jintArray p4, jint p5) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetActiveUniform");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    {
        ArrayPin<jint, jintArray> spin(env, p2, p3, false);
        ArrayPin<jint, jintArray> tpin(env, p4, p5, false);
        if (spin.failed() || tpin.failed()) return nullptr;
        if (p2 && !spin.check_remaining_elems(1u)) return nullptr;
        if (p4 && !tpin.check_remaining_elems(1u)) return nullptr;
        GLsizei out_len = 0;
        fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len,
           reinterpret_cast<GLint*>(spin.ptr()), reinterpret_cast<GLenum*>(tpin.ptr()), buf);
    }
    return env->NewStringUTF(buf);
}

jstring g20_71_glGetActiveUniform(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetActiveUniform");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    {
        NioBufferPin spin(env, p2, false);
        NioBufferPin tpin(env, p3, false);
        if (spin.failed() || tpin.failed()) return nullptr;
        if (p2 && !spin.check_remaining_elems(1u)) return nullptr;
        if (p3 && !tpin.check_remaining_elems(1u)) return nullptr;
        GLsizei out_len = 0;
        fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len,
           static_cast<GLint*>(spin.ptr()), static_cast<GLenum*>(tpin.ptr()), buf);
    }
    return env->NewStringUTF(buf);
}

void g20_72_glGetAttachedShaders(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jintArray p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, void*)>("glGetAttachedShaders");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    ArrayPin<jint, jintArray> pin4(env, p4, p5, false);
    if (pin2.failed()) return;
    if (pin4.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    if (p1 > 0 && !pin4.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()), reinterpret_cast<void*>(pin4.ptr()));
}

void g20_73_glGetAttachedShaders(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, void*)>("glGetAttachedShaders");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    NioBufferPin pin3(env, p3, false);
    if (pin2.failed()) return;
    if (pin3.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()), static_cast<void*>(pin3.ptr()));
}

jint g20_74_glGetAttribLocation(JNIEnv* env, jclass, jint p0, jstring p1) {
    (void)env;
    auto fn = resolve_gl<GLint (*)(GLint, const GLchar*)>("glGetAttribLocation");
    if (!fn) return 0;
    std::string s1 = jstr_to_utf8(env, p1);
    return static_cast<jint>(fn(static_cast<GLint>(p0), s1.c_str()));
}

void g20_75_glGetBooleanv(JNIEnv* env, jclass, jint p0, jbooleanArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLboolean*)>("glGetBooleanv");
    if (!fn) return;
    ArrayPin<jboolean, jbooleanArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<GLboolean*>(pin1.ptr()));
}

void g20_76_glGetBooleanv(JNIEnv* env, jclass, jint p0, jobject p1) {
    auto fn = resolve_gl<void (*)(GLenum, GLint*)>("glGetIntegerv");
    if (!fn) return;
    NioBufferPin pin(env, p1, false);
    if (pin.failed()) return;
    if (!pin.check_remaining_elems(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    if (pin.ptr()) fn(static_cast<GLenum>(p0), static_cast<GLint*>(pin.ptr()));
}

void g20_77_glGetBufferParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetBufferParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_78_glGetBufferParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetBufferParameteriv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

jint g20_79_glGetError(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<GLint (*)()>("glGetError");
    if (!fn) return 0;
    return static_cast<jint>(fn());
}

void g20_80_glGetFloatv(JNIEnv* env, jclass, jint p0, jfloatArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat*)>("glGetFloatv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<GLfloat*>(pin1.ptr()));
}

void g20_81_glGetFloatv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGetFloatv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g20_82_glGetFramebufferAttachmentParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jintArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, void*)>("glGetFramebufferAttachmentParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin3(env, p3, p4, false);
    if (pin3.failed()) return;
    if (!pin3.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), reinterpret_cast<void*>(pin3.ptr()));
}

void g20_83_glGetFramebufferAttachmentParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, void*)>("glGetFramebufferAttachmentParameteriv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, false);
    if (pin3.failed()) return;
    if (!pin3.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<void*>(pin3.ptr()));
}

void g20_84_glGetIntegerv(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGetIntegerv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g20_85_glGetIntegerv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGetIntegerv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g20_86_glGetProgramiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetProgramiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_87_glGetProgramiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetProgramiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

jstring g20_88_glGetProgramInfoLog(JNIEnv* env, jclass, jint p0) {
    auto fn_iv = resolve_gl<void (*)(GLuint, GLenum, GLint*)>("glGetProgramiv");
    auto fn_get = resolve_gl<void (*)(GLuint, GLsizei, GLsizei*, GLchar*)>("glGetProgramInfoLog");
    if (!fn_iv || !fn_get) return env->NewStringUTF("");
    GLint len = 0;
    fn_iv(static_cast<GLuint>(p0), 0x8B84, &len);
    if (len <= 0) return env->NewStringUTF("");
    std::vector<char> buf(static_cast<size_t>(len) + 1u, '\0');
    GLsizei out_len = 0;
    fn_get(static_cast<GLuint>(p0), static_cast<GLsizei>(len), &out_len, buf.data());
    return env->NewStringUTF(buf.data());
}

void g20_89_glGetRenderbufferParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetRenderbufferParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_90_glGetRenderbufferParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetRenderbufferParameteriv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g20_91_glGetShaderiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetShaderiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_92_glGetShaderiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetShaderiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

jstring g20_93_glGetShaderInfoLog(JNIEnv* env, jclass, jint p0) {
    auto fn_iv = resolve_gl<void (*)(GLuint, GLenum, GLint*)>("glGetShaderiv");
    auto fn_get = resolve_gl<void (*)(GLuint, GLsizei, GLsizei*, GLchar*)>("glGetShaderInfoLog");
    if (!fn_iv || !fn_get) return env->NewStringUTF("");
    GLint len = 0;
    fn_iv(static_cast<GLuint>(p0), 0x8B84, &len);
    if (len <= 0) return env->NewStringUTF("");
    std::vector<char> buf(static_cast<size_t>(len) + 1u, '\0');
    GLsizei out_len = 0;
    fn_get(static_cast<GLuint>(p0), static_cast<GLsizei>(len), &out_len, buf.data());
    return env->NewStringUTF(buf.data());
}

void g20_94_glGetShaderPrecisionFormat(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jintArray p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, void*)>("glGetShaderPrecisionFormat");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    ArrayPin<jint, jintArray> pin4(env, p4, p5, false);
    if (pin2.failed()) return;
    if (pin4.failed()) return;
    if (!pin2.check_remaining(2u)) return;
    if (!pin4.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()), reinterpret_cast<void*>(pin4.ptr()));
}

void g20_95_glGetShaderPrecisionFormat(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, void*)>("glGetShaderPrecisionFormat");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    NioBufferPin pin3(env, p3, false);
    if (pin2.failed()) return;
    if (pin3.failed()) return;
    if (!pin2.check_remaining_elems(2u)) return;
    if (!pin3.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()), static_cast<void*>(pin3.ptr()));
}

void g20_96_glGetShaderSource(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jbyteArray p4, jint p5) {
    auto fn = resolve_gl<void (*)(GLuint, GLsizei, GLsizei*, GLchar*)>("glGetShaderSource");
    if (!fn || !p4) return;
    ArrayPin<jint, jintArray> lpin(env, p2, p3, false);
    ArrayPin<jbyte, jbyteArray> bpin(env, p4, p5, false);
    if (lpin.failed() || bpin.failed()) return;
    if (p2 && !lpin.check_remaining_elems(1u)) return;
    if (p1 > 0 && !bpin.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLsizei>(p1),
       reinterpret_cast<GLsizei*>(lpin.ptr()), reinterpret_cast<GLchar*>(bpin.ptr()));
}

void g20_97_glGetShaderSource(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jbyte p3) { (void)env; }

jstring g20_98_glGetShaderSource(JNIEnv* env, jclass, jint p0) {
    auto fn_iv = resolve_gl<void (*)(GLuint, GLenum, GLint*)>("glGetShaderiv");
    auto fn_get = resolve_gl<void (*)(GLuint, GLsizei, GLsizei*, GLchar*)>("glGetShaderSource");
    if (!fn_iv || !fn_get) return env->NewStringUTF("");
    GLint len = 0;
    fn_iv(static_cast<GLuint>(p0), 0x8B88, &len);
    if (len <= 0) return env->NewStringUTF("");
    std::vector<char> buf(static_cast<size_t>(len) + 1u, '\0');
    GLsizei out_len = 0;
    fn_get(static_cast<GLuint>(p0), static_cast<GLsizei>(len), &out_len, buf.data());
    return env->NewStringUTF(buf.data());
}

jstring g20_99_glGetString(JNIEnv* env, jclass, jint p0) {
    auto fn = resolve_gl<const GLubyte* (*)(GLenum)>("glGetString");
    if (!fn) return nullptr;
    const char* s = reinterpret_cast<const char*>(fn(static_cast<GLenum>(p0)));
    return s ? env->NewStringUTF(s) : nullptr;
}

void g20_100_glGetTexParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat*)>("glGetTexParameterfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<GLfloat*>(pin2.ptr()));
}

void g20_101_glGetTexParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetTexParameterfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g20_102_glGetTexParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetTexParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_103_glGetTexParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetTexParameteriv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g20_104_glGetUniformfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat*)>("glGetUniformfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<GLfloat*>(pin2.ptr()));
}

void g20_105_glGetUniformfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetUniformfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g20_106_glGetUniformiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetUniformiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_107_glGetUniformiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetUniformiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

jint g20_108_glGetUniformLocation(JNIEnv* env, jclass, jint p0, jstring p1) {
    (void)env;
    auto fn = resolve_gl<GLint (*)(GLint, const GLchar*)>("glGetUniformLocation");
    if (!fn) return 0;
    std::string s1 = jstr_to_utf8(env, p1);
    return static_cast<jint>(fn(static_cast<GLint>(p0), s1.c_str()));
}

void g20_109_glGetVertexAttribfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat*)>("glGetVertexAttribfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<GLfloat*>(pin2.ptr()));
}

void g20_110_glGetVertexAttribfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g20_111_glGetVertexAttribiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g20_112_glGetVertexAttribiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g20_113_glHint(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glHint");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

jboolean g20_114_glIsBuffer(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsBuffer");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jboolean g20_115_glIsEnabled(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsEnabled");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jboolean g20_116_glIsFramebuffer(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsFramebuffer");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jboolean g20_117_glIsProgram(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsProgram");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jboolean g20_118_glIsRenderbuffer(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsRenderbuffer");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jboolean g20_119_glIsShader(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsShader");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jboolean g20_120_glIsTexture(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsTexture");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

void g20_121_glLineWidth(JNIEnv* env, jclass, jfloat p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat)>("glLineWidth");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0));
}

void g20_122_glLinkProgram(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glLinkProgram");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_123_glPixelStorei(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glPixelStorei");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_124_glPolygonOffset(JNIEnv* env, jclass, jfloat p0, jfloat p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat, GLfloat)>("glPolygonOffset");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0), static_cast<GLfloat>(p1));
}

void g20_125_glReadPixels(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jobject p6) {
    auto fn = resolve_gl<void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*)>("glReadPixels");
    if (!fn) return;
    NioBufferPin pin6(env, p6, false);
    if (pin6.failed()) return;
    if (p6 && p2 > 0 && p3 > 0) {
        const size_t need = gles_read_pixels_required_bytes(
            static_cast<GLsizei>(p2), static_cast<GLsizei>(p3),
            static_cast<GLenum>(p4), static_cast<GLenum>(p5));
        if (need == SIZE_MAX || !pin6.check_remaining_bytes(need)) return;
    }
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLsizei>(p2),
       static_cast<GLsizei>(p3), static_cast<GLenum>(p4), static_cast<GLenum>(p5), pin6.ptr());
}

void g20_126_glReleaseShaderCompiler(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<void (*)()>("glReleaseShaderCompiler");
    if (!fn) return;
    fn();
}

void g20_127_glRenderbufferStorage(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glRenderbufferStorage");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_128_glSampleCoverage(JNIEnv* env, jclass, jfloat p0, jboolean p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLfloat, GLboolean)>("glSampleCoverage");
    if (!fn) return;
    fn(static_cast<GLfloat>(p0), static_cast<GLboolean>(p1 ? 1 : 0));
}

void g20_129_glScissor(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glScissor");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_130_glShaderBinary(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2, jint p3, jobject p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*, GLint, const void*, GLint)>("glShaderBinary");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    NioBufferPin pin4(env, p4, true);
    if (pin1.failed()) return;
    if (pin4.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    if (p5 > 0 && !pin4.check_remaining_bytes(static_cast<size_t>(p5))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()), static_cast<GLint>(p3), static_cast<const void*>(pin4.ptr()), static_cast<GLint>(p5));
}

void g20_131_glShaderBinary(JNIEnv* env, jclass, jint p0, jobject p1, jint p2, jobject p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*, GLint, const void*, GLint)>("glShaderBinary");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    NioBufferPin pin3(env, p3, true);
    if (pin1.failed()) return;
    if (pin3.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    if (p4 > 0 && !pin3.check_remaining_bytes(static_cast<size_t>(p4))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()), static_cast<GLint>(p2), static_cast<const void*>(pin3.ptr()), static_cast<GLint>(p4));
}

void g20_132_glShaderSource(JNIEnv* env, jclass, jint p0, jstring p1) {
    auto fn = resolve_gl<void (*)(GLuint, GLsizei, const GLchar* const*, const GLint*)>("glShaderSource");
    if (!fn || !p1) return;
    const char* s = env->GetStringUTFChars(p1, nullptr);
    if (!s) return;
    fn(static_cast<GLuint>(p0), 1, &s, nullptr);
    env->ReleaseStringUTFChars(p1, s);
}

void g20_133_glStencilFunc(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glStencilFunc");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g20_134_glStencilFuncSeparate(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glStencilFuncSeparate");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_135_glStencilMask(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glStencilMask");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_136_glStencilMaskSeparate(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glStencilMaskSeparate");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_137_glStencilOp(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glStencilOp");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g20_138_glStencilOpSeparate(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glStencilOpSeparate");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_139_glTexImage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jobject p8) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glTexImage2D");
    if (!fn) return;
    NioBufferPin pin8(env, p8, true);
    if (pin8.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<const void*>(pin8.ptr()));
}

void g20_140_glTexParameterf(JNIEnv* env, jclass, jint p0, jint p1, jfloat p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat)>("glTexParameterf");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLfloat>(p2));
}

void g20_141_glTexParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glTexParameterfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g20_142_glTexParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glTexParameterfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_143_glTexParameteri(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glTexParameteri");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g20_144_glTexParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glTexParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g20_145_glTexParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glTexParameteriv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_146_glTexSubImage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jobject p8) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glTexSubImage2D");
    if (!fn) return;
    NioBufferPin pin8(env, p8, true);
    if (pin8.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<const void*>(pin8.ptr()));
}

void g20_147_glUniform1f(JNIEnv* env, jclass, jint p0, jfloat p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat)>("glUniform1f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1));
}

void g20_148_glUniform1fv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glUniform1fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g20_149_glUniform1fv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform1fv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_150_glUniform1i(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glUniform1i");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g20_151_glUniform1iv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform1iv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g20_152_glUniform1iv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform1iv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_153_glUniform2f(JNIEnv* env, jclass, jint p0, jfloat p1, jfloat p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat, GLfloat)>("glUniform2f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2));
}

void g20_154_glUniform2fv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glUniform2fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 2u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g20_155_glUniform2fv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform2fv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 2u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_156_glUniform2i(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glUniform2i");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g20_157_glUniform2iv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform2iv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 2u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g20_158_glUniform2iv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform2iv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 2u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_159_glUniform3f(JNIEnv* env, jclass, jint p0, jfloat p1, jfloat p2, jfloat p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat, GLfloat, GLfloat)>("glUniform3f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2), static_cast<GLfloat>(p3));
}

void g20_160_glUniform3fv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glUniform3fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 3u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g20_161_glUniform3fv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform3fv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 3u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_162_glUniform3i(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glUniform3i");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g20_163_glUniform3iv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform3iv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 3u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g20_164_glUniform3iv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform3iv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 3u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_165_glUniform4f(JNIEnv* env, jclass, jint p0, jfloat p1, jfloat p2, jfloat p3, jfloat p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat, GLfloat, GLfloat, GLfloat)>("glUniform4f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2), static_cast<GLfloat>(p3), static_cast<GLfloat>(p4));
}

void g20_166_glUniform4fv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glUniform4fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g20_167_glUniform4fv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform4fv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_168_glUniform4i(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glUniform4i");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g20_169_glUniform4iv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform4iv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g20_170_glUniform4iv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform4iv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g20_171_glUniformMatrix2fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix2fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g20_172_glUniformMatrix2fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix2fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g20_173_glUniformMatrix3fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix3fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 9u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g20_174_glUniformMatrix3fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix3fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 9u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g20_175_glUniformMatrix4fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix4fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 16u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g20_176_glUniformMatrix4fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix4fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 16u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g20_177_glUseProgram(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glUseProgram");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_178_glValidateProgram(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glValidateProgram");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g20_179_glVertexAttrib1f(JNIEnv* env, jclass, jint p0, jfloat p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat)>("glVertexAttrib1f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1));
}

void g20_180_glVertexAttrib1fv(JNIEnv* env, jclass, jint p0, jfloatArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const GLfloat*)>("glVertexAttrib1fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const GLfloat*>(pin1.ptr()));
}

void g20_181_glVertexAttrib1fv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttrib1fv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_182_glVertexAttrib2f(JNIEnv* env, jclass, jint p0, jfloat p1, jfloat p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat, GLfloat)>("glVertexAttrib2f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2));
}

void g20_183_glVertexAttrib2fv(JNIEnv* env, jclass, jint p0, jfloatArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const GLfloat*)>("glVertexAttrib2fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(2u)) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const GLfloat*>(pin1.ptr()));
}

void g20_184_glVertexAttrib2fv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttrib2fv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(2u)) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_185_glVertexAttrib3f(JNIEnv* env, jclass, jint p0, jfloat p1, jfloat p2, jfloat p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat, GLfloat, GLfloat)>("glVertexAttrib3f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2), static_cast<GLfloat>(p3));
}

void g20_186_glVertexAttrib3fv(JNIEnv* env, jclass, jint p0, jfloatArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const GLfloat*)>("glVertexAttrib3fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(3u)) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const GLfloat*>(pin1.ptr()));
}

void g20_187_glVertexAttrib3fv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttrib3fv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(3u)) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_188_glVertexAttrib4f(JNIEnv* env, jclass, jint p0, jfloat p1, jfloat p2, jfloat p3, jfloat p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLfloat, GLfloat, GLfloat, GLfloat)>("glVertexAttrib4f");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLfloat>(p1), static_cast<GLfloat>(p2), static_cast<GLfloat>(p3), static_cast<GLfloat>(p4));
}

void g20_189_glVertexAttrib4fv(JNIEnv* env, jclass, jint p0, jfloatArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const GLfloat*)>("glVertexAttrib4fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(4u)) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const GLfloat*>(pin1.ptr()));
}

void g20_190_glVertexAttrib4fv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttrib4fv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(4u)) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g20_191_glVertexAttribPointer(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jboolean p3, jint p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLboolean, GLint, const void*)>("glVertexAttribPointer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLboolean>(p3 ? 1 : 0), static_cast<GLint>(p4), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p5))));
}

void g20_192_glVertexAttribPointerBounds(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jboolean p3, jint p4, jobject p5, jint p6) {
    auto fn = resolve_gl<void (*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*)>("glVertexAttribPointer");
    if (!fn) return;
    void* ptr = nullptr;
    if (!resolve_direct_buffer_pointer(env, p5, &ptr)) return;
    fn(static_cast<GLuint>(p0), static_cast<GLint>(p1), static_cast<GLenum>(p2),
       static_cast<GLboolean>(p3 ? 1 : 0), static_cast<GLsizei>(p4), ptr);
}

void g20_193_glViewport(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glViewport");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g30_0__nativeClassInit(JNIEnv* env, jclass) { (void)env; }

void g30_1_glReadBuffer(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glReadBuffer");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g30_2_glDrawRangeElements(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jobject p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, const void*)>("glDrawRangeElements");
    if (!fn) return;
    NioBufferPin pin5(env, p5, true);
    if (pin5.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<const void*>(pin5.ptr()));
}

void g30_3_glDrawRangeElements(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, const void*)>("glDrawRangeElements");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p5))));
}

void g30_4_glTexImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jobject p9) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glTexImage3D");
    if (!fn) return;
    NioBufferPin pin9(env, p9, true);
    if (pin9.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), static_cast<const void*>(pin9.ptr()));
}

void g30_5_glTexImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jint p9) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glTexImage3D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p9))));
}

void g30_6_glTexSubImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jint p9, jobject p10) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glTexSubImage3D");
    if (!fn) return;
    NioBufferPin pin10(env, p10, true);
    if (pin10.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), static_cast<GLint>(p9), static_cast<const void*>(pin10.ptr()));
}

void g30_7_glTexSubImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jint p9, jint p10) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glTexSubImage3D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), static_cast<GLint>(p9), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p10))));
}

void g30_8_glCopyTexSubImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint)>("glCopyTexSubImage3D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8));
}

void g30_9_glCompressedTexImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jobject p8) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glCompressedTexImage3D");
    if (!fn) return;
    NioBufferPin pin8(env, p8, true);
    if (pin8.failed()) return;
    if (p8 && p7 > 0 && !pin8.check_remaining_bytes(static_cast<size_t>(p7))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<const void*>(pin8.ptr()));
}

void g30_10_glCompressedTexImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glCompressedTexImage3D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p8))));
}

void g30_11_glCompressedTexSubImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jint p9, jobject p10) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glCompressedTexSubImage3D");
    if (!fn) return;
    NioBufferPin pin10(env, p10, true);
    if (pin10.failed()) return;
    if (p10 && p9 > 0 && !pin10.check_remaining_bytes(static_cast<size_t>(p9))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), static_cast<GLint>(p9), static_cast<const void*>(pin10.ptr()));
}

void g30_12_glCompressedTexSubImage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jint p9, jint p10) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, const void*)>("glCompressedTexSubImage3D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), static_cast<GLint>(p9), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p10))));
}

void g30_13_glGenQueries(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenQueries");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g30_14_glGenQueries(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenQueries");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g30_15_glDeleteQueries(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteQueries");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_16_glDeleteQueries(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteQueries");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

jboolean g30_17_glIsQuery(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsQuery");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

void g30_18_glBeginQuery(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBeginQuery");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g30_19_glEndQuery(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glEndQuery");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g30_20_glGetQueryiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetQueryiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_21_glGetQueryiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetQueryiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_22_glGetQueryObjectuiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetQueryObjectuiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_23_glGetQueryObjectuiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetQueryObjectuiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

jboolean g30_24_glUnmapBuffer(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glUnmapBuffer");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

jobject g30_25_glGetBufferPointerv(JNIEnv* env, jclass, jint p0, jint p1) { (void)env; return nullptr; }

void g30_26_glDrawBuffers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDrawBuffers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_27_glDrawBuffers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDrawBuffers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g30_28_glUniformMatrix2x3fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix2x3fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 6u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g30_29_glUniformMatrix2x3fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix2x3fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 6u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g30_30_glUniformMatrix3x2fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix3x2fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 6u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g30_31_glUniformMatrix3x2fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix3x2fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 6u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g30_32_glUniformMatrix2x4fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix2x4fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 8u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g30_33_glUniformMatrix2x4fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix2x4fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 8u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g30_34_glUniformMatrix4x2fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix4x2fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 8u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g30_35_glUniformMatrix4x2fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix4x2fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 8u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g30_36_glUniformMatrix3x4fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix3x4fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 12u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g30_37_glUniformMatrix3x4fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix3x4fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 12u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g30_38_glUniformMatrix4x3fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jfloatArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const GLfloat*)>("glUniformMatrix4x3fv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin3(env, p3, p4, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 12u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), reinterpret_cast<const GLfloat*>(pin3.ptr()));
}

void g30_39_glUniformMatrix4x3fv(JNIEnv* env, jclass, jint p0, jint p1, jboolean p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLboolean, const void*)>("glUniformMatrix4x3fv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    if (p1 > 0 && !pin3.check_remaining_elems(static_cast<size_t>(p1) * 12u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLboolean>(p2 ? 1 : 0), static_cast<const void*>(pin3.ptr()));
}

void g30_40_glBlitFramebuffer(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6, jint p7, jint p8, jint p9) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint)>("glBlitFramebuffer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7), static_cast<GLint>(p8), static_cast<GLint>(p9));
}

void g30_41_glRenderbufferStorageMultisample(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glRenderbufferStorageMultisample");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g30_42_glFramebufferTextureLayer(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glFramebufferTextureLayer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

jobject g30_43_glMapBufferRange(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    auto fn = resolve_gl<void* (*)(GLenum, GLintptr, GLsizeiptr, GLbitfield)>("glMapBufferRange");
    if (!fn || p2 <= 0) return nullptr;
    void* ptr = fn(static_cast<GLenum>(p0), static_cast<GLintptr>(p1),
                   static_cast<GLsizeiptr>(p2), static_cast<GLbitfield>(p3));
    return ptr ? env->NewDirectByteBuffer(ptr, static_cast<jlong>(p2)) : nullptr;
}

void g30_44_glFlushMappedBufferRange(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLintptr, GLint)>("glFlushMappedBufferRange");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLintptr>(p1), static_cast<GLint>(p2));
}

void g30_45_glBindVertexArray(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glBindVertexArray");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g30_46_glDeleteVertexArrays(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteVertexArrays");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_47_glDeleteVertexArrays(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteVertexArrays");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g30_48_glGenVertexArrays(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenVertexArrays");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g30_49_glGenVertexArrays(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenVertexArrays");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

jboolean g30_50_glIsVertexArray(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsVertexArray");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

void g30_51_glGetIntegeri_v(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetIntegeri_v");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_52_glGetIntegeri_v(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetIntegeri_v");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_53_glBeginTransformFeedback(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint)>("glBeginTransformFeedback");
    if (!fn) return;
    fn(static_cast<GLint>(p0));
}

void g30_54_glEndTransformFeedback(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<void (*)()>("glEndTransformFeedback");
    if (!fn) return;
    fn();
}

void g30_55_glBindBufferRange(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLintptr, GLsizeiptr)>("glBindBufferRange");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLintptr>(p3), static_cast<GLsizeiptr>(p4));
}

void g30_56_glBindBufferBase(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glBindBufferBase");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g30_57_glTransformFeedbackVaryings(JNIEnv* env, jclass, jint p0, jobjectArray p1, jint p2) {
    auto fn = resolve_gl<void (*)(GLuint, GLsizei, const GLchar* const*, GLenum)>("glTransformFeedbackVaryings");
    if (!fn || !p1) return;
    const jsize n = env->GetArrayLength(p1);
    std::vector<std::string> owned;
    std::vector<const char*> ptrs;
    owned.reserve(static_cast<size_t>(n));
    ptrs.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        auto js = static_cast<jstring>(env->GetObjectArrayElement(p1, i));
        owned.push_back(jstr_to_utf8(env, js));
        if (js) env->DeleteLocalRef(js);
        ptrs.push_back(owned.back().c_str());
    }
    fn(static_cast<GLuint>(p0), static_cast<GLsizei>(n), ptrs.data(), static_cast<GLenum>(p2));
}

void g30_58_glGetTransformFeedbackVarying(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jintArray p3, jint p4, jintArray p5, jint p6, jintArray p7, jint p8, jbyteArray p9, jint p10) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetTransformFeedbackVarying");
    if (!fn) return;
    ArrayPin<jint, jintArray> lpin(env, p3, p4, false);
    ArrayPin<jint, jintArray> spin(env, p5, p6, false);
    ArrayPin<jint, jintArray> tpin(env, p7, p8, false);
    ArrayPin<jbyte, jbyteArray> npin(env, p9, p10, false);
    if (lpin.failed() || spin.failed() || tpin.failed() || npin.failed()) return;
    if (p3 && !lpin.check_remaining_elems(1u)) return;
    if (p5 && !spin.check_remaining_elems(1u)) return;
    if (p7 && !tpin.check_remaining_elems(1u)) return;
    if (p2 > 0 && !npin.check_remaining_elems(static_cast<size_t>(p2))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), static_cast<GLsizei>(p2),
       reinterpret_cast<GLsizei*>(lpin.ptr()), reinterpret_cast<GLint*>(spin.ptr()),
       reinterpret_cast<GLenum*>(tpin.ptr()), reinterpret_cast<GLchar*>(npin.ptr()));
}

void g30_59_glGetTransformFeedbackVarying(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3, jobject p4, jobject p5, jbyte p6) { (void)env; }

void g30_60_glGetTransformFeedbackVarying(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3, jobject p4, jobject p5, jobject p6) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetTransformFeedbackVarying");
    if (!fn) return;
    NioBufferPin lpin(env, p3, false);
    NioBufferPin spin(env, p4, false);
    NioBufferPin tpin(env, p5, false);
    NioBufferPin npin(env, p6, false);
    if (lpin.failed() || spin.failed() || tpin.failed() || npin.failed()) return;
    if (p3 && !lpin.check_remaining_elems(1u)) return;
    if (p4 && !spin.check_remaining_elems(1u)) return;
    if (p5 && !tpin.check_remaining_elems(1u)) return;
    if (p2 > 0 && !npin.check_remaining_bytes(static_cast<size_t>(p2))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), static_cast<GLsizei>(p2),
       static_cast<GLsizei*>(lpin.ptr()), static_cast<GLint*>(spin.ptr()),
       static_cast<GLenum*>(tpin.ptr()), static_cast<GLchar*>(npin.ptr()));
}

jstring g30_61_glGetTransformFeedbackVarying(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jintArray p4, jint p5) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetTransformFeedbackVarying");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    {
        ArrayPin<jint, jintArray> spin(env, p2, p3, false);
        ArrayPin<jint, jintArray> tpin(env, p4, p5, false);
        if (spin.failed() || tpin.failed()) return nullptr;
        if (p2 && !spin.check_remaining_elems(1u)) return nullptr;
        if (p4 && !tpin.check_remaining_elems(1u)) return nullptr;
        GLsizei out_len = 0;
        fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len,
           reinterpret_cast<GLint*>(spin.ptr()), reinterpret_cast<GLenum*>(tpin.ptr()), buf);
    }
    return env->NewStringUTF(buf);
}

jstring g30_62_glGetTransformFeedbackVarying(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*)>("glGetTransformFeedbackVarying");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    {
        NioBufferPin spin(env, p2, false);
        NioBufferPin tpin(env, p3, false);
        if (spin.failed() || tpin.failed()) return nullptr;
        if (p2 && !spin.check_remaining_elems(1u)) return nullptr;
        if (p3 && !tpin.check_remaining_elems(1u)) return nullptr;
        GLsizei out_len = 0;
        fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len,
           static_cast<GLint*>(spin.ptr()), static_cast<GLenum*>(tpin.ptr()), buf);
    }
    return env->NewStringUTF(buf);
}

void g30_63_glVertexAttribIPointerBounds(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jobject p4, jint p5) {
    auto fn = resolve_gl<void (*)(GLuint, GLint, GLenum, GLsizei, const void*)>("glVertexAttribIPointer");
    if (!fn) return;
    void* ptr = nullptr;
    if (!resolve_direct_buffer_pointer(env, p4, &ptr)) return;
    fn(static_cast<GLuint>(p0), static_cast<GLint>(p1), static_cast<GLenum>(p2),
       static_cast<GLsizei>(p3), ptr);
}

void g30_64_glVertexAttribIPointer(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, const void*)>("glVertexAttribIPointer");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p4))));
}

void g30_65_glGetVertexAttribIiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribIiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_66_glGetVertexAttribIiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribIiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_67_glGetVertexAttribIuiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribIuiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_68_glGetVertexAttribIuiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetVertexAttribIuiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p1) == 0x8626u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_69_glVertexAttribI4i(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glVertexAttribI4i");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g30_70_glVertexAttribI4ui(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glVertexAttribI4ui");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g30_71_glVertexAttribI4iv(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttribI4iv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(4u)) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_72_glVertexAttribI4iv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttribI4iv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(4u)) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g30_73_glVertexAttribI4uiv(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttribI4uiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(4u)) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_74_glVertexAttribI4uiv(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glVertexAttribI4uiv");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(4u)) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g30_75_glGetUniformuiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetUniformuiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_76_glGetUniformuiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetUniformuiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

jint g30_77_glGetFragDataLocation(JNIEnv* env, jclass, jint p0, jstring p1) {
    (void)env;
    auto fn = resolve_gl<GLint (*)(GLint, const GLchar*)>("glGetFragDataLocation");
    if (!fn) return 0;
    std::string s1 = jstr_to_utf8(env, p1);
    return static_cast<jint>(fn(static_cast<GLint>(p0), s1.c_str()));
}

void g30_78_glUniform1ui(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glUniform1ui");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g30_79_glUniform2ui(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glUniform2ui");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g30_80_glUniform3ui(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glUniform3ui");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g30_81_glUniform4ui(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glUniform4ui");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g30_82_glUniform1uiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform1uiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_83_glUniform1uiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform1uiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_84_glUniform2uiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform2uiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 2u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_85_glUniform2uiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform2uiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 2u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_86_glUniform3uiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform3uiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 3u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_87_glUniform3uiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform3uiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 3u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_88_glUniform4uiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform4uiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_89_glUniform4uiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glUniform4uiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1) * 4u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_90_glClearBufferiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glClearBufferiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p0) == 0x1800u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_91_glClearBufferiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glClearBufferiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p0) == 0x1800u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_92_glClearBufferuiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glClearBufferuiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p0) == 0x1800u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_93_glClearBufferuiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glClearBufferuiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p0) == 0x1800u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_94_glClearBufferfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glClearBufferfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining((static_cast<GLenum>(p0) == 0x1800u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g30_95_glClearBufferfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glClearBufferfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems((static_cast<GLenum>(p0) == 0x1800u ? 4u : 1u))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_96_glClearBufferfi(JNIEnv* env, jclass, jint p0, jint p1, jfloat p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat, GLint)>("glClearBufferfi");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLfloat>(p2), static_cast<GLint>(p3));
}

jstring g30_97_glGetStringi(JNIEnv* env, jclass, jint p0, jint p1) {
    auto fn = resolve_gl<const GLubyte* (*)(GLenum, GLuint)>("glGetStringi");
    if (!fn) return nullptr;
    const char* s = reinterpret_cast<const char*>(fn(static_cast<GLenum>(p0), static_cast<GLuint>(p1)));
    return s ? env->NewStringUTF(s) : nullptr;
}

void g30_98_glCopyBufferSubData(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLintptr, GLintptr, GLsizeiptr)>("glCopyBufferSubData");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLintptr>(p2), static_cast<GLintptr>(p3), static_cast<GLsizeiptr>(p4));
}

void g30_99_glGetUniformIndices(JNIEnv* env, jclass, jint p0, jobjectArray p1, jintArray p2, jint p3) {
    auto fn = resolve_gl<void (*)(GLuint, GLsizei, const GLchar* const*, GLuint*)>("glGetUniformIndices");
    if (!fn || !p1 || !p2) return;
    const jsize n = env->GetArrayLength(p1);
    std::vector<std::string> owned;
    std::vector<const char*> ptrs;
    owned.reserve(static_cast<size_t>(n));
    ptrs.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        auto js = static_cast<jstring>(env->GetObjectArrayElement(p1, i));
        owned.push_back(jstr_to_utf8(env, js));
        if (js) env->DeleteLocalRef(js);
        ptrs.push_back(owned.back().c_str());
    }
    ArrayPin<jint, jintArray> ipin(env, p2, p3, false);
    if (ipin.failed()) return;
    if (n > 0 && !ipin.check_remaining_elems(static_cast<size_t>(n))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLsizei>(n), ptrs.data(), reinterpret_cast<GLuint*>(ipin.ptr()));
}

void g30_100_glGetUniformIndices(JNIEnv* env, jclass, jint p0, jobjectArray p1, jobject p2) {
    auto fn = resolve_gl<void (*)(GLuint, GLsizei, const GLchar* const*, GLuint*)>("glGetUniformIndices");
    if (!fn || !p1 || !p2) return;
    const jsize n = env->GetArrayLength(p1);
    std::vector<std::string> owned;
    std::vector<const char*> ptrs;
    owned.reserve(static_cast<size_t>(n));
    ptrs.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        auto js = static_cast<jstring>(env->GetObjectArrayElement(p1, i));
        owned.push_back(jstr_to_utf8(env, js));
        if (js) env->DeleteLocalRef(js);
        ptrs.push_back(owned.back().c_str());
    }
    NioBufferPin ipin(env, p2, false);
    if (ipin.failed()) return;
    if (n > 0 && !ipin.check_remaining_elems(static_cast<size_t>(n))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLsizei>(n), ptrs.data(), static_cast<GLuint*>(ipin.ptr()));
}

void g30_101_glGetActiveUniformsiv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jint p4, jintArray p5, jint p6) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, GLint, void*)>("glGetActiveUniformsiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    ArrayPin<jint, jintArray> pin5(env, p5, p6, false);
    if (pin2.failed()) return;
    if (pin5.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1))) return;
    if (p1 > 0 && !pin5.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()), static_cast<GLint>(p4), reinterpret_cast<void*>(pin5.ptr()));
}

void g30_102_glGetActiveUniformsiv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jint p3, jobject p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, GLint, void*)>("glGetActiveUniformsiv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    NioBufferPin pin4(env, p4, false);
    if (pin2.failed()) return;
    if (pin4.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1))) return;
    if (p1 > 0 && !pin4.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()), static_cast<GLint>(p3), static_cast<void*>(pin4.ptr()));
}

jint g30_103_glGetUniformBlockIndex(JNIEnv* env, jclass, jint p0, jstring p1) {
    (void)env;
    auto fn = resolve_gl<GLint (*)(GLint, const GLchar*)>("glGetUniformBlockIndex");
    if (!fn) return 0;
    std::string s1 = jstr_to_utf8(env, p1);
    return static_cast<jint>(fn(static_cast<GLint>(p0), s1.c_str()));
}

void g30_104_glGetActiveUniformBlockiv(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jintArray p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, void*)>("glGetActiveUniformBlockiv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin3(env, p3, p4, false);
    if (pin3.failed()) return;
    if (!pin3.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), reinterpret_cast<void*>(pin3.ptr()));
}

void g30_105_glGetActiveUniformBlockiv(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, void*)>("glGetActiveUniformBlockiv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, false);
    if (pin3.failed()) return;
    if (!pin3.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<void*>(pin3.ptr()));
}

void g30_106_glGetActiveUniformBlockName(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jintArray p3, jint p4, jbyteArray p5, jint p6) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLchar*)>("glGetActiveUniformBlockName");
    if (!fn) return;
    ArrayPin<jint, jintArray> lpin(env, p3, p4, false);
    ArrayPin<jbyte, jbyteArray> npin(env, p5, p6, false);
    if (lpin.failed() || npin.failed()) return;
    if (p3 && !lpin.check_remaining_elems(1u)) return;
    if (p2 > 0 && !npin.check_remaining_elems(static_cast<size_t>(p2))) return;
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), static_cast<GLsizei>(p2),
       reinterpret_cast<GLsizei*>(lpin.ptr()), reinterpret_cast<GLchar*>(npin.ptr()));
}

void g30_107_glGetActiveUniformBlockName(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLchar*)>("glGetActiveUniformBlockName");
    if (!fn) return;
    NioBufferPin lpin(env, p2, false);
    NioBufferPin npin(env, p3, false);
    if (lpin.failed() || npin.failed()) return;
    if (p2 && !lpin.check_remaining_bytes(sizeof(GLsizei))) return;
    const GLsizei buf_sz = static_cast<GLsizei>(npin.remaining_bytes());
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), buf_sz,
       static_cast<GLsizei*>(lpin.ptr()), static_cast<GLchar*>(npin.ptr()));
}

jstring g30_108_glGetActiveUniformBlockName(JNIEnv* env, jclass, jint p0, jint p1) {
    auto fn = resolve_gl<void (*)(GLuint, GLuint, GLsizei, GLsizei*, GLchar*)>("glGetActiveUniformBlockName");
    if (!fn) return env->NewStringUTF("");
    char buf[512]{};
    GLsizei out_len = 0;
    fn(static_cast<GLuint>(p0), static_cast<GLuint>(p1), sizeof(buf), &out_len, buf);
    return env->NewStringUTF(buf);
}

void g30_109_glUniformBlockBinding(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glUniformBlockBinding");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g30_110_glDrawArraysInstanced(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint)>("glDrawArraysInstanced");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3));
}

void g30_111_glDrawElementsInstanced(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jobject p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, const void*, const void*)>("glDrawElementsInstanced");
    if (!fn) return;
    NioBufferPin pin3(env, p3, true);
    if (pin3.failed()) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<const void*>(pin3.ptr()), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p4))));
}

void g30_112_glDrawElementsInstanced(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, const void*)>("glDrawElementsInstanced");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), reinterpret_cast<const void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p4))));
}

jlong g30_113_glFenceSync(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<GLsync (*)(GLenum, GLbitfield)>("glFenceSync");
    if (!fn) return 0;
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(fn(static_cast<GLenum>(p0), static_cast<GLbitfield>(p1))));
}

jboolean g30_114_glIsSync(JNIEnv* env, jclass, jlong p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLsync)>("glIsSync");
    return (fn && fn(reinterpret_cast<GLsync>(static_cast<uintptr_t>(p0)))) ? JNI_TRUE : JNI_FALSE;
}

void g30_115_glDeleteSync(JNIEnv* env, jclass, jlong p0) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLsync)>("glDeleteSync");
    if (fn) fn(reinterpret_cast<GLsync>(static_cast<uintptr_t>(p0)));
}

jint g30_116_glClientWaitSync(JNIEnv* env, jclass, jlong p0, jint p1, jlong p2) {
    (void)env;
    auto fn = resolve_gl<GLenum (*)(GLsync, GLbitfield, GLuint64)>("glClientWaitSync");
    return fn ? static_cast<jint>(fn(reinterpret_cast<GLsync>(static_cast<uintptr_t>(p0)),
                                     static_cast<GLbitfield>(p1), static_cast<GLuint64>(p2))) : 0;
}

void g30_117_glWaitSync(JNIEnv* env, jclass, jlong p0, jint p1, jlong p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLsync, GLbitfield, GLuint64)>("glWaitSync");
    if (fn) fn(reinterpret_cast<GLsync>(static_cast<uintptr_t>(p0)),
               static_cast<GLbitfield>(p1), static_cast<GLuint64>(p2));
}

void g30_118_glGetInteger64v(JNIEnv* env, jclass, jint p0, jlongArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint64*)>("glGetInteger64v");
    if (!fn) return;
    ArrayPin<jlong, jlongArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<GLint64*>(pin1.ptr()));
}

void g30_119_glGetInteger64v(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGetInteger64v");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (!pin1.check_remaining_elems(gl_get_pname_min_count(static_cast<GLenum>(p0)))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g30_120_glGetSynciv(JNIEnv* env, jclass, jlong p0, jint p1, jint p2, jintArray p3, jint p4, jintArray p5, jint p6) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLsync, GLint, GLint, void*, void*)>("glGetSynciv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin3(env, p3, p4, false);
    ArrayPin<jint, jintArray> pin5(env, p5, p6, false);
    if (pin3.failed()) return;
    if (pin5.failed()) return;
    if (!pin3.check_remaining(1u)) return;
    if (p2 > 0 && !pin5.check_remaining_elems(static_cast<size_t>(p2))) return;
    fn(reinterpret_cast<GLsync>(static_cast<uintptr_t>(p0)), static_cast<GLint>(p1), static_cast<GLint>(p2), reinterpret_cast<void*>(pin3.ptr()), reinterpret_cast<void*>(pin5.ptr()));
}

void g30_121_glGetSynciv(JNIEnv* env, jclass, jlong p0, jint p1, jint p2, jobject p3, jobject p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLsync, GLint, GLint, void*, void*)>("glGetSynciv");
    if (!fn) return;
    NioBufferPin pin3(env, p3, false);
    NioBufferPin pin4(env, p4, false);
    if (pin3.failed()) return;
    if (pin4.failed()) return;
    if (!pin3.check_remaining_elems(1u)) return;
    if (p2 > 0 && !pin4.check_remaining_elems(static_cast<size_t>(p2))) return;
    fn(reinterpret_cast<GLsync>(static_cast<uintptr_t>(p0)), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<void*>(pin3.ptr()), static_cast<void*>(pin4.ptr()));
}

void g30_122_glGetInteger64i_v(JNIEnv* env, jclass, jint p0, jint p1, jlongArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint64*)>("glGetInteger64i_v");
    if (!fn) return;
    ArrayPin<jlong, jlongArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<GLint64*>(pin2.ptr()));
}

void g30_123_glGetInteger64i_v(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetInteger64i_v");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_124_glGetBufferParameteri64v(JNIEnv* env, jclass, jint p0, jint p1, jlongArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint64*)>("glGetBufferParameteri64v");
    if (!fn) return;
    ArrayPin<jlong, jlongArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<GLint64*>(pin2.ptr()));
}

void g30_125_glGetBufferParameteri64v(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetBufferParameteri64v");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_126_glGenSamplers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenSamplers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g30_127_glGenSamplers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenSamplers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

void g30_128_glDeleteSamplers(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteSamplers");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_129_glDeleteSamplers(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteSamplers");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

jboolean g30_130_glIsSampler(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsSampler");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

void g30_131_glBindSampler(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBindSampler");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g30_132_glSamplerParameteri(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glSamplerParameteri");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g30_133_glSamplerParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glSamplerParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_134_glSamplerParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glSamplerParameteriv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_135_glSamplerParameterf(JNIEnv* env, jclass, jint p0, jint p1, jfloat p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat)>("glSamplerParameterf");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLfloat>(p2));
}

void g30_136_glSamplerParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const GLfloat*)>("glSamplerParameterfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const GLfloat*>(pin2.ptr()));
}

void g30_137_glSamplerParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glSamplerParameterfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_138_glGetSamplerParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetSamplerParameteriv");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()));
}

void g30_139_glGetSamplerParameteriv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetSamplerParameteriv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_140_glGetSamplerParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jfloatArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLfloat*)>("glGetSamplerParameterfv");
    if (!fn) return;
    ArrayPin<jfloat, jfloatArray> pin2(env, p2, p3, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<GLfloat*>(pin2.ptr()));
}

void g30_141_glGetSamplerParameterfv(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*)>("glGetSamplerParameterfv");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    if (pin2.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()));
}

void g30_142_glVertexAttribDivisor(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glVertexAttribDivisor");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g30_143_glBindTransformFeedback(JNIEnv* env, jclass, jint p0, jint p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint)>("glBindTransformFeedback");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1));
}

void g30_144_glDeleteTransformFeedbacks(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteTransformFeedbacks");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<const void*>(pin1.ptr()));
}

void g30_145_glDeleteTransformFeedbacks(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, const void*)>("glDeleteTransformFeedbacks");
    if (!fn) return;
    NioBufferPin pin1(env, p1, true);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<const void*>(pin1.ptr()));
}

void g30_146_glGenTransformFeedbacks(JNIEnv* env, jclass, jint p0, jintArray p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenTransformFeedbacks");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin1(env, p1, p2, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), reinterpret_cast<void*>(pin1.ptr()));
}

void g30_147_glGenTransformFeedbacks(JNIEnv* env, jclass, jint p0, jobject p1) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, void*)>("glGenTransformFeedbacks");
    if (!fn) return;
    NioBufferPin pin1(env, p1, false);
    if (pin1.failed()) return;
    if (p0 > 0 && !pin1.check_remaining_elems(static_cast<size_t>(p0))) return;
    fn(static_cast<GLint>(p0), static_cast<void*>(pin1.ptr()));
}

jboolean g30_148_glIsTransformFeedback(JNIEnv* env, jclass, jint p0) {
    (void)env;
    auto fn = resolve_gl<GLboolean (*)(GLint)>("glIsTransformFeedback");
    if (!fn) return JNI_FALSE;
    return fn(static_cast<GLint>(p0)) ? JNI_TRUE : JNI_FALSE;
}

void g30_149_glPauseTransformFeedback(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<void (*)()>("glPauseTransformFeedback");
    if (!fn) return;
    fn();
}

void g30_150_glResumeTransformFeedback(JNIEnv* env, jclass) {
    (void)env;
    auto fn = resolve_gl<void (*)()>("glResumeTransformFeedback");
    if (!fn) return;
    fn();
}

void g30_151_glGetProgramBinary(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jintArray p4, jint p5, jobject p6) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, void*, void*)>("glGetProgramBinary");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, false);
    ArrayPin<jint, jintArray> pin4(env, p4, p5, false);
    NioBufferPin pin6(env, p6, false);
    if (pin2.failed()) return;
    if (pin4.failed()) return;
    if (pin6.failed()) return;
    if (!pin2.check_remaining(1u)) return;
    if (!pin4.check_remaining(1u)) return;
    if (p1 > 0 && !pin6.check_remaining_bytes(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<void*>(pin2.ptr()), reinterpret_cast<void*>(pin4.ptr()), static_cast<void*>(pin6.ptr()));
}

void g30_152_glGetProgramBinary(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jobject p3, jobject p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, void*, void*, void*)>("glGetProgramBinary");
    if (!fn) return;
    NioBufferPin pin2(env, p2, false);
    NioBufferPin pin3(env, p3, false);
    NioBufferPin pin4(env, p4, false);
    if (pin2.failed()) return;
    if (pin3.failed()) return;
    if (pin4.failed()) return;
    if (!pin2.check_remaining_elems(1u)) return;
    if (!pin3.check_remaining_elems(1u)) return;
    if (p1 > 0 && !pin4.check_remaining_bytes(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<void*>(pin2.ptr()), static_cast<void*>(pin3.ptr()), static_cast<void*>(pin4.ptr()));
}

void g30_153_glProgramBinary(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*, GLint)>("glProgramBinary");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p3 > 0 && !pin2.check_remaining_bytes(static_cast<size_t>(p3))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()), static_cast<GLint>(p3));
}

void g30_154_glProgramParameteri(JNIEnv* env, jclass, jint p0, jint p1, jint p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint)>("glProgramParameteri");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2));
}

void g30_155_glInvalidateFramebuffer(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glInvalidateFramebuffer");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()));
}

void g30_156_glInvalidateFramebuffer(JNIEnv* env, jclass, jint p0, jint p1, jobject p2) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*)>("glInvalidateFramebuffer");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()));
}

void g30_157_glInvalidateSubFramebuffer(JNIEnv* env, jclass, jint p0, jint p1, jintArray p2, jint p3, jint p4, jint p5, jint p6, jint p7) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*, GLint, GLint, GLint, GLint)>("glInvalidateSubFramebuffer");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin2(env, p2, p3, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), reinterpret_cast<const void*>(pin2.ptr()), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6), static_cast<GLint>(p7));
}

void g30_158_glInvalidateSubFramebuffer(JNIEnv* env, jclass, jint p0, jint p1, jobject p2, jint p3, jint p4, jint p5, jint p6) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, const void*, GLint, GLint, GLint, GLint)>("glInvalidateSubFramebuffer");
    if (!fn) return;
    NioBufferPin pin2(env, p2, true);
    if (pin2.failed()) return;
    if (p1 > 0 && !pin2.check_remaining_elems(static_cast<size_t>(p1))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<const void*>(pin2.ptr()), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), static_cast<GLint>(p6));
}

void g30_159_glTexStorage2D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint)>("glTexStorage2D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4));
}

void g30_160_glTexStorage3D(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint)>("glTexStorage3D");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5));
}

void g30_161_glGetInternalformativ(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jintArray p4, jint p5) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, void*)>("glGetInternalformativ");
    if (!fn) return;
    ArrayPin<jint, jintArray> pin4(env, p4, p5, false);
    if (pin4.failed()) return;
    if (p3 > 0 && !pin4.check_remaining_elems(static_cast<size_t>(p3))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), reinterpret_cast<void*>(pin4.ptr()));
}

void g30_162_glGetInternalformativ(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jobject p4) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, void*)>("glGetInternalformativ");
    if (!fn) return;
    NioBufferPin pin4(env, p4, false);
    if (pin4.failed()) return;
    if (p3 > 0 && !pin4.check_remaining_elems(static_cast<size_t>(p3))) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<void*>(pin4.ptr()));
}

void g30_163_glReadPixels(JNIEnv* env, jclass, jint p0, jint p1, jint p2, jint p3, jint p4, jint p5, jint p6) {
    (void)env;
    auto fn = resolve_gl<void (*)(GLint, GLint, GLint, GLint, GLint, GLint, void*)>("glReadPixels");
    if (!fn) return;
    fn(static_cast<GLint>(p0), static_cast<GLint>(p1), static_cast<GLint>(p2), static_cast<GLint>(p3), static_cast<GLint>(p4), static_cast<GLint>(p5), reinterpret_cast<void*>(static_cast<uintptr_t>(static_cast<uint32_t>(p6))));
}

}  // namespace

bool register_gles20_and_gles30_natives(JNIEnv* env, std::string* /*error*/) {
    init_nio_cache(env);
    if (jclass cls = env->FindClass("android/opengl/GLES20")) {
        const JNINativeMethod kMethods[] = {
            make_gl_method("_nativeClassInit", "()V", reinterpret_cast<void*>(&g20_0__nativeClassInit)),
            make_gl_method("glActiveTexture", "(I)V", reinterpret_cast<void*>(&g20_1_glActiveTexture)),
            make_gl_method("glAttachShader", "(II)V", reinterpret_cast<void*>(&g20_2_glAttachShader)),
            make_gl_method("glBindAttribLocation", "(IILjava/lang/String;)V", reinterpret_cast<void*>(&g20_3_glBindAttribLocation)),
            make_gl_method("glBindBuffer", "(II)V", reinterpret_cast<void*>(&g20_4_glBindBuffer)),
            make_gl_method("glBindFramebuffer", "(II)V", reinterpret_cast<void*>(&g20_5_glBindFramebuffer)),
            make_gl_method("glBindRenderbuffer", "(II)V", reinterpret_cast<void*>(&g20_6_glBindRenderbuffer)),
            make_gl_method("glBindTexture", "(II)V", reinterpret_cast<void*>(&g20_7_glBindTexture)),
            make_gl_method("glBlendColor", "(FFFF)V", reinterpret_cast<void*>(&g20_8_glBlendColor)),
            make_gl_method("glBlendEquation", "(I)V", reinterpret_cast<void*>(&g20_9_glBlendEquation)),
            make_gl_method("glBlendEquationSeparate", "(II)V", reinterpret_cast<void*>(&g20_10_glBlendEquationSeparate)),
            make_gl_method("glBlendFunc", "(II)V", reinterpret_cast<void*>(&g20_11_glBlendFunc)),
            make_gl_method("glBlendFuncSeparate", "(IIII)V", reinterpret_cast<void*>(&g20_12_glBlendFuncSeparate)),
            make_gl_method("glBufferData", "(IILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g20_13_glBufferData)),
            make_gl_method("glBufferSubData", "(IIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_14_glBufferSubData)),
            make_gl_method("glCheckFramebufferStatus", "(I)I", reinterpret_cast<void*>(&g20_15_glCheckFramebufferStatus)),
            make_gl_method("glClear", "(I)V", reinterpret_cast<void*>(&g20_16_glClear)),
            make_gl_method("glClearColor", "(FFFF)V", reinterpret_cast<void*>(&g20_17_glClearColor)),
            make_gl_method("glClearDepthf", "(F)V", reinterpret_cast<void*>(&g20_18_glClearDepthf)),
            make_gl_method("glClearStencil", "(I)V", reinterpret_cast<void*>(&g20_19_glClearStencil)),
            make_gl_method("glColorMask", "(ZZZZ)V", reinterpret_cast<void*>(&g20_20_glColorMask)),
            make_gl_method("glCompileShader", "(I)V", reinterpret_cast<void*>(&g20_21_glCompileShader)),
            make_gl_method("glCompressedTexImage2D", "(IIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_22_glCompressedTexImage2D)),
            make_gl_method("glCompressedTexSubImage2D", "(IIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_23_glCompressedTexSubImage2D)),
            make_gl_method("glCopyTexImage2D", "(IIIIIIII)V", reinterpret_cast<void*>(&g20_24_glCopyTexImage2D)),
            make_gl_method("glCopyTexSubImage2D", "(IIIIIIII)V", reinterpret_cast<void*>(&g20_25_glCopyTexSubImage2D)),
            make_gl_method("glCreateProgram", "()I", reinterpret_cast<void*>(&g20_26_glCreateProgram)),
            make_gl_method("glCreateShader", "(I)I", reinterpret_cast<void*>(&g20_27_glCreateShader)),
            make_gl_method("glCullFace", "(I)V", reinterpret_cast<void*>(&g20_28_glCullFace)),
            make_gl_method("glDeleteBuffers", "(I[II)V", reinterpret_cast<void*>(&g20_29_glDeleteBuffers)),
            make_gl_method("glDeleteBuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_30_glDeleteBuffers)),
            make_gl_method("glDeleteFramebuffers", "(I[II)V", reinterpret_cast<void*>(&g20_31_glDeleteFramebuffers)),
            make_gl_method("glDeleteFramebuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_32_glDeleteFramebuffers)),
            make_gl_method("glDeleteProgram", "(I)V", reinterpret_cast<void*>(&g20_33_glDeleteProgram)),
            make_gl_method("glDeleteRenderbuffers", "(I[II)V", reinterpret_cast<void*>(&g20_34_glDeleteRenderbuffers)),
            make_gl_method("glDeleteRenderbuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_35_glDeleteRenderbuffers)),
            make_gl_method("glDeleteShader", "(I)V", reinterpret_cast<void*>(&g20_36_glDeleteShader)),
            make_gl_method("glDeleteTextures", "(I[II)V", reinterpret_cast<void*>(&g20_37_glDeleteTextures)),
            make_gl_method("glDeleteTextures", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_38_glDeleteTextures)),
            make_gl_method("glDepthFunc", "(I)V", reinterpret_cast<void*>(&g20_39_glDepthFunc)),
            make_gl_method("glDepthMask", "(Z)V", reinterpret_cast<void*>(&g20_40_glDepthMask)),
            make_gl_method("glDepthRangef", "(FF)V", reinterpret_cast<void*>(&g20_41_glDepthRangef)),
            make_gl_method("glDetachShader", "(II)V", reinterpret_cast<void*>(&g20_42_glDetachShader)),
            make_gl_method("glDisable", "(I)V", reinterpret_cast<void*>(&g20_43_glDisable)),
            make_gl_method("glDisableVertexAttribArray", "(I)V", reinterpret_cast<void*>(&g20_44_glDisableVertexAttribArray)),
            make_gl_method("glDrawArrays", "(III)V", reinterpret_cast<void*>(&g20_45_glDrawArrays)),
            make_gl_method("glDrawElements", "(IIII)V", reinterpret_cast<void*>(&g20_46_glDrawElements)),
            make_gl_method("glDrawElements", "(IIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_47_glDrawElements)),
            make_gl_method("glEnable", "(I)V", reinterpret_cast<void*>(&g20_48_glEnable)),
            make_gl_method("glEnableVertexAttribArray", "(I)V", reinterpret_cast<void*>(&g20_49_glEnableVertexAttribArray)),
            make_gl_method("glFinish", "()V", reinterpret_cast<void*>(&g20_50_glFinish)),
            make_gl_method("glFlush", "()V", reinterpret_cast<void*>(&g20_51_glFlush)),
            make_gl_method("glFramebufferRenderbuffer", "(IIII)V", reinterpret_cast<void*>(&g20_52_glFramebufferRenderbuffer)),
            make_gl_method("glFramebufferTexture2D", "(IIIII)V", reinterpret_cast<void*>(&g20_53_glFramebufferTexture2D)),
            make_gl_method("glFrontFace", "(I)V", reinterpret_cast<void*>(&g20_54_glFrontFace)),
            make_gl_method("glGenBuffers", "(I[II)V", reinterpret_cast<void*>(&g20_55_glGenBuffers)),
            make_gl_method("glGenBuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_56_glGenBuffers)),
            make_gl_method("glGenerateMipmap", "(I)V", reinterpret_cast<void*>(&g20_57_glGenerateMipmap)),
            make_gl_method("glGenFramebuffers", "(I[II)V", reinterpret_cast<void*>(&g20_58_glGenFramebuffers)),
            make_gl_method("glGenFramebuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_59_glGenFramebuffers)),
            make_gl_method("glGenRenderbuffers", "(I[II)V", reinterpret_cast<void*>(&g20_60_glGenRenderbuffers)),
            make_gl_method("glGenRenderbuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_61_glGenRenderbuffers)),
            make_gl_method("glGenTextures", "(I[II)V", reinterpret_cast<void*>(&g20_62_glGenTextures)),
            make_gl_method("glGenTextures", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_63_glGenTextures)),
            make_gl_method("glGetActiveAttrib", "(III[II[II[II[BI)V", reinterpret_cast<void*>(&g20_64_glGetActiveAttrib)),
            make_gl_method("glGetActiveAttrib", "(IIILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;B)V", reinterpret_cast<void*>(&g20_65_glGetActiveAttrib)),
            make_gl_method("glGetActiveAttrib", "(II[II[II)Ljava/lang/String;", reinterpret_cast<void*>(&g20_66_glGetActiveAttrib)),
            make_gl_method("glGetActiveAttrib", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", reinterpret_cast<void*>(&g20_67_glGetActiveAttrib)),
            make_gl_method("glGetActiveUniform", "(III[II[II[II[BI)V", reinterpret_cast<void*>(&g20_68_glGetActiveUniform)),
            make_gl_method("glGetActiveUniform", "(IIILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;B)V", reinterpret_cast<void*>(&g20_69_glGetActiveUniform)),
            make_gl_method("glGetActiveUniform", "(II[II[II)Ljava/lang/String;", reinterpret_cast<void*>(&g20_70_glGetActiveUniform)),
            make_gl_method("glGetActiveUniform", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", reinterpret_cast<void*>(&g20_71_glGetActiveUniform)),
            make_gl_method("glGetAttachedShaders", "(II[II[II)V", reinterpret_cast<void*>(&g20_72_glGetAttachedShaders)),
            make_gl_method("glGetAttachedShaders", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_73_glGetAttachedShaders)),
            make_gl_method("glGetAttribLocation", "(ILjava/lang/String;)I", reinterpret_cast<void*>(&g20_74_glGetAttribLocation)),
            make_gl_method("glGetBooleanv", "(I[ZI)V", reinterpret_cast<void*>(&g20_75_glGetBooleanv)),
            make_gl_method("glGetBooleanv", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_76_glGetBooleanv)),
            make_gl_method("glGetBufferParameteriv", "(II[II)V", reinterpret_cast<void*>(&g20_77_glGetBufferParameteriv)),
            make_gl_method("glGetBufferParameteriv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_78_glGetBufferParameteriv)),
            make_gl_method("glGetError", "()I", reinterpret_cast<void*>(&g20_79_glGetError)),
            make_gl_method("glGetFloatv", "(I[FI)V", reinterpret_cast<void*>(&g20_80_glGetFloatv)),
            make_gl_method("glGetFloatv", "(ILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_81_glGetFloatv)),
            make_gl_method("glGetFramebufferAttachmentParameteriv", "(III[II)V", reinterpret_cast<void*>(&g20_82_glGetFramebufferAttachmentParameteriv)),
            make_gl_method("glGetFramebufferAttachmentParameteriv", "(IIILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_83_glGetFramebufferAttachmentParameteriv)),
            make_gl_method("glGetIntegerv", "(I[II)V", reinterpret_cast<void*>(&g20_84_glGetIntegerv)),
            make_gl_method("glGetIntegerv", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_85_glGetIntegerv)),
            make_gl_method("glGetProgramiv", "(II[II)V", reinterpret_cast<void*>(&g20_86_glGetProgramiv)),
            make_gl_method("glGetProgramiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_87_glGetProgramiv)),
            make_gl_method("glGetProgramInfoLog", "(I)Ljava/lang/String;", reinterpret_cast<void*>(&g20_88_glGetProgramInfoLog)),
            make_gl_method("glGetRenderbufferParameteriv", "(II[II)V", reinterpret_cast<void*>(&g20_89_glGetRenderbufferParameteriv)),
            make_gl_method("glGetRenderbufferParameteriv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_90_glGetRenderbufferParameteriv)),
            make_gl_method("glGetShaderiv", "(II[II)V", reinterpret_cast<void*>(&g20_91_glGetShaderiv)),
            make_gl_method("glGetShaderiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_92_glGetShaderiv)),
            make_gl_method("glGetShaderInfoLog", "(I)Ljava/lang/String;", reinterpret_cast<void*>(&g20_93_glGetShaderInfoLog)),
            make_gl_method("glGetShaderPrecisionFormat", "(II[II[II)V", reinterpret_cast<void*>(&g20_94_glGetShaderPrecisionFormat)),
            make_gl_method("glGetShaderPrecisionFormat", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_95_glGetShaderPrecisionFormat)),
            make_gl_method("glGetShaderSource", "(II[II[BI)V", reinterpret_cast<void*>(&g20_96_glGetShaderSource)),
            make_gl_method("glGetShaderSource", "(IILjava/nio/IntBuffer;B)V", reinterpret_cast<void*>(&g20_97_glGetShaderSource)),
            make_gl_method("glGetShaderSource", "(I)Ljava/lang/String;", reinterpret_cast<void*>(&g20_98_glGetShaderSource)),
            make_gl_method("glGetString", "(I)Ljava/lang/String;", reinterpret_cast<void*>(&g20_99_glGetString)),
            make_gl_method("glGetTexParameterfv", "(II[FI)V", reinterpret_cast<void*>(&g20_100_glGetTexParameterfv)),
            make_gl_method("glGetTexParameterfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_101_glGetTexParameterfv)),
            make_gl_method("glGetTexParameteriv", "(II[II)V", reinterpret_cast<void*>(&g20_102_glGetTexParameteriv)),
            make_gl_method("glGetTexParameteriv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_103_glGetTexParameteriv)),
            make_gl_method("glGetUniformfv", "(II[FI)V", reinterpret_cast<void*>(&g20_104_glGetUniformfv)),
            make_gl_method("glGetUniformfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_105_glGetUniformfv)),
            make_gl_method("glGetUniformiv", "(II[II)V", reinterpret_cast<void*>(&g20_106_glGetUniformiv)),
            make_gl_method("glGetUniformiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_107_glGetUniformiv)),
            make_gl_method("glGetUniformLocation", "(ILjava/lang/String;)I", reinterpret_cast<void*>(&g20_108_glGetUniformLocation)),
            make_gl_method("glGetVertexAttribfv", "(II[FI)V", reinterpret_cast<void*>(&g20_109_glGetVertexAttribfv)),
            make_gl_method("glGetVertexAttribfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_110_glGetVertexAttribfv)),
            make_gl_method("glGetVertexAttribiv", "(II[II)V", reinterpret_cast<void*>(&g20_111_glGetVertexAttribiv)),
            make_gl_method("glGetVertexAttribiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_112_glGetVertexAttribiv)),
            make_gl_method("glHint", "(II)V", reinterpret_cast<void*>(&g20_113_glHint)),
            make_gl_method("glIsBuffer", "(I)Z", reinterpret_cast<void*>(&g20_114_glIsBuffer)),
            make_gl_method("glIsEnabled", "(I)Z", reinterpret_cast<void*>(&g20_115_glIsEnabled)),
            make_gl_method("glIsFramebuffer", "(I)Z", reinterpret_cast<void*>(&g20_116_glIsFramebuffer)),
            make_gl_method("glIsProgram", "(I)Z", reinterpret_cast<void*>(&g20_117_glIsProgram)),
            make_gl_method("glIsRenderbuffer", "(I)Z", reinterpret_cast<void*>(&g20_118_glIsRenderbuffer)),
            make_gl_method("glIsShader", "(I)Z", reinterpret_cast<void*>(&g20_119_glIsShader)),
            make_gl_method("glIsTexture", "(I)Z", reinterpret_cast<void*>(&g20_120_glIsTexture)),
            make_gl_method("glLineWidth", "(F)V", reinterpret_cast<void*>(&g20_121_glLineWidth)),
            make_gl_method("glLinkProgram", "(I)V", reinterpret_cast<void*>(&g20_122_glLinkProgram)),
            make_gl_method("glPixelStorei", "(II)V", reinterpret_cast<void*>(&g20_123_glPixelStorei)),
            make_gl_method("glPolygonOffset", "(FF)V", reinterpret_cast<void*>(&g20_124_glPolygonOffset)),
            make_gl_method("glReadPixels", "(IIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_125_glReadPixels)),
            make_gl_method("glReleaseShaderCompiler", "()V", reinterpret_cast<void*>(&g20_126_glReleaseShaderCompiler)),
            make_gl_method("glRenderbufferStorage", "(IIII)V", reinterpret_cast<void*>(&g20_127_glRenderbufferStorage)),
            make_gl_method("glSampleCoverage", "(FZ)V", reinterpret_cast<void*>(&g20_128_glSampleCoverage)),
            make_gl_method("glScissor", "(IIII)V", reinterpret_cast<void*>(&g20_129_glScissor)),
            make_gl_method("glShaderBinary", "(I[IIILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g20_130_glShaderBinary)),
            make_gl_method("glShaderBinary", "(ILjava/nio/IntBuffer;ILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g20_131_glShaderBinary)),
            make_gl_method("glShaderSource", "(ILjava/lang/String;)V", reinterpret_cast<void*>(&g20_132_glShaderSource)),
            make_gl_method("glStencilFunc", "(III)V", reinterpret_cast<void*>(&g20_133_glStencilFunc)),
            make_gl_method("glStencilFuncSeparate", "(IIII)V", reinterpret_cast<void*>(&g20_134_glStencilFuncSeparate)),
            make_gl_method("glStencilMask", "(I)V", reinterpret_cast<void*>(&g20_135_glStencilMask)),
            make_gl_method("glStencilMaskSeparate", "(II)V", reinterpret_cast<void*>(&g20_136_glStencilMaskSeparate)),
            make_gl_method("glStencilOp", "(III)V", reinterpret_cast<void*>(&g20_137_glStencilOp)),
            make_gl_method("glStencilOpSeparate", "(IIII)V", reinterpret_cast<void*>(&g20_138_glStencilOpSeparate)),
            make_gl_method("glTexImage2D", "(IIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_139_glTexImage2D)),
            make_gl_method("glTexParameterf", "(IIF)V", reinterpret_cast<void*>(&g20_140_glTexParameterf)),
            make_gl_method("glTexParameterfv", "(II[FI)V", reinterpret_cast<void*>(&g20_141_glTexParameterfv)),
            make_gl_method("glTexParameterfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_142_glTexParameterfv)),
            make_gl_method("glTexParameteri", "(III)V", reinterpret_cast<void*>(&g20_143_glTexParameteri)),
            make_gl_method("glTexParameteriv", "(II[II)V", reinterpret_cast<void*>(&g20_144_glTexParameteriv)),
            make_gl_method("glTexParameteriv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_145_glTexParameteriv)),
            make_gl_method("glTexSubImage2D", "(IIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g20_146_glTexSubImage2D)),
            make_gl_method("glUniform1f", "(IF)V", reinterpret_cast<void*>(&g20_147_glUniform1f)),
            make_gl_method("glUniform1fv", "(II[FI)V", reinterpret_cast<void*>(&g20_148_glUniform1fv)),
            make_gl_method("glUniform1fv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_149_glUniform1fv)),
            make_gl_method("glUniform1i", "(II)V", reinterpret_cast<void*>(&g20_150_glUniform1i)),
            make_gl_method("glUniform1iv", "(II[II)V", reinterpret_cast<void*>(&g20_151_glUniform1iv)),
            make_gl_method("glUniform1iv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_152_glUniform1iv)),
            make_gl_method("glUniform2f", "(IFF)V", reinterpret_cast<void*>(&g20_153_glUniform2f)),
            make_gl_method("glUniform2fv", "(II[FI)V", reinterpret_cast<void*>(&g20_154_glUniform2fv)),
            make_gl_method("glUniform2fv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_155_glUniform2fv)),
            make_gl_method("glUniform2i", "(III)V", reinterpret_cast<void*>(&g20_156_glUniform2i)),
            make_gl_method("glUniform2iv", "(II[II)V", reinterpret_cast<void*>(&g20_157_glUniform2iv)),
            make_gl_method("glUniform2iv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_158_glUniform2iv)),
            make_gl_method("glUniform3f", "(IFFF)V", reinterpret_cast<void*>(&g20_159_glUniform3f)),
            make_gl_method("glUniform3fv", "(II[FI)V", reinterpret_cast<void*>(&g20_160_glUniform3fv)),
            make_gl_method("glUniform3fv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_161_glUniform3fv)),
            make_gl_method("glUniform3i", "(IIII)V", reinterpret_cast<void*>(&g20_162_glUniform3i)),
            make_gl_method("glUniform3iv", "(II[II)V", reinterpret_cast<void*>(&g20_163_glUniform3iv)),
            make_gl_method("glUniform3iv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_164_glUniform3iv)),
            make_gl_method("glUniform4f", "(IFFFF)V", reinterpret_cast<void*>(&g20_165_glUniform4f)),
            make_gl_method("glUniform4fv", "(II[FI)V", reinterpret_cast<void*>(&g20_166_glUniform4fv)),
            make_gl_method("glUniform4fv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_167_glUniform4fv)),
            make_gl_method("glUniform4i", "(IIIII)V", reinterpret_cast<void*>(&g20_168_glUniform4i)),
            make_gl_method("glUniform4iv", "(II[II)V", reinterpret_cast<void*>(&g20_169_glUniform4iv)),
            make_gl_method("glUniform4iv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g20_170_glUniform4iv)),
            make_gl_method("glUniformMatrix2fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g20_171_glUniformMatrix2fv)),
            make_gl_method("glUniformMatrix2fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_172_glUniformMatrix2fv)),
            make_gl_method("glUniformMatrix3fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g20_173_glUniformMatrix3fv)),
            make_gl_method("glUniformMatrix3fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_174_glUniformMatrix3fv)),
            make_gl_method("glUniformMatrix4fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g20_175_glUniformMatrix4fv)),
            make_gl_method("glUniformMatrix4fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_176_glUniformMatrix4fv)),
            make_gl_method("glUseProgram", "(I)V", reinterpret_cast<void*>(&g20_177_glUseProgram)),
            make_gl_method("glValidateProgram", "(I)V", reinterpret_cast<void*>(&g20_178_glValidateProgram)),
            make_gl_method("glVertexAttrib1f", "(IF)V", reinterpret_cast<void*>(&g20_179_glVertexAttrib1f)),
            make_gl_method("glVertexAttrib1fv", "(I[FI)V", reinterpret_cast<void*>(&g20_180_glVertexAttrib1fv)),
            make_gl_method("glVertexAttrib1fv", "(ILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_181_glVertexAttrib1fv)),
            make_gl_method("glVertexAttrib2f", "(IFF)V", reinterpret_cast<void*>(&g20_182_glVertexAttrib2f)),
            make_gl_method("glVertexAttrib2fv", "(I[FI)V", reinterpret_cast<void*>(&g20_183_glVertexAttrib2fv)),
            make_gl_method("glVertexAttrib2fv", "(ILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_184_glVertexAttrib2fv)),
            make_gl_method("glVertexAttrib3f", "(IFFF)V", reinterpret_cast<void*>(&g20_185_glVertexAttrib3f)),
            make_gl_method("glVertexAttrib3fv", "(I[FI)V", reinterpret_cast<void*>(&g20_186_glVertexAttrib3fv)),
            make_gl_method("glVertexAttrib3fv", "(ILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_187_glVertexAttrib3fv)),
            make_gl_method("glVertexAttrib4f", "(IFFFF)V", reinterpret_cast<void*>(&g20_188_glVertexAttrib4f)),
            make_gl_method("glVertexAttrib4fv", "(I[FI)V", reinterpret_cast<void*>(&g20_189_glVertexAttrib4fv)),
            make_gl_method("glVertexAttrib4fv", "(ILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g20_190_glVertexAttrib4fv)),
            make_gl_method("glVertexAttribPointer", "(IIIZII)V", reinterpret_cast<void*>(&g20_191_glVertexAttribPointer)),
            make_gl_method("glVertexAttribPointerBounds", "(IIIZILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g20_192_glVertexAttribPointerBounds)),
            make_gl_method("glViewport", "(IIII)V", reinterpret_cast<void*>(&g20_193_glViewport)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else { env->ExceptionClear(); }

    if (jclass cls = env->FindClass("android/opengl/GLES30")) {
        const JNINativeMethod kMethods[] = {
            make_gl_method("_nativeClassInit", "()V", reinterpret_cast<void*>(&g30_0__nativeClassInit)),
            make_gl_method("glReadBuffer", "(I)V", reinterpret_cast<void*>(&g30_1_glReadBuffer)),
            make_gl_method("glDrawRangeElements", "(IIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_2_glDrawRangeElements)),
            make_gl_method("glDrawRangeElements", "(IIIIII)V", reinterpret_cast<void*>(&g30_3_glDrawRangeElements)),
            make_gl_method("glTexImage3D", "(IIIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_4_glTexImage3D)),
            make_gl_method("glTexImage3D", "(IIIIIIIIII)V", reinterpret_cast<void*>(&g30_5_glTexImage3D)),
            make_gl_method("glTexSubImage3D", "(IIIIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_6_glTexSubImage3D)),
            make_gl_method("glTexSubImage3D", "(IIIIIIIIIII)V", reinterpret_cast<void*>(&g30_7_glTexSubImage3D)),
            make_gl_method("glCopyTexSubImage3D", "(IIIIIIIII)V", reinterpret_cast<void*>(&g30_8_glCopyTexSubImage3D)),
            make_gl_method("glCompressedTexImage3D", "(IIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_9_glCompressedTexImage3D)),
            make_gl_method("glCompressedTexImage3D", "(IIIIIIIII)V", reinterpret_cast<void*>(&g30_10_glCompressedTexImage3D)),
            make_gl_method("glCompressedTexSubImage3D", "(IIIIIIIIIILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_11_glCompressedTexSubImage3D)),
            make_gl_method("glCompressedTexSubImage3D", "(IIIIIIIIIII)V", reinterpret_cast<void*>(&g30_12_glCompressedTexSubImage3D)),
            make_gl_method("glGenQueries", "(I[II)V", reinterpret_cast<void*>(&g30_13_glGenQueries)),
            make_gl_method("glGenQueries", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_14_glGenQueries)),
            make_gl_method("glDeleteQueries", "(I[II)V", reinterpret_cast<void*>(&g30_15_glDeleteQueries)),
            make_gl_method("glDeleteQueries", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_16_glDeleteQueries)),
            make_gl_method("glIsQuery", "(I)Z", reinterpret_cast<void*>(&g30_17_glIsQuery)),
            make_gl_method("glBeginQuery", "(II)V", reinterpret_cast<void*>(&g30_18_glBeginQuery)),
            make_gl_method("glEndQuery", "(I)V", reinterpret_cast<void*>(&g30_19_glEndQuery)),
            make_gl_method("glGetQueryiv", "(II[II)V", reinterpret_cast<void*>(&g30_20_glGetQueryiv)),
            make_gl_method("glGetQueryiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_21_glGetQueryiv)),
            make_gl_method("glGetQueryObjectuiv", "(II[II)V", reinterpret_cast<void*>(&g30_22_glGetQueryObjectuiv)),
            make_gl_method("glGetQueryObjectuiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_23_glGetQueryObjectuiv)),
            make_gl_method("glUnmapBuffer", "(I)Z", reinterpret_cast<void*>(&g30_24_glUnmapBuffer)),
            make_gl_method("glGetBufferPointerv", "(II)Ljava/nio/Buffer;", reinterpret_cast<void*>(&g30_25_glGetBufferPointerv)),
            make_gl_method("glDrawBuffers", "(I[II)V", reinterpret_cast<void*>(&g30_26_glDrawBuffers)),
            make_gl_method("glDrawBuffers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_27_glDrawBuffers)),
            make_gl_method("glUniformMatrix2x3fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g30_28_glUniformMatrix2x3fv)),
            make_gl_method("glUniformMatrix2x3fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_29_glUniformMatrix2x3fv)),
            make_gl_method("glUniformMatrix3x2fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g30_30_glUniformMatrix3x2fv)),
            make_gl_method("glUniformMatrix3x2fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_31_glUniformMatrix3x2fv)),
            make_gl_method("glUniformMatrix2x4fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g30_32_glUniformMatrix2x4fv)),
            make_gl_method("glUniformMatrix2x4fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_33_glUniformMatrix2x4fv)),
            make_gl_method("glUniformMatrix4x2fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g30_34_glUniformMatrix4x2fv)),
            make_gl_method("glUniformMatrix4x2fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_35_glUniformMatrix4x2fv)),
            make_gl_method("glUniformMatrix3x4fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g30_36_glUniformMatrix3x4fv)),
            make_gl_method("glUniformMatrix3x4fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_37_glUniformMatrix3x4fv)),
            make_gl_method("glUniformMatrix4x3fv", "(IIZ[FI)V", reinterpret_cast<void*>(&g30_38_glUniformMatrix4x3fv)),
            make_gl_method("glUniformMatrix4x3fv", "(IIZLjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_39_glUniformMatrix4x3fv)),
            make_gl_method("glBlitFramebuffer", "(IIIIIIIIII)V", reinterpret_cast<void*>(&g30_40_glBlitFramebuffer)),
            make_gl_method("glRenderbufferStorageMultisample", "(IIIII)V", reinterpret_cast<void*>(&g30_41_glRenderbufferStorageMultisample)),
            make_gl_method("glFramebufferTextureLayer", "(IIIII)V", reinterpret_cast<void*>(&g30_42_glFramebufferTextureLayer)),
            make_gl_method("glMapBufferRange", "(IIII)Ljava/nio/Buffer;", reinterpret_cast<void*>(&g30_43_glMapBufferRange)),
            make_gl_method("glFlushMappedBufferRange", "(III)V", reinterpret_cast<void*>(&g30_44_glFlushMappedBufferRange)),
            make_gl_method("glBindVertexArray", "(I)V", reinterpret_cast<void*>(&g30_45_glBindVertexArray)),
            make_gl_method("glDeleteVertexArrays", "(I[II)V", reinterpret_cast<void*>(&g30_46_glDeleteVertexArrays)),
            make_gl_method("glDeleteVertexArrays", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_47_glDeleteVertexArrays)),
            make_gl_method("glGenVertexArrays", "(I[II)V", reinterpret_cast<void*>(&g30_48_glGenVertexArrays)),
            make_gl_method("glGenVertexArrays", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_49_glGenVertexArrays)),
            make_gl_method("glIsVertexArray", "(I)Z", reinterpret_cast<void*>(&g30_50_glIsVertexArray)),
            make_gl_method("glGetIntegeri_v", "(II[II)V", reinterpret_cast<void*>(&g30_51_glGetIntegeri_v)),
            make_gl_method("glGetIntegeri_v", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_52_glGetIntegeri_v)),
            make_gl_method("glBeginTransformFeedback", "(I)V", reinterpret_cast<void*>(&g30_53_glBeginTransformFeedback)),
            make_gl_method("glEndTransformFeedback", "()V", reinterpret_cast<void*>(&g30_54_glEndTransformFeedback)),
            make_gl_method("glBindBufferRange", "(IIIII)V", reinterpret_cast<void*>(&g30_55_glBindBufferRange)),
            make_gl_method("glBindBufferBase", "(III)V", reinterpret_cast<void*>(&g30_56_glBindBufferBase)),
            make_gl_method("glTransformFeedbackVaryings", "(I[Ljava/lang/String;I)V", reinterpret_cast<void*>(&g30_57_glTransformFeedbackVaryings)),
            make_gl_method("glGetTransformFeedbackVarying", "(III[II[II[II[BI)V", reinterpret_cast<void*>(&g30_58_glGetTransformFeedbackVarying)),
            make_gl_method("glGetTransformFeedbackVarying", "(IIILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;B)V", reinterpret_cast<void*>(&g30_59_glGetTransformFeedbackVarying)),
            make_gl_method("glGetTransformFeedbackVarying", "(IIILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/ByteBuffer;)V", reinterpret_cast<void*>(&g30_60_glGetTransformFeedbackVarying)),
            make_gl_method("glGetTransformFeedbackVarying", "(II[II[II)Ljava/lang/String;", reinterpret_cast<void*>(&g30_61_glGetTransformFeedbackVarying)),
            make_gl_method("glGetTransformFeedbackVarying", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", reinterpret_cast<void*>(&g30_62_glGetTransformFeedbackVarying)),
            make_gl_method("glVertexAttribIPointerBounds", "(IIIILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g30_63_glVertexAttribIPointerBounds)),
            make_gl_method("glVertexAttribIPointer", "(IIIII)V", reinterpret_cast<void*>(&g30_64_glVertexAttribIPointer)),
            make_gl_method("glGetVertexAttribIiv", "(II[II)V", reinterpret_cast<void*>(&g30_65_glGetVertexAttribIiv)),
            make_gl_method("glGetVertexAttribIiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_66_glGetVertexAttribIiv)),
            make_gl_method("glGetVertexAttribIuiv", "(II[II)V", reinterpret_cast<void*>(&g30_67_glGetVertexAttribIuiv)),
            make_gl_method("glGetVertexAttribIuiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_68_glGetVertexAttribIuiv)),
            make_gl_method("glVertexAttribI4i", "(IIIII)V", reinterpret_cast<void*>(&g30_69_glVertexAttribI4i)),
            make_gl_method("glVertexAttribI4ui", "(IIIII)V", reinterpret_cast<void*>(&g30_70_glVertexAttribI4ui)),
            make_gl_method("glVertexAttribI4iv", "(I[II)V", reinterpret_cast<void*>(&g30_71_glVertexAttribI4iv)),
            make_gl_method("glVertexAttribI4iv", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_72_glVertexAttribI4iv)),
            make_gl_method("glVertexAttribI4uiv", "(I[II)V", reinterpret_cast<void*>(&g30_73_glVertexAttribI4uiv)),
            make_gl_method("glVertexAttribI4uiv", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_74_glVertexAttribI4uiv)),
            make_gl_method("glGetUniformuiv", "(II[II)V", reinterpret_cast<void*>(&g30_75_glGetUniformuiv)),
            make_gl_method("glGetUniformuiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_76_glGetUniformuiv)),
            make_gl_method("glGetFragDataLocation", "(ILjava/lang/String;)I", reinterpret_cast<void*>(&g30_77_glGetFragDataLocation)),
            make_gl_method("glUniform1ui", "(II)V", reinterpret_cast<void*>(&g30_78_glUniform1ui)),
            make_gl_method("glUniform2ui", "(III)V", reinterpret_cast<void*>(&g30_79_glUniform2ui)),
            make_gl_method("glUniform3ui", "(IIII)V", reinterpret_cast<void*>(&g30_80_glUniform3ui)),
            make_gl_method("glUniform4ui", "(IIIII)V", reinterpret_cast<void*>(&g30_81_glUniform4ui)),
            make_gl_method("glUniform1uiv", "(II[II)V", reinterpret_cast<void*>(&g30_82_glUniform1uiv)),
            make_gl_method("glUniform1uiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_83_glUniform1uiv)),
            make_gl_method("glUniform2uiv", "(II[II)V", reinterpret_cast<void*>(&g30_84_glUniform2uiv)),
            make_gl_method("glUniform2uiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_85_glUniform2uiv)),
            make_gl_method("glUniform3uiv", "(II[II)V", reinterpret_cast<void*>(&g30_86_glUniform3uiv)),
            make_gl_method("glUniform3uiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_87_glUniform3uiv)),
            make_gl_method("glUniform4uiv", "(II[II)V", reinterpret_cast<void*>(&g30_88_glUniform4uiv)),
            make_gl_method("glUniform4uiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_89_glUniform4uiv)),
            make_gl_method("glClearBufferiv", "(II[II)V", reinterpret_cast<void*>(&g30_90_glClearBufferiv)),
            make_gl_method("glClearBufferiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_91_glClearBufferiv)),
            make_gl_method("glClearBufferuiv", "(II[II)V", reinterpret_cast<void*>(&g30_92_glClearBufferuiv)),
            make_gl_method("glClearBufferuiv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_93_glClearBufferuiv)),
            make_gl_method("glClearBufferfv", "(II[FI)V", reinterpret_cast<void*>(&g30_94_glClearBufferfv)),
            make_gl_method("glClearBufferfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_95_glClearBufferfv)),
            make_gl_method("glClearBufferfi", "(IIFI)V", reinterpret_cast<void*>(&g30_96_glClearBufferfi)),
            make_gl_method("glGetStringi", "(II)Ljava/lang/String;", reinterpret_cast<void*>(&g30_97_glGetStringi)),
            make_gl_method("glCopyBufferSubData", "(IIIII)V", reinterpret_cast<void*>(&g30_98_glCopyBufferSubData)),
            make_gl_method("glGetUniformIndices", "(I[Ljava/lang/String;[II)V", reinterpret_cast<void*>(&g30_99_glGetUniformIndices)),
            make_gl_method("glGetUniformIndices", "(I[Ljava/lang/String;Ljava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_100_glGetUniformIndices)),
            make_gl_method("glGetActiveUniformsiv", "(II[III[II)V", reinterpret_cast<void*>(&g30_101_glGetActiveUniformsiv)),
            make_gl_method("glGetActiveUniformsiv", "(IILjava/nio/IntBuffer;ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_102_glGetActiveUniformsiv)),
            make_gl_method("glGetUniformBlockIndex", "(ILjava/lang/String;)I", reinterpret_cast<void*>(&g30_103_glGetUniformBlockIndex)),
            make_gl_method("glGetActiveUniformBlockiv", "(III[II)V", reinterpret_cast<void*>(&g30_104_glGetActiveUniformBlockiv)),
            make_gl_method("glGetActiveUniformBlockiv", "(IIILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_105_glGetActiveUniformBlockiv)),
            make_gl_method("glGetActiveUniformBlockName", "(III[II[BI)V", reinterpret_cast<void*>(&g30_106_glGetActiveUniformBlockName)),
            make_gl_method("glGetActiveUniformBlockName", "(IILjava/nio/Buffer;Ljava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_107_glGetActiveUniformBlockName)),
            make_gl_method("glGetActiveUniformBlockName", "(II)Ljava/lang/String;", reinterpret_cast<void*>(&g30_108_glGetActiveUniformBlockName)),
            make_gl_method("glUniformBlockBinding", "(III)V", reinterpret_cast<void*>(&g30_109_glUniformBlockBinding)),
            make_gl_method("glDrawArraysInstanced", "(IIII)V", reinterpret_cast<void*>(&g30_110_glDrawArraysInstanced)),
            make_gl_method("glDrawElementsInstanced", "(IIILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g30_111_glDrawElementsInstanced)),
            make_gl_method("glDrawElementsInstanced", "(IIIII)V", reinterpret_cast<void*>(&g30_112_glDrawElementsInstanced)),
            make_gl_method("glFenceSync", "(II)J", reinterpret_cast<void*>(&g30_113_glFenceSync)),
            make_gl_method("glIsSync", "(J)Z", reinterpret_cast<void*>(&g30_114_glIsSync)),
            make_gl_method("glDeleteSync", "(J)V", reinterpret_cast<void*>(&g30_115_glDeleteSync)),
            make_gl_method("glClientWaitSync", "(JIJ)I", reinterpret_cast<void*>(&g30_116_glClientWaitSync)),
            make_gl_method("glWaitSync", "(JIJ)V", reinterpret_cast<void*>(&g30_117_glWaitSync)),
            make_gl_method("glGetInteger64v", "(I[JI)V", reinterpret_cast<void*>(&g30_118_glGetInteger64v)),
            make_gl_method("glGetInteger64v", "(ILjava/nio/LongBuffer;)V", reinterpret_cast<void*>(&g30_119_glGetInteger64v)),
            make_gl_method("glGetSynciv", "(JII[II[II)V", reinterpret_cast<void*>(&g30_120_glGetSynciv)),
            make_gl_method("glGetSynciv", "(JIILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_121_glGetSynciv)),
            make_gl_method("glGetInteger64i_v", "(II[JI)V", reinterpret_cast<void*>(&g30_122_glGetInteger64i_v)),
            make_gl_method("glGetInteger64i_v", "(IILjava/nio/LongBuffer;)V", reinterpret_cast<void*>(&g30_123_glGetInteger64i_v)),
            make_gl_method("glGetBufferParameteri64v", "(II[JI)V", reinterpret_cast<void*>(&g30_124_glGetBufferParameteri64v)),
            make_gl_method("glGetBufferParameteri64v", "(IILjava/nio/LongBuffer;)V", reinterpret_cast<void*>(&g30_125_glGetBufferParameteri64v)),
            make_gl_method("glGenSamplers", "(I[II)V", reinterpret_cast<void*>(&g30_126_glGenSamplers)),
            make_gl_method("glGenSamplers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_127_glGenSamplers)),
            make_gl_method("glDeleteSamplers", "(I[II)V", reinterpret_cast<void*>(&g30_128_glDeleteSamplers)),
            make_gl_method("glDeleteSamplers", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_129_glDeleteSamplers)),
            make_gl_method("glIsSampler", "(I)Z", reinterpret_cast<void*>(&g30_130_glIsSampler)),
            make_gl_method("glBindSampler", "(II)V", reinterpret_cast<void*>(&g30_131_glBindSampler)),
            make_gl_method("glSamplerParameteri", "(III)V", reinterpret_cast<void*>(&g30_132_glSamplerParameteri)),
            make_gl_method("glSamplerParameteriv", "(II[II)V", reinterpret_cast<void*>(&g30_133_glSamplerParameteriv)),
            make_gl_method("glSamplerParameteriv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_134_glSamplerParameteriv)),
            make_gl_method("glSamplerParameterf", "(IIF)V", reinterpret_cast<void*>(&g30_135_glSamplerParameterf)),
            make_gl_method("glSamplerParameterfv", "(II[FI)V", reinterpret_cast<void*>(&g30_136_glSamplerParameterfv)),
            make_gl_method("glSamplerParameterfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_137_glSamplerParameterfv)),
            make_gl_method("glGetSamplerParameteriv", "(II[II)V", reinterpret_cast<void*>(&g30_138_glGetSamplerParameteriv)),
            make_gl_method("glGetSamplerParameteriv", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_139_glGetSamplerParameteriv)),
            make_gl_method("glGetSamplerParameterfv", "(II[FI)V", reinterpret_cast<void*>(&g30_140_glGetSamplerParameterfv)),
            make_gl_method("glGetSamplerParameterfv", "(IILjava/nio/FloatBuffer;)V", reinterpret_cast<void*>(&g30_141_glGetSamplerParameterfv)),
            make_gl_method("glVertexAttribDivisor", "(II)V", reinterpret_cast<void*>(&g30_142_glVertexAttribDivisor)),
            make_gl_method("glBindTransformFeedback", "(II)V", reinterpret_cast<void*>(&g30_143_glBindTransformFeedback)),
            make_gl_method("glDeleteTransformFeedbacks", "(I[II)V", reinterpret_cast<void*>(&g30_144_glDeleteTransformFeedbacks)),
            make_gl_method("glDeleteTransformFeedbacks", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_145_glDeleteTransformFeedbacks)),
            make_gl_method("glGenTransformFeedbacks", "(I[II)V", reinterpret_cast<void*>(&g30_146_glGenTransformFeedbacks)),
            make_gl_method("glGenTransformFeedbacks", "(ILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_147_glGenTransformFeedbacks)),
            make_gl_method("glIsTransformFeedback", "(I)Z", reinterpret_cast<void*>(&g30_148_glIsTransformFeedback)),
            make_gl_method("glPauseTransformFeedback", "()V", reinterpret_cast<void*>(&g30_149_glPauseTransformFeedback)),
            make_gl_method("glResumeTransformFeedback", "()V", reinterpret_cast<void*>(&g30_150_glResumeTransformFeedback)),
            make_gl_method("glGetProgramBinary", "(II[II[IILjava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_151_glGetProgramBinary)),
            make_gl_method("glGetProgramBinary", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/Buffer;)V", reinterpret_cast<void*>(&g30_152_glGetProgramBinary)),
            make_gl_method("glProgramBinary", "(IILjava/nio/Buffer;I)V", reinterpret_cast<void*>(&g30_153_glProgramBinary)),
            make_gl_method("glProgramParameteri", "(III)V", reinterpret_cast<void*>(&g30_154_glProgramParameteri)),
            make_gl_method("glInvalidateFramebuffer", "(II[II)V", reinterpret_cast<void*>(&g30_155_glInvalidateFramebuffer)),
            make_gl_method("glInvalidateFramebuffer", "(IILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_156_glInvalidateFramebuffer)),
            make_gl_method("glInvalidateSubFramebuffer", "(II[IIIIII)V", reinterpret_cast<void*>(&g30_157_glInvalidateSubFramebuffer)),
            make_gl_method("glInvalidateSubFramebuffer", "(IILjava/nio/IntBuffer;IIII)V", reinterpret_cast<void*>(&g30_158_glInvalidateSubFramebuffer)),
            make_gl_method("glTexStorage2D", "(IIIII)V", reinterpret_cast<void*>(&g30_159_glTexStorage2D)),
            make_gl_method("glTexStorage3D", "(IIIIII)V", reinterpret_cast<void*>(&g30_160_glTexStorage3D)),
            make_gl_method("glGetInternalformativ", "(IIII[II)V", reinterpret_cast<void*>(&g30_161_glGetInternalformativ)),
            make_gl_method("glGetInternalformativ", "(IIIILjava/nio/IntBuffer;)V", reinterpret_cast<void*>(&g30_162_glGetInternalformativ)),
            make_gl_method("glReadPixels", "(IIIIIII)V", reinterpret_cast<void*>(&g30_163_glReadPixels)),
        };
        for (const auto& m : kMethods) {
            if (env->RegisterNatives(cls, &m, 1) != JNI_OK) env->ExceptionClear();
        }
        env->DeleteLocalRef(cls);
    } else { env->ExceptionClear(); }
    return true;
}

}  // namespace artlet::runtime::art
