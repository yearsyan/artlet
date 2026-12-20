#pragma once
#include "guest/abi/zlib_file.hpp"
#include "guest/translate/aapcs64.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <zlib.h>

namespace artlet::guest {

// Android's va_list and live argument registers cannot be forwarded to the
// host. Pass the rendered text as data so zlib still applies gzbuffer limits.
inline int arm64_gzprintf(uintptr_t handle, uintptr_t format, translate::Aapcs64ArgCursor args) {
    auto file = reinterpret_cast<gzFile>(translate::strip_a64_tbi(handle));
    auto fmt = reinterpret_cast<const char*>(translate::strip_a64_tbi(format));
    if (!file || !fmt) return Z_STREAM_ERROR;
    auto text = translate::format_aapcs64_string(fmt, args);
    if (text.find('\0') == std::string::npos)
        return ::gzprintf(file, "%s", text.c_str());
    // Keep embedded NULs from %c in the same bounded write. Escape every
    // literal '%' and use one positional argument for all NUL bytes.
    std::string escaped;
    escaped.reserve(text.size());
    for (char c : text) {
        if (c == '\0') escaped += "%1$c";
        else if (c == '%') escaped += "%%";
        else escaped += c;
    }
    return ::gzprintf(file, escaped.c_str(), 0);
}

// zlib keeps the original stream address in its private state. Temporarily
// replace callbacks on that same stream for every call (including resets
// and lazy window allocation), restoring guest PCs before returning.
template<auto Invoke, auto SetErrno = [](int code) { errno = code; }>
class Arm64Zlib {
    struct Scope {
        z_stream* stream;
        alloc_func alloc = nullptr;
        free_func release = nullptr;
        void* opaque = nullptr;

        explicit Scope(z_stream* s) : stream(s) {
            if (!s) return;
            alloc = s->zalloc;
            release = s->zfree;
            opaque = s->opaque;
            s->zalloc = [](void* ctx, unsigned items, unsigned bytes) -> void* {
                auto* scope = static_cast<Scope*>(ctx);
                if (!scope->alloc) return std::calloc(items, bytes);
                return reinterpret_cast<void*>(Invoke(uintptr_t(scope->alloc), uintptr_t(scope->opaque),
                                                       items, bytes));
            };
            s->zfree = [](void* ctx, void* ptr) {
                auto* scope = static_cast<Scope*>(ctx);
                if (!scope->release) return std::free(ptr);
                Invoke(uintptr_t(scope->release), uintptr_t(scope->opaque), uintptr_t(ptr), 0);
            };
            s->opaque = this;
        }
        void restore(z_stream* target) const {
            if (!target) return;
            target->zalloc = alloc;
            target->zfree = release;
            target->opaque = opaque;
        }
        ~Scope() { restore(stream); }
    };

    template<auto Fn, typename R, typename... Args>
    static auto adapt(R (*)(z_stream*, Args...)) {
        return +[](z_stream* stream, Args... args) -> R {
            Scope scope(stream);
            return Fn(stream, args...);
        };
    }

    template<auto Fn>
    static auto adapt2() {
        return +[](z_stream* dest, z_stream* source) -> int {
            // The destination can be uninitialized. zlib copies the source
            // allocators, including our temporary opaque pointer, into it.
            Scope scope(source);
            int rc = Fn(dest, source);
            if (rc == Z_OK || rc == Z_MEM_ERROR) scope.restore(dest);
            return rc;
        };
    }

    static int inflate_back(z_streamp stream, in_func input, void* in_desc,
                            out_func output, void* out_desc) {
        if (!stream || !input || !output) return Z_STREAM_ERROR;
        Scope scope(stream);
        // inflateBack calls both functions synchronously. Keep their guest
        // descriptors independent of each other and of the allocator state.
        struct Callback { uintptr_t pc, descriptor; };
        Callback in{uintptr_t(input), uintptr_t(in_desc)};
        Callback out{uintptr_t(output), uintptr_t(out_desc)};
        return ::inflateBack(stream,
            [](void* ctx, z_const unsigned char** buffer) -> unsigned {
                auto& cb = *static_cast<Callback*>(ctx);
                return static_cast<unsigned>(Invoke(cb.pc, cb.descriptor, uintptr_t(buffer), 0));
            }, &in,
            [](void* ctx, unsigned char* buffer, unsigned size) -> int {
                auto& cb = *static_cast<Callback*>(ctx);
                return static_cast<int>(Invoke(cb.pc, cb.descriptor, uintptr_t(buffer), size));
            }, &out);
    }

