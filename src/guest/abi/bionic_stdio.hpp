#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <locale.h>

namespace artlet::guest::streams {
using Invoke = uint64_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Unwrap = FILE* (*)(FILE*);

// Darwin can convert pending multibyte data during fflush or fclose, so
// the same encoding must cover the whole family of stream operations.
class ScopedEncoding {
    locale_t previous = nullptr;

public:
    ScopedEncoding();
    ~ScopedEncoding();
    ScopedEncoding(const ScopedEncoding&) = delete;
    ScopedEncoding& operator=(const ScopedEncoding&) = delete;
};

FILE* open_callbacks(
    Invoke, uintptr_t cookie, uintptr_t read, uintptr_t write, uintptr_t seek, uintptr_t close);
char* read_line(FILE*, size_t*);
char* legacy_gets(char*);
int close_file(FILE*);

template <auto Fn>
auto wide_character(wint_t wc) {
    ScopedEncoding encoding;
    return Fn(wc);
}

template <Unwrap File, auto SetError, Invoke Call = nullptr, class Add>
void install(Add add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };
    auto open =
        +[](uintptr_t cookie, uintptr_t read, uintptr_t write, uintptr_t seek, uintptr_t close) {
            auto* f = open_callbacks(Call, cookie, read, write, seek, close);
            if (!f) SetError(errno);
            return f;
        };
    reg("iswalnum", &wide_character<&std::iswalnum>);
    reg("iswalpha", &wide_character<&std::iswalpha>);
    reg("iswblank", &wide_character<&std::iswblank>);
    reg("iswcntrl", &wide_character<&std::iswcntrl>);
    reg("iswdigit", &wide_character<&std::iswdigit>);
    reg("iswgraph", &wide_character<&std::iswgraph>);
    reg("iswlower", &wide_character<&std::iswlower>);
    reg("iswprint", &wide_character<&std::iswprint>);
    reg("iswpunct", &wide_character<&std::iswpunct>);
    reg("iswspace", &wide_character<&std::iswspace>);
    reg("iswupper", &wide_character<&std::iswupper>);
    reg("iswxdigit", &wide_character<&std::iswxdigit>);
    reg("towlower", &wide_character<&std::towlower>);
    reg("towupper", &wide_character<&std::towupper>);
    reg(
        "wctype", +[](const char* name) {
            ScopedEncoding encoding;
            return std::wctype(name);
        });
    reg(
        "iswctype", +[](wint_t wc, wctype_t desc) {
            ScopedEncoding encoding;
            return std::iswctype(wc, desc);
        });
    reg(
        "wcsftime", +[](wchar_t* dst, size_t n, const wchar_t* fmt, const struct tm* time) {
            ScopedEncoding encoding;
            return std::wcsftime(dst, n, fmt, time);
        });
    reg(
        "rewind", +[](FILE* f) {
            ScopedEncoding encoding;
            std::rewind(File(f));
        });
    // A translated FILE slot may still exist after its host stream was
    // closed. Never pass that null stream to libc or flush unrelated files.
    auto descriptor = +[](FILE* f) {
        FILE* host = f ? File(f) : nullptr;
        if (!host) {
            SetError(EBADF);
            return -1;
        }
        int fd = ::fileno(host);
        if (fd < 0) SetError(errno);
        return fd;
    };
    reg("fileno", descriptor);
    reg("fileno_unlocked", descriptor);
    auto flush = +[](FILE* f) {
        FILE* host = f ? File(f) : nullptr;
        if (f && !host) {
            SetError(EBADF);
            return EOF;
        }
        ScopedEncoding encoding;
        int result = std::fflush(host);
        if (result == EOF) SetError(errno);
        return result;
    };
    reg("fflush", flush);
    reg("fflush_unlocked", flush);
    reg(
        "_flushlbf", +[]() {
            ScopedEncoding encoding;
            std::fflush(nullptr);
        });
    auto get = +[](FILE* f) {
        ScopedEncoding encoding;
        return std::fgetwc(File(f));
    };
    auto put = +[](wchar_t wc, FILE* f) {
        ScopedEncoding encoding;
        return std::fputwc(wc, File(f));
    };
    reg("getwc", get);
    reg("fgetwc", get);
    reg("putwc", put);
    reg("fputwc", put);
    reg(
        "getwchar", +[]() {
            ScopedEncoding encoding;
            return std::getwchar();
        });
    reg(
        "putwchar", +[](wchar_t wc) {
            ScopedEncoding encoding;
            return std::putwchar(wc);
        });
    reg(
        "ungetwc", +[](wint_t wc, FILE* f) {
            ScopedEncoding encoding;
            return std::ungetwc(wc, File(f));
        });
    reg(
        "fgetws", +[](wchar_t* s, int n, FILE* f) {
            ScopedEncoding encoding;
            return std::fgetws(s, n, File(f));
        });
    reg(
        "fputws", +[](const wchar_t* s, FILE* f) {
            ScopedEncoding encoding;
            return std::fputws(s, File(f));
        });
    reg(
        "fwide", +[](FILE* f, int mode) {
            ScopedEncoding encoding;
            return std::fwide(File(f), mode);
        });
    reg(
        "ctermid", +[](char* buffer) {
            static char tty[] = "/dev/tty";
            return buffer ? std::strcpy(buffer, tty) : tty;
        });
    reg("funopen", open);
    reg("funopen64", open);
    reg("fgetln", +[](FILE* f, size_t* len) { return read_line(File(f), len); });
    reg("gets", &legacy_gets);
    reg(
        "open_wmemstream", +[](wchar_t** buffer, size_t* len) {
            FILE* f = ::open_wmemstream(buffer, len);
            if (!f) SetError(errno);
            return f;
        });
}

enum class Operation {
    Scan,
    FileScan,
    StringScan,
    WideScan,
    WideFileScan,
    WideStringScan,
    WidePrint,
    WideFilePrint,
    WideStringPrint
};

struct Arguments {
    virtual uint64_t word(bool pointer) = 0;
    virtual double number() = 0;
    virtual long double extended() = 0;

protected:
    ~Arguments() = default;
};

// destination is the host FILE*, input string or swprintf destination.
int formatted(
    Operation op, void* destination, size_t capacity, const void* format, Arguments& args);

#if defined(__linux__) && defined(__x86_64__)
void install_native(void (*add)(const char*, void*));
#endif

}  // namespace artlet::guest::streams
