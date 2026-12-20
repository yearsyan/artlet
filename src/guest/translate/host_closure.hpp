#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

#include "guest/translate/aapcs64.hpp"

namespace artlet::guest::translate {

enum class HostClosureKind {
    // Plain C callback: compact shorty signature (e.g. "ILL" for int(const void*, const void*),
    // "VL" for void(void*), "LLL" for void*(void*)).
    CFunction,
    // Regular Android JNI method: prepends (Guest JNIEnv*, jobject/jclass) before shorty params.
    JniRegular,
    // @CriticalNative Android JNI method: primitive params only, NO JNIEnv* or jclass.
    JniCritical,
    // JNI_OnLoad(JavaVM*, void*) -> jint (wraps Host JavaVM* -> Guest JavaVM*).
    JniOnLoad,
    JniOnUnload,
};

// Generates and caches host-callable x86_64 SysV ABI function pointers (W^X executable pages via
// Xbyak) that marshal arguments into AAPCS64 and invoke an AArch64 guest PC via GuestThreadContext.
class HostClosurePool {
public:
    static HostClosurePool& instance();

    // Returns a stable host x86_64 function pointer cached by (guest_pc, kind, shorty_sig).
    // `descriptor_or_shorty` accepts either compact shorty ("JIIFD") or JVM descriptor ("(IIFD)J").
    void* get_or_create(uint64_t guest_pc,
                        HostClosureKind kind,
                        const std::string& descriptor_or_shorty);

    size_t closure_count() const;

private:
    HostClosurePool();

    struct Descriptor {
        uint64_t guest_pc = 0;
        HostClosureKind kind = HostClosureKind::CFunction;
        JniShorty shorty{};
    };

    struct SysVCallPack {
        uint64_t gpr[6];         // offset 0..47: rdi, rsi, rdx, rcx, r8, r9 (and rax, rdx return)
        uint64_t stack_args;     // offset 48..55: pointer to caller's stack arguments
        uint64_t _pad;           // offset 56..63: 16-byte alignment padding
        A64Vector xmm[8];        // offset 64..191: xmm0..xmm7 (and xmm0 return)
    };
    static_assert(sizeof(SysVCallPack) == 192);
    static_assert(offsetof(SysVCallPack, xmm) == 64);

    static void dispatch_trampoline(const Descriptor* desc, SysVCallPack* pack);
    void* emit_x86_64_thunk_locked(const Descriptor* desc);

    mutable std::mutex mu_;
    int arena_fd_ = -1;
    uint8_t* rw_view_ = nullptr;
    uint8_t* rx_view_ = nullptr;
    size_t exec_capacity_ = 0;
    size_t exec_used_ = 0;
    std::deque<Descriptor> descriptors_;  // pointer-stable storage
    std::unordered_map<std::string, void*> cache_;
};

}  // namespace artlet::guest::translate
