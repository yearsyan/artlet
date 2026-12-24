#include "guest/proc_maps.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/bionic_stdio.hpp"
#include "guest/abi/bionic_trace.hpp"
#include "guest/libdl.hpp"
#include "platform/virtual_files.hpp"
#include "platform/app_paths.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"
#include "guest/compatibility.hpp"
#include "guest/shell_hooks.hpp"
#include "guest/abi/arm64_libm.hpp"
#include "guest/abi/arm64_libc.hpp"
#include "guest/abi/arm64_libc_ext.hpp"
#include "guest/abi/arm64_c11_threads.hpp"
#include "guest/abi/arm64_log.hpp"
#include "guest/abi/bionic_regex.hpp"
#include "guest/abi/zlib_file.hpp"
#include "guest/guest_abi.hpp"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <ifaddrs.h>
#include <link.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "guest/abi/bionic_libc_ext.hpp"
#include "guest/abi/bionic_netdb.hpp"
#include "guest/abi/bionic_pthread.hpp"
#include "guest/abi/bionic_sem.hpp"
#include "guest/abi/bionic_setjmp.hpp"
#include "guest/abi/bionic_signal.hpp"
#include "guest/abi/guest_tls.hpp"
#include "guest/guest_loader.hpp"
#include "guest/ndk/ndk_apis.hpp"
#include "graphics/webview_functor.hpp"
#include "platform/pal.hpp"
#include "platform/system_properties.hpp"

namespace artlet::guest {

namespace {

// ----------------------------------------------------------------------------
// Runtime Pack host library handles (explicit dlopen, NEVER RTLD_DEFAULT)
// ----------------------------------------------------------------------------

std::mutex g_pack_mu;
void* g_host_libbase = nullptr;
void* g_host_liblog = nullptr;
void* g_host_libz = nullptr;
void* g_host_libm = nullptr;
int g_orig_stderr_fd = -1;
dev_t g_orig_stderr_dev = 0;
ino_t g_orig_stderr_ino = 0;
using SysPropGetFn = int (*)(const char*, char*);
using AndroidLogWriteFn = int (*)(int, const char*, const char*);
using AndroidLogVprintFn = int (*)(int, const char*, const char*, va_list);
using Crc32Fn = unsigned long (*)(unsigned long, const unsigned char*, unsigned int);
SysPropGetFn g_pack_sys_prop_get = nullptr;
AndroidLogWriteFn g_pack_log_write = nullptr;
AndroidLogVprintFn g_pack_log_vprint = nullptr;
std::atomic<Crc32Fn> g_host_crc32{nullptr};

std::unordered_map<std::string, void*> g_exports;
std::once_flag g_init_once;

// ----------------------------------------------------------------------------
// Guest __cxa_atexit / __cxa_finalize registry (per-DSO inverse order, re-entrant)
// ----------------------------------------------------------------------------

struct AtExitEntry {
    void (*func)(void*);
    void* arg;
    void* dso_handle;
};

std::mutex g_atexit_mu;
std::vector<AtExitEntry> g_atexit_entries;

extern "C" int bionic_cxa_atexit(void (*func)(void*), void* arg, void* dso_handle) {
    if (!func) return 0;
    std::lock_guard<std::mutex> lock(g_atexit_mu);
    g_atexit_entries.push_back({func, arg, dso_handle});
    return 0;
}

template<class Matches>
void finalize_entries(Matches matches) {
    while (true) {
        void (*fn)(void*) = nullptr;
        void* arg = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_atexit_mu);
            for (size_t i = g_atexit_entries.size(); i-- > 0;) {
                auto& e = g_atexit_entries[i];
                if (matches(e)) {
                    fn = e.func;
                    arg = e.arg;
                    g_atexit_entries.erase(g_atexit_entries.begin() + i);
                    break;
                }
            }
        }
        if (!fn) {
            break;
        }
        fn(arg);
    }
}

extern "C" void bionic_cxa_finalize(void* dso_handle) {
    finalize_entries([&](const AtExitEntry& e) { return !dso_handle || e.dso_handle == dso_handle; });
}

extern "C" int bionic_register_atfork(void (*)(void), void (*)(void), void (*)(void), void*) {
    return 0;
}

// ----------------------------------------------------------------------------
// Bionic errno, properties, logical identity, and POSIX strerror_r
// ----------------------------------------------------------------------------

extern "C" int* bionic_errno() {
    return &errno;
}

extern "C" int bionic_system_property_get(const char* name, char* value) {
    if (!name || !value) return 0;
    value[0] = '\0';
    if (g_pack_sys_prop_get) {
        int n = g_pack_sys_prop_get(name, value);
        if (n > 0) return n;
    }
    if (int n = artlet::platform::get_system_property(name, value); n > 0) {
        return n;
    }
    if (std::strcmp(name, "ro.build.version.sdk") == 0) {
        int n = std::snprintf(value, 92, "%u", GuestAbi::instance().android_api_level());
        return n > 0 ? n : 0;
    }
    if (std::strcmp(name, "ro.product.cpu.abi") == 0) {
        std::strcpy(value, "x86_64");
        return 6;
    }
    return 0;
}

struct ArtletPropInfo {
    char name[96];
    char value[92];
};

std::mutex g_prop_info_mu;
std::unordered_map<std::string, std::unique_ptr<ArtletPropInfo>> g_prop_info_cache;

extern "C" const void* bionic_system_property_find(const char* name) {
    if (!name || name[0] == '\0') return nullptr;
    char val[92]{};
    const int n = bionic_system_property_get(name, val);
    if (n <= 0) return nullptr;
    std::lock_guard<std::mutex> lock(g_prop_info_mu);
    auto& slot = g_prop_info_cache[name];
    if (!slot) {
        slot = std::make_unique<ArtletPropInfo>();
        std::snprintf(slot->name, sizeof(slot->name), "%s", name);
    }
    std::snprintf(slot->value, sizeof(slot->value), "%s", val);
    return slot.get();
}

extern "C" int bionic_system_property_read(const void* raw_pi, char* name, char* value) {
    if (!raw_pi) return 0;
    const auto* pi = static_cast<const ArtletPropInfo*>(raw_pi);
    std::lock_guard<std::mutex> lock(g_prop_info_mu);
    if (name) std::strcpy(name, pi->name);
    if (value) std::strcpy(value, pi->value);
    return static_cast<int>(std::strlen(pi->value));
}

extern "C" void bionic_system_property_read_callback(
    const void* raw_pi,
    void (*callback)(void* cookie, const char* name, const char* value, uint32_t serial),
    void* cookie) {
    if (!raw_pi || !callback) return;
    std::string n, v;
    {
        const auto* pi = static_cast<const ArtletPropInfo*>(raw_pi);
        std::lock_guard<std::mutex> lock(g_prop_info_mu);
        n = pi->name;
        v = pi->value;
    }
    callback(cookie, n.c_str(), v.c_str(), 1u);
}

