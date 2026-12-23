#pragma once

#include <array>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace artlet::guest::a64 {

// The guest PC is always an address in the original, non-executable ELF mapping.
// The CPU sees only translations and the two fixed assembly gateways.
struct Arguments {
    uint64_t x[8]{};
    uint64_t d[8]{};
    const uint64_t* stack = nullptr;
    size_t slots = 0;
};

struct Result {
    uint64_t x0, d0;
};

struct alignas(16) Registers {
    uint64_t x[31];
    uint64_t resume_sp;
    uint64_t nzcv, fpcr, fpsr, host_sp;
    alignas(16) std::byte q[32][16];
    uint64_t guest_sp_pad;
    uint64_t reserved_pad;

    // Exits push x16/x17 below a 128-byte red zone above this frame on every exit.
    static constexpr size_t kExitFrameBytes = 144;
    uintptr_t guest_sp() const {
        return reinterpret_cast<uintptr_t>(this + 1) + kExitFrameBytes + guest_sp_pad;
    }
};

struct Statistics {
    uint64_t blocks, linked, hits, syscalls, unsupported_syscalls, used_bytes;
};

// Only explicit, registered guest import tokens are eligible for a host call.
using Import = std::function<bool(Registers&, std::string&)>;
// Re-enter a whitelisted fixed-arity host function. Never pass an ELF address here.
extern "C" void artlet_a64_host(Registers*, void* function, uint64_t, uint64_t,
                                uint64_t = 0, uint64_t = 0);
using NativeCall = Result (*)(void*, const Arguments&, const uint8_t*);

class Rewriter {
public:
    static constexpr uintptr_t kReturn = uintptr_t(-4);
    Rewriter();
    ~Rewriter();
    Rewriter(const Rewriter&) = delete;
    Rewriter& operator=(const Rewriter&) = delete;

    // Code ranges must stay immutable and pinned throughout this object's lifetime.
    bool add_code(std::span<const std::byte> code, std::string& error);
    bool add_code_batch(std::span<const std::span<const std::byte>> code, std::string& error);
    uintptr_t add_import(Import fn);
    void remove_code(uintptr_t start, uintptr_t end);
    void invalidate_code(uintptr_t start, uintptr_t end);
    bool contains(uintptr_t pc) const;
    bool is_import(uintptr_t pc) const;
    bool invoke(uintptr_t pc, const Arguments& args, Result* result, std::string& error);
    void* make_entry(void* binding, NativeCall call, std::string& error);
    void* callback(uintptr_t pc, std::string& error, bool persistent = true);
    Statistics stats() const;
    int64_t linux_syscall(uint64_t nr, const uint64_t* args = nullptr);
    static uintptr_t thread_pointer();
    static void set_art_sigchain_add(void* fn);
    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace artlet::guest::a64
