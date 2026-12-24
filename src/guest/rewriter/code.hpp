#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

struct cs_insn;

namespace artlet::guest::a64 {

enum class Exit : uint32_t { Direct, Branch, Call, Syscall, ThreadPointer, IcacheInvalidate, Borrow, Release, Test, Address };
struct Edge {
    uint64_t pc; // Direct target or original PC of the instruction
    Exit kind;
    uint32_t insn;
};
static_assert(sizeof(Edge) == 16);
constexpr unsigned kThreadSlotLimit = 1u << 12; // scaled LDR immediate
constexpr uint32_t kReadThreadBase = 0xd53bd060u; // mrs Xt, TPIDRRO_EL0
// Inline virtual-register spill. An unaligned SP traps on the first STP and
// resumes through the original Edge descriptor after the seven instructions.
constexpr uint32_t kSkipRegisterEdge = 0x14000007u;
constexpr size_t kRegisterEdgeWords = 7;
extern "C" void artlet_a64_exit();
extern "C" void artlet_a64_return();
// Two instructions per input register (x0..x30) in gateway.S.
extern "C" const uint32_t artlet_a64_indirect[31][2];
extern "C" void artlet_a64_native();

using Code = std::vector<uint32_t>;

class Decoder {
public:
    Decoder();
    ~Decoder();
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
    bool translate(uintptr_t pc, size_t available, Code& out, std::string& error,
                   uintptr_t targets = 0, size_t* guest_bytes = nullptr,
                   unsigned thread_slot = UINT32_MAX);
private:
    size_t handle_ = 0;
    cs_insn* decoded_ = nullptr;
    // Full instruction tags, not guest addresses. Zero is UDF, never a hit.
    std::array<uint32_t, 65536> passthrough_{};
};

void constant(Code& out, unsigned reg, uint64_t value);

} // namespace artlet::guest::a64