extern "C" int bionic_android_get_device_api_level() {
    return static_cast<int>(GuestAbi::instance().android_api_level());
}

extern "C" uid_t bionic_getuid() {
    return static_cast<uid_t>(GuestAbi::instance().logical_uid());
}

extern "C" gid_t bionic_getgid() {
    return static_cast<gid_t>(GuestAbi::instance().logical_uid());
}

extern "C" pid_t bionic_gettid() {
    return static_cast<pid_t>(::syscall(SYS_gettid));
}

extern "C" int bionic_getpagesize() {
    return static_cast<int>(pal::page_size());
}

extern "C" void bionic_stack_chk_fail() {
    std::fprintf(stderr, "[Artlet][GuestABI] stack smashing detected in Guest DSO\n");
    std::abort();
}

// ----------------------------------------------------------------------------
// Core stdio wrappers delegating FILE* translation to bionic_to_host_file
// ----------------------------------------------------------------------------

extern "C" int bionic_vfprintf(FILE* f, const char* fmt, va_list ap) {
    return std::vfprintf(bionic_to_host_file(f), fmt, ap);
}

extern "C" int bionic_fprintf(FILE* f, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = std::vfprintf(bionic_to_host_file(f), fmt, ap);
    va_end(ap);
    return r;
}

extern "C" size_t bionic_fwrite(const void* ptr, size_t size, size_t nmemb, FILE* f) {
    return std::fwrite(ptr, size, nmemb, bionic_to_host_file(f));
}

extern "C" size_t bionic_fread(void* ptr, size_t size, size_t nmemb, FILE* f) {
    return std::fread(ptr, size, nmemb, bionic_to_host_file(f));
}

extern "C" int bionic_fputc(int c, FILE* f) {
    return std::fputc(c, bionic_to_host_file(f));
}

extern "C" int bionic_fputs(const char* s, FILE* f) {
    return std::fputs(s, bionic_to_host_file(f));
}

extern "C" int bionic_fclose(FILE* f) {
    return streams::close_file(bionic_to_host_file(f));
}

extern "C" int bionic_fseek(FILE* f, long offset, int whence) {
    return std::fseek(bionic_to_host_file(f), offset, whence);
}

extern "C" long bionic_ftell(FILE* f) {
    return std::ftell(bionic_to_host_file(f));
}

// ----------------------------------------------------------------------------
// Fortify _chk wrappers & BSD strlcpy/strlcat
// ----------------------------------------------------------------------------

extern "C" void* bionic_memcpy_chk(void* dst, const void* src, size_t len, size_t dst_len) {
    if (len > dst_len) bionic_stack_chk_fail();
    return std::memcpy(dst, src, len);
}

extern "C" void* bionic_memmove_chk(void* dst, const void* src, size_t len, size_t dst_len) {
    if (len > dst_len) bionic_stack_chk_fail();
    return std::memmove(dst, src, len);
}

extern "C" void* bionic_memset_chk(void* dst, int c, size_t len, size_t dst_len) {
    if (len > dst_len) bionic_stack_chk_fail();
    return std::memset(dst, c, len);
}

extern "C" size_t bionic_strlen_chk(const char* s, size_t s_len) {
    size_t len = ::strnlen(s, s_len);
    if (len == s_len) bionic_stack_chk_fail();
    return len;
}

extern "C" char* bionic_strcpy_chk(char* dst, const char* src, size_t dst_len) {
    size_t len = std::strlen(src);
    if (len + 1 > dst_len) bionic_stack_chk_fail();
    return static_cast<char*>(std::memcpy(dst, src, len + 1));
}

extern "C" char* bionic_strncpy_chk(char* dst, const char* src, size_t len, size_t dst_len) {
    if (len > dst_len) bionic_stack_chk_fail();
    return std::strncpy(dst, src, len);
}

extern "C" int bionic_vsnprintf_chk(char* dst,
                                    size_t supplied_size,
                                    int /*flags*/,
                                    size_t dst_len,
                                    const char* fmt,
                                    va_list ap) {
    if (supplied_size > dst_len) bionic_stack_chk_fail();
    return std::vsnprintf(dst, supplied_size, fmt, ap);
}

extern "C" int bionic_snprintf_chk(char* dst,
                                   size_t supplied_size,
                                   int flags,
                                   size_t dst_len,
                                   const char* fmt,
                                   ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = bionic_vsnprintf_chk(dst, supplied_size, flags, dst_len, fmt, ap);
    va_end(ap);
    return r;
}

extern "C" size_t bionic_strlcpy(char* dst, const char* src, size_t size) {
    size_t srclen = std::strlen(src);
    if (size > 0) {
        size_t copy = srclen >= size ? size - 1 : srclen;
        std::memcpy(dst, src, copy);
        dst[copy] = '\0';
    }
    return srclen;
}

extern "C" size_t bionic_strlcat(char* dst, const char* src, size_t size) {
    size_t dstlen = ::strnlen(dst, size);
    size_t srclen = std::strlen(src);
    if (dstlen == size) return size + srclen;
    size_t rem = size - dstlen;
    size_t copy = srclen >= rem ? rem - 1 : srclen;
    std::memcpy(dst + dstlen, src, copy);
    dst[dstlen + copy] = '\0';
    return dstlen + srclen;
}

// ----------------------------------------------------------------------------
// Guest libdl.so routed cleanly to GuestLoader
// ----------------------------------------------------------------------------

extern "C" void* bionic_dlopen(const char* filename, int flags) {
    return GuestLoader::instance().dlopen_guest(filename, flags, nullptr,
                                                uintptr_t(__builtin_return_address(0)));
}

extern "C" void* bionic_dlsym(void* handle, const char* symbol) {
    auto* result = GuestLoader::instance().dlsym_guest(handle, symbol, __builtin_return_address(0));
    if (!result) compat::missing_symbol(symbol, false);
    return result;
}

static void native_cfi_check(uint64_t id, void* ptr, void* diag) {
    // Native imports have no guest ELF range. Only accept registered code
    // addresses, never data symbols exported alongside the functions.
    static const auto imports = [] {
        std::unordered_set<void*> functions;
        ::dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) {
            for (size_t i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
                const auto start = info->dlpi_addr + ph.p_vaddr;
                for (const auto& [name, address] : g_exports) {
                    if (uintptr_t(address) - start < ph.p_memsz)
                        static_cast<std::unordered_set<void*>*>(out)->insert(address);
                }
            }
            return 0;
        }, &functions);
        return functions;
    }();
    if (imports.contains(ptr)) return;
    // Some libm and libz exports are resolved on demand.
    Dl_info info{};
    void* raw_sym = nullptr;
    if (dladdr1(ptr, &info, &raw_sym, RTLD_DL_SYMENT) && raw_sym && info.dli_saddr == ptr &&
        info.dli_sname && ELF64_ST_TYPE(static_cast<Elf64_Sym*>(raw_sym)->st_info) == STT_FUNC &&
        GuestAbi::instance().resolve_symbol(info.dli_sname) == ptr) {
        return;
    }
    auto check = GuestLoader::instance().linker_state().check_for(uintptr_t(ptr));
    if (check) reinterpret_cast<void (*)(uint64_t, void*, void*)>(check)(id, ptr, diag);
}

