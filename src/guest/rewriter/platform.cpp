#include "guest/abi/bionic_ctype.hpp"
#include "guest/abi/bionic_diagnostics.hpp"
#include "guest/abi/bionic_dns.hpp"
#include "guest/abi/bionic_libc_ext.hpp"
#include "guest/abi/bionic_pipe.hpp"
#include "guest/abi/bionic_trace.hpp"
#include "guest/abi/arm64_stdio.hpp"
#include "guest/abi/arm64_zlib.hpp"
#include "guest/abi/arm64_libm.hpp"
#include "guest/abi/arm64_libc.hpp"
#include "guest/abi/arm64_libc_ext.hpp"
#include "guest/abi/arm64_c11_threads.hpp"
#include "guest/abi/arm64_log.hpp"
#include "guest/rewriter/loader.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/rewriter/platform.hpp"
#include "guest/rewriter/jni.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/webview_functor.hpp"
#include "guest/translate/aapcs64.hpp"
#include "platform/app_paths.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"
#include "platform/virtual_files.hpp"

#include <crt_externs.h>
#include <xlocale.h>
#include <dirent.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <termios.h>
#include <utime.h>
#include <malloc/malloc.h>
#include <cstring>
#include <pthread.h>
#include <ctime>
#include <xlocale.h>
#include <unistd.h>
#include <mutex>
#include <unordered_map>

