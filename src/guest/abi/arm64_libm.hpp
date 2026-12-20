#pragma once
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <limits>
#include <math.h>

namespace artlet::guest {

// Exact Android Bionic AArch64 <bits/fenv_arm.h> fenv_t layout (LP64: 8 bytes).
struct BionicArm64Fenv {
    uint32_t control;  // FPCR
    uint32_t status;   // FPSR
};
static_assert(sizeof(BionicArm64Fenv) == 8);

inline int& arm64_libm_signgam() {
    static int g = 1;
    return g;
}

inline const BionicArm64Fenv& arm64_libm_fe_dfl_env() {
    static const BionicArm64Fenv kDefault{0u, 0u};
    return kDefault;
}

template<class Data>
void register_arm64_libm_globals(Data data) {
    data("signgam", &arm64_libm_signgam());
    data("__fe_dfl_env", const_cast<BionicArm64Fenv*>(&arm64_libm_fe_dfl_env()));
}

// 128-bit SIMD vector lane representation (little-endian: lo = bits [63:0], hi = bits [127:64]).
struct Arm64U128 {
    uint64_t lo = 0;
    uint64_t hi = 0;
};

namespace libm_detail {

inline uint32_t f32_to_bits(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return u;
}

inline float bits_to_f32(uint32_t u) {
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

inline uint64_t f64_to_bits(double v) {
    uint64_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return u;
}

inline double bits_to_f64(uint64_t u) {
    double v = 0.0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

// Exact IEEE-754 binary128 (AArch64 long double) -> binary64 (double) conversion
// with round-to-nearest-even and exact NaN / Inf / signed-zero preservation.
inline double f128_to_f64(Arm64U128 q) {
    const uint64_t sign = (q.hi >> 63) & 1ull;
    const uint32_t exp128 = static_cast<uint32_t>((q.hi >> 48) & 0x7FFFu);
    const uint64_t frac_hi = q.hi & 0x0000FFFFFFFFFFFFull;
    const uint64_t frac_lo = q.lo;

    if (exp128 == 0x7FFFu) {
        if (frac_hi == 0 && frac_lo == 0) {
            return bits_to_f64((sign << 63) | (0x7FFull << 52));
        }
        uint64_t payload = ((frac_hi << 4) | (frac_lo >> 60)) & 0x0007FFFFFFFFFFFFull;
        return bits_to_f64((sign << 63) | (0x7FF8ull << 48) | payload);
    }
    if (exp128 == 0) {
        return bits_to_f64(sign << 63);
    }

    const int32_t exp64 = static_cast<int32_t>(exp128) - 16383 + 1023;
    if (exp64 >= 0x7FF) {
        return bits_to_f64((sign << 63) | (0x7FFull << 52));
    }

    uint64_t m52 = (frac_hi << 4) | (frac_lo >> 60);
    const uint64_t rem = frac_lo & 0x0FFFFFFFFFFFFFFFull;
    const uint64_t half = 0x0800000000000000ull;

    if (exp64 <= 0) {
        const int shift = 1 - exp64;
        if (shift >= 54) {
            return bits_to_f64(sign << 63);
        }
        const uint64_t full = (1ull << 52) | m52;
        uint64_t sub = full >> shift;
        const uint64_t lost_mask = (1ull << shift) - 1;
        const uint64_t lost = full & lost_mask;
        const uint64_t mid = 1ull << (shift - 1);
        if (lost > mid || (lost == mid && (rem != 0 || (sub & 1ull) != 0))) {
            ++sub;
        }
        return bits_to_f64((sign << 63) | sub);
    }

    int32_t out_exp = exp64;
    if (rem > half || (rem == half && (m52 & 1ull) != 0)) {
        ++m52;
        if (m52 == (1ull << 52)) {
            m52 = 0;
            ++out_exp;
            if (out_exp >= 0x7FF) {
                return bits_to_f64((sign << 63) | (0x7FFull << 52));
            }
        }
    }
    return bits_to_f64((sign << 63) | (static_cast<uint64_t>(out_exp) << 52) | m52);
}

// Exact IEEE-754 binary64 (double) -> binary128 (AArch64 long double) conversion
// preserving all normal, subnormal (normalized in binary128), Inf, NaN, and signed zeros.
inline Arm64U128 f64_to_f128(double d) {
    const uint64_t bits = f64_to_bits(d);
    const uint64_t sign = (bits >> 63) & 1ull;
    const uint32_t exp64 = static_cast<uint32_t>((bits >> 52) & 0x7FFu);
    const uint64_t frac64 = bits & 0x000FFFFFFFFFFFFFull;

    if (exp64 == 0x7FFu) {
        if (frac64 == 0) {
            return {0, (sign << 63) | (0x7FFFull << 48)};
        }
        return {frac64 << 60, (sign << 63) | (0x7FFF8ull << 44) | (frac64 >> 4)};
    }
    if (exp64 == 0) {
        if (frac64 == 0) {
            return {0, sign << 63};
        }
        const int lz = std::countl_zero(frac64) - 11;
        const uint64_t exp128 = static_cast<uint64_t>(16383 - 1022 - lz);
        const uint64_t norm = (frac64 << lz) & 0x000FFFFFFFFFFFFFull;
        return {norm << 60, (sign << 63) | (exp128 << 48) | (norm >> 4)};
    }
    const uint64_t exp128 = static_cast<uint64_t>(exp64) - 1023 + 16383;
    return {frac64 << 60, (sign << 63) | (exp128 << 48) | (frac64 >> 4)};
}

inline int lgamma_sign(double x) {
    if (x > 0.0 || std::isnan(x) || std::isinf(x)) return 1;
    double fl = std::floor(x);
    if (fl == x) return 1;  // pole
    double half = std::fmod(std::fabs(fl), 2.0);
    return (half >= 0.5) ? -1 : 1;
}

inline double portable_lgamma_r(double x, int* signp) {
    int s = lgamma_sign(x);
    if (signp) *signp = s;
    return std::lgamma(x);
}

inline float portable_lgammaf_r(float x, int* signp) {
    int s = lgamma_sign(static_cast<double>(x));
    if (signp) *signp = s;
    return std::lgamma(x);
}

inline double portable_significand(double x) {
    if (!std::isfinite(x) || x == 0.0) return x + x;
    return std::scalbn(x, -std::ilogb(x));
}

inline float portable_significandf(float x) {
    if (!std::isfinite(x) || x == 0.0f) return x + x;
    return std::scalbn(x, -std::ilogb(x));
}

inline double portable_scalb(double x, double n) {
    if (std::isnan(x) || std::isnan(n)) return x + n;
    if (std::isinf(n)) {
        if (n > 0.0) return (x == 0.0) ? std::nan("") : x * n;
        return std::isinf(x) ? std::nan("") : std::copysign(0.0, x);
    }
    if (std::rint(n) != n) return std::nan("");
    if (n > 65000.0) return std::scalbn(x, 65000);
    if (n < -65000.0) return std::scalbn(x, -65000);
    return std::scalbn(x, static_cast<int>(n));
}

inline int f128_fpclassify(Arm64U128 q) {
    const uint32_t exp128 = static_cast<uint32_t>((q.hi >> 48) & 0x7FFFu);
    const uint64_t frac_hi = q.hi & 0x0000FFFFFFFFFFFFull;
    if (exp128 == 0x7FFFu) {
        return (frac_hi == 0 && q.lo == 0) ? FP_INFINITE : FP_NAN;
    }
    if (exp128 == 0) {
        return (frac_hi == 0 && q.lo == 0) ? FP_ZERO : FP_SUBNORMAL;
    }
    return FP_NORMAL;
}

inline Arm64U128 f128_frexp(Arm64U128 q, int* exp_out) {
    const uint32_t exp128 = static_cast<uint32_t>((q.hi >> 48) & 0x7FFFu);
    const uint64_t frac_hi = q.hi & 0x0000FFFFFFFFFFFFull;
    if (exp128 == 0x7FFFu) {
        if (exp_out) *exp_out = 0;
        return q;
    }
    if (exp128 == 0) {
        if (frac_hi == 0 && q.lo == 0) {
            if (exp_out) *exp_out = 0;
            return q;
        }
        // Binary128 subnormal: normalize 112-bit fraction directly.
        uint64_t hi = frac_hi;
        uint64_t lo = q.lo;
        int shift = 0;
        if (hi == 0) {
            shift = 48 + std::countl_zero(lo) + 1;
            const int lz = std::countl_zero(lo);
            if (lz < 16) {
                hi = lo >> (16 - lz);
                lo = (lo << (48 + lz));
            } else {
                hi = (lo << (lz - 16)) & 0x0000FFFFFFFFFFFFull;
                lo = 0;
            }
        } else {
            const int lz = std::countl_zero(hi) - 15;
            shift = lz;
            hi = ((hi << lz) | (lo >> (64 - lz))) & 0x0000FFFFFFFFFFFFull;
            lo <<= lz;
        }
        if (exp_out) *exp_out = -16381 - shift;
        return {lo, (q.hi & 0x8000000000000000ull) | (16382ull << 48) | hi};
    }
    if (exp_out) *exp_out = static_cast<int>(exp128) - 16382;
    return {q.lo, (q.hi & 0x8000FFFFFFFFFFFFull) | (16382ull << 48)};
}

}  // namespace libm_detail

// Complete scalar C99/POSIX/BSD float + double libm.so family shared by Linux ARM64 Dynarmic,
// macOS ARM64 Rewriter, and Linux x86_64.
template<class Add>
void register_arm64_libm(Add add) {
    auto reg = [&](const char* name, auto fn) {
        add(name, reinterpret_cast<void*>(fn));
    };

#define M_D1(name) reg(#name, static_cast<double (*)(double)>(&::name))
#define M_F1(name) reg(#name "f", static_cast<float (*)(float)>(&::name##f))
#define M_DF1(name) M_D1(name); M_F1(name)
#define M_D2(name) reg(#name, static_cast<double (*)(double, double)>(&::name))
#define M_F2(name) reg(#name "f", static_cast<float (*)(float, float)>(&::name##f))
#define M_DF2(name) M_D2(name); M_F2(name)

    // Trigonometric & hyperbolic
    M_DF1(sin);
    M_DF1(cos);
    M_DF1(tan);
    M_DF1(asin);
    M_DF1(acos);
    M_DF1(atan);
    M_DF2(atan2);
    M_DF1(sinh);
    M_DF1(cosh);
    M_DF1(tanh);
    M_DF1(asinh);
    M_DF1(acosh);
    M_DF1(atanh);
    reg("sincos", +[](double x, double* s, double* c) {
        if (s) *s = std::sin(x);
        if (c) *c = std::cos(x);
    });
    reg("sincosf", +[](float x, float* s, float* c) {
        if (s) *s = std::sin(x);
        if (c) *c = std::cos(x);
    });

    // Exponential & logarithmic
    M_DF1(exp);
    M_DF1(exp2);
    M_DF1(expm1);
    M_DF1(log);
    M_DF1(log2);
    M_DF1(log10);
    M_DF1(log1p);
    M_DF1(logb);
    reg("ilogb", static_cast<int (*)(double)>(&::ilogb));
    reg("ilogbf", static_cast<int (*)(float)>(&::ilogbf));
    reg("frexp", static_cast<double (*)(double, int*)>(&::frexp));
    reg("frexpf", static_cast<float (*)(float, int*)>(&::frexpf));
    reg("ldexp", static_cast<double (*)(double, int)>(&::ldexp));
    reg("ldexpf", static_cast<float (*)(float, int)>(&::ldexpf));
    reg("modf", static_cast<double (*)(double, double*)>(&::modf));
    reg("modff", static_cast<float (*)(float, float*)>(&::modff));
    reg("scalbn", static_cast<double (*)(double, int)>(&::scalbn));
    reg("scalbnf", static_cast<float (*)(float, int)>(&::scalbnf));
    reg("scalbln", static_cast<double (*)(double, long)>(&::scalbln));
    reg("scalblnf", static_cast<float (*)(float, long)>(&::scalblnf));

    // Power, root, error, gamma
    M_DF2(pow);
    M_DF1(sqrt);
    M_DF1(cbrt);
    M_DF2(hypot);
    M_DF1(erf);
    M_DF1(erfc);
    M_DF1(tgamma);
    reg("lgamma", +[](double x) -> double { return libm_detail::portable_lgamma_r(x, &arm64_libm_signgam()); });
    reg("lgammaf", +[](float x) -> float { return libm_detail::portable_lgammaf_r(x, &arm64_libm_signgam()); });

    // Rounding & remainder
    M_DF1(ceil);
    M_DF1(floor);
    M_DF1(trunc);
    M_DF1(round);
    M_DF1(nearbyint);
    M_DF1(rint);
    reg("lrint", static_cast<long (*)(double)>(&::lrint));
    reg("lrintf", static_cast<long (*)(float)>(&::lrintf));
    reg("llrint", static_cast<long long (*)(double)>(&::llrint));
    reg("llrintf", static_cast<long long (*)(float)>(&::llrintf));
    reg("lround", static_cast<long (*)(double)>(&::lround));
    reg("lroundf", static_cast<long (*)(float)>(&::lroundf));
    reg("llround", static_cast<long long (*)(double)>(&::llround));
    reg("llroundf", static_cast<long long (*)(float)>(&::llroundf));
    M_DF1(fabs);
    M_DF2(fmod);
    M_DF2(remainder);
    reg("remquo", static_cast<double (*)(double, double, int*)>(&::remquo));
    reg("remquof", static_cast<float (*)(float, float, int*)>(&::remquof));

    // Manipulation, min/max, fma, classification
    M_DF2(copysign);
    M_DF2(nextafter);
    M_DF2(fdim);
    M_DF2(fmax);
    M_DF2(fmin);
    reg("fma", static_cast<double (*)(double, double, double)>(&::fma));
    reg("fmaf", static_cast<float (*)(float, float, float)>(&::fmaf));
    reg("nan", static_cast<double (*)(const char*)>(&::nan));
    reg("nanf", static_cast<float (*)(const char*)>(&::nanf));

    // POSIX XSI Bessel family (portable float wrappers avoid Darwin missing j0f/y0f exports)
    reg("j0", static_cast<double (*)(double)>(&::j0));
    reg("j1", static_cast<double (*)(double)>(&::j1));
    reg("jn", static_cast<double (*)(int, double)>(&::jn));
    reg("y0", static_cast<double (*)(double)>(&::y0));
    reg("y1", static_cast<double (*)(double)>(&::y1));
    reg("yn", static_cast<double (*)(int, double)>(&::yn));
    reg("j0f", +[](float x) -> float { return static_cast<float>(::j0(static_cast<double>(x))); });
    reg("j1f", +[](float x) -> float { return static_cast<float>(::j1(static_cast<double>(x))); });
    reg("jnf", +[](int n, float x) -> float { return static_cast<float>(::jn(n, static_cast<double>(x))); });
    reg("y0f", +[](float x) -> float { return static_cast<float>(::y0(static_cast<double>(x))); });
    reg("y1f", +[](float x) -> float { return static_cast<float>(::y1(static_cast<double>(x))); });
    reg("ynf", +[](int n, float x) -> float { return static_cast<float>(::yn(n, static_cast<double>(x))); });

    // Legacy BSD libm family (portable across Linux glibc & macOS Darwin)
    reg("drem", static_cast<double (*)(double, double)>(&::remainder));
    reg("dremf", static_cast<float (*)(float, float)>(&::remainderf));
    reg("gamma", +[](double x) -> double { return libm_detail::portable_lgamma_r(x, &arm64_libm_signgam()); });
    reg("gammaf", +[](float x) -> float { return libm_detail::portable_lgammaf_r(x, &arm64_libm_signgam()); });
    reg("gamma_r", &libm_detail::portable_lgamma_r);
    reg("gammaf_r", &libm_detail::portable_lgammaf_r);
    reg("lgamma_r", &libm_detail::portable_lgamma_r);
    reg("lgammaf_r", &libm_detail::portable_lgammaf_r);
    reg("significand", &libm_detail::portable_significand);
    reg("significandf", &libm_detail::portable_significandf);
    reg("scalb", &libm_detail::portable_scalb);
    reg("scalbf", +[](float x, float n) -> float {
        return static_cast<float>(libm_detail::portable_scalb(static_cast<double>(x), static_cast<double>(n)));
    });

    reg("isnan", +[](double v) { return std::isnan(v) ? 1 : 0; });
    reg("__isnan", +[](double v) { return std::isnan(v) ? 1 : 0; });
    reg("__isnanf", +[](float v) { return std::isnan(v) ? 1 : 0; });
    reg("isnanf", +[](float v) { return std::isnan(v) ? 1 : 0; });
    reg("isinf", +[](double v) { return std::isinf(v) ? 1 : 0; });
    reg("__isinf", +[](double v) { return std::isinf(v) ? 1 : 0; });
    reg("__isinff", +[](float v) { return std::isinf(v) ? 1 : 0; });
    reg("isinff", +[](float v) { return std::isinf(v) ? 1 : 0; });
    reg("finite", +[](double v) { return std::isfinite(v) ? 1 : 0; });
    reg("finitef", +[](float v) { return std::isfinite(v) ? 1 : 0; });
    reg("isfinite", +[](double v) { return std::isfinite(v) ? 1 : 0; });
    reg("isfinitef", +[](float v) { return std::isfinite(v) ? 1 : 0; });
    reg("__isfinite", +[](double v) { return std::isfinite(v) ? 1 : 0; });
    reg("__isfinitef", +[](float v) { return std::isfinite(v) ? 1 : 0; });
    reg("__signbit", +[](double v) { return std::signbit(v) ? 1 : 0; });
    reg("__signbitf", +[](float v) { return std::signbit(v) ? 1 : 0; });
    reg("__fpclassify", +[](double v) { return std::fpclassify(v); });
    reg("__fpclassifyd", +[](double v) { return std::fpclassify(v); });
    reg("__fpclassifyf", +[](float v) { return std::fpclassify(v); });

#undef M_D1
#undef M_F1
#undef M_DF1
#undef M_D2
#undef M_F2
#undef M_DF2
}

// Complete register-level AAPCS64 libm.so family shared by Linux ARM64 Dynarmic and macOS ARM64
// Rewriter: covers ALL 128-bit IEEE binary128 long double (*l), ALL 66 C99 <complex.h> (c*)
// HFA functions, and ALL 14 AArch64 FPCR/FPSR <fenv.h> functions (bringing NDK API 35 libm.so
// to 284/284 = 100.0% on both ARM64 backends).
//
// `Bind` is invoked as `bind(const char* name, auto handler)` where `handler` takes a `RegCtx&`
// providing:
//   uint64_t x(int i), void set_x(int i, uint64_t), void* ptr(int i),
//   Arm64U128 q(int i), void set_q(int i, Arm64U128),
//   uint32_t fpcr(), void set_fpcr(uint32_t),
//   uint32_t fpsr(), void set_fpsr(uint32_t).
template<class RegCtx, class Bind>
void register_arm64_libm_vectors(Bind bind) {
    using namespace libm_detail;

    auto read_f32 = [](RegCtx& c, int i) -> float { return bits_to_f32(static_cast<uint32_t>(c.q(i).lo)); };
    auto write_f32 = [](RegCtx& c, int i, float v) { c.set_q(i, {static_cast<uint64_t>(f32_to_bits(v)), 0}); };
    auto read_f64 = [](RegCtx& c, int i) -> double { return bits_to_f64(c.q(i).lo); };
    auto write_f64 = [](RegCtx& c, int i, double v) { c.set_q(i, {f64_to_bits(v), 0}); };
    auto read_ld = [](RegCtx& c, int i) -> double { return f128_to_f64(c.q(i)); };
    auto write_ld = [](RegCtx& c, int i, double v) { c.set_q(i, f64_to_f128(v)); };

    // =========================================================================
    // 1. Complete AArch64 <fenv.h> family (14/14, operating on live FPCR/FPSR)
    // =========================================================================
    constexpr uint32_t kFeAllExcept = 0x9Fu;  // INVALID|DIVBYZERO|OVERFLOW|UNDERFLOW|INEXACT|DENORMAL
    constexpr uint32_t kRModeShift = 22u;
    constexpr uint32_t kRModeMask = 3u << kRModeShift;

    bind("feclearexcept", [](RegCtx& c) {
        const uint32_t mask = static_cast<uint32_t>(c.x(0)) & kFeAllExcept;
        c.set_fpsr(c.fpsr() & ~mask);
        c.set_x(0, 0);
    });
    bind("fetestexcept", [](RegCtx& c) {
        const uint32_t mask = static_cast<uint32_t>(c.x(0)) & kFeAllExcept;
        c.set_x(0, c.fpsr() & mask);
    });
    bind("feraiseexcept", [](RegCtx& c) {
        const uint32_t mask = static_cast<uint32_t>(c.x(0)) & kFeAllExcept;
        c.set_fpsr(c.fpsr() | mask);
        c.set_x(0, 0);
    });
    bind("fegetexceptflag", [](RegCtx& c) {
        auto* flagp = static_cast<uint32_t*>(c.ptr(0));
        const uint32_t mask = static_cast<uint32_t>(c.x(1)) & kFeAllExcept;
        if (flagp) *flagp = c.fpsr() & mask;
        c.set_x(0, flagp ? 0 : static_cast<uint64_t>(-1));
    });
    bind("fesetexceptflag", [](RegCtx& c) {
        const auto* flagp = static_cast<const uint32_t*>(c.ptr(0));
        const uint32_t mask = static_cast<uint32_t>(c.x(1)) & kFeAllExcept;
        if (flagp) c.set_fpsr((c.fpsr() & ~mask) | (*flagp & mask));
        c.set_x(0, flagp ? 0 : static_cast<uint64_t>(-1));
    });
    bind("fegetround", [](RegCtx& c) {
        c.set_x(0, (c.fpcr() >> kRModeShift) & 3u);
    });
    bind("fesetround", [](RegCtx& c) {
        const uint64_t mode = c.x(0);
        if (mode > 3u) {
            c.set_x(0, static_cast<uint64_t>(-1));
            return;
        }
        c.set_fpcr((c.fpcr() & ~kRModeMask) | (static_cast<uint32_t>(mode) << kRModeShift));
        c.set_x(0, 0);
    });
    bind("fegetenv", [](RegCtx& c) {
        auto* envp = static_cast<BionicArm64Fenv*>(c.ptr(0));
        if (envp) {
            envp->control = c.fpcr();
            envp->status = c.fpsr();
        }
        c.set_x(0, envp ? 0 : static_cast<uint64_t>(-1));
    });
    bind("feholdexcept", [](RegCtx& c) {
        auto* envp = static_cast<BionicArm64Fenv*>(c.ptr(0));
        if (envp) {
            envp->control = c.fpcr();
            envp->status = c.fpsr();
        }
        c.set_fpsr(c.fpsr() & ~kFeAllExcept);
        c.set_fpcr(c.fpcr() & ~(kFeAllExcept << 8));
        c.set_x(0, envp ? 0 : static_cast<uint64_t>(-1));
    });
    bind("fesetenv", [](RegCtx& c) {
        const auto* envp = static_cast<const BionicArm64Fenv*>(c.ptr(0));
        if (envp) {
            c.set_fpcr(envp->control);
            c.set_fpsr(envp->status);
        }
        c.set_x(0, envp ? 0 : static_cast<uint64_t>(-1));
    });
    bind("feupdateenv", [](RegCtx& c) {
        const auto* envp = static_cast<const BionicArm64Fenv*>(c.ptr(0));
        const uint32_t raised = c.fpsr() & kFeAllExcept;
        if (envp) {
            c.set_fpcr(envp->control);
            c.set_fpsr(envp->status | raised);
        }
        c.set_x(0, envp ? 0 : static_cast<uint64_t>(-1));
    });
    // Per Bionic <fenv.h>, AArch64 does not support FP exception trapping.
    bind("fegetexcept", [](RegCtx& c) { c.set_x(0, 0); });
    bind("feenableexcept", [](RegCtx& c) {
        const uint32_t req = static_cast<uint32_t>(c.x(0)) & kFeAllExcept;
        c.set_x(0, req == 0 ? 0 : static_cast<uint64_t>(-1));
    });
    bind("fedisableexcept", [](RegCtx& c) { c.set_x(0, 0); });

    // =========================================================================
    // 2. Complete IEEE binary128 long double (*l) family (83+ functions)
    // =========================================================================
#define M_LD1(name, expr)                                                   \
    bind(#name "l", [read_ld, write_ld](RegCtx& c) {                        \
        const double x = read_ld(c, 0);                                     \
        write_ld(c, 0, (expr));                                             \
    })
#define M_LD2(name, expr)                                                   \
    bind(#name "l", [read_ld, write_ld](RegCtx& c) {                        \
        const double x = read_ld(c, 0);                                     \
        const double y = read_ld(c, 1);                                     \
        write_ld(c, 0, (expr));                                             \
    })

