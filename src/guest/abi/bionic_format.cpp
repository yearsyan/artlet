#include "guest/abi/arm64_libm.hpp"
#include "guest/abi/bionic_stdio.hpp"
#if defined(__linux__) && defined(__x86_64__)
#include "guest/abi/bionic_libc_ext.hpp"
#endif

#include <algorithm>
#include <bit>
#include <climits>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace artlet::guest::streams {
namespace {
using Op = Operation;

enum class Kind {
    Empty,
    Word,
    Pointer,
    Double,
    Extended,
    ExtendedOut
};
struct Slot {
    Kind kind = Kind::Empty;
    int assignment = 0;
    long double temporary = 0;
    void* output = nullptr;
};

// Parse before consuming any guest arguments. A numbered conversion can
// reference an earlier argument, and * has opposite meanings in the two families.
struct Plan {
    std::vector<Slot> slots;
#if defined(__APPLE__)
    // Darwin's wide scanf matches '-' literally. Expand bounded ranges as
    // bionic does and put any literal ']' first so it cannot end the set.
    std::wstring expanded;
    const wchar_t* suffix = nullptr;
    void expand_set(const wchar_t* fmt, const wchar_t* first, const wchar_t* end) {
        if (end - first < 3 || !std::wmemchr(first, L'-', end - first)) return;
        expanded.append(suffix ? suffix : fmt, first);
        const auto start = expanded.size();
        if (*first == L'-' || *first == L']') expanded += *first++;
        for (auto p = first; p != end; ++p) {
            if (*p != L'-' || p == first || p + 1 == end || p[1] <= p[-1] || p[1] - p[-1] > 4096) {
                expanded += *p;
                continue;
            }
            for (wchar_t ch = p[-1] + 1; ch < p[1]; ++ch) {
                if (ch == L']')
                    expanded.insert(start, 1, ch);
                else
                    expanded += ch;
            }
        }
        suffix = end;
    }
#endif
    bool positional = false;
    int assignments = 0;
    bool put(size_t position, Kind kind) {
        if (position > 4096 || (!slots.empty() && positional != (position != 0))) return false;
        positional = position != 0;
        if (!position) position = slots.size() + 1;
        if (position > slots.size()) slots.resize(position);
        auto& slot = slots[position - 1];
        if (slot.kind != Kind::Empty && slot.kind != kind) return false;
        slot.kind = kind;
        if (!slot.assignment) slot.assignment = assignments;
        return true;
    }