namespace artlet::guest::a64 {
namespace {
// FILE is opaque to the guest, but bionic exports __sF[3] with a 152 byte stride.
alignas(16) std::byte streams[3 * 152];
FILE* stream(uint64_t pointer) {
    if (pointer == uintptr_t(streams)) return stdin;
    if (pointer == uintptr_t(streams) + 152) return stdout;
    if (pointer == uintptr_t(streams) + 304) return stderr;
    return reinterpret_cast<FILE*>(pointer);
}

// AAPCS64 leaves the high bits of a byte argument unspecified. Darwin
// requires the caller to extend it. For example, passing 0x100 through as
// GLboolean can silently enable depth writes on an otherwise valid draw.
unsigned boolean_mask(std::string_view name) {
    if (name == "glDepthMask" || name == "glCoverageMaskNV") return 1;
    if (name == "ANativeWindow_setFrameRate" || name == "ASensorEventQueue_requestAdditionalInfoEvents" ||
        name == "APerformanceHint_setPreferPowerEfficiency") return 2;
    if (name == "ASensorManager_getDefaultSensorEx" || name == "AFontMatcher_setStyle" ||
        name == "AMediaCodec_releaseOutputBuffer") return 4;
    if (name == "ANativeWindow_setFrameRateWithChangeStrategy") return 6;
    if (name == "glColorMask") return 0x0f;
    if (name.starts_with("glColorMaski")) return 0x1e;
    if (name == "glSampleCoverage") return 1;  // first argument uses v0
    if (name == "glRasterSamplesEXT" || name == "glSelectPerfMonitorCountersAMD") return 2;
    if (name.starts_with("glUniformMatrix") || name == "glGetImageHandleNV") return 4;
    if (name.starts_with("glProgramUniformMatrix") || name == "glVertexAttribPointer" ||
        name == "glVertexAttribFormat" || name == "glBindImageTexture") return 8;
    if (name.starts_with("glDebugMessageControl") || name.ends_with("2DMultisampleEXT") ||
        name == "glTexStorage2DMultisample") return 32;
    if (name.ends_with("3DMultisampleEXT") || name.starts_with("glTexStorage3DMultisample")) return 64;
    return 0;
}

// Darwin packs spilled integers in consecutive four-byte slots. Guest
// scalars each have an eight-byte slot, even for GLsizei and GLenum.
enum class Spill { None, Word, Pair, PairPointer, TwoWords, SevenInts, ThreePointers, Byte };

Spill spill_layout(std::string_view name) {
    if (name.starts_with("glBlitFramebuffer")) return Spill::Pair;
    if (name.starts_with("glCopyImageSubData")) return Spill::SevenInts;
    if (name == "glGetPerfCounterInfoINTEL") return Spill::ThreePointers;
    if (name == "glTexPageCommitmentEXT") return Spill::Byte;
    if (name.starts_with("glTexSubImage3D") || name.starts_with("glCompressedTexSubImage3D") ||
        name == "glClearTexSubImageEXT" || name == "glExtGetTexSubImageQCOM") return Spill::PairPointer;
    if (name.starts_with("glTexImage3D")) return Spill::TwoWords; // GLenum + aligned pointer
    if (name == "glTexImage2D" || name == "glTexSubImage2D" || name == "glCompressedTexSubImage2D" ||
        name.starts_with("glCompressedTexImage3D") || name.starts_with("glCopyTexSubImage3D") ||
        name.ends_with("StorageMem3DMultisampleEXT") || name == "glPathGlyphsNV" ||
        name == "glStencilThenCoverFillPathInstancedNV" ||
        name == "glStencilThenCoverStrokePathInstancedNV") return Spill::Word;
    return Spill::None;
}

struct IcuReplaceableCallbacks {
    void* length;
    void* char_at;
    void* char32_at;
    void* replace;
    void* extract;
    void* copy;
};

std::mutex g_ubidi_cb_mu;
std::unordered_map<void*, uint64_t> g_ubidi_guest_cb;

uintptr_t fixed(Rewriter& engine, void* fn, std::string_view name) {
    const bool jni = ndk_uses_jni(name);
    const auto narrow = boolean_mask(name);
    const auto spill = spill_layout(name);
    const auto simple_cb = ndk_simple_callback_spec(name);
    const bool ubidi_set_cb = (name == "ubidi_setClassCallback");
    const bool ubidi_get_cb = (name == "ubidi_getClassCallback");
    const bool utrans_cb = (name == "utrans_trans" || name == "utrans_transIncremental");
    return engine.add_import([&engine, fn, jni, narrow, spill, simple_cb, ubidi_set_cb, ubidi_get_cb,
                              utrans_cb](Registers& r, std::string& error) {
        if (jni) r.x[0] = uintptr_t(Jni::current_env());
        for (unsigned mask = narrow, i = 0; mask; ++i, mask >>= 1)
            if (mask & 1) r.x[i] &= 0xff;
        if (simple_cb.slot >= 0 && r.x[simple_cb.slot]) {
            r.x[simple_cb.slot] = uintptr_t(engine.callback(r.x[simple_cb.slot], error));
            if (!error.empty()) return false;
        }
        uint64_t saved_ubidi_guest_fn = 0;
        uint64_t prev_ubidi_guest_fn = 0;
        void* ubidi_ptr = nullptr;
        uint64_t* ubidi_old_fn_out = nullptr;
        if (ubidi_set_cb) {
            ubidi_ptr = reinterpret_cast<void*>(r.x[0]);
            saved_ubidi_guest_fn = r.x[1];
            ubidi_old_fn_out = reinterpret_cast<uint64_t*>(r.x[3]);
            {
                std::lock_guard<std::mutex> lock(g_ubidi_cb_mu);
                auto it = g_ubidi_guest_cb.find(ubidi_ptr);
                if (it != g_ubidi_guest_cb.end()) prev_ubidi_guest_fn = it->second;
            }
            if (r.x[1]) {
                r.x[1] = uintptr_t(engine.callback(r.x[1], error));
                if (!error.empty()) return false;
            }
        } else if (ubidi_get_cb) {
            ubidi_ptr = reinterpret_cast<void*>(r.x[0]);
            ubidi_old_fn_out = reinterpret_cast<uint64_t*>(r.x[1]);
        }
        IcuReplaceableCallbacks wrapped_rep{};
        if (utrans_cb && r.x[2]) {
            const auto* src = reinterpret_cast<const IcuReplaceableCallbacks*>(r.x[2]);
            auto wrap_slot = [&](void* p) -> void* {
                if (!p) return nullptr;
                return engine.callback(reinterpret_cast<uintptr_t>(p), error);
            };
            wrapped_rep.length = wrap_slot(src->length);
            if (!error.empty()) return false;
            wrapped_rep.char_at = wrap_slot(src->char_at);
            if (!error.empty()) return false;
            wrapped_rep.char32_at = wrap_slot(src->char32_at);
            if (!error.empty()) return false;
            wrapped_rep.replace = wrap_slot(src->replace);
            if (!error.empty()) return false;
            wrapped_rep.extract = wrap_slot(src->extract);
            if (!error.empty()) return false;
            wrapped_rep.copy = wrap_slot(src->copy);
            if (!error.empty()) return false;
            r.x[2] = reinterpret_cast<uintptr_t>(&wrapped_rep);
        }
        auto* stack = reinterpret_cast<const uint64_t*>(r.guest_sp());
        auto pair = [&](unsigned i) { return uint32_t(stack[i]) | (stack[i+1] << 32); };
        uint64_t a=0, b=0, c=0, d=0;
        switch (spill) {
            case Spill::None: break;
            case Spill::Byte: a = uint8_t(stack[0]); break;
            case Spill::Word: a = stack[0]; break;
            case Spill::TwoWords: a = stack[0]; b = stack[1]; break;
            case Spill::Pair: a = pair(0); break;
            case Spill::PairPointer: a = pair(0); b = stack[2]; break;
            case Spill::SevenInts: a = pair(0); b = pair(2); c = pair(4); d = stack[6]; break;
            case Spill::ThreePointers: a = stack[0]; b = stack[1]; c = stack[2]; break;
        }
        artlet_a64_host(&r, fn, a, b, c, d);
        if (ubidi_set_cb && ubidi_ptr) {
            auto* err = reinterpret_cast<const int32_t*>(r.x[5]);
            if (!err || *err <= 0) {
                std::lock_guard<std::mutex> lock(g_ubidi_cb_mu);
                if (saved_ubidi_guest_fn) g_ubidi_guest_cb[ubidi_ptr] = saved_ubidi_guest_fn;
                else g_ubidi_guest_cb.erase(ubidi_ptr);
                if (ubidi_old_fn_out) *ubidi_old_fn_out = prev_ubidi_guest_fn;
            }
        } else if (ubidi_get_cb && ubidi_ptr && ubidi_old_fn_out) {
            std::lock_guard<std::mutex> lock(g_ubidi_cb_mu);
            auto it = g_ubidi_guest_cb.find(ubidi_ptr);
            if (it != g_ubidi_guest_cb.end()) *ubidi_old_fn_out = it->second;
        }
        return true;
    });
}
}  // namespace

uintptr_t resolve_graphics(Rewriter& engine, const char* name) {
    if (!name || std::strncmp(name, "gl", 2) != 0) return 0;
    static std::mutex mu;
    static std::unordered_map<std::string, uintptr_t> tokens;
    std::lock_guard lock(mu);
    if (auto it = tokens.find(name); it != tokens.end()) return it->second;
    auto* fn = resolve_ndk_gles_symbol(name);
    if (!fn) return 0;
    // The GL driver must receive a host-callable thunk for the guest callback.
    if (std::strstr(name, "DebugMessageCallback")) {
        return tokens[name] = engine.add_import([fn, &engine](Registers& r, std::string& error) {
            r.x[0] = uintptr_t(engine.callback(r.x[0], error));
            if (!error.empty()) return false;
            artlet_a64_host(&r,fn,0,0);
            return true;
        });
    }
    return tokens[name] = fixed(engine, fn, name);
}

void install_android_imports(Rewriter& engine, Imports& imports) {
    register_ndk_android_symbols([&](const char* name, void* fn) {
        if (imports.contains(name)) return;
        if (!std::strcmp(name, "AInputQueue_getEvent")) {
            // AOSP returns a negative status_t, not errno. Darwin's
            // EWOULDBLOCK is 35 while Android expects EAGAIN (11).
            imports[name] = engine.add_import([fn](Registers& r, std::string&) {
                artlet_a64_host(&r, fn, 0, 0);
                if (static_cast<int32_t>(r.x[0]) == -EWOULDBLOCK)
                    r.x[0] = static_cast<uint32_t>(-darwin_to_linux_errno(EWOULDBLOCK));
                return true;
            });
            return;
        }
        const int slot = choreographer_callback(name) ? 1 : ndk_looper_callback_slot(name);
        if (slot < 0) {
            imports.emplace(name, fixed(engine, fn, name));
            return;
        }
        imports[name] = engine.add_import([&engine, fn, slot](Registers& r, std::string& error) {
            if (r.x[slot]) r.x[slot] = uintptr_t(engine.callback(r.x[slot], error));
            if (!error.empty()) return false;
            artlet_a64_host(&r, fn, 0, 0);
            return true;
        });
    });
    register_ndk_icu_symbols([&](const char* name, void* fn) {
        if (!imports.contains(name)) imports.emplace(name, fixed(engine, fn, name));
    });
}

void install_platform(Rewriter& engine, Imports& imports) {
    auto add = [&](const char* name, void* fn) {
        if (std::strcmp(name, "eglGetProcAddress"))
            imports.emplace(name, fixed(engine, fn, name));
    };
    pipes::install(add);
    register_ndk_activity_symbols(add);
    register_arm64_libc(add);
    register_arm64_libc_ext<[](int code) { guest_errno = code; }>(add);
    register_arm64_stdio_ext<+[](FILE* f) -> FILE* {
        return stream(reinterpret_cast<uintptr_t>(f));
    }>(add);
    register_arm64_c11_and_pthread_ext(add);
    register_arm64_container_degrades<[](int code) { guest_errno = code; }>(add);
    register_arm64_log(add);
    register_arm64_libm(add);
    register_arm64_sigset_ops<[](int code) { guest_errno = code; }>(add);
    auto data = [&](const char* name, void* p) { imports[name] = uintptr_t(p); };
    register_arm64_libm_globals(data);
    struct RewriterLibmCtx {
        Registers& r;
        uint64_t x(int i) const { return r.x[i]; }
        void set_x(int i, uint64_t v) { r.x[i] = v; }
        void* ptr(int i) const { return reinterpret_cast<void*>(r.x[i]); }
        Arm64U128 q(int i) const {
            Arm64U128 u{};
            std::memcpy(&u.lo, r.q[i], 8);
            std::memcpy(&u.hi, r.q[i] + 8, 8);
            return u;
        }
        void set_q(int i, Arm64U128 u) {
            std::memcpy(r.q[i], &u.lo, 8);
            std::memcpy(r.q[i] + 8, &u.hi, 8);
        }
        uint32_t fpcr() const { return static_cast<uint32_t>(r.fpcr); }
        void set_fpcr(uint32_t v) { r.fpcr = v; }
        uint32_t fpsr() const { return static_cast<uint32_t>(r.fpsr); }
        void set_fpsr(uint32_t v) { r.fpsr = v; }
    };
    register_arm64_libm_vectors<RewriterLibmCtx>([&](const char* name, auto fn) {
        imports[name] = engine.add_import([fn](Registers& r, std::string&) {
            RewriterLibmCtx view{r};
            fn(view);
            return true;
        });
    });
    register_ndk_audio_symbols(add, data, AudioAbi::Arm64,
        [&](void* fn) { return fixed(engine, fn, "OpenSL"); },
        [&engine](uintptr_t pc, const AudioArgs& args, unsigned) {
            std::string error;
            Arguments in{};
            std::memcpy(in.x, args.data(), sizeof(in.x));
            Result result{};
            engine.invoke(pc, in, &result, error);
            if (!error.empty()) std::fprintf(stderr, "[Artlet][OpenSL] %s\n", error.c_str());
        });
    register_ndk_aaudio_symbols(add, [](aaudio::Builder** out) {
        return aaudio::create(out,
            [](uintptr_t pc, uintptr_t stream, uintptr_t user, uintptr_t data, int32_t frames) {
                std::string error;
                auto ret = Loader::call_native4(pc, stream, user, data, uint32_t(frames), error);
                if (!error.empty()) std::fprintf(stderr, "[Artlet][AAudio] %s\n", error.c_str());
                return error.empty() ? int32_t(ret) : 1;
            },
            [](uintptr_t pc, uintptr_t stream, uintptr_t user, int32_t code) {
                std::string error;
                Loader::call_native(pc, stream, user, uint32_t(code), error);
                if (!error.empty()) std::fprintf(stderr, "[Artlet][AAudio] %s\n", error.c_str());
            });
    });
    register_bionic_globals(data);
    diagnostics::install(add, data);
    dns::install_tables(data);
    register_ndk_sensor_symbols(add);
    register_ndk_native_window_symbols(add);
    register_ndk_bitmap_symbols(add);
    register_ndk_shared_memory_symbols(add);
    register_ndk_media_drm_symbols(add);
    register_ndk_media_format_symbols(add, data);
    register_ndk_media_codec_symbols(add);
    register_ndk_egl_symbols(add);
    gfx::webview::register_guest(add, [](uintptr_t pc, uintptr_t state, int id, int event,
                                       const void* args) {
        std::string error;
        Loader::call_native4(pc, state, uint32_t(id), uint32_t(event),
                             reinterpret_cast<uintptr_t>(args), error);
        if (!error.empty()) std::fprintf(stderr, "[DrawFunctor] %s\n", error.c_str());
    });
    auto vulkan = std::make_shared<Imports>();
    register_ndk_vulkan_symbols([&](const VulkanSymbol& symbol) {
        auto token = engine.add_import([symbol, vulkan](Registers& r, std::string&) {
            VulkanArgs args{};
            std::memcpy(args.x, r.x, sizeof(args.x));
            for (size_t i = 0; i < 3; ++i) std::memcpy(&args.fp[i], r.q[i], sizeof(uint32_t));
            args.stack = reinterpret_cast<const uint64_t*>(r.guest_sp());
            uint64_t value = symbol.invoke(args);
            if (symbol.proc_address && value) {
                const auto* name = reinterpret_cast<const char*>(translate::strip_a64_tbi(args.x[1]));
                auto it = vulkan->find(name);
                value = it == vulkan->end() ? 0 : it->second;
            }
            r.x[0] = value;
            return true;
        });
        imports.emplace(symbol.name, token);
        vulkan->emplace(symbol.name, token);
    });
    register_ndk_sync_symbols(add);
    register_ndk_nativehelper_symbols(add, +[](void* host_vm) -> void* {
        return Jni::guest_vm_for(host_vm);
    });
    register_ndk_system_api_symbols(add);
    for (auto name : {"pthread_self", "pthread_join", "pthread_detach"}) add(name, dlsym(RTLD_DEFAULT, name));
    auto egl = std::make_shared<Imports>();
    for (auto& [key, token] : imports) if (key.starts_with("egl")) egl->emplace(key, token);
    imports["eglGetProcAddress"] = engine.add_import([egl, &engine](Registers& r, std::string&) {
        auto* name = reinterpret_cast<const char*>(r.x[0]);
        auto it = egl->find(name);
        r.x[0] = it != egl->end() ? it->second : resolve_graphics(engine, name);
        return true;
    });
    static FILE* stdio[] = {stdin, stdout, stderr};
    imports["stdin"] = uintptr_t(&stdio[0]);
    imports["stdout"] = uintptr_t(&stdio[1]);
    imports["stderr"] = uintptr_t(&stdio[2]);
    imports["_ctype_"] = uintptr_t(&bionic_ctype);
    // Legacy NDK libstdc++.so exported std::nothrow as a data symbol.
    static std::nothrow_t nothrow_tag{};
    imports["_ZSt7nothrow"] = uintptr_t(&nothrow_tag);
    imports["__sF"] = uintptr_t(streams);
    imports["environ"] = uintptr_t(_NSGetEnviron());
    // Only scalar/pointer functions with compatible non-variadic ABI and layouts.
    constexpr const char* compatible[] = {
        "puts", "clock",
        "btowc", "modf", "sqrt", "strlcpy", "gmtime",
        "atanf", "atof", "atol", "atoll", "clock_getres", "difftime", "flock", "frexp",
        "isalnum", "isalpha", "isspace", "ldexp", "log10", "log10f",
        "pthread_equal", "setenv", "strcasecmp", "strcoll",
        "strsep", "strxfrm", "tolower", "unsetenv", "usleep",
        "wcschr", "strpbrk", "strtok",
        "frexpf", "ldexpf",
        "fnmatch", "sinhf", "putchar", "wcscoll", "wcsxfrm", "wctob", "clearerr",
        "arc4random", "arc4random_buf", "arc4random_uniform",
        "malloc", "calloc", "realloc", "free", "posix_memalign", "memchr", "memcmp",
        "strchr", "strcmp", "strcpy", "strcspn", "strdup", "strcat", "strncat", "strncpy",
        "strndup", "strnlen", "strrchr", "strspn", "strstr", "strtod", "strtof", "strtok_r",
        "strtol", "strtoll", "strtoul", "strtoull", "wcslen", "wmemchr", "wmemcpy", "wmemmove",
        "wmemset", "getenv", "time", "gmtime_r",
        "nanosleep", "strftime", "getrusage",
        "acos", "acosf", "acosh", "asin", "asinf", "asinh", "atan", "atan2", "atan2f", "atanh",
        "cbrt", "cbrtf", "ceil", "ceilf", "cos", "cosf", "cosh", "erff", "exp", "exp2", "exp2f", "expf",
        "fabs", "fabsf", "floor", "floorf", "fmod", "fmodf", "hypot", "hypotf", "ilogbf", "log", "log2",
        "log2f", "logf", "modff", "nextafterf", "pow", "powf", "remainder", "round", "roundf", "scalbnf",
        "sin", "sinf", "sinh", "sqrtf", "tan", "tanf", "tanh", "tanhf", "trunc", "truncf", "fdopen", "rand", "srand", "sleep", "iscntrl", "isdigit", "islower", "isprint", "ispunct", "isupper",
        "isxdigit", "strncasecmp", "strtold", "toupper", "wcstod", "wcstof", "wcstol",
        "wcstoll", "wcstoul", "wcstoull", "wmemcmp", "localeconv", "wcsnrtombs", "mbsnrtowcs",
        "freelocale", "uselocale", "strtold_l",
        "mbrlen", "mbrtowc", "mbsrtowcs", "mbtowc", "wcrtomb", "setlocale",
        "fseek", "ftell", "fseeko", "ftello", "fread", "feof", "ferror",
        "getc", "ungetc", "rewinddir", "strcasestr",
    };
    for (auto name : compatible)
        if (auto* fn = dlsym(RTLD_DEFAULT, name)) add(name, fn);
    Arm64Zlib<[](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c) {
        std::string error;
        auto value = Loader::call_native(pc, a, b, c, error);
        if (!error.empty()) std::fprintf(stderr, "[Artlet][zlib] %s\n", error.c_str());
        return value;
    }, [](int code) { guest_errno = darwin_to_linux_errno(code); }>::install(add);
    add("wcsrtombs", reinterpret_cast<void*>(arm64_wcsrtombs));
    add("malloc_usable_size", reinterpret_cast<void*>(malloc_size));
    auto bind = [&](const char* name, Import fn) { imports[name] = engine.add_import(std::move(fn)); };
    bind("gzprintf", [](Registers& r, std::string&) {
        r.x[0] = arm64_gzprintf(r.x[0], r.x[1], variadic(r, 2));
        return true;
    });
    bind("gzvprintf", [](Registers& r, std::string&) {
        auto* va = reinterpret_cast<translate::Aapcs64VaList*>(translate::strip_a64_tbi(r.x[2]));
        r.x[0] = arm64_gzprintf(r.x[0], r.x[1], translate::Aapcs64ArgCursor(va));
        return true;
    });
    // A bionic jmp_buf holds 32 longs. Save guest state, never a Darwin
    // stack frame inside the import handler.
    struct Jump {
        uint64_t host_sp, sp, gp[12], fp[8], mask, saved;
    };
    static_assert(sizeof(Jump) <= 32 * 8);
    auto save = [](int mode) -> Import { return [mode](Registers& r, std::string&) {
        Jump state{r.host_sp, r.guest_sp(), {}, {}, 0, mode < 0 ? r.x[1] : uint64_t(mode)};
        if (state.saved) Arm64Signals::current().change_mask(0, nullptr, &state.mask);
        std::memcpy(state.gp, r.x+19, sizeof(state.gp));
        for (int i=0; i<8; ++i) std::memcpy(state.fp+i, r.q[8+i], 8);
        std::memcpy(reinterpret_cast<void*>(r.x[0]), &state, sizeof(state));
        r.x[0] = 0;
        return true;
    }; };
    bind("setjmp", save(1));
    bind("_setjmp", save(0));
    bind("sigsetjmp", save(-1));
    bind("longjmp", [](Registers& r, std::string& error) {
        Jump state;
        std::memcpy(&state, reinterpret_cast<void*>(r.x[0]), sizeof(state));
        if (state.host_sp != r.host_sp ||
            state.sp < r.guest_sp() || state.sp >= r.host_sp) {
            error = "invalid or cross-invocation guest longjmp";
            return false;
        }
        if (state.saved) Arm64Signals::current().change_mask(2, &state.mask, nullptr);
        r.resume_sp = state.sp;
        std::memcpy(r.x+19, state.gp, sizeof(state.gp));
        for (int i=0; i<8; ++i) std::memcpy(r.q[8+i], state.fp+i, 8);
        r.x[0] = int(r.x[1]) ? r.x[1] : 1;
        return true;
    });
    imports["siglongjmp"] = imports.at("longjmp");
    imports["_longjmp"] = imports.at("longjmp");
    bind("memalign", [](Registers& r, std::string&) {
        void* result = nullptr;
        const int err = posix_memalign(&result, std::max<uint64_t>(r.x[0], sizeof(void*)), r.x[1]);
        if (err) guest_errno = err;
        r.x[0] = uintptr_t(result);
        return true;
    });
    bind("sigaltstack", [](Registers& r, std::string&) {
        int rc = arm64_sigaltstack(reinterpret_cast<const Arm64AltStack*>(r.x[0]),
                                   reinterpret_cast<Arm64AltStack*>(r.x[1]));
        if (rc) guest_errno = rc;
        r.x[0] = rc ? -1 : 0;
        return true;
    });
    auto sigaction_fn = [](Registers& r, std::string&) {
        r.x[0] = arm64_sigaction(r.x[0], reinterpret_cast<const Arm64Action*>(r.x[1]),
                                reinterpret_cast<Arm64Action*>(r.x[2]));
        if (r.x[0]) guest_errno = EINVAL;
        return true;
    };
    bind("sigaction", sigaction_fn);
    bind("sigaction64", sigaction_fn);
    bind("signal", [](Registers& r, std::string&) {
        r.x[0] = arm64_signal(r.x[0], r.x[1]);
        if (r.x[0] == UINT64_MAX) guest_errno = EINVAL;
        return true;
    });
    // sigemptyset/sigfillset/sigaddset/sigdelset/sigismember (+ *64) registered via
    // shared register_arm64_sigset_ops() above.
    // Android masks are virtual. Host signals belong to ART and the runtime.
    auto sigprocmask_fn = [](Registers& r, std::string&) {
        int rc = Arm64Signals::current().change_mask(int(r.x[0]),
                reinterpret_cast<const uint64_t*>(r.x[1]), reinterpret_cast<uint64_t*>(r.x[2]));
        if (rc) guest_errno = rc;
        r.x[0] = rc ? -1 : 0;
        return true;
    };
    bind("sigprocmask", sigprocmask_fn);
    bind("sigprocmask64", sigprocmask_fn);
    auto pthread_sigmask_fn = [](Registers& r, std::string&) {
        r.x[0] = Arm64Signals::current().change_mask(int(r.x[0]),
                reinterpret_cast<const uint64_t*>(r.x[1]), reinterpret_cast<uint64_t*>(r.x[2]));
        return true;
    };
    bind("pthread_sigmask", pthread_sigmask_fn);
    bind("pthread_sigmask64", pthread_sigmask_fn);
    bind("pthread_kill", [](Registers& r, std::string&) {
        r.x[0] = Arm64Signals::send(r.x[0], r.x[1]);
        return true;
    });
    auto sigsuspend_fn = [](Registers& r, std::string&) {
        Arm64Signals::current().suspend(*reinterpret_cast<const uint64_t*>(r.x[0]));
        guest_errno = EINTR;
        r.x[0] = -1;
        return true;
    };
    bind("sigsuspend", sigsuspend_fn);
    bind("sigsuspend64", sigsuspend_fn);
    bind("bsearch", [&engine](Registers& r, std::string& error) {
        auto* cmp = engine.callback(r.x[4], error, false);
        if (!cmp) return false;
        r.x[0] = uintptr_t(bsearch(reinterpret_cast<const void*>(r.x[0]),
                reinterpret_cast<const void*>(r.x[1]), r.x[2], r.x[3],
                reinterpret_cast<int(*)(const void*,const void*)>(cmp)));
        return true;
    });
    bind("qsort", [&engine](Registers& r, std::string& error) {
        auto* cmp = engine.callback(r.x[3], error, false);
        if (!cmp) return false;
        qsort(reinterpret_cast<void*>(r.x[0]), r.x[1], r.x[2],
              reinterpret_cast<int(*)(const void*, const void*)>(cmp));
        return true;
    });
    bind("newlocale", [](Registers& r, std::string&) {
        r.x[0] = uintptr_t(newlocale(LC_ALL_MASK, reinterpret_cast<const char*>(r.x[1]), nullptr));
        return true;
    });
    bind("__ctype_get_mb_cur_max", [](Registers& r, std::string&) { r.x[0] = MB_CUR_MAX; return true; });
    bind("gettimeofday", [](Registers& r, std::string&) {
        // Darwin's suseconds_t is 32 bits, bionic LP64 reads a full long.
        timeval tv{};
        int rc = gettimeofday(&tv, reinterpret_cast<void*>(r.x[1]));
        if (!rc && r.x[0]) {
            auto out = reinterpret_cast<int64_t*>(r.x[0]);
            out[0] = tv.tv_sec;
            out[1] = tv.tv_usec;
        }
        r.x[0] = rc;
        return true;
    });
    add("fgets", reinterpret_cast<void*>(+[](char* dst, int n, uintptr_t f) {
        return std::fgets(dst, n, stream(f));
    }));
    add("setbuf", reinterpret_cast<void*>(+[](uintptr_t f, char* b) { setbuf(stream(f), b); }));
    bind("memrchr", [](Registers& r, std::string&) {
        auto* p = reinterpret_cast<unsigned char*>(r.x[0]);
        auto c = uint8_t(r.x[1]);
        r.x[0] = 0;
        for (size_t i = r.x[2]; i > 0; --i) {
            if (p[i-1] == c) { r.x[0] = uintptr_t(p+i-1); break; }
        }
        return true;
    });
    bind("__vsprintf_chk", [](Registers& r, std::string&) {
        translate::Aapcs64ArgCursor args(reinterpret_cast<translate::Aapcs64VaList*>(r.x[4]));
        auto s = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[3]), args);
        if (s.size() >= r.x[2]) fortify_fail();
        std::memcpy(reinterpret_cast<char*>(r.x[0]), s.c_str(), s.size()+1);
        r.x[0] = s.size();
        return true;
    });
    bind("__sprintf_chk", [](Registers& r, std::string&) {
        auto args = variadic(r, 4);
        auto s = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[3]), args);
        if (s.size() >= r.x[2]) fortify_fail();
        std::memcpy(reinterpret_cast<char*>(r.x[0]), s.c_str(), s.size() + 1);
        r.x[0] = s.size();
        return true;
    });
    for (bool indirect : {false, true}) {
        bind(indirect ? "vdprintf" : "dprintf", [indirect](Registers& r, std::string&) {
            auto args = indirect
                ? translate::Aapcs64ArgCursor(reinterpret_cast<translate::Aapcs64VaList*>(r.x[2]))
                : variadic(r, 2);
            auto s = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[1]), args);
            const ssize_t w = session::write(static_cast<int>(r.x[0]), s.data(), s.size());
            if (w < 0) guest_errno = darwin_to_linux_errno(errno);
            r.x[0] = static_cast<uint64_t>(w);
            return true;
        });
    }
    auto bsd_diag = [](Registers& r, std::string& err_out, bool with_errno, bool do_exit, bool indirect) {
        const int saved_errno = guest_errno;
        const int status = do_exit ? static_cast<int>(r.x[0]) : 0;
        const int fmt_idx = do_exit ? 1 : 0;
        const char* fmt = reinterpret_cast<const char*>(r.x[fmt_idx]);
        std::string msg;
        if (fmt) {
            auto args = indirect
                ? translate::Aapcs64ArgCursor(reinterpret_cast<translate::Aapcs64VaList*>(r.x[fmt_idx + 1]))
                : variadic(r, fmt_idx + 1);
            msg = translate::format_aapcs64_string(fmt, args);
        }
        std::fprintf(stderr, "%s: %s", diagnostics::program_name(), msg.c_str());
        if (with_errno)
            std::fprintf(stderr, "%s%s", msg.empty() ? "" : ": ", diagnostics::error_text(saved_errno));
        std::fputc('\n', stderr);
        if (do_exit) {
            err_out = "guest called err/errx (status=" + std::to_string(status) + "): " + msg;
            return false;
        }
        return true;
    };
    bind("err", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, true, true, false); });
    bind("verr", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, true, true, true); });
    bind("errx", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, false, true, false); });
    bind("verrx", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, false, true, true); });
    bind("warn", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, true, false, false); });
    bind("vwarn", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, true, false, true); });
    bind("warnx", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, false, false, false); });
    bind("vwarnx", [bsd_diag](Registers& r, std::string& e) { return bsd_diag(r, e, false, false, true); });
    auto error_handler = [&engine](Registers& r, std::string& error, bool at_line) {
        const int status = int(r.x[0]);
        const char* file = at_line ? reinterpret_cast<const char*>(r.x[2]) : nullptr;
        const unsigned line = at_line ? unsigned(r.x[3]) : 0;
        const int pos = at_line ? 4 : 2;
        const char* fmt = reinterpret_cast<const char*>(r.x[pos]);
        auto args = variadic(r, pos + 1);
        bool emitted = diagnostics::report(int(r.x[1]), file, line, [&](uintptr_t pc) {
            return engine.invoke(pc, Arguments{}, nullptr, error);
        }, [&] {
            if (fmt) std::fputs(translate::format_aapcs64_string(fmt, args).c_str(), stderr);
        });
        if (!emitted) return error.empty();
        if (!status) return true;
        error = std::string("guest called ") + (at_line ? "error_at_line" : "error") +
                " (status=" + std::to_string(status) + ")";
        return false;
    };
    bind("error", [error_handler](Registers& r, std::string& error) {
        return error_handler(r, error, false);
    });
    bind("error_at_line", [error_handler](Registers& r, std::string& error) {
        return error_handler(r, error, true);
    });
    add("__memset_chk", reinterpret_cast<void*>(+[](void* d, int c, size_t n, size_t cap) {
        if (n > cap) fortify_fail();
        return std::memset(d, c, n);
    }));
    add("__strchr_chk", reinterpret_cast<void*>(+[](const char* s, int c, size_t cap) {
        for (size_t i=0; i<cap; ++i) {
            if (s[i] == char(c)) return s+i;
            if (!s[i]) return static_cast<const char*>(nullptr);
        }
        fortify_fail();
    }));
    bind("__strlen_chk", [](Registers& r, std::string& error) {
        auto n = strnlen(reinterpret_cast<const char*>(r.x[0]), r.x[1]);
        if (n == r.x[1]) { error = "unterminated guest string"; return false; }
        r.x[0] = n;
        return true;
    });
    for (auto name : {"__memcpy_chk", "__memmove_chk", "__strcpy_chk", "__strcat_chk"}) {
        auto* fn = dlsym(RTLD_DEFAULT, name);
        if (fn) add(name, fn);
    }
    // __android_log_write and other non-variadic liblog.so functions are registered above
    // via shared register_arm64_log().
    bind("__android_log_buf_print", [](Registers& r, std::string&) {
        auto args = variadic(r, 4);
        auto message = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[3]), args);
        r.x[0] = arm64_log_emit_stderr(static_cast<int32_t>(r.x[0]), static_cast<int32_t>(r.x[1]),
                                       reinterpret_cast<const char*>(r.x[2]), message.c_str());
        return true;
    });
    for (std::string name : {"vfprintf","fprintf","printf","vprintf","asprintf","vasprintf","sprintf","vsprintf"}) {
        bind(name.c_str(), [name](Registers& r, std::string&) {
            int fmt = name == "printf" || name == "vprintf" ? 0 : 1;
            auto args = name[0] == 'v'
                ? translate::Aapcs64ArgCursor(reinterpret_cast<translate::Aapcs64VaList*>(r.x[fmt+1]))
                : variadic(r, fmt+1);
            auto text = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[fmt]), args);
            if (name == "sprintf" || name == "vsprintf") {
                std::memcpy(reinterpret_cast<char*>(r.x[0]), text.c_str(), text.size() + 1);
                r.x[0] = text.size();
            } else if (name == "asprintf" || name == "vasprintf") {
                *reinterpret_cast<char**>(r.x[0]) = strdup(text.c_str());
                r.x[0] = text.size();
            } else r.x[0] = fwrite(text.data(), 1, text.size(), fmt ? stream(r.x[0]) : stdout);
            return true;
        });
    }
    constexpr auto file = &bionic_to_host_file;
    guest::streams::install<file, [](int code) { guest_errno = darwin_to_linux_errno(code); },
                            [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c) -> uint64_t {
                                std::string error;
                                auto result = Loader::call_native(pc, a, b, c, error);
                                if (error.empty()) return result;
                                guest_errno = EIO;
                                return UINT64_MAX;
                            }>(add);
    bind("fclose", [](Registers& r, std::string&) {
        r.x[0] = guest::streams::close_file(stream(r.x[0]));
        return true;
    });
    guest::streams::install_formats([&](const char* name, guest::streams::FormatCall call) {
        bind(name, [call](Registers& r, std::string&) {
            int result = call.run([&](unsigned i) { return r.x[i]; },
                                  [&](unsigned i) { return variadic(r, i); }, file);
            r.x[0] = uint64_t(int64_t(result));
            return true;
        });
    });
    for (bool localized : {false, true}) {
        bind(localized ? "wcstold_l" : "wcstold", [localized](Registers& r, std::string&) {
            auto* text = reinterpret_cast<const wchar_t*>(r.x[0]);
            auto** end = reinterpret_cast<wchar_t**>(r.x[1]);
            auto loc = localized ? reinterpret_cast<locale_t>(r.x[2]) : nullptr;
            auto value = loc && loc != LC_GLOBAL_LOCALE ? ::wcstold_l(text, end, loc)
                                                        : ::wcstold(text, end);
            auto bits = libm_detail::f64_to_f128(value);
            std::memcpy(r.q[0], &bits, sizeof(bits));
            return true;
        });
    }
    for (bool indirect : {false, true}) {
        bind(indirect ? "vsyslog" : "syslog", [indirect](Registers& r, std::string&) {
            const int prio = static_cast<int>(r.x[0]);
            const char* fmt = reinterpret_cast<const char*>(r.x[1]);
            auto args = indirect
                ? translate::Aapcs64ArgCursor(reinterpret_cast<translate::Aapcs64VaList*>(r.x[2]))
                : variadic(r, 2);
            auto text = translate::format_aapcs64_string(fmt, args);
            std::fprintf(stderr, "[Artlet][ARM64Syslog][%d] %s\n", prio, text.c_str());
            return true;
        });
    }
    bind("fwrite", [](Registers& r, std::string&) {
        r.x[0] = fwrite(reinterpret_cast<const void*>(r.x[0]), r.x[1], r.x[2], stream(r.x[3]));
        return true;
    });
    bind("__fread_chk", [](Registers& r, std::string&) {
        r.x[0] = checked_fread(reinterpret_cast<void*>(r.x[0]), r.x[1], r.x[2], stream(r.x[3]), r.x[4]);
        return true;
    });
    bind("__fwrite_chk", [](Registers& r, std::string&) {
        r.x[0] = checked_fwrite(reinterpret_cast<const void*>(r.x[0]), r.x[1], r.x[2], stream(r.x[3]), r.x[4]);
        return true;
    });
    bind("__read_chk", [](Registers& r, std::string&) {
        if (r.x[2] > r.x[3]) fortify_fail();
        const ssize_t rc = session::read(static_cast<int>(r.x[0]), reinterpret_cast<void*>(r.x[1]), r.x[2]);
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(rc);
        return true;
    });
    bind("__write_chk", [](Registers& r, std::string&) {
        if (r.x[2] > r.x[3]) fortify_fail();
        const ssize_t rc = session::write(static_cast<int>(r.x[0]), reinterpret_cast<const void*>(r.x[1]), r.x[2]);
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(rc);
        return true;
    });
    auto pread_chk_fn = [](Registers& r, std::string&) {
        if (r.x[2] > r.x[4]) fortify_fail();
        const ssize_t rc = ::pread(static_cast<int>(r.x[0]), reinterpret_cast<void*>(r.x[1]), r.x[2], static_cast<off_t>(r.x[3]));
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(rc);
        return true;
    };
    auto pwrite_chk_fn = [](Registers& r, std::string&) {
        if (r.x[2] > r.x[4]) fortify_fail();
        const ssize_t rc = resource_limits::pwrite(static_cast<int>(r.x[0]), reinterpret_cast<const void*>(r.x[1]), r.x[2], static_cast<off_t>(r.x[3]));
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(rc);
        return true;
    };
    bind("__pread_chk", pread_chk_fn);
    bind("__pread64_chk", pread_chk_fn);
    bind("__pwrite_chk", pwrite_chk_fn);
    bind("__pwrite64_chk", pwrite_chk_fn);
    bind("perror", [](Registers& r, std::string&) {
        const char* pfx = reinterpret_cast<const char*>(r.x[0]);
        const char* msg = diagnostics::error_text(guest_errno);
        if (pfx && pfx[0]) std::fprintf(stderr, "%s: %s\n", pfx, msg ? msg : "Unknown error");
        else std::fprintf(stderr, "%s\n", msg ? msg : "Unknown error");
        return true;
    });
    bind("ldiv", [](Registers& r, std::string&) {
        auto res = std::ldiv(static_cast<long>(r.x[0]), static_cast<long>(r.x[1]));
        r.x[0] = static_cast<uint64_t>(res.quot);
        r.x[1] = static_cast<uint64_t>(res.rem);
        return true;
    });
    bind("lldiv", [](Registers& r, std::string&) {
        auto res = std::lldiv(static_cast<long long>(r.x[0]), static_cast<long long>(r.x[1]));
        r.x[0] = static_cast<uint64_t>(res.quot);
        r.x[1] = static_cast<uint64_t>(res.rem);
        return true;
    });
    imports["imaxdiv"] = imports.at("lldiv");
    bind("pause", [](Registers& r, std::string&) {
        auto& signals = Arm64Signals::current();
        uint64_t mask = 0;
        signals.change_mask(0, nullptr, &mask);
        signals.suspend(mask);
        guest_errno = EINTR;
        r.x[0] = UINT64_MAX;
        return true;
    });
    auto mallinfo_fn = [](Registers& r, std::string&) {
        fill_bionic_mallinfo(reinterpret_cast<BionicMallinfo*>(r.x[8]));
        return true;
    };
    bind("mallinfo", mallinfo_fn);
    bind("mallinfo2", mallinfo_fn);
    bind("__system_property_read_callback", [](Registers& r, std::string& error) {
        const auto* pi = reinterpret_cast<const Arm64PropInfo*>(r.x[0]);
        const uintptr_t cb_pc = r.x[1];
        const uintptr_t cookie = r.x[2];
        if (!pi || !cb_pc) return true;
        char val[92]{};
        arm64_read_system_property_value(pi->name.c_str(), val, sizeof(val));
        Loader::call_native4(cb_pc, cookie, reinterpret_cast<uintptr_t>(pi->name.c_str()),
                             reinterpret_cast<uintptr_t>(val), 1, error);
        return error.empty();
    });
    bind("__system_property_foreach", [](Registers& r, std::string&) {
        r.x[0] = 0;
        return true;
    });
    bind("getitimer", [](Registers& r, std::string&) {
        itimerval cur{};
        const int rc = ::getitimer(static_cast<int>(r.x[0]), &cur);
        if (rc < 0) { guest_errno = darwin_to_linux_errno(errno); r.x[0] = UINT64_MAX; return true; }
        if (auto* out = reinterpret_cast<int64_t*>(r.x[1])) {
            out[0] = cur.it_interval.tv_sec;
            out[1] = cur.it_interval.tv_usec;
            out[2] = cur.it_value.tv_sec;
            out[3] = cur.it_value.tv_usec;
        }
        r.x[0] = 0;
        return true;
    });
    bind("setitimer", [](Registers& r, std::string&) {
        itimerval nv{}, ov{};
        if (const auto* in = reinterpret_cast<const int64_t*>(r.x[1])) {
            nv.it_interval = {static_cast<time_t>(in[0]), static_cast<suseconds_t>(in[1])};
            nv.it_value = {static_cast<time_t>(in[2]), static_cast<suseconds_t>(in[3])};
        }
        const int rc = ::setitimer(static_cast<int>(r.x[0]), r.x[1] ? &nv : nullptr, r.x[2] ? &ov : nullptr);
        if (rc < 0) { guest_errno = darwin_to_linux_errno(errno); r.x[0] = UINT64_MAX; return true; }
        if (auto* out = reinterpret_cast<int64_t*>(r.x[2])) {
            out[0] = ov.it_interval.tv_sec;
            out[1] = ov.it_interval.tv_usec;
            out[2] = ov.it_value.tv_sec;
            out[3] = ov.it_value.tv_usec;
        }
        r.x[0] = 0;
        return true;
    });
    bind("clock_getcpuclockid", [](Registers& r, std::string&) {
        if (auto* out = reinterpret_cast<int32_t*>(r.x[1])) *out = 2;  // CLOCK_PROCESS_CPUTIME_ID
        r.x[0] = 0;
        return true;
    });
    constexpr auto capture = +[](const Registers& r, void** buffer, int count) {
        auto thread = pthread_self();
        const auto top = uintptr_t(pthread_get_stackaddr_np(thread));
        const trace::Stack stack{r.guest_sp(), top, r.x[29], r.x[30], 4};
        return stack.sp < top - pthread_get_stacksize_np(thread)
                   ? 0 : trace::capture(buffer, count, stack, Loader::dladdr_guest);
    };
    trace::install<Loader::dladdr_guest>(add);
    bind("backtrace", [](Registers& r, std::string&) {
        r.x[0] = capture(r, reinterpret_cast<void**>(r.x[0]), int(r.x[1]));
        return true;
    });
    auto map_pc = [](int bionic_name) -> int {
        switch (bionic_name) {
            case 1: return _PC_LINK_MAX;
            case 2: return _PC_MAX_CANON;
            case 3: return _PC_MAX_INPUT;
            case 4: return _PC_NAME_MAX;
            case 5: return _PC_PATH_MAX;
            case 6: return _PC_PIPE_BUF;
            default: return bionic_name;
        }
    };
    bind("pathconf", [map_pc](Registers& r, std::string&) {
        const long rc = ::pathconf(reinterpret_cast<const char*>(r.x[0]), map_pc(static_cast<int>(r.x[1])));
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(rc);
        return true;
    });
    bind("fpathconf", [map_pc](Registers& r, std::string&) {
        const long rc = ::fpathconf(static_cast<int>(r.x[0]), map_pc(static_cast<int>(r.x[1])));
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(rc);
        return true;
    });
    bind("fchmodat", [](Registers& r, std::string&) {
        const int dirfd = static_cast<int>(r.x[0]) == -100 ? AT_FDCWD : static_cast<int>(r.x[0]);
        const int flags = (r.x[3] & 0x100) ? AT_SYMLINK_NOFOLLOW : 0;
        const int rc = vfs::paths::fchmodat(dirfd, reinterpret_cast<const char*>(r.x[1]),
                                            static_cast<mode_t>(r.x[2]), flags);
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
        return true;
    });
    auto creat_fn = [](Registers& r, std::string&) {
        const int fd = vfs::open_at(AT_FDCWD, reinterpret_cast<const char*>(r.x[0]),
                                    O_CREAT | O_WRONLY | O_TRUNC, static_cast<mode_t>(r.x[1]));
        if (fd < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(static_cast<int64_t>(fd));
        return true;
    };
    bind("creat", creat_fn);
    bind("creat64", creat_fn);
    auto posix_fallocate_fn = [](Registers& r, std::string&) {
        const int fd = static_cast<int>(r.x[0]);
        const off_t off = static_cast<off_t>(r.x[1]);
        const off_t len = static_cast<off_t>(r.x[2]);
        if (off < 0 || len <= 0) { r.x[0] = EINVAL; return true; }
        struct stat st{};
        if (::fstat(fd, &st) != 0) { r.x[0] = darwin_to_linux_errno(errno); return true; }
        const off_t target = off + len;
        if (target > st.st_size && resource_limits::truncate_fd(fd, target) != 0) {
            r.x[0] = darwin_to_linux_errno(errno);
            return true;
        }
        r.x[0] = 0;
        return true;
    };
    bind("posix_fallocate", posix_fallocate_fn);
    bind("posix_fallocate64", posix_fallocate_fn);
    bind("__poll_chk", [](Registers& r, std::string&) {
        auto* fds = reinterpret_cast<struct pollfd*>(r.x[0]);
        const nfds_t nfds = static_cast<nfds_t>(r.x[1]);
        const size_t fds_size = static_cast<size_t>(r.x[3]);
        if (nfds > fds_size / sizeof(struct pollfd)) fortify_fail();
        const int rc = session::poll(fds, nfds, static_cast<int>(r.x[2]));
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
        return true;
    });
    auto ppoll_fn = [](Registers& r, std::string&) {
        auto* fds = reinterpret_cast<struct pollfd*>(r.x[0]);
        const nfds_t nfds = static_cast<nfds_t>(r.x[1]);
        const auto* tmo = reinterpret_cast<const timespec*>(r.x[2]);
        int timeout_ms = -1;
        if (tmo) {
            const int64_t ms = static_cast<int64_t>(tmo->tv_sec) * 1000 + (tmo->tv_nsec + 999999) / 1000000;
            timeout_ms = ms > INT32_MAX ? INT32_MAX : (ms < 0 ? 0 : static_cast<int>(ms));
        }
        const int rc = ::poll(fds, nfds, timeout_ms);
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
        return true;
    };
    bind("ppoll", ppoll_fn);
    bind("ppoll64", ppoll_fn);
    auto ppoll_chk_fn = [](Registers& r, std::string&) {
        auto* fds = reinterpret_cast<struct pollfd*>(r.x[0]);
        const nfds_t nfds = static_cast<nfds_t>(r.x[1]);
        const auto* tmo = reinterpret_cast<const timespec*>(r.x[2]);
        const size_t fds_size = static_cast<size_t>(r.x[4]);
        if (nfds > fds_size / sizeof(struct pollfd)) fortify_fail();
        int timeout_ms = -1;
        if (tmo) {
            const int64_t ms = static_cast<int64_t>(tmo->tv_sec) * 1000 + (tmo->tv_nsec + 999999) / 1000000;
            timeout_ms = ms > INT32_MAX ? INT32_MAX : (ms < 0 ? 0 : static_cast<int>(ms));
        }
        const int rc = ::poll(fds, nfds, timeout_ms);
        if (rc < 0) guest_errno = darwin_to_linux_errno(errno);
        r.x[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
        return true;
    };
    bind("__ppoll_chk", ppoll_chk_fn);
    bind("__ppoll64_chk", ppoll_chk_fn);
    auto readdir_r_fn = [](Registers& r, std::string&) {
        struct BionicDirent {
            uint64_t d_ino;
            int64_t d_off;
            uint16_t d_reclen;
            uint8_t d_type;
            char d_name[256];
        };
        static_assert(offsetof(BionicDirent, d_name) == 19);
        DIR* dirp = reinterpret_cast<DIR*>(r.x[0]);
        auto* entry = reinterpret_cast<BionicDirent*>(r.x[1]);
        auto** result = reinterpret_cast<BionicDirent**>(r.x[2]);
        if (!dirp || !entry || !result) { r.x[0] = EINVAL; return true; }
        errno = 0;
        struct dirent* d = ::readdir(dirp);
        if (!d) {
            *result = nullptr;
            r.x[0] = errno ? darwin_to_linux_errno(errno) : 0;
            return true;
        }
        std::memset(entry, 0, sizeof(*entry));
        entry->d_ino = d->d_ino;
        entry->d_off = static_cast<int64_t>(d->d_seekoff);
        entry->d_reclen = sizeof(*entry);
        entry->d_type = d->d_type;
        strlcpy(entry->d_name, d->d_name, sizeof(entry->d_name));
        *result = entry;
        r.x[0] = 0;
        return true;
    };
    bind("readdir_r", readdir_r_fn);
    bind("readdir64_r", readdir_r_fn);
    auto linux_enosys = [](Registers& r, std::string&) {
        guest_errno = 38;  // Linux ENOSYS
        r.x[0] = UINT64_MAX;
        return true;
    };
    for (auto name : {"inotify_init", "inotify_init1", "inotify_add_watch", "inotify_rm_watch", "raise"}) {
        bind(name, linux_enosys);
    }
    auto linux_eperm = [](Registers& r, std::string&) {
        guest_errno = EPERM;
        r.x[0] = UINT64_MAX;
        return true;
    };
    for (auto name : {"setuid", "seteuid", "setreuid", "setresuid",
                      "setgid", "setegid", "setregid", "setresgid", "setgroups"}) {
        bind(name, linux_eperm);
    }
    bind("fputs", [](Registers& r, std::string&) {
        r.x[0] = fputs(reinterpret_cast<const char*>(r.x[0]), stream(r.x[1])); return true;
    });
    bind("fputc", [](Registers& r, std::string&) {
        r.x[0] = fputc(int(r.x[0]), stream(r.x[1])); return true;
    });
    imports["putc"] = imports.at("fputc");
    imports["fgetc"] = imports.at("getc");
    add("setvbuf", reinterpret_cast<void*>(+[](uintptr_t f, char* b, int m, size_t n) {
        return setvbuf(stream(f), b, m, n);
    }));
    add("isnan", reinterpret_cast<void*>(+[](double x) { return int(__builtin_isnan(x)); }));
    add("__isnanf", reinterpret_cast<void*>(+[](float x) { return int(__builtin_isnan(x)); }));
    bind("sincos", [](Registers& r, std::string&) {
        double value;
        std::memcpy(&value, r.q[0], 8);
        *reinterpret_cast<double*>(r.x[0]) = __builtin_sin(value);
        *reinterpret_cast<double*>(r.x[1]) = __builtin_cos(value);
        return true;
    });
    bind("sincosf", [](Registers& r, std::string&) {
        float x;
        std::memcpy(&x, r.q[0], sizeof(x));
        *reinterpret_cast<float*>(r.x[0]) = __builtin_sinf(x);
        *reinterpret_cast<float*>(r.x[1]) = __builtin_cosf(x);
        return true;
    });
    for (auto name : {"abort", "exit", "_exit", "_Exit", "__assert", "__assert2", "android_set_abort_message"}) {
        bind(name, [name](Registers& r, std::string& err) {
            err = std::string("guest called ") + name;
            if (!std::strcmp(name, "abort") || !std::strncmp(name, "__assert", 8)) {
                void* frames[32];
                int n = capture(r, frames, 32);
                trace::report(frames, n, Loader::dladdr_guest);
            }
            if (!std::strcmp(name, "__assert") && r.x[2])
                err += std::string(": ") + reinterpret_cast<const char*>(r.x[2]);
            if (!std::strcmp(name, "__assert2") && r.x[3])
                err += std::string(": ") + reinterpret_cast<const char*>(r.x[3]);
            if (!std::strcmp(name, "android_set_abort_message") && r.x[0])
                err += std::string(": ") + reinterpret_cast<const char*>(r.x[0]);
            return false;
        });
    }
}
}  // namespace artlet::guest::a64

namespace artlet::guest {
FILE* bionic_to_host_file(FILE* file) {
    return a64::stream(reinterpret_cast<uintptr_t>(file));
}
}  // namespace artlet::guest
