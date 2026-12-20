#include "guest/abi/bionic_stdio.hpp"

#include "guest/libdl.hpp"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>

namespace artlet::guest::streams {
namespace {
// Android LP64 funopen and funopen64 share the same signed 64-bit seek ABI.
// Pin each callback's owner independently until the host calls close.
struct Callback {
    uintptr_t pc;
    dl::Lease owner;
    explicit Callback(uintptr_t address) : pc(address), owner(pc ? dl::retain(pc) : dl::Lease{}) {}
};
struct Cookie {
    Invoke invoke;
    uintptr_t guest;
    Callback read, write, seek, close;

    int transfer(bool writing, void* buffer, int count) {
        const auto pc = writing ? write.pc : read.pc;
        int n;
        if (invoke)
            n = int(invoke(pc, guest, uintptr_t(buffer), count));
        else if (writing)
            n = reinterpret_cast<int (*)(void*, const char*, int)>(pc)(
                reinterpret_cast<void*>(guest), static_cast<const char*>(buffer), count);
        else
            n = reinterpret_cast<int (*)(void*, char*, int)>(pc)(reinterpret_cast<void*>(guest),
                                                                 static_cast<char*>(buffer), count);
        if (n > count) {
            errno = EIO;
            return -1;
        }
        return n;
    }

    int64_t reposition(int64_t offset, int whence) {
        if (invoke) return int64_t(invoke(seek.pc, guest, uint64_t(offset), whence));
        return reinterpret_cast<int64_t (*)(void*, int64_t, int)>(seek.pc)(
            reinterpret_cast<void*>(guest), offset, whence);
    }

    static int finish(void* ptr) {
        std::unique_ptr<Cookie> self(static_cast<Cookie*>(ptr));
        if (!self->close.pc) return 0;
        if (self->invoke) return int(self->invoke(self->close.pc, self->guest, 0, 0));
        return reinterpret_cast<int (*)(void*)>(self->close.pc)(
            reinterpret_cast<void*>(self->guest));
    }
};

struct Line {
    char* data = nullptr;
    size_t capacity = 0;
    ~Line() { std::free(data); }
};
std::mutex lines_mutex;
std::unordered_map<FILE*, Line> lines;
}  // namespace

// ART can start in the single-byte C locale. Only change the calling
// thread, and keep the guest's locale selection intact after the call.
ScopedEncoding::ScopedEncoding() {
    if (MB_CUR_MAX != 1) return;
    static locale_t utf8 = ::newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    if (utf8) previous = ::uselocale(utf8);
}
ScopedEncoding::~ScopedEncoding() {
    if (previous) ::uselocale(previous);
}

FILE* open_callbacks(Invoke invoke,
                     uintptr_t guest,
                     uintptr_t read,
                     uintptr_t write,
                     uintptr_t seek,
                     uintptr_t close) {
    if (!read && !write) {
        errno = EINVAL;
        return nullptr;
    }
    std::unique_ptr<Cookie> cookie(new (std::nothrow) Cookie{
        invoke, guest, Callback(read), Callback(write), Callback(seek), Callback(close)});
    if (!cookie) {
        errno = ENOMEM;
        return nullptr;
    }
#if defined(__APPLE__)
    auto in = +[](void* p, char* buf, int n) {
        return static_cast<Cookie*>(p)->transfer(false, buf, n);
    };
    auto out = +[](void* p, const char* buf, int n) {
        return static_cast<Cookie*>(p)->transfer(true, const_cast<char*>(buf), n);
    };
    auto move = +[](void* p, fpos_t off, int origin) -> fpos_t {
        return static_cast<Cookie*>(p)->reposition(off, origin);
    };
    FILE* f = ::funopen(cookie.get(), read ? in : nullptr, write ? out : nullptr,
                        seek ? move : nullptr, Cookie::finish);
#else
    cookie_io_functions_t io{};
    if (read)
        io.read = [](void* p, char* buf, size_t n) -> ssize_t {
            return static_cast<Cookie*>(p)->transfer(false, buf, int(std::min<size_t>(n, INT_MAX)));
        };
    if (write)
        io.write = [](void* p, const char* buf, size_t n) -> ssize_t {
            // Bionic retries short writes. GNU cookie streams treat a
            // short count as an error, so complete the transfer here.
            size_t total = 0;
            while (total < n) {
                int rc =
                    static_cast<Cookie*>(p)->transfer(true, const_cast<char*>(buf + total),
                                                      int(std::min<size_t>(n - total, INT_MAX)));
                if (rc <= 0) break;
                total += size_t(rc);
            }
            return ssize_t(total);
        };
    if (seek)
        io.seek = [](void* p, off64_t* offset, int origin) {
            auto next = static_cast<Cookie*>(p)->reposition(*offset, origin);
            if (next < 0) return -1;
            *offset = next;
            return 0;
        };
    io.close = Cookie::finish;
    FILE* f = ::fopencookie(cookie.get(), read ? (write ? "r+" : "r") : "w", io);
#endif
    if (f) cookie.release();
    return f;
}

char* read_line(FILE* f, size_t* len) {
    if (!f || !len) {
        errno = EINVAL;
        return nullptr;
    }
    // Bionic owns a separate line buffer per stream. Only hold the map lock
    // during lookup, since getline may re-enter guest I/O on another FILE.
    ::flockfile(f);
    Line* line;
    {
        std::lock_guard lock(lines_mutex);
        line = &lines[f];
    }
    ssize_t n = ::getline(&line->data, &line->capacity, f);
    if (n > 0) *len = size_t(n);
    auto* result = n < 0 ? nullptr : line->data;
    ::funlockfile(f);
    return result;
}

int close_file(FILE* f) {
    {
        std::lock_guard lock(lines_mutex);
        lines.erase(f);
    }
    if (f == stdin || f == stdout || f == stderr) return 0;
    ScopedEncoding encoding;
    return std::fclose(f);
}

// Legacy ABI only. The caller supplies storage and there is no size argument.
char* legacy_gets(char* buffer) {
    if (!buffer) {
        errno = EINVAL;
        return nullptr;
    }
    ::flockfile(stdin);
    char* out = buffer;
    int c;
    while ((c = getc_unlocked(stdin)) != EOF && c != '\n')
        *out++ = char(c);
    ::funlockfile(stdin);
    if (c == EOF && out == buffer) return nullptr;
    *out = 0;
    return buffer;
}
}  // namespace artlet::guest::streams
