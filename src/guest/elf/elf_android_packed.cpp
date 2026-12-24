#include "guest/elf/elf_android_packed.hpp"

#include <cstring>

namespace artlet::guest::elf {

namespace {

constexpr uint64_t kRelocGroupedByInfoFlag = 1u << 0;
constexpr uint64_t kRelocGroupedByOffsetDeltaFlag = 1u << 1;
constexpr uint64_t kRelocGroupedByAddendFlag = 1u << 2;
constexpr uint64_t kRelocGroupHasAddendFlag = 1u << 3;

// Sanity bound to reject malformed streams claiming billions of relocations.
constexpr uint64_t kMaxPackedRelocs = 16ull * 1024ull * 1024ull;

class Sleb128Reader {
public:
    Sleb128Reader(const uint8_t* data, size_t size) : cur_(data), end_(data + size) {}

    bool read_sleb128(int64_t* out) {
        uint64_t value = 0;
        unsigned shift = 0;
        uint8_t byte = 0;
        do {
            if (cur_ >= end_) {
                return false;
            }
            byte = *cur_++;
            if (shift >= 64) {
                return false;
            }
            if (shift == 63) {
                // Accept canonical SLEB128 sign-extension bytes (0x00, 0x7F) as well as
                // 0x01 emitted by Android's relocation_packer for unsigned 64-bit
                // wraparound deltas (matching AOSP Bionic's sleb128_decoder).
                if (byte != 0x00u && byte != 0x01u && byte != 0x7Fu) {
                    return false;
                }
            }
            value |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
            shift += 7;
        } while ((byte & 0x80u) != 0);

        if (shift < 64 && (byte & 0x40u) != 0) {
            value |= (~0ull << shift);
        }
        *out = static_cast<int64_t>(value);
        return true;
    }

    bool read_size(uint64_t* out) {
        int64_t v = 0;
        if (!read_sleb128(&v) || v < 0) {
            return false;
        }
        *out = static_cast<uint64_t>(v);
        return true;
    }

private:
    const uint8_t* cur_;
    const uint8_t* end_;
};

}  // namespace

bool decode_android_packed_rela(const uint8_t* data,
                                size_t size,
                                std::vector<Elf64Rela>* out_relas,
                                std::string* error) {
    if (!data || size < 4 || !out_relas) {
        if (error) *error = "DT_ANDROID_RELA section too small for APS2 header";
        return false;
    }
    if (std::memcmp(data, "APS2", 4) != 0) {
        if (error) *error = "DT_ANDROID_RELA has unsupported packed relocation magic (expected APS2)";
        return false;
    }

    Sleb128Reader reader(data + 4, size - 4);

    uint64_t num_relocs = 0;
    int64_t initial_offset = 0;
    if (!reader.read_size(&num_relocs) || !reader.read_sleb128(&initial_offset)) {
        if (error) *error = "truncated APS2 relocation header";
        return false;
    }
    if (num_relocs > kMaxPackedRelocs) {
        if (error) *error = "APS2 relocation count exceeds safety limit";
        return false;
    }

    out_relas->clear();
    out_relas->reserve(static_cast<size_t>(num_relocs));

    Elf64Rela reloc{};
    reloc.r_offset = static_cast<uint64_t>(initial_offset);

    uint64_t produced = 0;
    while (produced < num_relocs) {
        uint64_t group_size = 0;
        int64_t group_flags_signed = 0;
        if (!reader.read_size(&group_size) || !reader.read_sleb128(&group_flags_signed)) {
            if (error) *error = "truncated APS2 relocation group header";
            return false;
        }
        if (group_size == 0 || group_size > num_relocs - produced) {
            if (error) *error = "invalid APS2 relocation group size";
            return false;
        }

        const uint64_t group_flags = static_cast<uint64_t>(group_flags_signed);
        int64_t group_offset_delta = 0;
        if ((group_flags & kRelocGroupedByOffsetDeltaFlag) != 0) {
            if (!reader.read_sleb128(&group_offset_delta)) {
                if (error) *error = "truncated APS2 group offset delta";
                return false;
            }
        }
        if ((group_flags & kRelocGroupedByInfoFlag) != 0) {
            int64_t info_val = 0;
            if (!reader.read_sleb128(&info_val)) {
                if (error) *error = "truncated APS2 group r_info";
                return false;
            }
            reloc.r_info = static_cast<uint64_t>(info_val);
        }

        const uint64_t addend_flags =
            group_flags & (kRelocGroupHasAddendFlag | kRelocGroupedByAddendFlag);
        if (addend_flags == (kRelocGroupHasAddendFlag | kRelocGroupedByAddendFlag)) {
            int64_t addend_delta = 0;
            if (!reader.read_sleb128(&addend_delta)) {
                if (error) *error = "truncated APS2 group addend delta";
                return false;
            }
            reloc.r_addend = static_cast<int64_t>(
                static_cast<uint64_t>(reloc.r_addend) + static_cast<uint64_t>(addend_delta));
        } else if (addend_flags != kRelocGroupHasAddendFlag) {
            reloc.r_addend = 0;
        }

        for (uint64_t i = 0; i < group_size; ++i) {
            if ((group_flags & kRelocGroupedByOffsetDeltaFlag) != 0) {
                reloc.r_offset += static_cast<uint64_t>(group_offset_delta);
            } else {
                int64_t delta = 0;
                if (!reader.read_sleb128(&delta)) {
                    if (error) *error = "truncated APS2 per-entry offset delta";
                    return false;
                }
                reloc.r_offset += static_cast<uint64_t>(delta);
            }

            if ((group_flags & kRelocGroupedByInfoFlag) == 0) {
                int64_t info_val = 0;
                if (!reader.read_sleb128(&info_val)) {
                    if (error) *error = "truncated APS2 per-entry r_info";
                    return false;
                }
                reloc.r_info = static_cast<uint64_t>(info_val);
            }

            if (addend_flags == kRelocGroupHasAddendFlag) {
                int64_t addend_delta = 0;
                if (!reader.read_sleb128(&addend_delta)) {
                    if (error) *error = "truncated APS2 per-entry addend delta";
                    return false;
                }
                reloc.r_addend = static_cast<int64_t>(
                    static_cast<uint64_t>(reloc.r_addend) + static_cast<uint64_t>(addend_delta));
            }

            out_relas->push_back(reloc);
        }

        produced += group_size;
    }

    return true;
}

}  // namespace artlet::guest::elf
