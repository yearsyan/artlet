#include "guest/abi/bionic_iconv.hpp"

#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace artlet::guest::charset {
namespace {
// Bionic only accepts stateless encodings. Host iconv aliases, replacement
// rules and even the errno for an unrepresentable character differ by host.
enum class Charset {
    Invalid,
    Ascii,
    Utf8,
    Le16,
    Be16,
    Le32,
    Be32
};
enum class Mode {
    Strict,
    Ignore,
    Translit
};
struct Codec {
    Charset from, to;
    Mode mode;
};
constexpr int illegal = 84;  // Android EILSEQ
std::mutex lock;
std::unordered_map<uintptr_t, Codec> codecs;
uintptr_t next = 1;

Charset parse(std::string_view name) {
    if (name.find('/') != name.npos) return Charset::Invalid;
    std::string key;
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) key += c;
    }
    if (key == "utf8") return Charset::Utf8;
    if (key == "ascii" || key == "usascii") return Charset::Ascii;
    if (key == "utf16le") return Charset::Le16;
    if (key == "utf16be") return Charset::Be16;
    if (key == "utf32le" || key == "wchart") return Charset::Le32;
    if (key == "utf32be") return Charset::Be32;
    return Charset::Invalid;
}

// Unaligned input and output are valid. Both guest ABIs are little-endian.
uint32_t load(const uint8_t* p, int width, bool big) {
    uint32_t value = 0;
    for (int i = 0; i < width; ++i)
        value = (value << 8) | p[big ? i : width - 1 - i];
    return value;
}
void store(uint8_t* p, int width, bool big, uint32_t value) {
    for (int i = 0; i < width; ++i, value >>= 8)
        p[big ? width - 1 - i : i] = uint8_t(value);
}

int decode(Charset cs, const uint8_t* p, size_t left, uint32_t& cp, size_t& used) {
    used = 1;
    cp = *p;
    if (cs == Charset::Ascii) return cp < 128 ? 0 : illegal;
    if (cs == Charset::Utf8) {
        if (cp < 128) return 0;
        if (cp < 0xc2 || cp > 0xf4) return illegal;
        int bytes = cp < 0xe0 ? 2 : cp < 0xf0 ? 3 : 4;
        cp &= 0x7f >> bytes;
        for (int i = 1; i < bytes; ++i) {
            if (size_t(i) >= left) return EINVAL;
            if ((p[i] & 0xc0) != 0x80) return illegal;
            cp = (cp << 6) | (p[i] & 63);
        }
        if ((bytes == 3 && cp < 0x800) || (bytes == 4 && cp < 0x10000)) return illegal;
        used = bytes;
    } else if (cs == Charset::Le16 || cs == Charset::Be16) {
        if (left < 2) return EINVAL;
        bool big = cs == Charset::Be16;
        cp = load(p, 2, big);
        used = 2;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (left < 4) return EINVAL;
            auto low = load(p + 2, 2, big);
            if (low < 0xdc00 || low > 0xdfff) return illegal;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
            used = 4;
        }
    } else {
        if (left < 4) return EINVAL;
        cp = load(p, 4, cs == Charset::Be32);
        used = 4;
    }
    return cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) ? illegal : 0;
}

size_t encode(Charset cs, uint32_t cp, uint8_t* out) {
    if (cs == Charset::Utf8 || cs == Charset::Ascii) {
        if (cp < 128) {
            out[0] = uint8_t(cp);
            return 1;
        }
        int bytes = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        for (int i = bytes - 1; i; --i, cp >>= 6)
            out[i] = 0x80 | (cp & 63);
        out[0] = (bytes == 2 ? 0xc0 : bytes == 3 ? 0xe0 : 0xf0) | cp;
        return bytes;
    }
    if (cs == Charset::Le16 || cs == Charset::Be16) {
        bool big = cs == Charset::Be16;
        if (cp < 0x10000) {
            store(out, 2, big, cp);
            return 2;
        }
        cp -= 0x10000;
        store(out, 2, big, 0xd800 + (cp >> 10));
        store(out + 2, 2, big, 0xdc00 + (cp & 1023));
    } else {
        store(out, 4, cs == Charset::Be32, cp);
    }
    return 4;
}
}  // namespace

uintptr_t open(const char* to, const char* from) {
    if (!to || !from) return UINTPTR_MAX;
    std::string_view target(to);
    Mode mode = Mode::Strict;
    if (target.ends_with("//IGNORE")) {
        target.remove_suffix(8);
        mode = Mode::Ignore;
    } else if (target.ends_with("//TRANSLIT")) {
        target.remove_suffix(10);
        mode = Mode::Translit;
    }
    Codec codec{parse(from), parse(target), mode};
    if (codec.from == Charset::Invalid || codec.to == Charset::Invalid) return UINTPTR_MAX;
    std::lock_guard guard(lock);
    auto handle = next++;
    codecs.emplace(handle, codec);
    return handle;
}

int close(uintptr_t handle) {
    std::lock_guard guard(lock);
    return codecs.erase(handle) ? 0 : EBADF;
}

size_t convert(uintptr_t handle, char** in, size_t* left, char** out, size_t* space, int& error) {
    auto fail = [&](int code) {
        error = code;
        return SIZE_MAX;
    };
    Codec codec;
    {
        std::lock_guard guard(lock);
        auto it = codecs.find(handle);
        if (it == codecs.end()) return fail(EBADF);
        codec = it->second;
    }
    if (!in || !*in) return 0;
    if (!left || !out || !space) return fail(EINVAL);
    size_t changes = 0;
    while (*left) {
        uint32_t cp;
        size_t used;
        int rc = decode(codec.from, reinterpret_cast<const uint8_t*>(*in), *left, cp, used);
        if (rc == EINVAL) return fail(rc);
        if (rc || (codec.to == Charset::Ascii && cp > 127)) {
            if (codec.mode == Mode::Strict) return fail(illegal);
            ++changes;
            if (codec.mode == Mode::Ignore) {
                *in += used;
                *left -= used;
                continue;
            }
            cp = '?';
        }
        uint8_t bytes[4];
        auto n = encode(codec.to, cp, bytes);
        if (n > *space) return fail(E2BIG);
        if (!*out) return fail(EFAULT);
        std::memcpy(*out, bytes, n);
        *out += n;
        *space -= n;
        *in += used;
        *left -= used;
    }
    return changes && codec.mode == Mode::Ignore ? fail(illegal) : changes;
}
}  // namespace artlet::guest::charset
