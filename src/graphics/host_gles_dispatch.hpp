#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include "graphics/gfx_export.hpp"

namespace artlet::gfx {

// Portable Khronos GLES 2.0 / 3.0 / OES ABI typedefs (zero external header dependency).
using GLenum = uint32_t;
using GLboolean = uint8_t;
using GLbitfield = uint32_t;
using GLbyte = int8_t;
using GLshort = int16_t;
using GLint = int32_t;
using GLsizei = int32_t;
using GLubyte = uint8_t;
using GLushort = uint16_t;
using GLuint = uint32_t;
using GLfloat = float;
using GLclampf = float;
using GLfixed = int32_t;
using GLintptr = intptr_t;
using GLsizeiptr = ptrdiff_t;
using GLint64 = int64_t;
using GLuint64 = uint64_t;
using GLsync = void*;
using GLchar = char;

constexpr GLenum kGlNoError = 0x0000;
constexpr GLenum kGlBack = 0x0405;
constexpr GLenum kGlReadBuffer = 0x0C02;
constexpr GLenum kGlUnpackRowLength = 0x0CF2;
constexpr GLenum kGlUnpackSkipRows = 0x0CF3;
constexpr GLenum kGlUnpackSkipPixels = 0x0CF4;
constexpr GLenum kGlUnpackAlignment = 0x0CF5;
constexpr GLenum kGlPackRowLength = 0x0D02;
constexpr GLenum kGlPackSkipRows = 0x0D03;
constexpr GLenum kGlPackSkipPixels = 0x0D04;
constexpr GLenum kGlPackAlignment = 0x0D05;
constexpr GLenum kGlTexture2D = 0x0DE1;
constexpr GLenum kGlUnsignedByte = 0x1401;
constexpr GLenum kGlRgba = 0x1908;
constexpr GLenum kGlLinear = 0x2601;
constexpr GLenum kGlTextureMagFilter = 0x2800;
constexpr GLenum kGlTextureMinFilter = 0x2801;
constexpr GLenum kGlTextureWrapS = 0x2802;
constexpr GLenum kGlTextureWrapT = 0x2803;
constexpr GLenum kGlTextureBinding2D = 0x8069;
constexpr GLenum kGlClampToEdge = 0x812F;
constexpr GLenum kGlPixelPackBuffer = 0x88EB;
constexpr GLenum kGlPixelUnpackBuffer = 0x88EC;
constexpr GLenum kGlPixelPackBufferBinding = 0x88ED;
constexpr GLenum kGlPixelUnpackBufferBinding = 0x88EF;
constexpr GLenum kGlFramebufferBinding = 0x8CA6;
constexpr GLenum kGlDrawFramebufferBinding = 0x8CA6;
constexpr GLenum kGlReadFramebuffer = 0x8CA8;
constexpr GLenum kGlDrawFramebuffer = 0x8CA9;
constexpr GLenum kGlReadFramebufferBinding = 0x8CAA;
constexpr GLenum kGlFramebuffer = 0x8D40;
constexpr GLenum kGlTextureExternalOes = 0x8D65;
constexpr GLenum kGlTextureBindingExternalOes = 0x8D67;

// Single process-wide dynamic loader and symbol resolver for host libGLESv2.so.2 +
// eglGetProcAddress extensions (shared across Java GLES20/30 JNI and Guest NDK libGLESv2/v3).
class ARTLET_GFX_API HostGlesDispatch {
public:
    static HostGlesDispatch& instance();

#if defined(__APPLE__)
    void set_driver_directory(std::string directory);
#endif
    bool ensure_loaded(std::string* error = nullptr);
    bool is_loaded() const;

    // Resolves a GLES / OES / EXT entry point from libGLESv2.so.2 or eglGetProcAddress.
    void* resolve_proc(const char* name);

    // Raw EGL/GLES shared object handles (RTLD_NODELETE, process-lifetime).
    void* egl_lib_handle();
    void* gles_lib_handle();

    // Direct typed pointers used internally by HostEglLayer and HostSurfaceTexture.
    using FnGetError = GLenum (*)();
    using FnGetIntegerv = void (*)(GLenum, GLint*);
    using FnPixelStorei = void (*)(GLenum, GLint);
    using FnBindFramebuffer = void (*)(GLenum, GLuint);
    using FnBindBuffer = void (*)(GLenum, GLuint);
    using FnGetString = const GLubyte* (*)(GLenum);
#if defined(__APPLE__)
    using FnGenBuffers = void (*)(GLsizei, GLuint*);
    using FnDeleteBuffers = void (*)(GLsizei, const GLuint*);
    using FnBufferData = void (*)(GLenum, GLsizeiptr, const void*, GLenum);
    using FnMapBufferRange = void* (*)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
    using FnUnmapBuffer = GLboolean (*)(GLenum);
#endif
    using FnReadBuffer = void (*)(GLenum);
    using FnReadPixels = void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
    using FnFinish = void (*)();
    using FnFlush = void (*)();
    using FnGenTextures = void (*)(GLsizei, GLuint*);
    using FnDeleteTextures = void (*)(GLsizei, const GLuint*);
    using FnBindTexture = void (*)(GLenum, GLuint);
    using FnTexParameteri = void (*)(GLenum, GLenum, GLint);
    using FnTexImage2D = void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
    using FnTexSubImage2D = void (*)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*);
    using FnEglImageTargetTexture2DOES = void (*)(GLenum, void*);

    struct CoreFns {
        FnGetError getError = nullptr;
        FnGetIntegerv getIntegerv = nullptr;
        FnPixelStorei pixelStorei = nullptr;
        FnBindFramebuffer bindFramebuffer = nullptr;
        FnBindBuffer bindBuffer = nullptr;
        FnGetString getString = nullptr;
#if defined(__APPLE__)
        FnGenBuffers genBuffers = nullptr;
        FnDeleteBuffers deleteBuffers = nullptr;
        FnBufferData bufferData = nullptr;
        FnMapBufferRange mapBufferRange = nullptr;
        FnUnmapBuffer unmapBuffer = nullptr;
#endif
        FnReadBuffer readBuffer = nullptr;
        FnReadPixels readPixels = nullptr;
        FnFinish finish = nullptr;
        FnFlush flush = nullptr;
        FnGenTextures genTextures = nullptr;
        FnDeleteTextures deleteTextures = nullptr;
        FnBindTexture bindTexture = nullptr;
        FnTexParameteri texParameteri = nullptr;
        FnTexImage2D texImage2D = nullptr;
        FnTexSubImage2D texSubImage2D = nullptr;
        FnEglImageTargetTexture2DOES eglImageTargetTexture2DOES = nullptr;
    };

    const CoreFns& core();
#if defined(__APPLE__)
    // ANGLE Metal lacks external EGL images. Use the same target for the
    // SurfaceTexture upload and for the guest's external sampler.
    static bool emulate_external_texture();
#endif

private:
    HostGlesDispatch() = default;
#if defined(__APPLE__)
    std::string driver_directory_;
#endif
    bool load_locked(std::string* error);

    mutable std::mutex mu_;
    bool loaded_ = false;
    void* egl_lib_ = nullptr;
    void* gles_lib_ = nullptr;
    void* (*egl_get_proc_address_)(const char*) = nullptr;
    CoreFns core_{};
    std::unordered_map<std::string, void*> proc_cache_;
};

}  // namespace artlet::gfx