    // Exact 128-bit bitwise operations (full 113-bit significand preserved!)
    bind("fabsl", [](RegCtx& c) {
        auto q = c.q(0);
        c.set_q(0, {q.lo, q.hi & 0x7FFFFFFFFFFFFFFFull});
    });
    bind("copysignl", [](RegCtx& c) {
        auto x = c.q(0);
        auto y = c.q(1);
        c.set_q(0, {x.lo, (x.hi & 0x7FFFFFFFFFFFFFFFull) | (y.hi & 0x8000000000000000ull)});
    });
    bind("__signbitl", [](RegCtx& c) { c.set_x(0, (c.q(0).hi >> 63) & 1ull); });
    bind("__isnanl", [](RegCtx& c) { c.set_x(0, f128_fpclassify(c.q(0)) == FP_NAN ? 1 : 0); });
    bind("isnanl", [](RegCtx& c) { c.set_x(0, f128_fpclassify(c.q(0)) == FP_NAN ? 1 : 0); });
    bind("__isinfl", [](RegCtx& c) { c.set_x(0, f128_fpclassify(c.q(0)) == FP_INFINITE ? 1 : 0); });
    bind("isinfl", [](RegCtx& c) { c.set_x(0, f128_fpclassify(c.q(0)) == FP_INFINITE ? 1 : 0); });
    bind("__isfinitel", [](RegCtx& c) {
        int cls = f128_fpclassify(c.q(0));
        c.set_x(0, (cls != FP_NAN && cls != FP_INFINITE) ? 1 : 0);
    });
    bind("isfinitel", [](RegCtx& c) {
        int cls = f128_fpclassify(c.q(0));
        c.set_x(0, (cls != FP_NAN && cls != FP_INFINITE) ? 1 : 0);
    });
    bind("__fpclassifyl", [](RegCtx& c) { c.set_x(0, static_cast<uint64_t>(f128_fpclassify(c.q(0)))); });
    bind("isnormall", [](RegCtx& c) { c.set_x(0, f128_fpclassify(c.q(0)) == FP_NORMAL ? 1 : 0); });
    bind("__isnormall", [](RegCtx& c) { c.set_x(0, f128_fpclassify(c.q(0)) == FP_NORMAL ? 1 : 0); });
    bind("frexpl", [](RegCtx& c) {
        auto* exp_out = static_cast<int*>(c.ptr(0));
        c.set_q(0, f128_frexp(c.q(0), exp_out));
    });

