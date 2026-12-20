#pragma once

#include "guest/guest_module.hpp"

#include <functional>

namespace artlet::guest::dl { struct LoadPlan; }
namespace artlet::guest::elf {
struct ElfSourceBlob;

// AArch64 ELF64 relocation constants (standalone, decoupled from host <elf.h>).
constexpr uint32_t kRAArch64None = 0;
constexpr uint32_t kRAArch64Abs64 = 257;
constexpr uint32_t kRAArch64Copy = 1024;
constexpr uint32_t kRAArch64GlobDat = 1025;
constexpr uint32_t kRAArch64JumpSlot = 1026;
constexpr uint32_t kRAArch64Relative = 1027;
constexpr uint32_t kRAArch64TlsDtpMod64 = 1028;
constexpr uint32_t kRAArch64TlsDtpRel64 = 1029;
constexpr uint32_t kRAArch64TlsTpRel64 = 1030;
constexpr uint32_t kRAArch64TlsDesc = 1031;
constexpr uint32_t kRAArch64IRelative = 1032;

struct A64Symbol {
    uint64_t address = 0;
    uint64_t raw_value = 0;
    uint8_t sym_type = 0;
    const GuestModule* defining_module = nullptr;
    bool is_defined = false;
};

// Mapping, symbol metadata and relocation are ISA properties. Neither the
// image nor these callbacks can execute guest code during relocation.
using ResolveA64 = std::function<bool(const char*, const char*, bool, A64Symbol*)>;
using TlsDescA64 = std::function<bool(uint64_t*, uint64_t, uint64_t)>;

bool map_a64_image(const ElfSourceBlob& blob, GuestModule* mod, std::string* error,
                   dl::LoadPlan* plan = nullptr);
bool parse_a64_dynamic(GuestModule* mod, std::string* error);
bool relocate_a64(GuestModule* mod, const ResolveA64& resolve, const TlsDescA64& tls,
                  std::string* error);
bool protect_a64_image(GuestModule* mod, std::string* error);

} // namespace artlet::guest::elf