extern "C" void* bionic_gzopen(const char* path, const char* mode) {
    // Other native gz* calls resolve from this handle as well. Never mix
    // gzFile objects from the runtime pack with a different system zlib.
    using Gzdopen = void* (*)(int, const char*);
    auto open_fd = reinterpret_cast<Gzdopen>(GuestAbi::instance().resolve_symbol("gzdopen"));
    if (!open_fd) {
        errno = ENOSYS;
        return nullptr;
    }
    return open_guest_gzip(path, mode, open_fd);
}

extern "C" unsigned long bionic_crc32(unsigned long crc,
                                      const unsigned char* buf,
                                      unsigned int len) {
    Crc32Fn fn = g_host_crc32.load(std::memory_order_acquire);
    if (!fn) {
        std::lock_guard<std::mutex> lock(g_pack_mu);
        fn = g_host_crc32.load(std::memory_order_relaxed);
        if (!fn) {
            if (!g_host_libz) {
                g_host_libz = ::dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
            }
            if (g_host_libz) {
                fn = reinterpret_cast<Crc32Fn>(::dlsym(g_host_libz, "crc32"));
                g_host_crc32.store(fn, std::memory_order_release);
            }
        }
    }
    if (fn) {
        return fn(crc, buf, len);
    }
    // Fallback IEEE 802.3 CRC32 if host libz is unavailable.
    if (!buf) return 0;
    uint32_t c = static_cast<uint32_t>(crc) ^ 0xFFFFFFFFu;
    for (unsigned int i = 0; i < len; ++i) {
        c ^= buf[i];
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return static_cast<unsigned long>(c ^ 0xFFFFFFFFu);
}

extern "C" int bionic_dlclose(void* handle) {
    return GuestLoader::instance().dlclose_guest(handle, uintptr_t(__builtin_return_address(0)));
}

extern "C" const char* bionic_dlerror() {
    return GuestLoader::instance().take_dlerror();
}

extern "C" int bionic_dladdr(const void* addr, Dl_info* info) {
    return GuestLoader::instance().dladdr_guest(addr, info);
}

extern "C" int bionic_dl_iterate_phdr(int (*cb)(struct dl_phdr_info*, size_t, void*), void* data) {
    return GuestLoader::instance().dl_iterate_phdr_guest(cb, data);
}

// ----------------------------------------------------------------------------
// Guest liblog.so routed to Runtime Pack liblog.so (or stderr fallback)
// ----------------------------------------------------------------------------

extern "C" int bionic_android_log_write(int prio, const char* tag, const char* text) {
    // Guard against gomobile/mobileinit redirecting fd 1/2 to pipes read by a goroutine calling
    // __android_log_write: Host liblog.so writes to fd 2, which would otherwise form an infinite
    // feedback loop and deadlock when the 64 KiB pipe fills.
    if (g_orig_stderr_fd >= 0) {
        struct stat cur{};
        if (::fstat(STDERR_FILENO, &cur) == 0 &&
            (cur.st_dev != g_orig_stderr_dev || cur.st_ino != g_orig_stderr_ino)) {
            char line[1152];
            int n = std::snprintf(line, sizeof(line), "[Artlet][GuestLog/%d][%s] %s\n",
                                  prio, tag ? tag : "Guest", text ? text : "");
            if (n > 0) {
                size_t len = static_cast<size_t>(n) < sizeof(line) ? static_cast<size_t>(n)
                                                                   : (sizeof(line) - 1);
                ssize_t ignored = ::write(g_orig_stderr_fd, line, len);
                (void)ignored;
            }
            return n;
        }
    }
    if (g_pack_log_write) {
        return g_pack_log_write(prio, tag ? tag : "Guest", text ? text : "");
    }
    return std::fprintf(stderr, "[Artlet][GuestLog/%d][%s] %s\n",
                        prio, tag ? tag : "Guest", text ? text : "");
}

extern "C" int bionic_android_log_vprint(int prio, const char* tag, const char* fmt, va_list ap) {
    if (g_pack_log_vprint) {
        return g_pack_log_vprint(prio, tag ? tag : "Guest", fmt ? fmt : "", ap);
    }
    char buf[1024];
    int n = std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    bionic_android_log_write(prio, tag, buf);
    return n;
}

extern "C" int bionic_android_log_print(int prio, const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = bionic_android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

extern "C" int bionic_android_log_buf_print(int buf_id, int prio, const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[2048];
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    va_end(ap);
    return arm64_log_emit_stderr(buf_id, prio, tag, buf);
}

extern "C" void bionic_android_log_assert(const char* cond, const char* tag, const char* fmt, ...) {
    char buf[1024];
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
    } else {
        std::snprintf(buf, sizeof(buf), "Assertion failed: %s", cond ? cond : "");
    }
    bionic_android_log_write(7, tag ? tag : "GuestAssert", buf);
    std::abort();
}

extern "C" int bionic_android_log_is_loggable(int /*prio*/, const char* /*tag*/, int /*def*/) {
    return 1;
}

// ----------------------------------------------------------------------------
// open / fcntl variadic wrappers (explicit Bionic/Linux x86_64)
// ----------------------------------------------------------------------------

extern "C" FILE* bionic_fopen(const char* path, const char* mode) {
    if (path && path[0] == '/') {
        std::string mapped = translate_bionic_guest_path(path);
        if (!mapped.empty()) {
            return vfs::open_file(mapped.c_str(), mode);
        }
    }
    return procfs::open_file(path, mode);
}

extern "C" int bionic_access(const char* path, int mode) {
    if (path && path[0] == '/') {
        std::string mapped = translate_bionic_guest_path(path);
        if (!mapped.empty()) {
            return vfs::access(mapped.c_str(), mode);
        }
    }
    return vfs::access(path, mode);
}

extern "C" int bionic_open(const char* path, int flags, ...) {
    std::string mapped;
    const char* p = path;
    if (path && path[0] == '/') {
        mapped = translate_bionic_guest_path(path);
        if (!mapped.empty()) p = mapped.c_str();
    }
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
        return procfs::open_at(AT_FDCWD, p, flags, mode);
    }
    return procfs::open_at(AT_FDCWD, p, flags, 0);
}

extern "C" int bionic_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    return resource_limits::control(fd, cmd, arg);
}

extern "C" int bionic_sprintf_chk(char* dst, int /*flags*/, size_t dst_len, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(dst, dst_len, fmt, ap);
    va_end(ap);
    if (n >= 0 && static_cast<size_t>(n) >= dst_len) fortify_fail();
    return n;
}

struct X86ThrdStart {
    int (*fn)(void*);
    void* arg;
    dl::Lease lease;
};