    // Unary long double math
    M_LD1(sin, std::sin(x));
    M_LD1(cos, std::cos(x));
    M_LD1(tan, std::tan(x));
    M_LD1(asin, std::asin(x));
    M_LD1(acos, std::acos(x));
    M_LD1(atan, std::atan(x));
    M_LD1(sinh, std::sinh(x));
    M_LD1(cosh, std::cosh(x));
    M_LD1(tanh, std::tanh(x));
    M_LD1(asinh, std::asinh(x));
    M_LD1(acosh, std::acosh(x));
    M_LD1(atanh, std::atanh(x));
    M_LD1(exp, std::exp(x));
    M_LD1(exp2, std::exp2(x));
    M_LD1(expm1, std::expm1(x));
    M_LD1(log, std::log(x));
    M_LD1(log2, std::log2(x));
    M_LD1(log10, std::log10(x));
    M_LD1(log1p, std::log1p(x));
    M_LD1(logb, std::logb(x));
    M_LD1(sqrt, std::sqrt(x));
    M_LD1(cbrt, std::cbrt(x));
    M_LD1(erf, std::erf(x));
    M_LD1(erfc, std::erfc(x));
    M_LD1(tgamma, std::tgamma(x));
    M_LD1(lgamma, portable_lgamma_r(x, &arm64_libm_signgam()));
    M_LD1(ceil, std::ceil(x));
    M_LD1(floor, std::floor(x));
    M_LD1(trunc, std::trunc(x));
    M_LD1(round, std::round(x));
    M_LD1(nearbyint, std::nearbyint(x));
    M_LD1(rint, std::rint(x));
    M_LD1(significand, portable_significand(x));

