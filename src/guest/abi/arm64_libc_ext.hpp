#pragma once

#include "guest/abi/arm64_libc.hpp"
#include "guest/compatibility.hpp"
#include "platform/system_properties.hpp"
#include "platform/resource_limits.hpp"
#include "platform/guest_session.hpp"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <net/if.h>
#include <search.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#ifdef __APPLE__
#include <xlocale.h>
#else
#include <sched.h>
#include <stdio_ext.h>
#include <sys/random.h>
#endif

namespace artlet::guest {

namespace libc_ext_detail {

inline int utf8_encode(uint32_t cp, char* out) {
    if (cp <= 0x7Fu) {
        out[0] = static_cast<char>(cp);
        return 1;
    }
    if (cp <= 0x7FFu) {
        out[0] = static_cast<char>(0xC0u | (cp >> 6));
        out[1] = static_cast<char>(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp <= 0xFFFFu) {
        out[0] = static_cast<char>(0xE0u | (cp >> 12));
        out[1] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = static_cast<char>(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = static_cast<char>(0xF0u | (cp >> 18));
        out[1] = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = static_cast<char>(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return -1;
}

inline int utf8_decode(const char* s, size_t n, uint32_t* cp_out) {
    if (!s || n == 0) return -2;
    const uint8_t b0 = static_cast<uint8_t>(s[0]);
    if (b0 < 0x80u) {
        *cp_out = b0;
        return b0 == 0 ? 0 : 1;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        if (n < 2) return -2;
        const uint8_t b1 = static_cast<uint8_t>(s[1]);
        if ((b1 & 0xC0u) != 0x80u) return -1;
        uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        if (cp < 0x80u) return -1;
        *cp_out = cp;
        return 2;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        if (n < 3) return -2;
        const uint8_t b1 = static_cast<uint8_t>(s[1]);
        const uint8_t b2 = static_cast<uint8_t>(s[2]);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return -1;
        uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return -1;
        *cp_out = cp;
        return 3;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        if (n < 4) return -2;
        const uint8_t b1 = static_cast<uint8_t>(s[1]);
        const uint8_t b2 = static_cast<uint8_t>(s[2]);
        const uint8_t b3 = static_cast<uint8_t>(s[3]);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return -1;
        uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return -1;
        *cp_out = cp;
        return 4;
    }
    return -1;
}

inline int b64_ntop_impl(const uint8_t* src, size_t srclength, char* target, size_t targsize) {
    static constexpr char kAlpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!target || targsize == 0) return -1;
    size_t out = 0;
    size_t i = 0;
    while (i + 2 < srclength) {
        if (out + 4 >= targsize) return -1;
        const uint32_t v = (uint32_t(src[i]) << 16) | (uint32_t(src[i + 1]) << 8) | src[i + 2];
        target[out++] = kAlpha[(v >> 18) & 0x3Fu];
        target[out++] = kAlpha[(v >> 12) & 0x3Fu];
        target[out++] = kAlpha[(v >> 6) & 0x3Fu];
        target[out++] = kAlpha[v & 0x3Fu];
        i += 3;
    }
    if (i < srclength) {
        if (out + 4 >= targsize) return -1;
        const uint32_t b0 = src[i];
        const uint32_t b1 = (i + 1 < srclength) ? src[i + 1] : 0u;
        target[out++] = kAlpha[(b0 >> 2) & 0x3Fu];
        target[out++] = kAlpha[((b0 & 0x03u) << 4) | ((b1 >> 4) & 0x0Fu)];
        target[out++] = (i + 1 < srclength) ? kAlpha[(b1 & 0x0Fu) << 2] : '=';
        target[out++] = '=';
    }
    target[out] = '\0';
    return static_cast<int>(out);
}

inline int b64_pton_impl(const char* src, uint8_t* target, size_t targsize) {
    if (!src) return -1;
    auto val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    size_t out = 0;
    int vals[4];
    int n = 0;
    bool pad = false;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(src); *p; ++p) {
        if (std::isspace(*p)) continue;
        if (*p == '=') {
            pad = true;
            vals[n++] = -2;
        } else {
            if (pad) return -1;
            int v = val(*p);
            if (v < 0) return -1;
            vals[n++] = v;
        }
        if (n == 4) {
            if (vals[0] < 0 || vals[1] < 0) return -1;
            if (target) {
                if (out >= targsize) return -1;
                target[out] = static_cast<uint8_t>((vals[0] << 2) | (vals[1] >> 4));
            }
            ++out;
            if (vals[2] >= 0) {
                if (target) {
                    if (out >= targsize) return -1;
                    target[out] = static_cast<uint8_t>(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
                }
                ++out;
                if (vals[3] >= 0) {
                    if (target) {
                        if (out >= targsize) return -1;
                        target[out] = static_cast<uint8_t>(((vals[2] & 0x03) << 6) | vals[3]);
                    }
                    ++out;
                }
            }
            n = 0;
        }
    }
    return n == 0 ? static_cast<int>(out) : -1;
}

inline std::mutex& fdsan_mu() {
    static std::mutex mu;
    return mu;
}

inline std::unordered_map<int, uint64_t>& fdsan_tags() {
    static auto* m = new std::unordered_map<int, uint64_t>();
    return *m;
}

inline std::atomic<int>& fdsan_error_level() {
    static std::atomic<int> lvl{0};  // ANDROID_FDSAN_ERROR_LEVEL_DISABLED
    return lvl;
}

inline std::atomic<uint32_t>& prop_area_serial() {
    static std::atomic<uint32_t> s{1};
    return s;
}

inline const char* bionic_nl_langinfo_impl(int item) {
    // Bionic <langinfo.h> 1-indexed item values (stable across Android API levels).
    static constexpr const char* kDays[] = {
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static constexpr const char* kAbDays[] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char* kMonths[] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"};
    static constexpr const char* kAbMonths[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (item >= 8 && item <= 14) return kDays[item - 8];
    if (item >= 15 && item <= 21) return kAbDays[item - 15];
    if (item >= 22 && item <= 33) return kMonths[item - 22];
    if (item >= 34 && item <= 45) return kAbMonths[item - 34];
    switch (item) {
        case 1: return "UTF-8";  // CODESET
        case 2: return "%a %b %e %H:%M:%S %Y";  // D_T_FMT
        case 3: return "%m/%d/%y";  // D_FMT
        case 4: return "%H:%M:%S";  // T_FMT
        case 5: return "%I:%M:%S %p";  // T_FMT_AMPM
        case 6: return "AM";  // AM_STR
        case 7: return "PM";  // PM_STR
        case 51: return ".";  // RADIXCHAR
        case 52: return "";   // THOUSEP
        case 53: return "^[yY]";  // YESEXPR
        case 54: return "^[nN]";  // NOEXPR
        default: return "";
    }
}

struct PortableHsearchTable {
    std::unordered_map<std::string, ENTRY> map;
};

}  // namespace libc_ext_detail

// Complete practical C99/C11/POSIX/Bionic libc.so extension families shared across
// Linux ARM64 Dynarmic, macOS ARM64 Rewriter, and Linux x86_64.
template<auto SetErrno, class Add>
void register_arm64_libc_ext(Add add) {
    using namespace libc_ext_detail;
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };

    // ---- 1. Integer, stdlib, PRNG, search, Base64 ----
    reg("abs", +[](int x) -> int { return std::abs(x); });
    reg("labs", +[](long x) -> long { return std::labs(x); });
    reg("llabs", +[](long long x) -> long long { return std::llabs(x); });
    reg("div", +[](int num, int den) -> uint64_t {
        auto r = std::div(num, den);
        return (static_cast<uint64_t>(static_cast<uint32_t>(r.rem)) << 32) |
               static_cast<uint32_t>(r.quot);
    });
    reg("rand_r", +[](unsigned int* seedp) -> int {
        if (!seedp) return 0;
        *seedp = *seedp * 1103515245u + 12345u;
        return static_cast<int>((*seedp >> 16) & 0x7FFFu);
    });
    reg("initstate", &::initstate);
    reg("setstate", &::setstate);
    reg("a64l", &::a64l);
    reg("l64a", &::l64a);
    reg("reallocarray", +[](void* ptr, size_t nmemb, size_t size) -> void* {
        size_t total = 0;
        if (__builtin_mul_overflow(nmemb, size, &total)) {
            SetErrno(ENOMEM);
            return nullptr;
        }
        return std::realloc(ptr, total);
    });
    reg("mallopt", +[](int, int) -> int { return 1; });
    reg("__b64_ntop", &b64_ntop_impl);
    reg("__b64_pton", &b64_pton_impl);
    reg("insque", &::insque);
    reg("remque", &::remque);
    reg("hcreate", &::hcreate);
    reg("hdestroy", &::hdestroy);
    reg("hsearch", &::hsearch);
    // Portable GNU hcreate_r/hdestroy_r/hsearch_r (uses first pointer field of hsearch_data).
    reg("hcreate_r", +[](size_t nel, void* htab) -> int {
        if (!htab) { SetErrno(EINVAL); return 0; }
        auto* tbl = new PortableHsearchTable();
        tbl->map.reserve(nel);
        *reinterpret_cast<PortableHsearchTable**>(htab) = tbl;
        return 1;
    });
    reg("hdestroy_r", +[](void* htab) {
        if (!htab) return;
        auto** slot = reinterpret_cast<PortableHsearchTable**>(htab);
        delete *slot;
        *slot = nullptr;
    });
    reg("hsearch_r", +[](char* key, void* data, int action, ENTRY** retval, void* htab) -> int {
        if (!htab || !retval || !key) { SetErrno(EINVAL); return 0; }
        auto* tbl = *reinterpret_cast<PortableHsearchTable**>(htab);
        if (!tbl) { SetErrno(EINVAL); return 0; }
        std::string k(key);
        auto it = tbl->map.find(k);
        if (it != tbl->map.end()) {
            *retval = &it->second;
            return 1;
        }
        if (action == static_cast<int>(ENTER)) {
            ENTRY item{key, data};
            auto [ins, ok] = tbl->map.emplace(std::move(k), item);
            *retval = &ins->second;
            return 1;
        }
        *retval = nullptr;
        SetErrno(ESRCH);
        return 0;
    });
    reg("getsubopt", &::getsubopt);

    // ---- 2. Byte string / memory / BSD / error strings ----
    reg("memccpy", &::memccpy);
    reg("memmem", &::memmem);
    reg("mempcpy", +[](void* d, const void* s, size_t n) -> void* {
        if (n) std::memcpy(d, s, n);
        return static_cast<unsigned char*>(d) + n;
    });
    reg("memset_explicit", +[](void* d, int c, size_t n) -> void* {
        volatile unsigned char* p = static_cast<volatile unsigned char*>(d);
        while (n--) *p++ = static_cast<unsigned char>(c);
        return d;
    });
    reg("strchrnul", +[](const char* s, int c) -> char* {
        const char ch = static_cast<char>(c);
        while (*s && *s != ch) ++s;
        return const_cast<char*>(s);
    });
    reg("swab", +[](const void* from, void* to, ssize_t n) {
        if (n < 2) return;
        const auto* s = static_cast<const uint8_t*>(from);
        auto* d = static_cast<uint8_t*>(to);
        for (ssize_t i = 0; i + 1 < n; i += 2) {
            uint8_t a = s[i], b = s[i + 1];
            d[i] = b;
            d[i + 1] = a;
        }
    });
    reg("bcopy", +[](const void* s, void* d, size_t n) { if (n) std::memmove(d, s, n); });
    reg("bzero", +[](void* d, size_t n) { if (n) std::memset(d, 0, n); });
    reg("bcmp", +[](const void* a, const void* b, size_t n) -> int { return n ? std::memcmp(a, b, n) : 0; });
    reg("index", +[](const char* s, int c) -> char* { return const_cast<char*>(std::strchr(s, c)); });
    reg("rindex", +[](const char* s, int c) -> char* { return const_cast<char*>(std::strrchr(s, c)); });

    // ---- 3. Complete <ctype.h> / <wctype.h> missing siblings ----
    reg("isascii", +[](int c) -> int { return (static_cast<unsigned>(c) & ~0x7Fu) == 0 ? 1 : 0; });
    reg("toascii", +[](int c) -> int { return c & 0x7F; });
    reg("isblank", +[](int c) -> int { return (c == ' ' || c == '\t') ? 1 : 0; });
    reg("isgraph", +[](int c) -> int { return (c >= 0x21 && c <= 0x7E) ? 1 : 0; });
    reg("wctrans", &::wctrans);
    reg("wctrans_l", +[](const char* p, locale_t l) -> wctrans_t { return ::wctrans_l(p, arm64_safe_locale(l)); });
    reg("towctrans", &::towctrans);
    reg("towctrans_l", +[](wint_t c, wctrans_t d, locale_t l) -> wint_t {
        return ::towctrans_l(c, d, arm64_safe_locale(l));
    });
    reg("isnormal", +[](double v) -> int { return std::isnormal(v) ? 1 : 0; });
    reg("isnormalf", +[](float v) -> int { return std::isnormal(v) ? 1 : 0; });
    reg("__isnormal", +[](double v) -> int { return std::isnormal(v) ? 1 : 0; });
    reg("__isnormalf", +[](float v) -> int { return std::isnormal(v) ? 1 : 0; });
    reg("_tolower", +[](int c) -> int { return std::tolower(static_cast<unsigned char>(c)); });
    reg("_toupper", +[](int c) -> int { return std::toupper(static_cast<unsigned char>(c)); });
    reg("duplocale", +[](locale_t l) -> locale_t { return ::duplocale(arm64_safe_locale(l)); });
    reg("nl_langinfo", &bionic_nl_langinfo_impl);
    reg("nl_langinfo_l", +[](int item, locale_t) -> const char* { return bionic_nl_langinfo_impl(item); });
    reg("__gnu_basename", +[](const char* path) -> const char* {
        if (!path) return "";
        const char* slash = std::strrchr(path, '/');
        return slash ? slash + 1 : path;
    });
    reg("wmempcpy", +[](wchar_t* d, const wchar_t* s, size_t n) -> wchar_t* {
        if (n) std::memcpy(d, s, n * sizeof(wchar_t));
        return d + n;
    });
    reg("htonl", +[](uint32_t x) -> uint32_t { return __builtin_bswap32(x); });
    reg("ntohl", +[](uint32_t x) -> uint32_t { return __builtin_bswap32(x); });
    reg("htons", +[](uint16_t x) -> uint16_t { return __builtin_bswap16(x); });
    reg("ntohs", +[](uint16_t x) -> uint16_t { return __builtin_bswap16(x); });
    reg("putenv", &::putenv);
    reg("setlogmask", &::setlogmask);
    reg("getloadavg", &::getloadavg);
    reg("if_nameindex", &::if_nameindex);
    reg("if_freenameindex", &::if_freenameindex);
    reg("getrandom", +[](void* buf, size_t buflen, unsigned flags) -> ssize_t {
        if (!buf && buflen > 0) { SetErrno(EFAULT); return -1; }
#ifdef __APPLE__
        (void)flags;
        arc4random_buf(buf, buflen);
        return static_cast<ssize_t>(buflen);
#else
        ssize_t rc = ::getrandom(buf, buflen, flags);
        if (rc < 0 && errno == ENOSYS) {
            for (size_t i = 0; i < buflen; ++i)
                static_cast<uint8_t*>(buf)[i] = static_cast<uint8_t>(std::rand() & 0xFF);
            return static_cast<ssize_t>(buflen);
        }
        return rc;
#endif
    });
    reg("getentropy", +[](void* buf, size_t buflen) -> int {
        if (!buf || buflen > 256) { SetErrno(EIO); return -1; }
#ifdef __APPLE__
        arc4random_buf(buf, buflen);
        return 0;
#else
        return ::getentropy(buf, buflen);
#endif
    });
    reg("posix_madvise", +[](void* addr, size_t len, int advice) -> int {
        int hadvice = MADV_NORMAL;
        switch (advice) {
            case 0: hadvice = MADV_NORMAL; break;
            case 1: hadvice = MADV_RANDOM; break;
            case 2: hadvice = MADV_SEQUENTIAL; break;
            case 3: hadvice = MADV_WILLNEED; break;
            case 4: hadvice = MADV_DONTNEED; break;
            default: return EINVAL;
        }
        return ::madvise(addr, len, hadvice) == 0 ? 0 : errno;
    });
    reg("readv", &session::readv);
    reg("process_vm_readv", +[](pid_t pid, const iovec* local, size_t lc,
                                const iovec* remote, size_t rc, unsigned long flags) -> ssize_t {
        const auto n = session::read_selfv(pid, local, lc, remote, rc, flags);
        if (n < 0) SetErrno(errno);
        return n;
    });
    auto preadv_impl = +[](int fd, const struct iovec* iov, int iovcnt, off_t off) -> ssize_t {
        return ::preadv(fd, iov, iovcnt, off);
    };
    auto pwritev_impl = +[](int fd, const struct iovec* iov, int iovcnt, off_t off) -> ssize_t {
        return ::pwritev(fd, iov, iovcnt, off);
    };
    reg("preadv", preadv_impl);
    reg("preadv64", preadv_impl);
    reg("pwritev", pwritev_impl);
    reg("pwritev64", pwritev_impl);
    auto preadv2_impl = +[](int fd, const struct iovec* iov, int iovcnt, off_t off, int) -> ssize_t {
        return off == -1 ? ::readv(fd, iov, iovcnt) : ::preadv(fd, iov, iovcnt, off);
    };
    auto pwritev2_impl = +[](int fd, const struct iovec* iov, int iovcnt, off_t off, int) -> ssize_t {
        return off == -1 ? ::writev(fd, iov, iovcnt) : ::pwritev(fd, iov, iovcnt, off);
    };
    reg("preadv2", preadv2_impl);
    reg("preadv64v2", preadv2_impl);
    reg("pwritev2", pwritev2_impl);
    reg("pwritev64v2", pwritev2_impl);
    reg("dup3", +[](int oldfd, int newfd, int flags) -> int {
        if (oldfd == newfd) { SetErrno(EINVAL); return -1; }
        int rc = resource_limits::duplicate_to(oldfd, newfd);
        if (rc >= 0 && (flags & 0x80000)) ::fcntl(rc, F_SETFD, FD_CLOEXEC);
        return rc;
    });
    reg("copy_file_range", +[](int fd_in, off_t* off_in, int fd_out, off_t* off_out,
                               size_t len, unsigned /*flags*/) -> ssize_t {
        uint8_t buf[16384];
        ssize_t total = 0;
        off_t cur_in = off_in ? *off_in : 0;
        off_t cur_out = off_out ? *off_out : 0;
        while (len > 0) {
            const size_t chunk = len < sizeof(buf) ? len : sizeof(buf);
            const ssize_t rd = off_in ? ::pread(fd_in, buf, chunk, cur_in) : ::read(fd_in, buf, chunk);
            if (rd < 0) return total > 0 ? total : -1;
            if (rd == 0) break;
            size_t done = 0;
            while (done < static_cast<size_t>(rd)) {
                const ssize_t wr = off_out
                    ? resource_limits::pwrite(fd_out, buf + done, static_cast<size_t>(rd) - done, cur_out)
                    : resource_limits::write(fd_out, buf + done, static_cast<size_t>(rd) - done);
                if (wr < 0) {
                    if (off_in) *off_in = cur_in;
                    if (off_out) *off_out = cur_out;
                    return total > 0 ? total : -1;
                }
                done += static_cast<size_t>(wr);
                cur_in += wr;
                cur_out += wr;
                total += wr;
            }
            len -= static_cast<size_t>(rd);
        }
        if (off_in) *off_in = cur_in;
        if (off_out) *off_out = cur_out;
        return total;
    });
    reg("tmpfile64", &::tmpfile);
    reg("tmpnam", +[](char* s) -> char* {
        static thread_local char buf[64];
        static std::atomic<uint64_t> seq{1};
        char* out = s ? s : buf;
        std::snprintf(out, 64, "/tmp/artlet-tmp-%d-%llu",
                      static_cast<int>(::getpid()),
                      static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));
        return out;
    });

    // ---- 4. Complete <wchar.h> & <uchar.h> family ----
    reg("wcscmp", +[](const wchar_t* a, const wchar_t* b) -> int { return std::wcscmp(a, b); });
    reg("wcsncmp", +[](const wchar_t* a, const wchar_t* b, size_t n) -> int { return std::wcsncmp(a, b, n); });
    reg("wcscpy", +[](wchar_t* d, const wchar_t* s) -> wchar_t* { return std::wcscpy(d, s); });
    reg("wcsncpy", +[](wchar_t* d, const wchar_t* s, size_t n) -> wchar_t* { return std::wcsncpy(d, s, n); });
    reg("wcscat", +[](wchar_t* d, const wchar_t* s) -> wchar_t* { return std::wcscat(d, s); });
    reg("wcsncat", +[](wchar_t* d, const wchar_t* s, size_t n) -> wchar_t* { return std::wcsncat(d, s, n); });
    reg("wcscspn", +[](const wchar_t* s, const wchar_t* rej) -> size_t { return std::wcscspn(s, rej); });
    reg("wcsspn", +[](const wchar_t* s, const wchar_t* acc) -> size_t { return std::wcsspn(s, acc); });
    reg("wcspbrk", +[](const wchar_t* s, const wchar_t* acc) -> wchar_t* {
        return const_cast<wchar_t*>(std::wcspbrk(s, acc));
    });
    reg("wcsrchr", +[](const wchar_t* s, wchar_t c) -> wchar_t* {
        return const_cast<wchar_t*>(std::wcsrchr(s, c));
    });
    reg("wcsstr", +[](const wchar_t* h, const wchar_t* n) -> wchar_t* {
        return const_cast<wchar_t*>(std::wcsstr(h, n));
    });
    reg("wcstok", +[](wchar_t* s, const wchar_t* d, wchar_t** ptr) -> wchar_t* { return std::wcstok(s, d, ptr); });
    reg("wcsnlen", +[](const wchar_t* s, size_t maxlen) -> size_t {
        size_t i = 0;
        while (i < maxlen && s[i] != 0) ++i;
        return i;
    });
    reg("wcsdup", +[](const wchar_t* s) -> wchar_t* {
        if (!s) return nullptr;
        const size_t n = std::wcslen(s) + 1;
        auto* out = static_cast<wchar_t*>(std::malloc(n * sizeof(wchar_t)));
        if (out) std::memcpy(out, s, n * sizeof(wchar_t));
        return out;
    });
    reg("wcpcpy", +[](wchar_t* d, const wchar_t* s) -> wchar_t* {
        const size_t n = std::wcslen(s);
        std::memcpy(d, s, (n + 1) * sizeof(wchar_t));
        return d + n;
    });
    reg("wcpncpy", +[](wchar_t* d, const wchar_t* s, size_t n) -> wchar_t* {
        size_t i = 0;
        while (i < n && s[i] != 0) { d[i] = s[i]; ++i; }
        wchar_t* end = d + i;
        while (i < n) d[i++] = 0;
        return end;
    });
    reg("wcslcpy", +[](wchar_t* d, const wchar_t* s, size_t sz) -> size_t {
        const size_t len = std::wcslen(s);
        if (sz > 0) {
            const size_t c = len < sz ? len : sz - 1;
            std::memcpy(d, s, c * sizeof(wchar_t));
            d[c] = 0;
        }
        return len;
    });
    reg("wcslcat", +[](wchar_t* d, const wchar_t* s, size_t sz) -> size_t {
        size_t dlen = 0;
        while (dlen < sz && d[dlen] != 0) ++dlen;
        const size_t slen = std::wcslen(s);
        if (dlen < sz) {
            const size_t rem = sz - dlen - 1;
            const size_t c = slen < rem ? slen : rem;
            std::memcpy(d + dlen, s, c * sizeof(wchar_t));
            d[dlen + c] = 0;
        }
        return dlen + slen;
    });
    reg("wcscasecmp", +[](const wchar_t* a, const wchar_t* b) -> int {
        for (; *a || *b; ++a, ++b) {
            const wint_t ca = std::towlower(*a), cb = std::towlower(*b);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        return 0;
    });
    reg("wcsncasecmp", +[](const wchar_t* a, const wchar_t* b, size_t n) -> int {
        for (size_t i = 0; i < n && (*a || *b); ++i, ++a, ++b) {
            const wint_t ca = std::towlower(*a), cb = std::towlower(*b);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        return 0;
    });
    reg("wcscasecmp_l", +[](const wchar_t* a, const wchar_t* b, locale_t l) -> int {
        locale_t sl = arm64_safe_locale(l);
        for (; *a || *b; ++a, ++b) {
            const wint_t ca = ::towlower_l(*a, sl), cb = ::towlower_l(*b, sl);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        return 0;
    });
    reg("wcsncasecmp_l", +[](const wchar_t* a, const wchar_t* b, size_t n, locale_t l) -> int {
        locale_t sl = arm64_safe_locale(l);
        for (size_t i = 0; i < n && (*a || *b); ++i, ++a, ++b) {
            const wint_t ca = ::towlower_l(*a, sl), cb = ::towlower_l(*b, sl);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        return 0;
    });
    reg("wcstoimax", &::wcstoimax);
    reg("wcstoumax", &::wcstoumax);
    reg("wcstod_l", +[](const wchar_t* s, wchar_t** e, locale_t l) -> double {
        return ::wcstod_l(s, e, arm64_safe_locale(l));
    });
    reg("wcstof_l", +[](const wchar_t* s, wchar_t** e, locale_t l) -> float {
        return ::wcstof_l(s, e, arm64_safe_locale(l));
    });
    reg("wcstol_l", +[](const wchar_t* s, wchar_t** e, int b, locale_t l) -> long {
        return ::wcstol_l(s, e, b, arm64_safe_locale(l));
    });
    reg("wcstoll_l", +[](const wchar_t* s, wchar_t** e, int b, locale_t l) -> long long {
        return ::wcstoll_l(s, e, b, arm64_safe_locale(l));
    });
    reg("wcstoul_l", +[](const wchar_t* s, wchar_t** e, int b, locale_t l) -> unsigned long {
        return ::wcstoul_l(s, e, b, arm64_safe_locale(l));
    });
    reg("wcstoull_l", +[](const wchar_t* s, wchar_t** e, int b, locale_t l) -> unsigned long long {
        return ::wcstoull_l(s, e, b, arm64_safe_locale(l));
    });
    reg("wcsftime_l", +[](wchar_t* s, size_t m, const wchar_t* f, const struct tm* t, locale_t) -> size_t {
        return std::wcsftime(s, m, f, t);
    });
    reg("wcsrtombs_l", +[](char* d, const wchar_t** s, size_t n, void* ps, locale_t) -> size_t {
        return arm64_wcsrtombs(d, s, n, ps);
    });
    reg("mbsrtowcs_l", +[](wchar_t* d, const char** s, size_t n, void*, locale_t) -> size_t {
        std::mbstate_t st{};
        return std::mbsrtowcs(d, s, n, &st);
    });
    reg("wcstombs", &std::wcstombs);
    reg("mbstowcs", &std::mbstowcs);
    reg("wctomb", &std::wctomb);
    reg("mblen", &std::mblen);
    reg("mbsinit", +[](const void* ps) -> int {
        if (!ps) return 1;
        uint64_t v = 0;
        std::memcpy(&v, ps, sizeof(v));
        return v == 0 ? 1 : 0;
    });
    reg("wcwidth", &::wcwidth);
    reg("wcswidth", &::wcswidth);
    reg("c32rtomb", +[](char* s, uint32_t c32, void*) -> size_t {
        if (!s) return 1;
        int n = utf8_encode(c32, s);
        if (n < 0) { SetErrno(84); return static_cast<size_t>(-1); }  // Linux EILSEQ
        return static_cast<size_t>(n);
    });
    reg("c16rtomb", +[](char* s, uint16_t c16, void*) -> size_t {
        if (!s) return 1;
        int n = utf8_encode(c16, s);
        if (n < 0) { SetErrno(84); return static_cast<size_t>(-1); }
        return static_cast<size_t>(n);
    });
    reg("mbrtoc32", +[](uint32_t* pc32, const char* s, size_t n, void*) -> size_t {
        if (!s) return 0;
        uint32_t cp = 0;
        int rc = utf8_decode(s, n, &cp);
        if (rc == -2) return static_cast<size_t>(-2);
        if (rc == -1) { SetErrno(84); return static_cast<size_t>(-1); }
        if (pc32) *pc32 = cp;
        return static_cast<size_t>(rc);
    });
    reg("mbrtoc16", +[](uint16_t* pc16, const char* s, size_t n, void*) -> size_t {
        if (!s) return 0;
        uint32_t cp = 0;
        int rc = utf8_decode(s, n, &cp);
        if (rc == -2) return static_cast<size_t>(-2);
        if (rc == -1) { SetErrno(84); return static_cast<size_t>(-1); }
        if (pc16) *pc16 = static_cast<uint16_t>(cp <= 0xFFFFu ? cp : 0xFFFDu);
        return static_cast<size_t>(rc);
    });

    // ---- 5. Complete <time.h> missing siblings ----
    reg("asctime", &::asctime);
    reg("asctime_r", &::asctime_r);
    reg("timelocal", &::mktime);
    reg("strptime_l", +[](const char* s, const char* fmt, struct tm* tm, locale_t) -> char* {
        return ::strptime(s, fmt, tm);
    });
    reg("timespec_get", +[](struct timespec* ts, int base) -> int {
        if (base != 1 || !ts) return 0;  // TIME_UTC == 1
        return ::clock_gettime(CLOCK_REALTIME, ts) == 0 ? base : 0;
    });
    reg("timespec_getres", +[](struct timespec* ts, int base) -> int {
        if (base != 1) return 0;
        return (!ts || ::clock_getres(CLOCK_REALTIME, ts) == 0) ? base : 0;
    });

    // ---- 6. Shared FORTIFY siblings ----
    reg("__mempcpy_chk", +[](void* d, const void* s, size_t n, size_t cap) -> void* {
        if (n > cap) fortify_fail();
        if (n) std::memcpy(d, s, n);
        return static_cast<unsigned char*>(d) + n;
    });
    reg("__memrchr_chk", +[](const void* s, int c, size_t n, size_t cap) -> void* {
        if (n > cap) fortify_fail();
        const auto* p = static_cast<const unsigned char*>(s);
        const uint8_t target = static_cast<uint8_t>(c);
        for (size_t i = n; i > 0; --i) {
            if (p[i - 1] == target) return const_cast<unsigned char*>(p + i - 1);
        }
        return nullptr;
    });
    reg("__stpncpy_chk2", +[](char* d, const char* s, size_t n, size_t dcap, size_t scap) -> char* {
        if (n > dcap || (scap < n && strnlen(s, scap) == scap)) fortify_fail();
        const size_t len = strnlen(s, n);
        if (len) std::memcpy(d, s, len);
        if (len < n) std::memset(d + len, 0, n - len);
        return d + len;
    });
    reg("__strlcat_chk", +[](char* d, const char* s, size_t sz, size_t cap) -> size_t {
        if (sz > cap) fortify_fail();
        const size_t dlen = strnlen(d, sz);
        const size_t slen = std::strlen(s);
        if (dlen < sz) {
            const size_t rem = sz - dlen - 1;
            const size_t c = slen < rem ? slen : rem;
            if (c) std::memcpy(d + dlen, s, c);
            d[dlen + c] = '\0';
        }
        return dlen + slen;
    });
    reg("__umask_chk", +[](mode_t mode) -> mode_t {
        if ((mode & ~static_cast<mode_t>(0777)) != 0) fortify_fail();
        return ::umask(mode);
    });
    reg("umask", &::umask);

    // ---- 7. Complete Android Bionic fdsan / crash_detail / system_property extensions ----
    reg("android_fdsan_create_owner_tag", +[](uint32_t type, uint64_t tag) -> uint64_t {
        if (tag == 0) return 0;
        const uint64_t shifted = static_cast<uint64_t>(type & 0xFFu) << 56;
        return shifted | (tag & 0x00FFFFFFFFFFFFFFull);
    });
    reg("android_fdsan_exchange_owner_tag", +[](int fd, uint64_t /*expected*/, uint64_t new_tag) {
        std::lock_guard<std::mutex> lock(fdsan_mu());
        if (new_tag == 0) fdsan_tags().erase(fd);
        else fdsan_tags()[fd] = new_tag;
    });
    reg("android_fdsan_close_with_tag", +[](int fd, uint64_t /*tag*/) -> int {
        {
            std::lock_guard<std::mutex> lock(fdsan_mu());
            fdsan_tags().erase(fd);
        }
        return ::close(fd);
    });
    reg("android_fdsan_get_owner_tag", +[](int fd) -> uint64_t {
        std::lock_guard<std::mutex> lock(fdsan_mu());
        auto it = fdsan_tags().find(fd);
        return it != fdsan_tags().end() ? it->second : 0;
    });
    reg("android_fdsan_get_tag_type", +[](uint64_t tag) -> const char* {
        switch ((tag >> 56) & 0xFFu) {
            case 0: return "unowned";
            case 1: return "FILE*";
            case 2: return "DIR*";
            case 3: return "unique_fd";
            case 4: return "sqlite";
            case 5: return "java.io.FileInputStream";
            case 6: return "java.io.FileOutputStream";
            case 7: return "java.io.RandomAccessFile";
            case 8: return "android.os.ParcelFileDescriptor";
            default: return "generic";
        }
    });
    reg("android_fdsan_get_tag_value", +[](uint64_t tag) -> uint64_t {
        return tag & 0x00FFFFFFFFFFFFFFull;
    });
    reg("android_fdsan_get_error_level", +[]() -> int {
        return fdsan_error_level().load(std::memory_order_relaxed);
    });
    reg("android_fdsan_set_error_level", +[](int new_level) -> int {
        return fdsan_error_level().exchange(new_level, std::memory_order_relaxed);
    });
    reg("android_crash_detail_register", +[](const void*, size_t, const void*, size_t) -> void* {
        static int dummy_handle = 1;
        return &dummy_handle;
    });
    reg("android_crash_detail_unregister", +[](void*) {});
    reg("android_crash_detail_replace_name", +[](void*, const void*, size_t) {});
    reg("android_crash_detail_replace_data", +[](void*, const void*, size_t) {});
    reg("android_reset_stack_guards", +[]() {});

    reg("__system_property_area_serial", +[]() -> uint32_t {
        return prop_area_serial().load(std::memory_order_acquire);
    });
    reg("__system_property_serial", +[](const Arm64PropInfo*) -> uint32_t {
        return prop_area_serial().load(std::memory_order_acquire);
    });
    reg("__system_property_set", +[](const char* key, const char* value) -> int {
        if (!key || !value) return -1;
        artlet::platform::set_system_property(key, value);
        prop_area_serial().fetch_add(1, std::memory_order_release);
        return 0;
    });
    reg("__system_property_find_nth", +[](unsigned) -> const Arm64PropInfo* { return nullptr; });
    reg("__system_property_wait",
        +[](const Arm64PropInfo*, uint32_t, uint32_t* new_serial, const struct timespec*) -> bool {
            if (new_serial) *new_serial = prop_area_serial().load(std::memory_order_acquire);
            return false;
        });
    reg("__system_property_wait_any", +[](uint32_t) -> uint32_t {
        return prop_area_serial().load(std::memory_order_acquire);
    });

    // ---- 8. Practical portable filesystem / temp / sync helpers ----
    reg("mkdtemp", &::mkdtemp);
    reg("mkstemp64", &::mkstemp);
    reg("mkstemps", &::mkstemps);
    reg("mkstemps64", &::mkstemps);
    reg("mkostemp", +[](char* tmpl, int flags) -> int {
        const int fd = ::mkstemp(tmpl);
        if (fd >= 0 && (flags & 0x80000)) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        return fd;
    });
    reg("mkostemp64", +[](char* tmpl, int flags) -> int {
        const int fd = ::mkstemp(tmpl);
        if (fd >= 0 && (flags & 0x80000)) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        return fd;
    });
    reg("mkostemps", +[](char* tmpl, int suffixlen, int flags) -> int {
        const int fd = ::mkstemps(tmpl, suffixlen);
        if (fd >= 0 && (flags & 0x80000)) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        return fd;
    });
    reg("mkostemps64", +[](char* tmpl, int suffixlen, int flags) -> int {
        const int fd = ::mkstemps(tmpl, suffixlen);
        if (fd >= 0 && (flags & 0x80000)) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        return fd;
    });
    reg("lockf", &::lockf);
    reg("lockf64", &::lockf);
    reg("posix_fadvise", +[](int, off_t, off_t, int) -> int { return 0; });
    reg("posix_fadvise64", +[](int, off_t, off_t, int) -> int { return 0; });
    reg("readahead", +[](int, off_t, size_t) -> ssize_t { return 0; });
    reg("sync", +[]() {});
    reg("syncfs", +[](int) -> int { return 0; });
    reg("sync_file_range", +[](int, off_t, off_t, unsigned) -> int { return 0; });
    reg("seekdir", &::seekdir);
    reg("telldir", &::telldir);
    reg("fmemopen", &::fmemopen);
    reg("open_memstream", &::open_memstream);
}

// Complete practical stdio_ext / unlocked / getline / getdelim family parameterized by
// backend FILE* unwrapper (`host_file` on Linux Dynarmic, `stream` on macOS Rewriter).
template<auto UnwrapFile, class Add>
void register_arm64_stdio_ext(Add add) {
    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };

    reg("getline", +[](char** lineptr, size_t* n, FILE* f) -> ssize_t {
        return ::getline(lineptr, n, UnwrapFile(f));
    });
    reg("getdelim", +[](char** lineptr, size_t* n, int delim, FILE* f) -> ssize_t {
        return ::getdelim(lineptr, n, delim, UnwrapFile(f));
    });
    reg("flockfile", +[](FILE* f) { ::flockfile(UnwrapFile(f)); });
    reg("funlockfile", +[](FILE* f) { ::funlockfile(UnwrapFile(f)); });
    reg("ftrylockfile", +[](FILE* f) -> int { return ::ftrylockfile(UnwrapFile(f)); });
    reg("clearerr_unlocked", +[](FILE* f) { std::clearerr(UnwrapFile(f)); });
    reg("feof_unlocked", +[](FILE* f) -> int { return std::feof(UnwrapFile(f)); });
    reg("ferror_unlocked", +[](FILE* f) -> int { return std::ferror(UnwrapFile(f)); });
    reg("fgetc_unlocked", +[](FILE* f) -> int { return std::fgetc(UnwrapFile(f)); });
    reg("getc_unlocked", +[](FILE* f) -> int { return std::fgetc(UnwrapFile(f)); });
    reg("getchar_unlocked", +[]() -> int { return std::getchar(); });
    reg("__fgets_chk", +[](char* dst, int n, FILE* f, size_t cap) {
        return checked_fgets(dst, n, UnwrapFile(f), cap);
    });
    reg("fgets_unlocked", +[](char* s, int n, FILE* f) -> char* { return std::fgets(s, n, UnwrapFile(f)); });
    reg("fputc_unlocked", +[](int c, FILE* f) -> int { return std::fputc(c, UnwrapFile(f)); });
    reg("putc_unlocked", +[](int c, FILE* f) -> int { return std::fputc(c, UnwrapFile(f)); });
    reg("putchar_unlocked", +[](int c) -> int { return std::putchar(c); });
    reg("fputs_unlocked", +[](const char* s, FILE* f) -> int { return std::fputs(s, UnwrapFile(f)); });
    reg("fread_unlocked", +[](void* p, size_t s, size_t n, FILE* f) -> size_t {
        return std::fread(p, s, n, UnwrapFile(f));
    });
    reg("fwrite_unlocked", +[](const void* p, size_t s, size_t n, FILE* f) -> size_t {
        return std::fwrite(p, s, n, UnwrapFile(f));
    });
    auto purge_fn = +[](FILE* f) -> int {
        FILE* hf = UnwrapFile(f);
#ifdef __APPLE__
        return ::fpurge(hf);
#else
        ::__fpurge(hf);
        return 0;
#endif
    };
    reg("fpurge", purge_fn);
    reg("__fpurge", purge_fn);
    reg("__fbufsize", +[](FILE* f) -> size_t {
#ifdef __APPLE__
        (void)f;
        return BUFSIZ;
#else
        return ::__fbufsize(UnwrapFile(f));
#endif
    });
    reg("__flbf", +[](FILE* f) -> int {
#ifdef __APPLE__
        (void)f;
        return 0;
#else
        return ::__flbf(UnwrapFile(f));
#endif
    });
    reg("__fpending", +[](FILE* f) -> size_t {
#ifdef __APPLE__
        (void)f;
        return 0;
#else
        return ::__fpending(UnwrapFile(f));
#endif
    });
    reg("__freadable", +[](FILE* f) -> int {
#ifdef __APPLE__
        return UnwrapFile(f) ? 1 : 0;
#else
        return ::__freadable(UnwrapFile(f));
#endif
    });
    reg("__fwritable", +[](FILE* f) -> int {
#ifdef __APPLE__
        return UnwrapFile(f) ? 1 : 0;
#else
        return ::__fwritable(UnwrapFile(f));
#endif
    });
    reg("__freading", +[](FILE* f) -> int {
#ifdef __APPLE__
        (void)f;
        return 0;
#else
        return ::__freading(UnwrapFile(f));
#endif
    });
    reg("__fwriting", +[](FILE* f) -> int {
#ifdef __APPLE__
        (void)f;
        return 0;
#else
        return ::__fwriting(UnwrapFile(f));
#endif
    });
    reg("__fsetlocking", +[](FILE*, int type) -> int { return type ? type : 1; });
    reg("__fseterr", +[](FILE* f) { (void)UnwrapFile(f); });
    reg("malloc_info", +[](int, FILE* fp) -> int {
        if (fp) std::fputs("<malloc version=\"1\"></malloc>\n", UnwrapFile(fp));
        return 0;
    });
    reg("getchar", +[]() -> int { return std::getchar(); });
    reg("setbuffer", +[](FILE* f, char* buf, size_t sz) {
        std::setvbuf(UnwrapFile(f), buf, buf ? _IOFBF : _IONBF, sz);
    });
    reg("setlinebuf", +[](FILE* f) { std::setvbuf(UnwrapFile(f), nullptr, _IOLBF, 0); });
    reg("fseeko64", +[](FILE* f, off_t off, int whence) -> int { return ::fseeko(UnwrapFile(f), off, whence); });
    reg("ftello64", +[](FILE* f) -> off_t { return ::ftello(UnwrapFile(f)); });
    // Bionic LP64 fpos_t / fpos64_t is 8-byte off_t (vs glibc's 16-byte struct).
    auto fgetpos_impl = +[](FILE* f, int64_t* pos) -> int {
        if (!pos) return -1;
        off_t o = ::ftello(UnwrapFile(f));
        if (o < 0) return -1;
        *pos = static_cast<int64_t>(o);
        return 0;
    };
    auto fsetpos_impl = +[](FILE* f, const int64_t* pos) -> int {
        if (!pos) return -1;
        return ::fseeko(UnwrapFile(f), static_cast<off_t>(*pos), SEEK_SET);
    };
    reg("fgetpos", fgetpos_impl);
    reg("fgetpos64", fgetpos_impl);
    reg("fsetpos", fsetpos_impl);
    reg("fsetpos64", fsetpos_impl);
    auto freopen_impl = +[](const char* path, const char* mode, FILE* f) -> FILE* {
        return std::freopen(path, mode, UnwrapFile(f));
    };
    reg("freopen", freopen_impl);
    reg("freopen64", freopen_impl);
    reg("__freadahead", +[](FILE*) -> size_t { return 0; });
}

// Unified unprivileged-Android container boundary degrades shared identically across
// Linux ARM64 Dynarmic and macOS ARM64 Rewriter (matching real Android untrusted_app
// SELinux/seccomp EPERM/ENOSYS restrictions without breaking .so loading).
template<auto SetErrno, class Add>
void register_arm64_container_degrades(Add add) {
#define BIONIC_FALLBACK(kind, name) \
    add(#name, reinterpret_cast<void*>(+[] { \
        return compat::fallback<SetErrno, compat::Fallback::kind>(#name); \
    }))
    BIONIC_FALLBACK(Denied, mount);
    BIONIC_FALLBACK(Denied, umount);
    BIONIC_FALLBACK(Denied, umount2);
    BIONIC_FALLBACK(Denied, reboot);
    BIONIC_FALLBACK(Denied, swapon);
    BIONIC_FALLBACK(Denied, swapoff);
    BIONIC_FALLBACK(Denied, chroot);
    BIONIC_FALLBACK(Denied, acct);
    BIONIC_FALLBACK(Denied, adjtimex);
    BIONIC_FALLBACK(Denied, clock_adjtime);
    BIONIC_FALLBACK(Denied, clock_settime);
    BIONIC_FALLBACK(Denied, settimeofday);
    BIONIC_FALLBACK(Denied, capget);
    BIONIC_FALLBACK(Denied, capset);
    BIONIC_FALLBACK(Denied, init_module);
    BIONIC_FALLBACK(Denied, delete_module);
    BIONIC_FALLBACK(Denied, klogctl);
    BIONIC_FALLBACK(Denied, personality);
    BIONIC_FALLBACK(Denied, quotactl);
    BIONIC_FALLBACK(Denied, setdomainname);
    BIONIC_FALLBACK(Denied, sethostname);
    BIONIC_FALLBACK(Denied, setfsgid);
    BIONIC_FALLBACK(Denied, setfsuid);
    BIONIC_FALLBACK(Denied, setns);
    BIONIC_FALLBACK(Denied, unshare);
    BIONIC_FALLBACK(Denied, vhangup);
    BIONIC_FALLBACK(Denied, mlock2);
    BIONIC_FALLBACK(Unsupported, _Fork);
    BIONIC_FALLBACK(Unsupported, tgkill);
    BIONIC_FALLBACK(Unsupported, ptrace);
    BIONIC_FALLBACK(Unsupported, daemon);
    BIONIC_FALLBACK(Unsupported, forkpty);
    BIONIC_FALLBACK(Unsupported, process_vm_writev);
    BIONIC_FALLBACK(Unsupported, pidfd_open);
    BIONIC_FALLBACK(Unsupported, pidfd_send_signal);
    BIONIC_FALLBACK(Unsupported, pidfd_getfd);
    BIONIC_FALLBACK(Unsupported, close_range);
    BIONIC_FALLBACK(Unsupported, brk);
    BIONIC_FALLBACK(Unsupported, sbrk);
    BIONIC_FALLBACK(Default, posix_spawnattr_init);
    BIONIC_FALLBACK(Default, posix_spawnattr_destroy);
    BIONIC_FALLBACK(Default, posix_spawnattr_getflags);
    BIONIC_FALLBACK(Default, posix_spawnattr_setflags);
    BIONIC_FALLBACK(Default, posix_spawnattr_getpgroup);
    BIONIC_FALLBACK(Default, posix_spawnattr_setpgroup);
    BIONIC_FALLBACK(Default, posix_spawnattr_getschedparam);
    BIONIC_FALLBACK(Default, posix_spawnattr_setschedparam);
    BIONIC_FALLBACK(Default, posix_spawnattr_getschedpolicy);
    BIONIC_FALLBACK(Default, posix_spawnattr_setschedpolicy);
    BIONIC_FALLBACK(Default, posix_spawnattr_getsigdefault);
    BIONIC_FALLBACK(Default, posix_spawnattr_setsigdefault);
    BIONIC_FALLBACK(Default, posix_spawnattr_getsigdefault64);
    BIONIC_FALLBACK(Default, posix_spawnattr_setsigdefault64);
    BIONIC_FALLBACK(Default, posix_spawnattr_getsigmask);
    BIONIC_FALLBACK(Default, posix_spawnattr_setsigmask);
    BIONIC_FALLBACK(Default, posix_spawnattr_getsigmask64);
    BIONIC_FALLBACK(Default, posix_spawnattr_setsigmask64);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_init);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_destroy);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_addopen);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_addclose);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_adddup2);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_addchdir_np);
    BIONIC_FALLBACK(Default, posix_spawn_file_actions_addfchdir_np);
    BIONIC_FALLBACK(Spawn, posix_spawn);
    BIONIC_FALLBACK(Spawn, posix_spawnp);
    BIONIC_FALLBACK(NoOp, siginterrupt);
    BIONIC_FALLBACK(Unsupported, sigqueue);
    BIONIC_FALLBACK(NoOp, sigblock);
    BIONIC_FALLBACK(NoOp, sigsetmask);
    BIONIC_FALLBACK(NoOp, sighold);
    BIONIC_FALLBACK(NoOp, sigrelse);
    BIONIC_FALLBACK(NoOp, sigignore);
    BIONIC_FALLBACK(Unsupported, sigpause);
    BIONIC_FALLBACK(NoOp, sigset);
    BIONIC_FALLBACK(Unsupported, signalfd);
    BIONIC_FALLBACK(Unsupported, signalfd64);
#undef BIONIC_FALLBACK
}

}  // namespace artlet::guest
