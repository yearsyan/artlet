#pragma once

#include "guest/rewriter/rewriter.hpp"
#include <map>
#include "guest/translate/aapcs64.hpp"
#include <algorithm>
#include <cstring>

namespace artlet::guest::a64 {
extern thread_local int guest_errno;
inline translate::Aapcs64ArgCursor variadic(const Registers& r, int first) {
    std::array<uint64_t, 8> gr;
    std::array<translate::A64Vector, 8> vr;
    std::copy_n(r.x, 8, gr.begin());
    std::memcpy(vr.data(), r.q, sizeof(vr));
    return {gr, vr, r.guest_sp(), first, 0};
}

using Imports = std::map<std::string, uintptr_t, std::less<>>;
void add_bionic_imports(Rewriter& engine, Imports& imports);
}  // namespace artlet::guest::a64
