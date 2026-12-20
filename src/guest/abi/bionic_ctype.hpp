#pragma once

#include <array>
#include <cstdint>

namespace artlet::guest {

// Older NDK headers inline ctype predicates using (*_ctype_)[ch + 1].
// Entry zero is EOF. Android's default locale classifies ASCII only.
inline constexpr auto bionic_ctype_table = [] {
    std::array<uint8_t, 257> table{};
    for (int c = 0; c < 128; ++c) {
        uint8_t flags = 0;
        if ('A' <= c && c <= 'Z') flags |= 1;
        if ('a' <= c && c <= 'z') flags |= 2;
        if ('0' <= c && c <= '9') flags |= 4;
        if (c == ' ' || (9 <= c && c <= 13)) flags |= 8;
        if (c > ' ' && c < 127 && !(flags & 7)) flags |= 16;
        if (c < ' ' || c == 127) flags |= 32;
        if (('A' <= c && c <= 'F') || ('a' <= c && c <= 'f')) flags |= 64;
        if (c == ' ') flags |= 128;
        table[c + 1] = flags;
    }
    return table;
}();
inline const uint8_t* bionic_ctype = bionic_ctype_table.data();

}  // namespace artlet::guest