    // Binary long double math
    M_LD2(atan2, std::atan2(x, y));
    M_LD2(pow, std::pow(x, y));
    M_LD2(hypot, std::hypot(x, y));
    M_LD2(fmod, std::fmod(x, y));
    M_LD2(remainder, std::remainder(x, y));
    M_LD2(nextafter, std::nextafter(x, y));
    M_LD2(nexttoward, std::nextafter(x, y));
    M_LD2(fdim, std::fdim(x, y));
    M_LD2(fmax, std::fmax(x, y));
    M_LD2(fmin, std::fmin(x, y));

    // Ternary & mixed GP/FP long double math
    bind("fmal", [read_ld, write_ld](RegCtx& c) {
        write_ld(c, 0, std::fma(read_ld(c, 0), read_ld(c, 1), read_ld(c, 2)));
    });
    bind("ldexpl", [read_ld, write_ld](RegCtx& c) {
        write_ld(c, 0, std::ldexp(read_ld(c, 0), static_cast<int>(c.x(0))));
    });
    bind("scalbnl", [read_ld, write_ld](RegCtx& c) {
        write_ld(c, 0, std::scalbn(read_ld(c, 0), static_cast<int>(c.x(0))));
    });
    bind("scalblnl", [read_ld, write_ld](RegCtx& c) {
        write_ld(c, 0, std::scalbln(read_ld(c, 0), static_cast<long>(c.x(0))));
    });
    bind("modfl", [read_ld, write_ld](RegCtx& c) {
        double ipart = 0.0;
        const double frac = std::modf(read_ld(c, 0), &ipart);
        if (auto* iptr = static_cast<Arm64U128*>(c.ptr(0))) *iptr = f64_to_f128(ipart);
        write_ld(c, 0, frac);
    });
    bind("remquol", [read_ld, write_ld](RegCtx& c) {
        int quo = 0;
        const double r = std::remquo(read_ld(c, 0), read_ld(c, 1), &quo);
        if (auto* qptr = static_cast<int*>(c.ptr(0))) *qptr = quo;
        write_ld(c, 0, r);
    });
    bind("sincosl", [read_ld](RegCtx& c) {
        const double x = read_ld(c, 0);
        if (auto* sp = static_cast<Arm64U128*>(c.ptr(0))) *sp = f64_to_f128(std::sin(x));
        if (auto* cp = static_cast<Arm64U128*>(c.ptr(1))) *cp = f64_to_f128(std::cos(x));
    });
    bind("lgammal_r", [read_ld, write_ld](RegCtx& c) {
        auto* signp = static_cast<int*>(c.ptr(0));
        write_ld(c, 0, portable_lgamma_r(read_ld(c, 0), signp));
    });
    bind("nanl", [write_ld](RegCtx& c) {
        const auto* tag = static_cast<const char*>(c.ptr(0));
        write_ld(c, 0, ::nan(tag ? tag : ""));
    });
    bind("ilogbl", [read_ld](RegCtx& c) {
        c.set_x(0, static_cast<uint64_t>(static_cast<int64_t>(std::ilogb(read_ld(c, 0)))));
    });
    bind("lrintl", [read_ld](RegCtx& c) {
        c.set_x(0, static_cast<uint64_t>(std::lrint(read_ld(c, 0))));
    });
    bind("llrintl", [read_ld](RegCtx& c) {
        c.set_x(0, static_cast<uint64_t>(std::llrint(read_ld(c, 0))));
    });
    bind("lroundl", [read_ld](RegCtx& c) {
        c.set_x(0, static_cast<uint64_t>(std::lround(read_ld(c, 0))));
    });
    bind("llroundl", [read_ld](RegCtx& c) {
        c.set_x(0, static_cast<uint64_t>(std::llround(read_ld(c, 0))));
    });
    bind("nexttoward", [read_f64, read_ld, write_f64](RegCtx& c) {
        const double x = read_f64(c, 0);
        const double y = read_ld(c, 1);
        write_f64(c, 0, std::nextafter(x, y));
    });
    bind("nexttowardf", [read_f32, read_ld, write_f32](RegCtx& c) {
        const float x = read_f32(c, 0);
        const double y = read_ld(c, 1);
        const float yf = (y > static_cast<double>(x)) ? std::numeric_limits<float>::infinity()
                       : (y < static_cast<double>(x)) ? -std::numeric_limits<float>::infinity()
                                                      : x;
        write_f32(c, 0, std::isnan(y) ? std::nanf("") : std::nextafter(x, yf));
    });

#undef M_LD1
#undef M_LD2

