#pragma once
#include <cstddef>
#include <cstdint>

namespace artlet::shared {
// Shared across Java, the guest loader and its mmap adapter via artlet_gfx.
// Metadata follows dup and Parcel by file identity. No extra fd is held.
int create(const char* name, size_t size);
int64_t size(int fd);
int protect(int fd, int prot);
int check(int fd, int prot, int64_t offset, int64_t count);
int seals(int fd);
}  // namespace artlet::shared