void* x86_thrd_trampoline(void* raw) {
    auto* p = static_cast<X86ThrdStart*>(raw);
    auto fn = p->fn;
    void* arg = p->arg;
    auto lease = std::move(p->lease);
    delete p;
    callbacks::begin_thread();
    int code = fn(arg);
    callbacks::finish_native_routine();
    return reinterpret_cast<void*>(static_cast<intptr_t>(code));
}

}  // namespace

GuestAbi& GuestAbi::instance() {
    static GuestAbi* inst = new GuestAbi();
    return *inst;
}

GuestAbi::GuestAbi() {
    struct stat st{};
    if (::fstat(STDERR_FILENO, &st) == 0) {
        g_orig_stderr_dev = st.st_dev;
        g_orig_stderr_ino = st.st_ino;
        g_orig_stderr_fd = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    }
    register_all_symbols();
}

void GuestAbi::configure(const GuestAbiConfig& cfg) {
    cfg_ = cfg;
    configure_bionic_runtime_pack_paths(cfg.runtime_pack_lib64);
    configure_bionic_signal_chain(cfg.runtime_pack_lib64);
    configure_ndk_runtime_pack_lib64(cfg.runtime_pack_lib64);
    configure_ndk_fonts_dir(cfg.runtime_pack_lib64);
    configure_ndk_android(cfg.runtime_pack_lib64);
    register_ndk_android_symbols([](const char* name, void* fn) { g_exports.emplace(name, fn); });
    configure_ndk_icu(cfg.runtime_pack_lib64);
    register_ndk_icu_symbols([](const char* name, void* fn) { g_exports.emplace(name, fn); });
    ensure_host_pack_handles_locked();
}

void GuestAbi::ensure_host_pack_handles_locked() const {
    std::lock_guard<std::mutex> lock(g_pack_mu);
    if (!cfg_.runtime_pack_lib64.empty()) {
        std::filesystem::path dir(cfg_.runtime_pack_lib64);
        if (!g_host_libbase) {
            auto p = dir / "libbase.so";
            if (std::filesystem::exists(p)) {
                g_host_libbase = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (g_host_libbase) {
                    g_pack_sys_prop_get = reinterpret_cast<SysPropGetFn>(
                        ::dlsym(g_host_libbase, "__system_property_get"));
                }
            }
        }
        if (!g_host_liblog) {
            auto p = dir / "liblog.so";
            if (std::filesystem::exists(p)) {
                g_host_liblog = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (g_host_liblog) {
                    g_pack_log_write = reinterpret_cast<AndroidLogWriteFn>(
                        ::dlsym(g_host_liblog, "__android_log_write"));
                    g_pack_log_vprint = reinterpret_cast<AndroidLogVprintFn>(
                        ::dlsym(g_host_liblog, "__android_log_vprint"));
                }
            }
        }
    }
    if (!g_host_libz && !cfg_.runtime_pack_lib64.empty()) {
        auto p = std::filesystem::path(cfg_.runtime_pack_lib64) / "libz.so";
        if (std::filesystem::exists(p)) {
            g_host_libz = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
        }
    }
    if (!g_host_libz) {
        g_host_libz = ::dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
    }
    if (g_host_libz && !g_host_crc32.load(std::memory_order_relaxed)) {
        g_host_crc32.store(reinterpret_cast<Crc32Fn>(::dlsym(g_host_libz, "crc32")),
                           std::memory_order_release);
    }
}

bool GuestAbi::is_virtual_system_library(const std::string& soname) const {
    return virtual_library_handle(soname) != nullptr;
}

void* GuestAbi::virtual_library_handle(const std::string& soname) const {
    if (soname == "libc.so" || soname == "libm.so" || soname == "libdl.so" ||
        soname == "liblog.so" || soname == "libdl_android.so" || soname == "libstdc++.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(2));
    }
    if (soname == "libandroid.so" || soname == "libnativewindow.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(3));
    }
    if (soname == "libEGL.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(4));
    }
    if (soname == "libGLESv2.so" || soname == "libGLESv3.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(5));
    }
    if (soname == "libjnigraphics.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(6));
    }
    if (soname == "libOpenSLES.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(7));
    }
    if (soname == "libaaudio.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(8));
    }
    if (soname == "libz.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(9));
    }
    if (soname == "libsync.so" || soname == "libnativehelper.so" || soname == "libicu.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(10));
    }
    if (soname == "libmediandk.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(11));
    }
    if (soname == "libvulkan.so") {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(12));
    }
    return nullptr;
}

bool GuestAbi::is_virtual_library_handle(void* handle) const {
    const uintptr_t v = reinterpret_cast<uintptr_t>(handle);
    return v >= 2u && v <= 12u;
}

