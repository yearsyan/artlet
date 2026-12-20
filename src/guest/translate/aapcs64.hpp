#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace artlet::guest::translate {

using A64Vector = std::array<uint64_t, 2>;

struct A64Registers {
    std::array<uint64_t, 31> x{};
    std::array<A64Vector, 32> v{};
    uint64_t sp = 0;
    uint64_t pc = 0;
    uint32_t pstate = 0;
    uint32_t fpcr = 0;
    uint32_t fpsr = 0;
};

// Strips ARMv8 Top-Byte Ignore (TBI, bits 63..56) for user-space data pointers while preserving
// negative POSIX/kernel sentinel values (-1..-4095 such as LC_GLOBAL_LOCALE, MAP_FAILED, RTLD_NEXT).
inline uintptr_t strip_a64_tbi(uint64_t addr) {
    if (addr >= 0xFFFFFFFFFFFFF000ull) {
        return static_cast<uintptr_t>(addr);
    }
    return static_cast<uintptr_t>(addr & 0x00FFFFFFFFFFFFFFull);
}

// Verified exact AAPCS64 Linux/Bionic va_list layout (sizeof == 32).
struct Aapcs64VaList {
    void* stack;      // next stack argument
    void* gr_top;     // end of GP argument save area
    void* vr_top;     // end of FP/SIMD argument save area
    int32_t gr_offs;  // negative byte offset from gr_top (0 when exhausted)
    int32_t vr_offs;  // negative byte offset from vr_top (0 when exhausted)
};

static_assert(sizeof(Aapcs64VaList) == 32);

// Uniform argument reader for AAPCS64 variadic functions: supports BOTH direct register/stack
// variadic calls (e.g. snprintf, __android_log_print, JNI Call*Method) AND indirect AArch64
// va_list* arguments (e.g. vsnprintf, __android_log_vprint, JNI Call*MethodV).
class Aapcs64ArgCursor {
public:
    // Construct from live register/stack state at entry to a variadic function.
    // `next_gr` is the index of the first variadic GPR (0..8), `next_vr` is first SIMD reg (0..8).
    Aapcs64ArgCursor(const std::array<uint64_t, 8>& gprs,
                     const std::array<A64Vector, 8>& vrs,
                     uint64_t guest_sp,
                     int next_gr,
                     int next_vr);

    // Construct from an existing guest AArch64 va_list* (mutates the va_list as args are consumed,
    // matching C va_arg semantics).
    explicit Aapcs64ArgCursor(Aapcs64VaList* guest_va_list);

    uint64_t next_u64();
    int64_t next_i64() { return static_cast<int64_t>(next_u64()); }
    uint32_t next_u32() { return static_cast<uint32_t>(next_u64()); }
    int32_t next_i32() { return static_cast<int32_t>(next_u64()); }
    void* next_ptr() { return reinterpret_cast<void*>(strip_a64_tbi(next_u64())); }
    double next_f64();
    float next_f32_unpromoted();  // For non-variadic or explicit float slots
    A64Vector next_v128();

private:
    bool from_va_list_ = false;
    Aapcs64VaList* va_ = nullptr;

    std::array<uint64_t, 8> gprs_{};
    std::array<A64Vector, 8> vrs_{};
    uint64_t stack_ptr_ = 0;
    int next_gr_ = 0;
    int next_vr_ = 0;
};

struct Aapcs64CallFrame {
    std::array<uint64_t, 8> x{};
    std::array<A64Vector, 8> v{};
    uint64_t x8_indirect_result = 0;
    std::vector<uint64_t> stack_args;

    std::array<uint64_t, 2> ret_x{};
    std::array<A64Vector, 4> ret_v{};
};

// Format-aware printf bridge reading arguments from an Aapcs64ArgCursor (never forwards an
// AArch64 va_list to x86_64 glibc!). Returns the number of characters that would have been
// written (excluding trailing NUL), matching standard C99 snprintf semantics.
int format_aapcs64_printf(char* out, size_t out_cap, const char* fmt, Aapcs64ArgCursor& cursor);

// Convenience returning a std::string (for __android_log_print, fprintf, printf).
std::string format_aapcs64_string(const char* fmt, Aapcs64ArgCursor& cursor);

// Parsed JNI method signature (shorty format: return type char + parameter type chars).
// Type chars: 'V','Z','B','C','S','I','J','F','D','L' (objects & arrays both map to 'L').
struct JniShorty {
    char ret = 'V';
    std::string params;

    bool valid() const { return !shorty_error; }
    bool shorty_error = false;
};

// Parses either a full JVM descriptor like "(IJFDLjava/lang/String;[B)V" OR an already-compact
// ART shorty like "VIJFDLL".
JniShorty parse_jni_descriptor_or_shorty(const char* desc_or_shorty);

// Bit-level float/double helpers for A64Vector lane 0.
inline uint64_t f64_to_u64(double d) {
    uint64_t u = 0;
    static_assert(sizeof(d) == sizeof(u));
    __builtin_memcpy(&u, &d, sizeof(u));
    return u;
}
inline double u64_to_f64(uint64_t u) {
    double d = 0.0;
    __builtin_memcpy(&d, &u, sizeof(d));
    return d;
}
inline uint32_t f32_to_u32(float f) {
    uint32_t u = 0;
    static_assert(sizeof(f) == sizeof(u));
    __builtin_memcpy(&u, &f, sizeof(u));
    return u;
}
inline float u32_to_f32(uint32_t u) {
    float f = 0.0f;
    __builtin_memcpy(&f, &u, sizeof(f));
    return f;
}

}  // namespace artlet::guest::translate