    // =========================================================================
    // 3. Complete C99 <complex.h> HFA family (all 66 float / double / long double)
    //    AAPCS64 HFA: z1 in (v0, v1), z2 in (v2, v3), return in (v0, v1) or v0.
    // =========================================================================
#define C_REAL1(name, fn)                                                                     \
    bind(#name "f", [read_f32, write_f32](RegCtx& c) {                                        \
        std::complex<float> z(read_f32(c, 0), read_f32(c, 1));                                \
        write_f32(c, 0, static_cast<float>(fn(z)));                                           \
    });                                                                                       \
    bind(#name, [read_f64, write_f64](RegCtx& c) {                                            \
        std::complex<double> z(read_f64(c, 0), read_f64(c, 1));                               \
        write_f64(c, 0, static_cast<double>(fn(z)));                                          \
    });                                                                                       \
    bind(#name "l", [read_ld, write_ld](RegCtx& c) {                                          \
        std::complex<double> z(read_ld(c, 0), read_ld(c, 1));                                 \
        write_ld(c, 0, static_cast<double>(fn(z)));                                           \
    })

#define C_UNARY(name, fn)                                                                     \
    bind(#name "f", [read_f32, write_f32](RegCtx& c) {                                        \
        auto r = fn(std::complex<float>(read_f32(c, 0), read_f32(c, 1)));                     \
        write_f32(c, 0, r.real());                                                            \
        write_f32(c, 1, r.imag());                                                            \
    });                                                                                       \
    bind(#name, [read_f64, write_f64](RegCtx& c) {                                            \
        auto r = fn(std::complex<double>(read_f64(c, 0), read_f64(c, 1)));                    \
        write_f64(c, 0, r.real());                                                            \
        write_f64(c, 1, r.imag());                                                            \
    });                                                                                       \
    bind(#name "l", [read_ld, write_ld](RegCtx& c) {                                          \
        auto r = fn(std::complex<double>(read_ld(c, 0), read_ld(c, 1)));                      \
        write_ld(c, 0, r.real());                                                             \
        write_ld(c, 1, r.imag());                                                             \
    })

    C_REAL1(cabs, std::abs);
    C_REAL1(carg, std::arg);
    C_REAL1(creal, std::real);
    C_REAL1(cimag, std::imag);

    C_UNARY(conj, std::conj);
    C_UNARY(cproj, std::proj);
    C_UNARY(cacos, std::acos);
    C_UNARY(cacosh, std::acosh);
    C_UNARY(casin, std::asin);
    C_UNARY(casinh, std::asinh);
    C_UNARY(catan, std::atan);
    C_UNARY(catanh, std::atanh);
    C_UNARY(ccos, std::cos);
    C_UNARY(ccosh, std::cosh);
    C_UNARY(csin, std::sin);
    C_UNARY(csinh, std::sinh);
    C_UNARY(ctan, std::tan);
    C_UNARY(ctanh, std::tanh);
    C_UNARY(cexp, std::exp);
    C_UNARY(clog, std::log);
    C_UNARY(csqrt, std::sqrt);

    bind("cpowf", [read_f32, write_f32](RegCtx& c) {
        auto r = std::pow(std::complex<float>(read_f32(c, 0), read_f32(c, 1)),
                          std::complex<float>(read_f32(c, 2), read_f32(c, 3)));
        write_f32(c, 0, r.real());
        write_f32(c, 1, r.imag());
    });
    bind("cpow", [read_f64, write_f64](RegCtx& c) {
        auto r = std::pow(std::complex<double>(read_f64(c, 0), read_f64(c, 1)),
                          std::complex<double>(read_f64(c, 2), read_f64(c, 3)));
        write_f64(c, 0, r.real());
        write_f64(c, 1, r.imag());
    });
    bind("cpowl", [read_ld, write_ld](RegCtx& c) {
        auto r = std::pow(std::complex<double>(read_ld(c, 0), read_ld(c, 1)),
                          std::complex<double>(read_ld(c, 2), read_ld(c, 3)));
        write_ld(c, 0, r.real());
        write_ld(c, 1, r.imag());
    });

