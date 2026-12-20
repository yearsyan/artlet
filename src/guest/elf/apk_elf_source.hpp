#pragma once

#include "guest/elf/elf_format.hpp"
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace artlet::guest::elf {

struct ElfSourceBlob {
    std::string canonical_id;
    std::string source_kind;  // "file" or "apk-entry"
    std::string container_path;
    std::string entry_path;   // non-empty for apk-entry
    uint64_t data_offset = 0;
    // Keep the validated header (or full snapshot for fd and x86 loads).
    // For ARM64 files, stream PT_LOAD directly into the final anonymous image.
    std::vector<uint8_t> bytes;
    std::shared_ptr<std::ifstream> stream;
    size_t length = 0;

    size_t size() const { return stream ? length : bytes.size(); }
    bool read_at(void* dest, size_t offset, size_t count) const;
};

// Reads a Guest ELF64 image from either:
//   1. A direct host filesystem path ("/path/to/libfoo.so"), or
//   2. An Android APK ZIP entry path ("/path/to/app.apk!/lib/x86_64/libfoo.so", STORED only).
// Validates ELF64 little-endian ET_DYN and the requested ELF machine before returning success.
bool read_elf_source(const std::string& spec, ElfSourceBlob* out, std::string* error,
                     uint16_t machine = kEmX86_64);

bool read_elf_fd(int fd, int64_t offset, ElfSourceBlob* out, std::string* error, uint16_t machine);

// Prefer native x86_64 if present, including compressed APK libraries.
bool apk_prefers_arm64(const char* path);

// Lightweight probe checking whether `spec` refers to a valid ET_DYN Android ELF64.
bool probe_elf_supported(const std::string& spec, uint16_t machine = kEmX86_64);

// Splits "apk_path!/entry_path" if "!/" is present.
bool split_apk_entry_spec(const std::string& spec, std::string* apk_path, std::string* entry_path);

}  // namespace artlet::guest::elf