void* GuestAbi::resolve_symbol_in_virtual_library(void* virtual_handle, const char* name) const {
    if (!name || name[0] == '\0') return nullptr;
    const uintptr_t h = reinterpret_cast<uintptr_t>(virtual_handle);
    if (h == 12u) {
        if (std::strncmp(name, "vk", 2) != 0) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 5u) {
        return resolve_ndk_gles_symbol(name);
    }
    if (h == 4u) {
        if (std::strncmp(name, "egl", 3) != 0) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 3u) {
        const std::string_view sv(name);
        const bool is_android_ndk =
            sv.starts_with("AAsset") ||
            sv.starts_with("AConfiguration_") ||
            sv.starts_with("ASharedMemory_") ||
            sv.starts_with("ANativeActivity_") ||
            sv.starts_with("AInputReceiver") || sv.starts_with("AInputTransferToken_") ||
            sv.starts_with("AStorageManager_") || sv.starts_with("AObb") ||
            sv == "android_getaddrinfofornetwork" || sv == "android_setsocknetwork" ||
            sv == "android_getprocnetwork" || sv == "android_setprocnetwork" ||
            sv == "android_getprocdns" || sv == "android_setprocdns" ||
            sv.starts_with("android_res_") || sv == "android_untag_socket" ||
            sv == "android_tag_socket" || sv == "android_tag_socket_with_uid" ||
            sv.starts_with("ANativeWindow_") ||
            sv.starts_with("ASurfaceTexture_") ||
            sv.starts_with("ASurfaceControl_") || sv.starts_with("ASurfaceTransaction_") ||
            sv.starts_with("ASurfaceTransactionStats_") ||
            sv.starts_with("AHardwareBuffer_") ||
            sv.starts_with("AInputEvent_") ||
            sv.starts_with("AInputQueue_") ||
            sv.starts_with("AKeyEvent_") ||
            sv.starts_with("AMotionEvent_") ||
            sv.starts_with("AChoreographer") ||
            sv.starts_with("ALooper_") ||
            sv.starts_with("ASensor") ||
            sv.starts_with("ATrace_") ||
            sv.starts_with("AThermal_") ||
            sv.starts_with("APerformanceHint_") ||
            sv.starts_with("AWorkDuration_") ||
            sv.starts_with("AFont_") ||
            sv.starts_with("AFontMatcher_") ||
            sv.starts_with("ASystemFontIterator_") ||
            sv.starts_with("APermissionManager_");
        if (!is_android_ndk) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 6u) {
        if (std::strncmp(name, "AndroidBitmap_", 14) != 0) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 7u) {
        const std::string_view symbol(name);
        if (symbol != "slCreateEngine" && symbol != "slQueryNumSupportedEngineInterfaces" &&
            symbol != "slQuerySupportedEngineInterfaces" && !symbol.starts_with("SL_IID_")) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 8u) {
        if (std::strncmp(name, "AAudio", 6) != 0) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 9u) {
        // Match relocation-time overrides, including VFS access for both aliases.
        std::string_view symbol(name);
        if (symbol == "gzopen" || symbol == "gzopen64" || symbol == "crc32")
            return g_exports.at(name);
        if (symbol.starts_with('_')) return nullptr;
        if (!g_host_libz) ensure_host_pack_handles_locked();
        if (!g_host_libz) return nullptr;
        // dlsym also searches dependencies. Only expose definitions owned by libz.
        void* fn = ::dlsym(g_host_libz, name);
        link_map* lib = nullptr;
        Dl_info info{};
        if (!fn || ::dlinfo(g_host_libz, RTLD_DI_LINKMAP, &lib) != 0 || !lib ||
            !::dladdr(fn, &info) || uintptr_t(info.dli_fbase) != lib->l_addr) return nullptr;
        return fn;
    }
    if (h == 11u) {
        const std::string_view symbol(name);
        if (!symbol.starts_with("AMedia") && !symbol.starts_with("AMEDIAFORMAT_KEY_") &&
            !symbol.starts_with("AImageReader_") && !symbol.starts_with("AImage_")) return nullptr;
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    if (h == 2u || h == 10u) {
        auto it = g_exports.find(name);
        return it != g_exports.end() ? it->second : nullptr;
    }
    return nullptr;
}

void GuestAbi::register_all_symbols() {
    std::call_once(g_init_once, []() {
        auto add_raw = [](const char* name, void* ptr) {
            g_exports[name] = ptr;
        };
        auto add = [&](const char* name, auto ptr) {
            g_exports[name] = reinterpret_cast<void*>(ptr);
        };

        // Runtime, lifecycle, TLS, error, properties, identity
        add("__cxa_atexit", &bionic_cxa_atexit);
        add("__cxa_finalize", &bionic_cxa_finalize);
        add("__cxa_thread_atexit_impl", &bionic_cxa_thread_atexit_impl);
        add("__tls_get_addr", &bionic_tls_get_addr);
        add("__register_atfork", &bionic_register_atfork);
        add("__stack_chk_fail", &bionic_stack_chk_fail);
        add("__errno", &bionic_errno);
        add("__system_property_get", &bionic_system_property_get);
        add("__system_property_find", &bionic_system_property_find);
        add("__system_property_read", &bionic_system_property_read);
        add("__system_property_read_callback", &bionic_system_property_read_callback);
        add("android_get_device_api_level", &bionic_android_get_device_api_level);
        add("abort", &trace::native_abort<bionic_dladdr>);
        add("exit", &std::exit);
        add("_exit", &::_exit);
        add("_Exit", &std::_Exit);
        add("getuid", &bionic_getuid);
        add("geteuid", &bionic_getuid);
        add("getgid", &bionic_getgid);
        add("getegid", &bionic_getgid);
        add("getpid", &::getpid);
        add("gettid", &bionic_gettid);
        add("getpagesize", &bionic_getpagesize);

        // Allocators & memory
        add("malloc", &std::malloc);
        add("calloc", &std::calloc);
        add("realloc", &std::realloc);
        add("free", &std::free);
        add("aligned_alloc", &std::aligned_alloc);
        add("posix_memalign", &::posix_memalign);
        add("memcpy", &std::memcpy);
        add("memmove", &std::memmove);
        add("memset", &std::memset);
        add("memcmp", &std::memcmp);
        add("memchr", static_cast<const void* (*)(const void*, int, size_t)>(&std::memchr));

        // Strings & formatting
        add("strlen", &std::strlen);
        add("strnlen", &::strnlen);
        add("strcmp", &std::strcmp);
        add("strncmp", &std::strncmp);
        add("strcasecmp", &::strcasecmp);
        add("strncasecmp", &::strncasecmp);
        add("strcpy", &std::strcpy);
        add("strncpy", &std::strncpy);
        add("strlcpy", &bionic_strlcpy);
        add("strlcat", &bionic_strlcat);
        add("strcat", &std::strcat);
        add("strncat", &std::strncat);
        add("strchr", static_cast<const char* (*)(const char*, int)>(&std::strchr));
        add("strrchr", static_cast<const char* (*)(const char*, int)>(&std::strrchr));
        add("strstr", static_cast<const char* (*)(const char*, const char*)>(&std::strstr));
        add("strdup", &::strdup);
        add("strndup", &::strndup);
        add("atoi", &std::atoi);
        add("atol", &std::atol);
        add("atoll", &std::atoll);
        add("strtol", &std::strtol);
        add("strtoul", &std::strtoul);
        add("strtoll", &std::strtoll);
        add("strtoull", &std::strtoull);
        add("strtod", &std::strtod);
        add("strtof", &std::strtof);
        add("snprintf", &std::snprintf);
        add("vsnprintf", &std::vsnprintf);
        add("sprintf", &std::sprintf);
        add("vsprintf", &std::vsprintf);
        add("qsort", &std::qsort);
        add("bsearch", &std::bsearch);

        // Fortify _chk aliases
        add("__memcpy_chk", &bionic_memcpy_chk);
        add("__memmove_chk", &bionic_memmove_chk);
        add("__memset_chk", &bionic_memset_chk);
        add("__strlen_chk", &bionic_strlen_chk);
        add("__strcpy_chk", &bionic_strcpy_chk);
        add("__strncpy_chk", &bionic_strncpy_chk);
        add("__snprintf_chk", &bionic_snprintf_chk);
        add("__vsnprintf_chk", &bionic_vsnprintf_chk);

        // Guest stdio & Bionic __sF
        add("__sF", bionic_sF_table());
        add("stdin", bionic_stdin_ptr());
        add("stdout", bionic_stdout_ptr());
        add("stderr", bionic_stderr_ptr());
        add("fopen", &bionic_fopen);
        add("fopen64", &bionic_fopen);
        add("fclose", &bionic_fclose);
        add("popen", &artlet::guest::invoke_guest_popen);
        add("pclose", &artlet::guest::invoke_guest_pclose);
        add("system", &artlet::guest::invoke_guest_system);
        add("fread", &bionic_fread);
        add("fwrite", &bionic_fwrite);
        add("fprintf", &bionic_fprintf);
        add("vfprintf", &bionic_vfprintf);
        add("fputc", &bionic_fputc);
        add("fputs", &bionic_fputs);
        add("fseek", &bionic_fseek);
        add("ftell", &bionic_ftell);
        add("puts", &std::puts);
        add("printf", &std::printf);

        // POSIX files, mmap, time
        auto map = +[](void* addr, size_t size, int prot, int flags, int fd, off_t offset) {
            std::lock_guard lock(procfs::mapping_mutex());
            if ((flags & MAP_FIXED) && !procfs::mutable_range(addr, size)) return MAP_FAILED;
            void* p = ::mmap(addr, size, prot, flags, fd, offset);
            procfs::mapped(p, size, prot, flags, fd, offset);
            return p;
        };
        add("mmap", map);
        add("mmap64", map);
        add("munmap", +[](void* addr, size_t size) {
            std::lock_guard lock(procfs::mapping_mutex());
            if (!procfs::mutable_range(addr, size)) return -1;
            int rc = ::munmap(addr, size);
            if (!rc) procfs::unmapped(addr, size);
            return rc;
        });
        add("mprotect", +[](void* addr, size_t size, int prot) {
            std::lock_guard lock(procfs::mapping_mutex());
            if (!procfs::mutable_range(addr, size)) return -1;
            int rc = ::mprotect(addr, size, prot);
            if (!rc) procfs::protected_range(addr, size, prot);
            return rc;
        });
        add("madvise", &::madvise);
        add("msync", &::msync);
        add("mincore", &::mincore);
        add("open", &bionic_open);
        add("open64", &bionic_open);
        add("close", &session::close_fd);
        add("read", &session::read);
        add("write", &session::write);
        add("pread", &::pread);
        add("pread64", &::pread);
        add("pwrite", &resource_limits::pwrite);
        add("pwrite64", &resource_limits::pwrite);
        add("lseek", &::lseek);
        add("lseek64", &::lseek);
        add("ftruncate", &resource_limits::truncate_fd);
        add("ftruncate64", &resource_limits::truncate_fd);
        add("fsync", &::fsync);
        add("fdatasync", &::fdatasync);
        add("fcntl", &bionic_fcntl);
        add("dup", &resource_limits::duplicate);
        add("dup2", &resource_limits::duplicate_to);
        add("pipe", &resource_limits::make_pipe);
        add("pipe2", &resource_limits::make_pipe2);
        add("unlink", &vfs::paths::unlink);
        add("rename", &vfs::paths::rename);
        add("mkdir", &vfs::paths::mkdir);
        add("rmdir", &vfs::paths::rmdir);
        add("access", &bionic_access);
        add("getcwd", &vfs::paths::getcwd);
        add("realpath", &vfs::paths::realpath);
        add("clock_gettime", &::clock_gettime);
        add("gettimeofday", &::gettimeofday);
        add("time", &::time);
        add("nanosleep", &::nanosleep);
        add("usleep", &::usleep);
        add("sleep", &::sleep);
        add("sched_yield", &::sched_yield);
        add("getenv", &std::getenv);

        // Modular Bionic subsystems (extended libc/locale/sysconf/syscall, netdb/cred, pthread, sem, setjmp, signals)
        register_bionic_libc_ext_symbols(add_raw);
        streams::install<bionic_to_host_file, [](int code) { errno = code; }>(add_raw);
        streams::install_native(add_raw);
        trace::install<bionic_dladdr>(add_raw);
        add("backtrace", &trace::native_entry<bionic_dladdr>);
        register_bionic_netdb_and_cred_symbols(add_raw);
        register_bionic_pthread_symbols(add_raw);
        register_bionic_sem_symbols(add_raw);
        register_bionic_setjmp_symbols(add_raw);
        register_bionic_signal_symbols(add_raw);

        // Guest libz.so (explicit core exports)
        add("crc32", &bionic_crc32);
        add("gzopen", &bionic_gzopen);
        add("gzopen64", &bionic_gzopen);

        // JNI-backed & memfd-backed NDK APIs (libandroid.so, libjnigraphics.so, libsync.so, libnativehelper.so)
        register_ndk_bitmap_symbols(add_raw);
        register_ndk_shared_memory_symbols(add_raw);
        register_ndk_activity_symbols(add_raw);
        register_ndk_media_drm_symbols(add_raw);
        register_ndk_media_format_symbols(add_raw, add_raw);
        register_ndk_media_codec_symbols(add_raw);
        register_ndk_sync_symbols(add_raw);
        register_ndk_nativehelper_symbols(add_raw, nullptr);
        register_ndk_system_api_symbols(add_raw);
        register_ndk_sensor_symbols(add_raw);

        // Guest libdl.so & dl_iterate_phdr
        add("dlopen", &bionic_dlopen);
        add("android_dlopen_ext", +[](const char* name, int flags, const dl::ExtInfo* ext) -> void* {
            return GuestLoader::instance().dlopen_guest(name, flags, ext,
                                                        uintptr_t(__builtin_return_address(0)));
        });
        add("android_create_namespace", +[](const char* name, const char* path, const char* dirs,
                                             uint64_t type, const char* allowed, void* parent) {
            auto ns = GuestLoader::instance().linker_state().caller_namespace(
                uintptr_t(__builtin_return_address(0)));
            return dl::create_namespace(name, path, dirs, type, allowed, parent, ns);
        });
        add("android_link_namespaces", &dl::link_namespaces);
        add("android_get_exported_namespace", &dl::exported_namespace);
        add("android_init_anonymous_namespace", &dl::init_anonymous_namespace);
        add("dlsym", &bionic_dlsym);
        add("dlvsym", +[](void* handle, const char* sym, const char* version) -> void* {
            auto* result = GuestLoader::instance().dlsym_guest(handle, sym, __builtin_return_address(0), version);
            if (!result) compat::missing_symbol(sym, true);
            return result;
        });
        add("__cfi_shadow_size", +[]() { return GuestLoader::instance().linker_state().shadow_size(); });
        add("__cfi_slowpath", +[](uint64_t id, void* ptr) { native_cfi_check(id, ptr, nullptr); });
        add("__cfi_slowpath_diag", &native_cfi_check);
        add("dlclose", &bionic_dlclose);
        add("dlerror", &bionic_dlerror);
        add("dladdr", &bionic_dladdr);
        add("dl_iterate_phdr", &bionic_dl_iterate_phdr);

        // Guest liblog.so (keep host runtime-pack forwarding + variadic bridges on top)
        add("__android_log_write", &bionic_android_log_write);
        add("__android_log_print", &bionic_android_log_print);
        add("__android_log_buf_print", &bionic_android_log_buf_print);
        add("__android_log_vprint", &bionic_android_log_vprint);
        add("__android_log_assert", &bionic_android_log_assert);
        add("__android_log_is_loggable", &bionic_android_log_is_loggable);

        // Shared complete liblog.so, standard C99 libm.so, portable libc/FORTIFY, and POSIX regex
        // families (use emplace so x86_64-specific registrations above are never overwritten).
        auto add_if_missing = [](const char* name, void* fn) {
            if (name && fn) g_exports.emplace(name, fn);
        };
        register_arm64_log(add_if_missing);
        register_arm64_libm(add_if_missing);
#if defined(__x86_64__)
        register_x86_64_bionic_libm_f128(add_if_missing);
#endif
        register_arm64_libc(add_if_missing);
        register_arm64_libc_ext<[](int code) { errno = code; }>(add_if_missing);
        register_arm64_stdio_ext<bionic_to_host_file>(add_if_missing);
        register_arm64_c11_and_pthread_ext(add_if_missing);
        register_arm64_container_degrades<[](int code) { errno = code; }>(add_if_missing);
        register_bionic_regex(add_if_missing);
        add_if_missing("ldiv", reinterpret_cast<void*>(&::ldiv));
        add_if_missing("lldiv", reinterpret_cast<void*>(&::lldiv));
        add_if_missing("imaxdiv", reinterpret_cast<void*>(&::lldiv));
        add_if_missing("getresuid", reinterpret_cast<void*>(+[](uid_t* r, uid_t* e, uid_t* s) -> int {
            const uid_t u = bionic_getuid();
            if (r) *r = u;
            if (e) *e = u;
            if (s) *s = u;
            return 0;
        }));
        add_if_missing("getresgid", reinterpret_cast<void*>(+[](gid_t* r, gid_t* e, gid_t* s) -> int {
            const gid_t g = bionic_getgid();
            if (r) *r = g;
            if (e) *e = g;
            if (s) *s = g;
            return 0;
        }));
        add_if_missing("renameat2", reinterpret_cast<void*>(
            +[](int olddirfd, const char* oldpath, int newdirfd, const char* newpath, unsigned) -> int {
                return vfs::paths::renameat(olddirfd, oldpath, newdirfd, newpath);
            }));
        add_if_missing("chown", reinterpret_cast<void*>(+[](const char* path, uid_t o, gid_t g) -> int {
            auto resolved = vfs::paths::resolve(AT_FDCWD, path, vfs::paths::Intent::Mutate);
            return resolved.empty() ? -1 : ::chown(resolved.c_str(), o, g);
        }));
        add_if_missing("lchown", reinterpret_cast<void*>(+[](const char* path, uid_t o, gid_t g) -> int {
            auto resolved = vfs::paths::resolve(AT_FDCWD, path, vfs::paths::Intent::Mutate);
            return resolved.empty() ? -1 : ::lchown(resolved.c_str(), o, g);
        }));
        add_if_missing("dprintf", reinterpret_cast<void*>(&::dprintf));
        add_if_missing("vdprintf", reinterpret_cast<void*>(&::vdprintf));
        add_if_missing("__sprintf_chk", reinterpret_cast<void*>(&bionic_sprintf_chk));
        add_if_missing("getifaddrs", reinterpret_cast<void*>(&::getifaddrs));
        add_if_missing("freeifaddrs", reinterpret_cast<void*>(&::freeifaddrs));
        add_if_missing("memfd_create", reinterpret_cast<void*>(&::memfd_create));
        add_if_missing("sendfile64", reinterpret_cast<void*>(&::sendfile));
        add_if_missing("truncate64", reinterpret_cast<void*>(&vfs::paths::truncate));
        add_if_missing("fchdir", reinterpret_cast<void*>(&vfs::paths::fchdir));
        add_if_missing("linkat", reinterpret_cast<void*>(&vfs::paths::linkat));
        add_if_missing("symlinkat", reinterpret_cast<void*>(&vfs::paths::symlinkat));
        add_if_missing("futimens", reinterpret_cast<void*>(&::futimens));
        add_if_missing("futimes", reinterpret_cast<void*>(&::futimes));
        add_if_missing("getitimer", reinterpret_cast<void*>(&::getitimer));
        add_if_missing("setitimer", reinterpret_cast<void*>(&::setitimer));
        add_if_missing("clock_getcpuclockid", reinterpret_cast<void*>(&::clock_getcpuclockid));
        add_if_missing("__system_property_foreach",
                       reinterpret_cast<void*>(+[](void*, void*) -> int { return 0; }));
        add_if_missing("__getcwd_chk", reinterpret_cast<void*>(+[](char* buf, size_t len, size_t cap) -> char* {
            if (len > cap) fortify_fail();
            return vfs::paths::getcwd(buf, len);
        }));
        add_if_missing("__readlink_chk",
                       reinterpret_cast<void*>(+[](const char* p, char* b, size_t l, size_t cap) -> ssize_t {
                           if (l > cap) fortify_fail();
                           return vfs::readlink(p, b, l);
                       }));
        add_if_missing("__readlinkat_chk",
                       reinterpret_cast<void*>(+[](int d, const char* p, char* b, size_t l, size_t cap) -> ssize_t {
                           if (l > cap) fortify_fail();
                           return vfs::readlinkat(d, p, b, l);
                       }));
        add_if_missing("__poll_chk",
                       reinterpret_cast<void*>(+[](struct pollfd* fds, nfds_t nfds, int tmo, size_t sz) -> int {
                           if (nfds > sz / sizeof(struct pollfd)) fortify_fail();
                           return ::poll(fds, nfds, tmo);
                       }));
        add_if_missing("__pread64_chk",
                       reinterpret_cast<void*>(+[](int fd, void* b, size_t c, off_t o, size_t bos) -> ssize_t {
                           if (c > bos) fortify_fail();
                           return ::pread(fd, b, c, o);
                       }));
        add_if_missing("__pwrite64_chk",
                       reinterpret_cast<void*>(+[](int fd, const void* b, size_t c, off_t o, size_t bos) -> ssize_t {
                           if (c > bos) fortify_fail();
                           return resource_limits::pwrite(fd, b, c, o);
                       }));
        add_if_missing("__recvfrom_chk",
                       reinterpret_cast<void*>(+[](int fd, void* b, size_t l, size_t bl, int f,
                                                   struct sockaddr* sa, socklen_t* sl) -> ssize_t {
                           if (l > bl) fortify_fail();
                           return ::recvfrom(fd, b, l, f, sa, sl);
                       }));
        add_if_missing("__sendto_chk",
                       reinterpret_cast<void*>(+[](int fd, const void* b, size_t l, size_t bl, int f,
                                                   const struct sockaddr* sa, socklen_t sl) -> ssize_t {
                           if (l > bl) fortify_fail();
                           return ::sendto(fd, b, l, f, sa, sl);
                       }));
        add_if_missing("thrd_create",
                       reinterpret_cast<void*>(+[](pthread_t* thr, int (*fn)(void*), void* arg) -> int {
                           if (!thr || !fn) return c11_threads_detail::kThrdError;
                           auto* p = new X86ThrdStart{fn, arg, dl::retain(uintptr_t(fn))};
                           int rc = ::pthread_create(thr, nullptr, &x86_thrd_trampoline, p);
                           if (rc != 0) {
                               delete p;
                               return rc == ENOMEM ? c11_threads_detail::kThrdNomem : c11_threads_detail::kThrdError;
                           }
                           return c11_threads_detail::kThrdSuccess;
                       }));
        add_if_missing("thrd_detach", reinterpret_cast<void*>(+[](pthread_t t) -> int {
            return ::pthread_detach(t) == 0 ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        }));
        add_if_missing("thrd_join", reinterpret_cast<void*>(+[](pthread_t t, int* res) -> int {
            void* raw = nullptr;
            if (::pthread_join(t, &raw) != 0) return c11_threads_detail::kThrdError;
            if (res) *res = static_cast<int>(reinterpret_cast<intptr_t>(raw));
            return c11_threads_detail::kThrdSuccess;
        }));
        add_if_missing("thrd_exit", reinterpret_cast<void*>(+[](int res) {
            callbacks::finish_native_routine();
            ::pthread_exit(reinterpret_cast<void*>(static_cast<intptr_t>(res)));
        }));
        add_if_missing("call_once", reinterpret_cast<void*>(&::pthread_once));
        add_if_missing("tss_create", reinterpret_cast<void*>(+[](pthread_key_t* key, void (*dtor)(void*)) -> int {
            int rc = ::pthread_key_create(key, dtor);
            if (!rc && dtor) dl::pin_address(uintptr_t(dtor));
            return rc == 0
                ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        }));
        add_if_missing("tss_delete", reinterpret_cast<void*>(+[](pthread_key_t key) {
            (void)::pthread_key_delete(key);
        }));
        add_if_missing("tss_get", reinterpret_cast<void*>(&::pthread_getspecific));
        add_if_missing("tss_set", reinterpret_cast<void*>(+[](pthread_key_t key, void* val) -> int {
            return ::pthread_setspecific(key, val) == 0
                ? c11_threads_detail::kThrdSuccess : c11_threads_detail::kThrdError;
        }));
        add_if_missing("mallinfo", reinterpret_cast<void*>(+[]() -> BionicMallinfo {
            BionicMallinfo m{};
            fill_bionic_mallinfo(&m);
            return m;
        }));
        add_if_missing("mallinfo2", reinterpret_cast<void*>(+[]() -> BionicMallinfo {
            BionicMallinfo m{};
            fill_bionic_mallinfo(&m);
            return m;
        }));
        add_if_missing("__fread_chk", reinterpret_cast<void*>(
            +[](void* buf, size_t size, size_t count, FILE* stream, size_t bos) -> size_t {
                return checked_fread(buf, size, count, stream, bos);
            }));
        add_if_missing("putc", reinterpret_cast<void*>(&std::fputc));
        add_if_missing("posix_fallocate", reinterpret_cast<void*>(&::posix_fallocate));
        add_if_missing("posix_fallocate64", reinterpret_cast<void*>(&::posix_fallocate));
        add_if_missing("signgam", &arm64_libm_signgam());
        static fenv_t host_fe_dfl_env = [] {
            fenv_t env{};
            ::fegetenv(&env);
            // Guarantee clean default environment (FE_TONEAREST, zero raised exceptions)
            // matching Android Bionic __fe_dfl_env regardless of prior host FP activity.
            env.__control_word = static_cast<unsigned short>((env.__control_word & ~0x0C00u) | 0x003Fu);
            env.__status_word &= ~0x003Fu;
            env.__mxcsr = (env.__mxcsr & ~(0x6000u | 0x003Fu)) | 0x1F80u;
            return env;
        }();
        add_if_missing("__fe_dfl_env", &host_fe_dfl_env);

        // NDK graphics (libEGL.so, ANativeWindow_*).
        register_ndk_egl_symbols(add_raw);
        gfx::webview::register_guest(add_raw, [](uintptr_t pc, uintptr_t state, int id, int event,
                                               const void* args) {
            reinterpret_cast<void (*)(uintptr_t, int, int, const void*)>(pc)(state, id, event, args);
        });
        register_ndk_vulkan_symbols([&](const VulkanSymbol& symbol) {
            add_raw(symbol.name, symbol.native);
        });
        register_ndk_native_window_symbols(add_raw);

        // NDK Audio (libOpenSLES.so + libaaudio.so).
        register_ndk_audio_symbols(
            add_raw, add_raw, AudioAbi::Native,
            [](void* fn) { return reinterpret_cast<uintptr_t>(fn); },
            [](uintptr_t pc, const AudioArgs& a, unsigned count) {
                if (count == 2) reinterpret_cast<void (*)(uintptr_t, uintptr_t)>(pc)(a[0], a[1]);
                else if (count == 3)
                    reinterpret_cast<void (*)(uintptr_t, uintptr_t, uint32_t)>(pc)(a[0], a[1], a[2]);
                else {
                    using Fn = uint32_t (*)(void*, void*, void*, void*, uint32_t, uint32_t,
                                            const void*, uint32_t);
                    reinterpret_cast<Fn>(pc)(reinterpret_cast<void*>(a[0]), reinterpret_cast<void*>(a[1]),
                            reinterpret_cast<void*>(a[2]), reinterpret_cast<void*>(a[3]), a[4], a[5],
                            reinterpret_cast<const void*>(a[6]), a[7]);
                }
            });
        register_ndk_aaudio_symbols(add_raw, [](aaudio::Builder** out) {
            return aaudio::create(out,
                [](uintptr_t pc, uintptr_t stream, uintptr_t user, uintptr_t data, int32_t frames) {
                    return reinterpret_cast<int32_t (*)(uintptr_t, uintptr_t, uintptr_t, int32_t)>(
                            pc)(stream, user, data, frames);
                },
                [](uintptr_t pc, uintptr_t stream, uintptr_t user, int32_t error) {
                    reinterpret_cast<void (*)(uintptr_t, uintptr_t, int32_t)>(pc)(stream, user, error);
                });
        });
    });
}

void* GuestAbi::resolve_symbol(const char* name, const char* /*version*/) const {
    if (!name || name[0] == '\0') {
        return nullptr;
    }
    auto it = g_exports.find(name);
    if (it != g_exports.end()) {
        return it->second;
    }
    if (void* gl_sym = resolve_ndk_gles_symbol(name)) {
        return gl_sym;
    }
    if (!g_host_libz) {
        ensure_host_pack_handles_locked();
    }
    if (g_host_libz) {
        if (void* z_sym = ::dlsym(g_host_libz, name)) {
            return z_sym;
        }
    }
    if (!g_host_libm) {
        static std::once_flag libm_once;
        std::call_once(libm_once, [] {
            g_host_libm = ::dlopen("libm.so.6", RTLD_LAZY | RTLD_LOCAL);
        });
    }
    if (g_host_libm) {
        if (void* m_sym = ::dlsym(g_host_libm, name)) {
            return m_sym;
        }
    }
    return nullptr;
}

void GuestAbi::run_cxa_finalize(void* dso_handle) {
    bionic_cxa_finalize(dso_handle);
}

void GuestAbi::finalize_image(const GuestModule& module) {
    finalize_entries([&](const AtExitEntry& e) {
        return module.contains_address(uintptr_t(e.dso_handle)) ||
               (!e.dso_handle && module.contains_address(uintptr_t(e.func)));
    });
}

}  // namespace artlet::guest
