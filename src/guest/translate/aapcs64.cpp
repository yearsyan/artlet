#include "guest/translate/aapcs64.hpp"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cmath>

namespace artlet::guest::translate {

Aapcs64ArgCursor::Aapcs64ArgCursor(const std::array<uint64_t, 8>& gprs,
                                   const std::array<A64Vector, 8>& vrs,
                                   uint64_t guest_sp,
                                   int next_gr,
                                   int next_vr)
    : from_va_list_(false),
      gprs_(gprs),
      vrs_(vrs),
      stack_ptr_(strip_a64_tbi(guest_sp)),
      next_gr_(next_gr),
      next_vr_(next_vr) {}

Aapcs64ArgCursor::Aapcs64ArgCursor(Aapcs64VaList* guest_va_list)
    : from_va_list_(true), va_(guest_va_list) {}

uint64_t Aapcs64ArgCursor::next_u64() {
    if (from_va_list_) {
        if (!va_) return 0;
        int32_t offs = va_->gr_offs;
        if (offs < 0) {
            int32_t new_offs = offs + 8;
            va_->gr_offs = new_offs;
            if (new_offs <= 0) {
                const auto* base = static_cast<const uint8_t*>(
                    reinterpret_cast<const void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->gr_top))));
                uint64_t val = 0;
                std::memcpy(&val, base + offs, sizeof(val));
                return val;
            }
        }
        auto* sp = static_cast<uint8_t*>(
            reinterpret_cast<void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->stack))));
        uint64_t val = 0;
        std::memcpy(&val, sp, sizeof(val));
        va_->stack = sp + 8;
        return val;
    }

    if (next_gr_ < 8) {
        return gprs_[static_cast<size_t>(next_gr_++)];
    }
    uint64_t val = 0;
    std::memcpy(&val, reinterpret_cast<const void*>(stack_ptr_), sizeof(val));
    stack_ptr_ += 8;
    return val;
}

double Aapcs64ArgCursor::next_f64() {
    if (from_va_list_) {
        if (!va_) return 0.0;
        int32_t offs = va_->vr_offs;
        if (offs < 0) {
            int32_t new_offs = offs + 16;
            va_->vr_offs = new_offs;
            if (new_offs <= 0) {
                const auto* base = static_cast<const uint8_t*>(
                    reinterpret_cast<const void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->vr_top))));
                double val = 0.0;
                std::memcpy(&val, base + offs, sizeof(val));
                return val;
            }
        }
        auto* sp = static_cast<uint8_t*>(
            reinterpret_cast<void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->stack))));
        double val = 0.0;
        std::memcpy(&val, sp, sizeof(val));
        va_->stack = sp + 8;
        return val;
    }

    if (next_vr_ < 8) {
        return u64_to_f64(vrs_[static_cast<size_t>(next_vr_++)][0]);
    }
    double val = 0.0;
    std::memcpy(&val, reinterpret_cast<const void*>(stack_ptr_), sizeof(val));
    stack_ptr_ += 8;
    return val;
}

float Aapcs64ArgCursor::next_f32_unpromoted() {
    if (from_va_list_) {
        if (!va_) return 0.0f;
        int32_t offs = va_->vr_offs;
        if (offs < 0) {
            int32_t new_offs = offs + 16;
            va_->vr_offs = new_offs;
            if (new_offs <= 0) {
                const auto* base = static_cast<const uint8_t*>(
                    reinterpret_cast<const void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->vr_top))));
                float val = 0.0f;
                std::memcpy(&val, base + offs, sizeof(val));
                return val;
            }
        }
        auto* sp = static_cast<uint8_t*>(
            reinterpret_cast<void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->stack))));
        float val = 0.0f;
        std::memcpy(&val, sp, sizeof(val));
        va_->stack = sp + 8;
        return val;
    }

    if (next_vr_ < 8) {
        return u32_to_f32(static_cast<uint32_t>(vrs_[static_cast<size_t>(next_vr_++)][0]));
    }
    float val = 0.0f;
    std::memcpy(&val, reinterpret_cast<const void*>(stack_ptr_), sizeof(val));
    stack_ptr_ += 8;
    return val;
}

A64Vector Aapcs64ArgCursor::next_v128() {
    if (from_va_list_) {
        if (!va_) return {0, 0};
        int32_t offs = va_->vr_offs;
        if (offs < 0) {
            int32_t new_offs = offs + 16;
            va_->vr_offs = new_offs;
            if (new_offs <= 0) {
                const auto* base = static_cast<const uint8_t*>(
                    reinterpret_cast<const void*>(strip_a64_tbi(reinterpret_cast<uint64_t>(va_->vr_top))));
                A64Vector val{};
                std::memcpy(&val, base + offs, sizeof(val));
                return val;
            }
        }
        uintptr_t sp_addr = strip_a64_tbi(reinterpret_cast<uint64_t>(va_->stack));
        sp_addr = (sp_addr + 15u) & ~static_cast<uintptr_t>(15u);
        A64Vector val{};
        std::memcpy(&val, reinterpret_cast<const void*>(sp_addr), sizeof(val));
        va_->stack = reinterpret_cast<void*>(sp_addr + 16);
        return val;
    }

    if (next_vr_ < 8) {
        return vrs_[static_cast<size_t>(next_vr_++)];
    }
    stack_ptr_ = (stack_ptr_ + 15u) & ~static_cast<uint64_t>(15u);
    A64Vector val{};
    std::memcpy(&val, reinterpret_cast<const void*>(stack_ptr_), sizeof(val));
    stack_ptr_ += 16;
    return val;
}