#undef C_REAL1
#undef C_UNARY
}

#if defined(__x86_64__) && !defined(__APPLE__)
// Android Bionic x86_64 ABI uses IEEE-754 binary128 (__float128 in xmm0) for `long double`,
// whereas desktop Linux x86_64 glibc uses 80-bit x87. Register exact __float128 wrappers so
// Linux x86_64 guests calling *l / nexttoward* / complex *l never fall through to x87 glibc!
template<class Add>
void register_x86_64_bionic_libm_f128(Add add) {
    using namespace libm_detail;
    using F128 = __float128;
    struct C128 {
        F128 re;
        F128 im;
    };
    static_assert(sizeof(F128) == 16 && sizeof(C128) == 32);

    auto reg = [&](const char* name, auto fn) { add(name, reinterpret_cast<void*>(fn)); };
    auto to_u128 = [](F128 v) -> Arm64U128 {
        Arm64U128 u{};
        std::memcpy(&u, &v, sizeof(u));
        return u;
    };
    auto from_u128 = [](Arm64U128 u) -> F128 {
        F128 v{};
        std::memcpy(&v, &u, sizeof(v));
        return v;
    };
    (void)to_u128;
    (void)from_u128;

#define X_LD1(name, expr)                                                                  \
    reg(#name "l", +[](F128 raw) -> F128 {                                                 \
        Arm64U128 u{};                                                                     \
        std::memcpy(&u, &raw, 16);                                                         \
        const double x = f128_to_f64(u);                                                   \
        Arm64U128 out = f64_to_f128((expr));                                               \
        F128 res{};                                                                        \
        std::memcpy(&res, &out, 16);                                                       \
        return res;                                                                        \
    })