    static gzFile wrap_gzopen(const char* path, const char* mode) {
        auto file = open_guest_gzip(path, mode, &::gzdopen);
        if (!file) SetErrno(errno);
        return file;
    }

    static int wrap_gzgetc(gzFile file) { return gzgetc(file); }

public:
    // gzprintf and gzvprintf need the backend's guest register context.
    template<class Add>
    static void install(Add add) {
#define STREAM(name) add(#name, reinterpret_cast<void*>(adapt<&::name>(&::name)))
        // Deflate family
        STREAM(deflateInit_);
        STREAM(deflateInit2_);
        STREAM(deflate);
        STREAM(deflateEnd);
        STREAM(deflateReset);
        STREAM(deflateResetKeep);
        STREAM(deflateBound);
        STREAM(deflateParams);
        STREAM(deflateTune);
        STREAM(deflatePrime);
        STREAM(deflatePending);
        STREAM(deflateSetDictionary);
        STREAM(deflateGetDictionary);
        STREAM(deflateSetHeader);
        add("deflateCopy", reinterpret_cast<void*>(adapt2<&::deflateCopy>()));

        // Inflate family
        STREAM(inflateInit_);
        STREAM(inflateInit2_);
        STREAM(inflate);
        STREAM(inflateEnd);
        STREAM(inflateReset);
        STREAM(inflateReset2);
        STREAM(inflateResetKeep);
        STREAM(inflateUndermine);
        STREAM(inflateBackInit_);
        add("inflateBack", reinterpret_cast<void*>(&inflate_back));
        STREAM(inflateBackEnd);
        STREAM(inflateSync);
        STREAM(inflateSyncPoint);
        STREAM(inflatePrime);
        STREAM(inflateMark);
        STREAM(inflateSetDictionary);
        STREAM(inflateGetDictionary);
        STREAM(inflateGetHeader);
        STREAM(inflateCodesUsed);
        STREAM(inflateValidate);
        add("inflateCopy", reinterpret_cast<void*>(adapt2<&::inflateCopy>()));
#undef STREAM

#define DIRECT(name) add(#name, reinterpret_cast<void*>(&::name))
        // Utility & checksum family
        DIRECT(compress);
        DIRECT(compress2);
        DIRECT(compressBound);
        DIRECT(uncompress);
        DIRECT(uncompress2);
        DIRECT(adler32);
        DIRECT(adler32_z);
        DIRECT(adler32_combine);
        add("adler32_combine64", reinterpret_cast<void*>(&::adler32_combine));
        DIRECT(crc32);
        DIRECT(crc32_z);
        DIRECT(crc32_combine);
        add("crc32_combine64", reinterpret_cast<void*>(&::crc32_combine));
        DIRECT(get_crc_table);
        DIRECT(zlibVersion);
        DIRECT(zlibCompileFlags);
        DIRECT(zError);

        // gzFile family (non-variadic)
        add("gzopen", reinterpret_cast<void*>(&wrap_gzopen));
        add("gzopen64", reinterpret_cast<void*>(&wrap_gzopen));
        DIRECT(gzdopen);
        DIRECT(gzbuffer);
        DIRECT(gzsetparams);
        DIRECT(gzread);
        DIRECT(gzfread);
        DIRECT(gzwrite);
        DIRECT(gzfwrite);
        DIRECT(gzputs);
        DIRECT(gzgets);
        DIRECT(gzputc);
        add("gzgetc", reinterpret_cast<void*>(&wrap_gzgetc));
        DIRECT(gzgetc_);
        DIRECT(gzungetc);
        DIRECT(gzflush);
        DIRECT(gzseek);
        add("gzseek64", reinterpret_cast<void*>(&::gzseek));
        DIRECT(gzrewind);
        DIRECT(gztell);
        add("gztell64", reinterpret_cast<void*>(&::gztell));
        DIRECT(gzoffset);
        add("gzoffset64", reinterpret_cast<void*>(&::gzoffset));
        DIRECT(gzeof);
        DIRECT(gzdirect);
        DIRECT(gzclose);
        DIRECT(gzclose_r);
        DIRECT(gzclose_w);
        DIRECT(gzerror);
        DIRECT(gzclearerr);
#undef DIRECT
    }
};

}  // namespace artlet::guest