std::string format_aapcs64_string(const char* fmt, Aapcs64ArgCursor& cursor) {
    if (!fmt) return {};
    std::string result;
    const char* p = fmt;
    while (*p != '\0') {
        if (*p != '%') {
            result.push_back(*p++);
            continue;
        }
        const char* spec_start = p;
        ++p;
        if (*p == '%') {
            result.push_back('%');
            ++p;
            continue;
        }

        // Parse flags
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0' || *p == '\'') {
            ++p;
        }

        // Parse width
        bool dyn_width = false;
        int width_val = 0;
        if (*p == '*') {
            dyn_width = true;
            width_val = cursor.next_i32();
            ++p;
        } else {
            while (std::isdigit(static_cast<unsigned char>(*p))) ++p;
        }

        // Parse precision
        bool dyn_prec = false;
        int prec_val = 0;
        if (*p == '.') {
            ++p;
            if (*p == '*') {
                dyn_prec = true;
                prec_val = cursor.next_i32();
                ++p;
            } else {
                while (std::isdigit(static_cast<unsigned char>(*p))) ++p;
            }
        }

        // Parse length modifier
        enum class LenMod { None, hh, h, l, ll, z, t, j, L };
        LenMod len = LenMod::None;
        if (p[0] == 'h' && p[1] == 'h') {
            len = LenMod::hh;
            p += 2;
        } else if (p[0] == 'h') {
            len = LenMod::h;
            ++p;
        } else if (p[0] == 'l' && p[1] == 'l') {
            len = LenMod::ll;
            p += 2;
        } else if (p[0] == 'l') {
            len = LenMod::l;
            ++p;
        } else if (p[0] == 'z') {
            len = LenMod::z;
            ++p;
        } else if (p[0] == 't') {
            len = LenMod::t;
            ++p;
        } else if (p[0] == 'j') {
            len = LenMod::j;
            ++p;
        } else if (p[0] == 'L') {
            len = LenMod::L;
            ++p;
        }

        if (*p == '\0') {
            result.append(spec_start, static_cast<size_t>(p - spec_start));
            break;
        }
        char conv = *p++;
        std::string spec(spec_start, static_cast<size_t>(p - spec_start));

        auto append_formatted = [&](auto value) {
            char stack_buf[256];
            int n = 0;
            if (dyn_width && dyn_prec) {
                n = std::snprintf(stack_buf, sizeof(stack_buf), spec.c_str(), width_val, prec_val, value);
            } else if (dyn_width) {
                n = std::snprintf(stack_buf, sizeof(stack_buf), spec.c_str(), width_val, value);
            } else if (dyn_prec) {
                n = std::snprintf(stack_buf, sizeof(stack_buf), spec.c_str(), prec_val, value);
            } else {
                n = std::snprintf(stack_buf, sizeof(stack_buf), spec.c_str(), value);
            }
            if (n <= 0) return;
            if (static_cast<size_t>(n) < sizeof(stack_buf)) {
                result.append(stack_buf, static_cast<size_t>(n));
            } else {
                std::string dyn(static_cast<size_t>(n) + 1, '\0');
                if (dyn_width && dyn_prec) {
                    std::snprintf(dyn.data(), dyn.size(), spec.c_str(), width_val, prec_val, value);
                } else if (dyn_width) {
                    std::snprintf(dyn.data(), dyn.size(), spec.c_str(), width_val, value);
                } else if (dyn_prec) {
                    std::snprintf(dyn.data(), dyn.size(), spec.c_str(), prec_val, value);
                } else {
                    std::snprintf(dyn.data(), dyn.size(), spec.c_str(), value);
                }
                result.append(dyn.data(), static_cast<size_t>(n));
            }
        };

        switch (conv) {
            case 'd':
            case 'i': {
                if (len == LenMod::ll || len == LenMod::l || len == LenMod::z ||
                    len == LenMod::t || len == LenMod::j) {
                    append_formatted(static_cast<long long>(cursor.next_i64()));
                } else {
                    append_formatted(static_cast<int>(cursor.next_i32()));
                }
                break;
            }
            case 'u':
            case 'o':
            case 'x':
            case 'X': {
                if (len == LenMod::ll || len == LenMod::l || len == LenMod::z ||
                    len == LenMod::t || len == LenMod::j) {
                    append_formatted(static_cast<unsigned long long>(cursor.next_u64()));
                } else {
                    append_formatted(static_cast<unsigned int>(cursor.next_u32()));
                }
                break;
            }
            case 'c': {
                append_formatted(static_cast<int>(cursor.next_i32()));
                break;
            }
            case 's': {
                const char* s = static_cast<const char*>(cursor.next_ptr());
                append_formatted(s ? s : "(null)");
                break;
            }
            case 'p': {
                append_formatted(cursor.next_ptr());
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            case 'a':
            case 'A': {
                if (len == LenMod::L) {
                    // Android long double is binary128. Darwin arm64 lacks
                    // __float128, and its libc expects a double for %f.
                    A64Vector v = cursor.next_v128();
#if defined(__SIZEOF_FLOAT128__)
                    __float128 q = 0;
                    std::memcpy(&q, &v, sizeof(q));
#else
                    int exp = int((v[1] >> 48) & 0x7fff);
                    double frac = std::ldexp(double(v[1] & 0xffffffffffffull), -48)
                                + std::ldexp(double(v[0]), -112);
                    double q = exp == 0x7fff ? (frac ? NAN : INFINITY)
                                            : std::ldexp((exp ? 1.0 : 0.0) + frac,
                                                         (exp ? exp : 1) - 16383);
                    if (v[1] >> 63) q = -q;
#endif
                    auto pos = spec.rfind('L');
                    if (pos != std::string::npos) spec.erase(pos, 1);
                    append_formatted(static_cast<double>(q));
                } else {
                    append_formatted(cursor.next_f64());
                }
                break;
            }
            case 'n': {
                void* out_n = cursor.next_ptr();
                if (out_n) {
                    if (len == LenMod::ll || len == LenMod::l || len == LenMod::z) {
                        *static_cast<long long*>(out_n) = static_cast<long long>(result.size());
                    } else if (len == LenMod::h) {
                        *static_cast<short*>(out_n) = static_cast<short>(result.size());
                    } else if (len == LenMod::hh) {
                        *static_cast<signed char*>(out_n) = static_cast<signed char>(result.size());
                    } else {
                        *static_cast<int*>(out_n) = static_cast<int>(result.size());
                    }
                }
                break;
            }
            default:
                result.append(spec);
                break;
        }
    }
    return result;
}

