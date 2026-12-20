#pragma once

// Linux host POSIX <regex.h> bridge translating Android Bionic LP64 layouts and flags
// to/from glibc. (On Darwin/macOS, Bionic LP64 and Darwin share BSD regex_t/regmatch_t
// layouts directly; on Linux glibc, sizeof(regex_t)==64 vs Bionic 32, regoff_t is 32-bit
// vs Bionic 64-bit, and REG_NOSUB/REG_NEWLINE bit positions are swapped!)

#ifndef __APPLE__

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <regex.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace artlet::guest {

struct BionicRegexT {
    int32_t re_magic;
    int32_t _pad;
    size_t re_nsub;
    const char* re_endp;
    void* re_g;
};

struct BionicRegmatchT {
    int64_t rm_so;
    int64_t rm_eo;
};

static_assert(sizeof(BionicRegexT) == 32);
static_assert(offsetof(BionicRegexT, re_nsub) == 8);
static_assert(sizeof(BionicRegmatchT) == 16);

namespace detail {

struct HostRegexState {
    regex_t compiled{};
    bool valid = false;
    bool nosub = false;

    ~HostRegexState() {
        if (valid) ::regfree(&compiled);
    }
};

inline std::mutex& bionic_regex_mu() {
    static std::mutex mu;
    return mu;
}

inline std::unordered_map<uintptr_t, std::shared_ptr<HostRegexState>>& bionic_regex_table() {
    static auto* tbl = new std::unordered_map<uintptr_t, std::shared_ptr<HostRegexState>>();
    return *tbl;
}

// Bionic <regex.h> error codes match POSIX 1..13; map any glibc-specific extras cleanly.
inline int glibc_to_bionic_regerr(int rc) {
    if (rc == 0) return 0;
    if (rc == REG_NOMATCH) return 1;
    if (rc == REG_BADPAT) return 2;
    if (rc == REG_ECOLLATE) return 3;
    if (rc == REG_ECTYPE) return 4;
    if (rc == REG_EESCAPE) return 5;
    if (rc == REG_ESUBREG) return 6;
    if (rc == REG_EBRACK) return 7;
    if (rc == REG_EPAREN) return 8;
    if (rc == REG_EBRACE) return 9;
    if (rc == REG_BADBR) return 10;
    if (rc == REG_ERANGE) return 11;
    if (rc == REG_ESPACE) return 12;
    if (rc == REG_BADRPT) return 13;
    return 16;  // Bionic REG_INVARG
}

}  // namespace detail

inline int bionic_regcomp(BionicRegexT* preg, const char* pattern, int bionic_cflags) {
    if (!preg || !pattern) return 16;  // REG_INVARG

    // Bionic flags (BSD):
    //   REG_EXTENDED = 0001 (1)
    //   REG_ICASE    = 0002 (2)
    //   REG_NOSUB    = 0004 (4)  <-- swapped vs glibc REG_NOSUB (8)!
    //   REG_NEWLINE  = 0010 (8)  <-- swapped vs glibc REG_NEWLINE (4)!
    //   REG_NOSPEC   = 0020 (16)
    //   REG_PEND     = 0040 (32)
    int host_cflags = 0;
    if (bionic_cflags & 0001) host_cflags |= REG_EXTENDED;
    if (bionic_cflags & 0002) host_cflags |= REG_ICASE;
    const bool nosub = (bionic_cflags & 0004) != 0;
    if (nosub) host_cflags |= REG_NOSUB;
    if (bionic_cflags & 0010) host_cflags |= REG_NEWLINE;

    std::string pat_buf;
    const char* pat = pattern;
    if ((bionic_cflags & 0040) && preg->re_endp && preg->re_endp >= pattern) {
        pat_buf.assign(pattern, static_cast<size_t>(preg->re_endp - pattern));
        pat = pat_buf.c_str();
    }
    if (bionic_cflags & 0020) {
        // REG_NOSPEC: treat every character in pattern as literal.
        std::string escaped;
        escaped.reserve(std::strlen(pat) * 2);
        for (const char* p = pat; *p; ++p) {
            if (std::strchr("\\.^$*+?()[]{}|", *p)) escaped.push_back('\\');
            escaped.push_back(*p);
        }
        pat_buf = std::move(escaped);
        pat = pat_buf.c_str();
        host_cflags |= REG_EXTENDED;
    }

    auto state = std::make_shared<detail::HostRegexState>();
    state->nosub = nosub;
    const int rc = ::regcomp(&state->compiled, pat, host_cflags);
    if (rc != 0) {
        return detail::glibc_to_bionic_regerr(rc);
    }
    state->valid = true;

    preg->re_magic = 0x52454758;  // "REGX"
    preg->re_nsub = state->compiled.re_nsub;
    preg->re_g = state.get();

    std::lock_guard<std::mutex> lock(detail::bionic_regex_mu());
    detail::bionic_regex_table()[reinterpret_cast<uintptr_t>(preg)] = std::move(state);
    return 0;
}

inline int bionic_regexec(const BionicRegexT* preg, const char* str, size_t nmatch,
                          BionicRegmatchT* pmatch, int bionic_eflags) {
    if (!preg || !str) return 16;  // REG_INVARG

    std::shared_ptr<detail::HostRegexState> state;
    {
        std::lock_guard<std::mutex> lock(detail::bionic_regex_mu());
        auto it = detail::bionic_regex_table().find(reinterpret_cast<uintptr_t>(preg));
        if (it == detail::bionic_regex_table().end() || !it->second || !it->second->valid) {
            return 16;  // REG_INVARG
        }
        state = it->second;
    }

    int host_eflags = 0;
    if (bionic_eflags & 0001) host_eflags |= REG_NOTBOL;
    if (bionic_eflags & 0002) host_eflags |= REG_NOTEOL;
    const bool startend = (bionic_eflags & 0004) != 0;
#ifdef REG_STARTEND
    if (startend) host_eflags |= REG_STARTEND;
#endif

    const size_t need = (startend && pmatch && nmatch == 0) ? 1 : nmatch;
    std::vector<regmatch_t> host_matches;
    regmatch_t* host_pmatch = nullptr;
    if (pmatch && need > 0) {
        host_matches.resize(need);
        if (startend) {
            host_matches[0].rm_so = static_cast<regoff_t>(pmatch[0].rm_so);
            host_matches[0].rm_eo = static_cast<regoff_t>(pmatch[0].rm_eo);
        }
        host_pmatch = host_matches.data();
    }

    const int rc = ::regexec(&state->compiled, str, state->nosub ? 0 : nmatch, host_pmatch, host_eflags);
    if (rc == 0 && pmatch && !state->nosub && nmatch > 0) {
        for (size_t i = 0; i < nmatch; ++i) {
            pmatch[i].rm_so = static_cast<int64_t>(host_matches[i].rm_so);
            pmatch[i].rm_eo = static_cast<int64_t>(host_matches[i].rm_eo);
        }
    }
    return detail::glibc_to_bionic_regerr(rc);
}

inline size_t bionic_regerror(int errcode, const BionicRegexT* preg, char* errbuf, size_t errbuf_size) {
    std::shared_ptr<detail::HostRegexState> state;
    if (preg) {
        std::lock_guard<std::mutex> lock(detail::bionic_regex_mu());
        auto it = detail::bionic_regex_table().find(reinterpret_cast<uintptr_t>(preg));
        if (it != detail::bionic_regex_table().end()) state = it->second;
    }
    return ::regerror(errcode, state ? &state->compiled : nullptr, errbuf, errbuf_size);
}

inline void bionic_regfree(BionicRegexT* preg) {
    if (!preg) return;
    std::shared_ptr<detail::HostRegexState> old;
    {
        std::lock_guard<std::mutex> lock(detail::bionic_regex_mu());
        auto& tbl = detail::bionic_regex_table();
        auto it = tbl.find(reinterpret_cast<uintptr_t>(preg));
        if (it != tbl.end()) {
            old = std::move(it->second);
            tbl.erase(it);
        }
    }
    preg->re_magic = 0;
    preg->re_nsub = 0;
    preg->re_g = nullptr;
}

template<class Add>
void register_bionic_regex(Add add) {
    add("regcomp", reinterpret_cast<void*>(&bionic_regcomp));
    add("regexec", reinterpret_cast<void*>(&bionic_regexec));
    add("regerror", reinterpret_cast<void*>(&bionic_regerror));
    add("regfree", reinterpret_cast<void*>(&bionic_regfree));
}

}  // namespace artlet::guest

#endif  // !__APPLE__
