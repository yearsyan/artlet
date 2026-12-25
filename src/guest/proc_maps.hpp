#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace artlet::guest {
struct GuestModule;

namespace procfs {
// The guest sees Android virtual addresses and permissions, even when the
// execution backend keeps the corresponding host memory non-executable.
void configure(std::string package, std::string apk, std::string data, std::string pack);
// Freeze opt-in 4 KiB guest page compatibility mode before any guest code runs.
// Active only on Darwin arm64 when host page size > 4096; a no-op elsewhere.
void configure_compat_4k_pages(bool enabled);
bool compat_4k_pages();
size_t guest_page_size();
size_t image_page_size(const GuestModule& module);
void publish(const std::shared_ptr<GuestModule>& module, std::string_view abi);
void mapped(void* address, size_t length, int prot, int flags, int fd, off_t offset,
            size_t page_size = 0);
void unmapped(void* address, size_t length, size_t page_size = 0);
void protected_range(void* address, size_t length, int prot, size_t page_size = 0);
void remapped(void* old_address, size_t old_size, void* address, size_t length);
int set_anonymous_name(uintptr_t start, size_t length, const char* name);
void set_anonymous_claimable(uintptr_t start, uintptr_t end, bool claimable);
void owned_host_span_added(uintptr_t start, uintptr_t end);
void owned_host_span_removed(uintptr_t start, uintptr_t end);

// Hold across a guest VM operation and its metadata update. A reservation
// claimed by the linker is no longer available to guest mmap/munmap.
std::recursive_mutex& mapping_mutex();
bool mutable_range(void* address, size_t length);
bool allows_access(const void* address, size_t length, bool write);
bool claim_reservation(void* address, size_t length);
void restore_reservation(void* address, size_t length);

bool is_maps(std::string_view path);
enum class MapFormat { Maps, Smaps, Rollup };
std::string maps(MapFormat format = MapFormat::Maps);
std::string guest_path(std::string_view file);
int open_maps(int flags);
int open_at(int dirfd, const char* path, int flags, mode_t mode);
FILE* open_file(const char* path, const char* mode);

}  // namespace procfs
}  // namespace artlet::guest