int format_aapcs64_printf(char* out, size_t out_cap, const char* fmt, Aapcs64ArgCursor& cursor) {
    std::string formatted = format_aapcs64_string(fmt, cursor);
    if (out && out_cap > 0) {
        size_t copy_len = formatted.size() < (out_cap - 1) ? formatted.size() : (out_cap - 1);
        if (copy_len > 0) {
            std::memcpy(out, formatted.data(), copy_len);
        }
        out[copy_len] = '\0';
    }
    return static_cast<int>(formatted.size());
}

JniShorty parse_jni_descriptor_or_shorty(const char* s) {
    JniShorty out;
    if (!s || s[0] == '\0') {
        out.shorty_error = true;
        return out;
    }

    auto is_shorty_char = [](char c, bool allow_void) {
        switch (c) {
            case 'Z':
            case 'B':
            case 'C':
            case 'S':
            case 'I':
            case 'J':
            case 'F':
            case 'D':
            case 'L':
                return true;
            case 'V':
                return allow_void;
            default:
                return false;
        }
    };

    if (s[0] != '(') {
        // Compact ART shorty: first char is return type, remaining chars are param types.
        if (!is_shorty_char(s[0], /*allow_void=*/true)) {
            out.shorty_error = true;
            return out;
        }
        out.ret = s[0];
        for (const char* p = s + 1; *p != '\0'; ++p) {
            if (!is_shorty_char(*p, /*allow_void=*/false)) {
                out.shorty_error = true;
                return out;
            }
            out.params.push_back(*p);
        }
        return out;
    }

    // Full JVM descriptor: "(params)ret"
    const char* p = s + 1;
    while (*p != '\0' && *p != ')') {
        switch (*p) {
            case 'Z':
            case 'B':
            case 'C':
            case 'S':
            case 'I':
            case 'J':
            case 'F':
            case 'D':
                out.params.push_back(*p++);
                break;
            case 'L': {
                out.params.push_back('L');
                while (*p != '\0' && *p != ';') ++p;
                if (*p != ';') {
                    out.shorty_error = true;
                    return out;
                }
                ++p;
                break;
            }
            case '[': {
                out.params.push_back('L');
                while (*p == '[') ++p;
                if (*p == 'L') {
                    while (*p != '\0' && *p != ';') ++p;
                    if (*p != ';') {
                        out.shorty_error = true;
                        return out;
                    }
                    ++p;
                } else if (is_shorty_char(*p, /*allow_void=*/false)) {
                    ++p;
                } else {
                    out.shorty_error = true;
                    return out;
                }
                break;
            }
            default:
                out.shorty_error = true;
                return out;
        }
    }
    if (*p != ')') {
        out.shorty_error = true;
        return out;
    }
    ++p;
    if (*p == '[') {
        out.ret = 'L';
    } else if (*p == 'L') {
        out.ret = 'L';
    } else if (is_shorty_char(*p, /*allow_void=*/true)) {
        out.ret = *p;
    } else {
        out.shorty_error = true;
    }
    return out;
}

}  // namespace artlet::guest::translate