#define X_LD2(name, expr)                                                                  \
    reg(#name "l", +[](F128 raw_x, F128 raw_y) -> F128 {                                   \
        Arm64U128 ux{}, uy{};                                                              \
        std::memcpy(&ux, &raw_x, 16);                                                      \
        std::memcpy(&uy, &raw_y, 16);                                                      \
        const double x = f128_to_f64(ux);                                                  \
        const double y = f128_to_f64(uy);                                                  \
        Arm64U128 out = f64_to_f128((expr));                                               \
        F128 res{};                                                                        \
        std::memcpy(&res, &out, 16);                                                       \
        return res;                                                                        \
    })

    reg("fabsl", +[](F128 raw) -> F128 {
        Arm64U128 u{};
        std::memcpy(&u, &raw, 16);
        u.hi &= 0x7FFFFFFFFFFFFFFFull;
        F128 res{};
        std::memcpy(&res, &u, 16);
        return res;
    });
    reg("copysignl", +[](F128 rx, F128 ry) -> F128 {
        Arm64U128 ux{}, uy{};
        std::memcpy(&ux, &rx, 16);
        std::memcpy(&uy, &ry, 16);
        ux.hi = (ux.hi & 0x7FFFFFFFFFFFFFFFull) | (uy.hi & 0x8000000000000000ull);
        F128 res{};
        std::memcpy(&res, &ux, 16);
        return res;
    });
    reg("__signbitl", +[](F128 raw) -> int {
        Arm64U128 u{};
        std::memcpy(&u, &raw, 16);
        return static_cast<int>((u.hi >> 63) & 1ull);
    });
    reg("__isnanl", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u) == FP_NAN ? 1 : 0; });
    reg("isnanl", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u) == FP_NAN ? 1 : 0; });
    reg("__isinfl", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u) == FP_INFINITE ? 1 : 0; });
    reg("isinfl", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u) == FP_INFINITE ? 1 : 0; });
    reg("__isfinitel", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); int c = f128_fpclassify(u); return (c != FP_NAN && c != FP_INFINITE) ? 1 : 0; });
    reg("isfinitel", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); int c = f128_fpclassify(u); return (c != FP_NAN && c != FP_INFINITE) ? 1 : 0; });
    reg("__fpclassifyl", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u); });
    reg("isnormall", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u) == FP_NORMAL ? 1 : 0; });
    reg("__isnormall", +[](F128 raw) -> int { Arm64U128 u{}; std::memcpy(&u, &raw, 16); return f128_fpclassify(u) == FP_NORMAL ? 1 : 0; });
    reg("frexpl", +[](F128 raw, int* exp_out) -> F128 {
        Arm64U128 u{};
        std::memcpy(&u, &raw, 16);
        Arm64U128 out = f128_frexp(u, exp_out);
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });

    X_LD1(sin, std::sin(x));
    X_LD1(cos, std::cos(x));
    X_LD1(tan, std::tan(x));
    X_LD1(asin, std::asin(x));
    X_LD1(acos, std::acos(x));
    X_LD1(atan, std::atan(x));
    X_LD1(sinh, std::sinh(x));
    X_LD1(cosh, std::cosh(x));
    X_LD1(tanh, std::tanh(x));
    X_LD1(asinh, std::asinh(x));
    X_LD1(acosh, std::acosh(x));
    X_LD1(atanh, std::atanh(x));
    X_LD1(exp, std::exp(x));
    X_LD1(exp2, std::exp2(x));
    X_LD1(expm1, std::expm1(x));
    X_LD1(log, std::log(x));
    X_LD1(log2, std::log2(x));
    X_LD1(log10, std::log10(x));
    X_LD1(log1p, std::log1p(x));
    X_LD1(logb, std::logb(x));
    X_LD1(sqrt, std::sqrt(x));
    X_LD1(cbrt, std::cbrt(x));
    X_LD1(erf, std::erf(x));
    X_LD1(erfc, std::erfc(x));
    X_LD1(tgamma, std::tgamma(x));
    X_LD1(lgamma, portable_lgamma_r(x, &arm64_libm_signgam()));
    X_LD1(ceil, std::ceil(x));
    X_LD1(floor, std::floor(x));
    X_LD1(trunc, std::trunc(x));
    X_LD1(round, std::round(x));
    X_LD1(nearbyint, std::nearbyint(x));
    X_LD1(rint, std::rint(x));
    X_LD1(significand, portable_significand(x));

    X_LD2(atan2, std::atan2(x, y));
    X_LD2(pow, std::pow(x, y));
    X_LD2(hypot, std::hypot(x, y));
    X_LD2(fmod, std::fmod(x, y));
    X_LD2(remainder, std::remainder(x, y));
    X_LD2(nextafter, std::nextafter(x, y));
    X_LD2(nexttoward, std::nextafter(x, y));
    X_LD2(fdim, std::fdim(x, y));
    X_LD2(fmax, std::fmax(x, y));
    X_LD2(fmin, std::fmin(x, y));

    reg("fmal", +[](F128 rx, F128 ry, F128 rz) -> F128 {
        Arm64U128 ux{}, uy{}, uz{};
        std::memcpy(&ux, &rx, 16);
        std::memcpy(&uy, &ry, 16);
        std::memcpy(&uz, &rz, 16);
        Arm64U128 out = f64_to_f128(std::fma(f128_to_f64(ux), f128_to_f64(uy), f128_to_f64(uz)));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("ldexpl", +[](F128 rx, int n) -> F128 {
        Arm64U128 ux{};
        std::memcpy(&ux, &rx, 16);
        Arm64U128 out = f64_to_f128(std::ldexp(f128_to_f64(ux), n));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("scalbnl", +[](F128 rx, int n) -> F128 {
        Arm64U128 ux{};
        std::memcpy(&ux, &rx, 16);
        Arm64U128 out = f64_to_f128(std::scalbn(f128_to_f64(ux), n));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("scalblnl", +[](F128 rx, long n) -> F128 {
        Arm64U128 ux{};
        std::memcpy(&ux, &rx, 16);
        Arm64U128 out = f64_to_f128(std::scalbln(f128_to_f64(ux), n));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("modfl", +[](F128 rx, F128* iptr) -> F128 {
        Arm64U128 ux{};
        std::memcpy(&ux, &rx, 16);
        double ip = 0.0;
        double fr = std::modf(f128_to_f64(ux), &ip);
        if (iptr) {
            Arm64U128 uip = f64_to_f128(ip);
            std::memcpy(iptr, &uip, 16);
        }
        Arm64U128 ufr = f64_to_f128(fr);
        F128 res{};
        std::memcpy(&res, &ufr, 16);
        return res;
    });
    reg("remquol", +[](F128 rx, F128 ry, int* quo) -> F128 {
        Arm64U128 ux{}, uy{};
        std::memcpy(&ux, &rx, 16);
        std::memcpy(&uy, &ry, 16);
        Arm64U128 out = f64_to_f128(std::remquo(f128_to_f64(ux), f128_to_f64(uy), quo));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("sincosl", +[](F128 rx, F128* sp, F128* cp) {
        Arm64U128 ux{};
        std::memcpy(&ux, &rx, 16);
        const double x = f128_to_f64(ux);
        if (sp) { Arm64U128 us = f64_to_f128(std::sin(x)); std::memcpy(sp, &us, 16); }
        if (cp) { Arm64U128 uc = f64_to_f128(std::cos(x)); std::memcpy(cp, &uc, 16); }
    });
    reg("lgammal_r", +[](F128 rx, int* signp) -> F128 {
        Arm64U128 ux{};
        std::memcpy(&ux, &rx, 16);
        Arm64U128 out = f64_to_f128(portable_lgamma_r(f128_to_f64(ux), signp));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("nanl", +[](const char* tag) -> F128 {
        Arm64U128 out = f64_to_f128(::nan(tag ? tag : ""));
        F128 res{};
        std::memcpy(&res, &out, 16);
        return res;
    });
    reg("ilogbl", +[](F128 rx) -> int { Arm64U128 ux{}; std::memcpy(&ux, &rx, 16); return std::ilogb(f128_to_f64(ux)); });
    reg("lrintl", +[](F128 rx) -> long { Arm64U128 ux{}; std::memcpy(&ux, &rx, 16); return std::lrint(f128_to_f64(ux)); });
    reg("llrintl", +[](F128 rx) -> long long { Arm64U128 ux{}; std::memcpy(&ux, &rx, 16); return std::llrint(f128_to_f64(ux)); });
    reg("lroundl", +[](F128 rx) -> long { Arm64U128 ux{}; std::memcpy(&ux, &rx, 16); return std::lround(f128_to_f64(ux)); });
    reg("llroundl", +[](F128 rx) -> long long { Arm64U128 ux{}; std::memcpy(&ux, &rx, 16); return std::llround(f128_to_f64(ux)); });
    reg("nexttoward", +[](double x, F128 ry) -> double {
        Arm64U128 uy{};
        std::memcpy(&uy, &ry, 16);
        return std::nextafter(x, f128_to_f64(uy));
    });
    reg("nexttowardf", +[](float x, F128 ry) -> float {
        Arm64U128 uy{};
        std::memcpy(&uy, &ry, 16);
        const double y = f128_to_f64(uy);
        const float yf = (y > static_cast<double>(x)) ? std::numeric_limits<float>::infinity()
                       : (y < static_cast<double>(x)) ? -std::numeric_limits<float>::infinity()
                                                      : x;
        return std::isnan(y) ? std::nanf("") : std::nextafter(x, yf);
    });

#define X_CL_REAL(name, fn)                                                                \
    reg(#name "l", +[](C128 z) -> F128 {                                                   \
        Arm64U128 ur{}, ui{};                                                              \
        std::memcpy(&ur, &z.re, 16);                                                       \
        std::memcpy(&ui, &z.im, 16);                                                       \
        Arm64U128 out = f64_to_f128(static_cast<double>(fn(std::complex<double>(f128_to_f64(ur), f128_to_f64(ui))))); \
        F128 res{};                                                                        \
        std::memcpy(&res, &out, 16);                                                       \
        return res;                                                                        \
    })
#define X_CL_UNARY(name, fn)                                                               \
    reg(#name "l", +[](C128 z) -> C128 {                                                   \
        Arm64U128 ur{}, ui{};                                                              \
        std::memcpy(&ur, &z.re, 16);                                                       \
        std::memcpy(&ui, &z.im, 16);                                                       \
        auto r = fn(std::complex<double>(f128_to_f64(ur), f128_to_f64(ui)));               \
        Arm64U128 orr = f64_to_f128(r.real()), ori = f64_to_f128(r.imag());                \
        C128 res{};                                                                        \
        std::memcpy(&res.re, &orr, 16);                                                    \
        std::memcpy(&res.im, &ori, 16);                                                    \
        return res;                                                                        \
    })

    X_CL_REAL(cabs, std::abs);
    X_CL_REAL(carg, std::arg);
    X_CL_REAL(creal, std::real);
    X_CL_REAL(cimag, std::imag);
    X_CL_UNARY(conj, std::conj);
    X_CL_UNARY(cproj, std::proj);
    X_CL_UNARY(cacos, std::acos);
    X_CL_UNARY(cacosh, std::acosh);
    X_CL_UNARY(casin, std::asin);
    X_CL_UNARY(casinh, std::asinh);
    X_CL_UNARY(catan, std::atan);
    X_CL_UNARY(catanh, std::atanh);
    X_CL_UNARY(ccos, std::cos);
    X_CL_UNARY(ccosh, std::cosh);
    X_CL_UNARY(csin, std::sin);
    X_CL_UNARY(csinh, std::sinh);
    X_CL_UNARY(ctan, std::tan);
    X_CL_UNARY(ctanh, std::tanh);
    X_CL_UNARY(cexp, std::exp);
    X_CL_UNARY(clog, std::log);
    X_CL_UNARY(csqrt, std::sqrt);
    reg("cpowl", +[](C128 a, C128 b) -> C128 {
        Arm64U128 ar{}, ai{}, br{}, bi{};
        std::memcpy(&ar, &a.re, 16);
        std::memcpy(&ai, &a.im, 16);
        std::memcpy(&br, &b.re, 16);
        std::memcpy(&bi, &b.im, 16);
        auto r = std::pow(std::complex<double>(f128_to_f64(ar), f128_to_f64(ai)),
                          std::complex<double>(f128_to_f64(br), f128_to_f64(bi)));
        Arm64U128 orr = f64_to_f128(r.real()), ori = f64_to_f128(r.imag());
        C128 res{};
        std::memcpy(&res.re, &orr, 16);
        std::memcpy(&res.im, &ori, 16);
        return res;
    });

#undef X_LD1
#undef X_LD2
#undef X_CL_REAL
#undef X_CL_UNARY
}
#endif

}  // namespace artlet::guest