    template <class C>
    static bool digits(const C*& p) {
        auto start = p;
        while (*p >= '0' && *p <= '9')
            ++p;
        return p != start;
    }
    template <class C>
    static size_t index(const C*& p) {
        const C* start = p;
        if (!digits(p) || *p != '$') {
            p = start;
            return 0;
        }
        size_t n = 0;
        for (; start < p; ++start) {
            n = n * 10 + size_t(*start - '0');
            if (n > 4096) return SIZE_MAX;
        }
        ++p;
        return n ? n : SIZE_MAX;
    }
    template <class C>
    bool parse(const C* fmt, bool scan) {
        auto p = fmt;
        if (!p) return false;
        while (*p) {
            if (*p++ != '%') continue;
            if (*p == '%') {
                ++p;
                continue;
            }
            size_t pos = index(p);
            bool suppress = false;
            if (scan) {
                if (*p == '*') {
                    ++p;
                    suppress = true;
                }
                digits(p);
                if (*p == 'm') ++p;
            } else {
                while (*p && unsigned(*p) < 128 && std::strchr("#0- +'", int(*p)))
                    ++p;
                if (*p == '*') {
                    ++p;
                    if (!put(index(p), Kind::Word)) return false;
                } else
                    digits(p);
                if (*p == '.') {
                    ++p;
                    if (*p == '*') {
                        ++p;
                        if (!put(index(p), Kind::Word)) return false;
                    } else
                        digits(p);
                }
            }
            bool extended = false;
            if (*p == 'l' || *p == 'h') {
                auto c = *p++;
                if (*p == c) ++p;
            } else if (*p == 'L' || *p == 'j' || *p == 't' || *p == 'z' || *p == 'q') {
                extended = *p++ == 'L';
            }
            if (!*p || unsigned(*p) >= 128) return false;
            int code = int(*p++);
            bool floating = std::strchr("aAeEfFgG", code) != nullptr;
            if (scan) {
                if (code == '[') {
                    if (*p == '^') ++p;
                    [[maybe_unused]] auto first = p;
                    if (*p == ']') ++p;
                    while (*p && *p != ']')
                        ++p;
                    if (!*p) return false;
#if defined(__APPLE__)
                    if constexpr (std::is_same_v<C, wchar_t>) expand_set(fmt, first, p);
#endif
                    ++p;
                } else if (!floating && !std::strchr("diouxXcCsSpn", code))
                    return false;
                if (suppress) continue;
                if (code != 'n') ++assignments;
                if (!put(pos, extended && floating ? Kind::ExtendedOut : Kind::Pointer))
                    return false;
            } else {
                Kind kind;
                if (floating)
                    kind = extended ? Kind::Extended : Kind::Double;
                else if (std::strchr("sSp", code))
                    kind = Kind::Pointer;
                else if (std::strchr("diouxXcC", code))
                    kind = Kind::Word;
                else if (code == 'm')
                    continue;
                else
                    return false;  // Includes %n, prohibited in bionic printf.
                if (!put(pos, kind)) return false;
            }
        }
        return std::none_of(slots.begin(), slots.end(),
                            [](auto& s) { return s.kind == Kind::Empty; });
    }
};

// Place arguments entirely in the host overflow area. No guest va_list or
// register save area is ever passed to a host libc. Each scalar occupies
// eight bytes, except for the aligned SysV long double stack slot.
class HostList {
    std::vector<uint64_t> words;

public:
    va_list list;
    HostList(Plan& plan, Arguments& input) {
        words.reserve(plan.slots.size() * 3 + 1);
        for (auto& slot : plan.slots) {
            switch (slot.kind) {
                case Kind::ExtendedOut:
                    slot.output = reinterpret_cast<void*>(input.word(true));
                    words.push_back(uintptr_t(&slot.temporary));
                    break;
                case Kind::Extended: {
                    long double d = input.extended();
                    if (alignof(long double) == 16 && words.size() % 2) words.push_back(0);
                    const size_t i = words.size();
                    words.resize(i + sizeof(d) / 8);
                    std::memcpy(words.data() + i, &d, sizeof(d));
                    break;
                }
                case Kind::Double: words.push_back(std::bit_cast<uint64_t>(input.number())); break;
                default: words.push_back(input.word(slot.kind == Kind::Pointer)); break;
            }
        }
        words.push_back(0);
#if defined(__APPLE__) && defined(__aarch64__)
        list = reinterpret_cast<char*>(words.data());
#elif defined(__x86_64__)
        struct {
            unsigned gp_offset, fp_offset;
            void* overflow;
            void* save;
        } frame{48, 176, words.data(), nullptr};
        static_assert(sizeof(list) == sizeof(frame));
        std::memcpy(&list, &frame, sizeof(frame));
#elif defined(__aarch64__)
        struct {
            void* stack;
            void* gp;
            void* fp;
            int gp_offset, fp_offset;
        } frame{words.data(), nullptr, nullptr, 0, 0};
        static_assert(sizeof(list) == sizeof(frame));
        std::memcpy(&list, &frame, sizeof(frame));
#endif
    }
};

// stdout may already have been oriented for byte I/O by the launcher.
// Use a temporary wide stream in that case and emit the converted bytes.
int print_file(FILE* file, const wchar_t* format, va_list ap) {
    if (std::fwide(file, 0) >= 0) return std::vfwprintf(file, format, ap);
    wchar_t* text = nullptr;
    size_t len = 0;
    FILE* mem = ::open_wmemstream(&text, &len);
    if (!mem) return -1;
    int rc = std::vfwprintf(mem, format, ap);
    if (std::fclose(mem) != 0) rc = -1;
    if (rc >= 0) {
        std::mbstate_t state{};
        ::flockfile(file);
        for (size_t i = 0; i < len; ++i) {
            char buf[MB_LEN_MAX];
            size_t n = std::wcrtomb(buf, text[i], &state);
            if (n == size_t(-1) || std::fwrite(buf, 1, n, file) != n) {
                rc = -1;
                break;
            }
        }
        ::funlockfile(file);
    }
    std::free(text);
    return rc;
}
}  // namespace

