#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "guest/elf/elf_format.hpp"

namespace artlet::guest::elf {

// Decodes an Android APS2 packed relocation stream (DT_ANDROID_RELA / DT_ANDROID_RELA_SZ)
// into standard Elf64Rela entries. Performs strict bounds and overflow checks on all SLEB128
// fields before returning.
bool decode_android_packed_rela(const uint8_t* data,
                                size_t size,
                                std::vector<Elf64Rela>* out_relas,
                                std::string* error);

}  // namespace artlet::guest::elf
