#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace artlet::pal {

enum class MemProt : uint32_t {
    None = 0,
    Read = 1u << 0,
    Write = 1u << 1,
    Exec = 1u << 2,
};

inline MemProt operator|(MemProt a, MemProt b) {
    return static_cast<MemProt>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline bool has_prot(MemProt mask, MemProt flag) {
    return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(flag)) != 0;
}

// Cross-platform virtual memory reservation & protection handle for Guest ELF mappings.
// Enforces W^X and dynamically queries pal::page_size() (never hardcoding 4096).
class GuestMemoryRegion {
public:
    GuestMemoryRegion() = default;
    ~GuestMemoryRegion();

    GuestMemoryRegion(const GuestMemoryRegion&) = delete;
    GuestMemoryRegion& operator=(const GuestMemoryRegion&) = delete;
    GuestMemoryRegion(GuestMemoryRegion&& other) noexcept;
    GuestMemoryRegion& operator=(GuestMemoryRegion&& other) noexcept;

    // Reserves a contiguous PROT_NONE address span of at least `size` bytes, aligned to
    // `alignment` (which must be a power of two >= pal::page_size()).
    static bool reserve(size_t size,
                        size_t alignment,
                        GuestMemoryRegion* out,
                        std::string* error = nullptr,
                        void* reserved = nullptr);

    // Changes protection on [offset, offset + len) rounded to host page boundaries.
    // Rejects simultaneous Write | Exec (W^X).
    bool protect(size_t offset, size_t len, MemProt prot, std::string* error = nullptr);

    // Commits writable pages over [offset, offset + len) for loading ELF segment payloads.
    bool make_writable(size_t offset, size_t len, std::string* error = nullptr);

    // Releases the reservation (only called on load failure; loaded modules stay pinned).
    void release();

    // Relinquishes ownership so the mapping stays pinned until process exit.
    void detach();

    bool valid() const { return base_ != nullptr && size_ > 0; }
    uint8_t* base() const { return base_; }
    size_t size() const { return size_; }

private:
    uint8_t* alloc_base_ = nullptr;
    size_t alloc_size_ = 0;
    uint8_t* base_ = nullptr;
    size_t size_ = 0;
    bool borrowed_ = false;
};

}  // namespace artlet::pal