int formatted(
    Operation op, void* destination, size_t capacity, const void* format, Arguments& input) {
    const bool scan = op <= Op::WideStringScan;
    auto* narrow = static_cast<const char*>(format);
    auto* wide = static_cast<const wchar_t*>(format);
    Plan plan;
    if (!(op <= Op::StringScan ? plan.parse(narrow, true) : plan.parse(wide, scan))) {
        errno = EINVAL;
        return -1;
    }
#if defined(__APPLE__)
    if (plan.suffix) wide = plan.expanded.append(plan.suffix).c_str();
#endif
    ScopedEncoding encoding;
    HostList args(plan, input);
    auto* f = static_cast<FILE*>(destination);
    int result = EOF;
    switch (op) {
        case Op::Scan: result = std::vfscanf(stdin, narrow, args.list); break;
        case Op::FileScan: result = std::vfscanf(f, narrow, args.list); break;
        case Op::StringScan:
            result = std::vsscanf(static_cast<const char*>(destination), narrow, args.list);
            break;
        case Op::WideScan: result = std::vfwscanf(stdin, wide, args.list); break;
        case Op::WideFileScan: result = std::vfwscanf(f, wide, args.list); break;
        case Op::WideStringScan:
            result = std::vswscanf(static_cast<const wchar_t*>(destination), wide, args.list);
            break;
        case Op::WidePrint: return print_file(stdout, wide, args.list);
        case Op::WideFilePrint: return print_file(f, wide, args.list);
        case Op::WideStringPrint:
            return std::vswprintf(static_cast<wchar_t*>(destination), capacity, wide, args.list);
    }
    // Host long double is x87 extended on x86_64 and binary64 on Darwin.
    // Copy back binary128 only for conversions that actually succeeded.
    for (const auto& slot : plan.slots) {
        if (!slot.output || result < slot.assignment) continue;
#if defined(__APPLE__)
        auto value = libm_detail::f64_to_f128(slot.temporary);
#elif defined(__x86_64__)
        __float128 value = static_cast<__float128>(slot.temporary);
#else
        auto value = slot.temporary;
#endif
        static_assert(sizeof(value) == 16);
        std::memcpy(slot.output, &value, sizeof(value));
    }
    return result;
}

#if defined(__linux__) && defined(__x86_64__)
namespace {
struct NativeArguments final : Arguments {
    va_list ap;
    explicit NativeArguments(va_list source) { va_copy(ap, source); }
    ~NativeArguments() { va_end(ap); }
    uint64_t word(bool pointer) override {
        return pointer ? uintptr_t(va_arg(ap, void*)) : va_arg(ap, uint64_t);
    }
    double number() override { return va_arg(ap, double); }
    long double extended() override { return static_cast<long double>(va_arg(ap, __float128)); }
};

template <Op op, class... Prefix>
struct Native {
    static int indirect(Prefix... prefix, const void* fmt, va_list ap) {
        NativeArguments args(ap);
        uintptr_t fields[2] = {uintptr_t(prefix)...};
        void* dest = reinterpret_cast<void*>(fields[0]);
        if constexpr (op == Op::FileScan || op == Op::WideFileScan || op == Op::WideFilePrint)
            dest = bionic_to_host_file(static_cast<FILE*>(dest));
        return formatted(op, dest, fields[1], fmt, args);
    }
    static int direct(Prefix... prefix, const void* fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        int rc = indirect(prefix..., fmt, ap);
        va_end(ap);
        return rc;
    }
};
}  // namespace
void install_native(void (*add)(const char*, void*)) {
    auto pair = [&]<class T>(const char* direct, const char* indirect, T) {
        add(direct, reinterpret_cast<void*>(T::direct));
        add(indirect, reinterpret_cast<void*>(T::indirect));
    };
    pair("scanf", "vscanf", Native<Op::Scan>{});
    pair("fscanf", "vfscanf", Native<Op::FileScan, FILE*>{});
    pair("sscanf", "vsscanf", Native<Op::StringScan, const char*>{});
    pair("wscanf", "vwscanf", Native<Op::WideScan>{});
    pair("fwscanf", "vfwscanf", Native<Op::WideFileScan, FILE*>{});
    pair("swscanf", "vswscanf", Native<Op::WideStringScan, const wchar_t*>{});
    pair("wprintf", "vwprintf", Native<Op::WidePrint>{});
    pair("fwprintf", "vfwprintf", Native<Op::WideFilePrint, FILE*>{});
    pair("swprintf", "vswprintf", Native<Op::WideStringPrint, wchar_t*, size_t>{});
}
#endif
}  // namespace artlet::guest::streams
