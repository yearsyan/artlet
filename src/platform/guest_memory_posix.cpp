#include "platform/guest_memory.hpp"

#include <errno.h>
#include <sys/mman.h>

#include <cstring>

#include "platform/pal.hpp"
#include "guest/proc_maps.hpp"

namespace artlet::pal {

namespace {

size_t align_down(size_t v, size_t align) {
    return v & ~(align - 1);
}

size_t align_up(size_t v, size_t align) {
    return (v + align - 1) & ~(align - 1);
}

int to_posix_prot(MemProt prot) {
    int p = PROT_NONE;
    if (has_prot(prot, MemProt::Read)) p |= PROT_READ;
    if (has_prot(prot, MemProt::Write)) p |= PROT_WRITE;
    if (has_prot(prot, MemProt::Exec)) p |= PROT_EXEC;
    return p;
}

}  // namespace

GuestMemoryRegion::~GuestMemoryRegion() {
    release();
}

GuestMemoryRegion::GuestMemoryRegion(GuestMemoryRegion&& other) noexcept
    : alloc_base_(other.alloc_base_),
      alloc_size_(other.alloc_size_),
      base_(other.base_),
      size_(other.size_), borrowed_(other.borrowed_) {
    other.alloc_base_ = nullptr;
    other.alloc_size_ = 0;
    other.base_ = nullptr;
    other.size_ = 0;
}

GuestMemoryRegion& GuestMemoryRegion::operator=(GuestMemoryRegion&& other) noexcept {
    if (this != &other) {
        release();
        alloc_base_ = other.alloc_base_;
        alloc_size_ = other.alloc_size_;
        base_ = other.base_;
        size_ = other.size_;
        borrowed_ = other.borrowed_;
        other.alloc_base_ = nullptr;
        other.alloc_size_ = 0;
        other.base_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

bool GuestMemoryRegion::reserve(size_t size,
                                size_t alignment,
                                GuestMemoryRegion* out,
                                std::string* error,
                                void* reserved) {
    if (!out || size == 0) {
        if (error) *error = "invalid guest memory reservation size";
        return false;
    }
    const size_t ps = page_size();
    size_t eff_align = alignment > ps ? alignment : ps;
    if ((eff_align & (eff_align - 1)) != 0) {
        if (error) *error = "guest memory alignment must be a power of two";
        return false;
    }
    const size_t rounded_size = align_up(size, ps);
    if (rounded_size < size) {
        if (error) *error = "guest memory size overflow";
        return false;
    }

    if (reserved) {
        if (uintptr_t(reserved) % eff_align || !guest::procfs::claim_reservation(reserved, rounded_size)) {
            if (error) *error = "reserved address must be aligned, anonymous and owned by the guest";
            return false;
        }
        out->release();
        out->base_ = out->alloc_base_ = static_cast<uint8_t*>(reserved);
        out->size_ = out->alloc_size_ = rounded_size;
        out->borrowed_ = true;
        return true;
    }

    // Over-allocate when ELF p_align exceeds host page size (e.g. 16 KiB ELF on 4 KiB host).
    const size_t extra = eff_align > ps ? eff_align : 0;
    if (rounded_size > SIZE_MAX - extra) {
        if (error) *error = "guest memory allocation size overflow";
        return false;
    }
    const size_t total = rounded_size + extra;
    void* raw = ::mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        if (error) *error = std::string("mmap reserve failed: ") + std::strerror(errno);
        return false;
    }

    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
    uintptr_t aligned_addr = (raw_addr + eff_align - 1) & ~(eff_align - 1);
    size_t prefix = static_cast<size_t>(aligned_addr - raw_addr);
    size_t suffix = total - prefix - rounded_size;

    // Trim unused guard margins so /proc/self/maps reflects exact guest bounds.
    if (prefix > 0) {
        ::munmap(raw, prefix);
    }
    if (suffix > 0) {
        ::munmap(reinterpret_cast<void*>(aligned_addr + rounded_size), suffix);
    }

    out->release();
    out->alloc_base_ = reinterpret_cast<uint8_t*>(aligned_addr);
    out->alloc_size_ = rounded_size;
    out->base_ = out->alloc_base_;
    out->size_ = rounded_size;
    return true;
}

bool GuestMemoryRegion::make_writable(size_t offset, size_t len, std::string* error) {
    return protect(offset, len, MemProt::Read | MemProt::Write, error);
}

bool GuestMemoryRegion::protect(size_t offset, size_t len, MemProt prot, std::string* error) {
    if (!valid()) {
        if (error) *error = "guest memory region not mapped";
        return false;
    }
    if (has_prot(prot, MemProt::Write) && has_prot(prot, MemProt::Exec)) {
        if (error) *error = "W^X violation: refusing simultaneous Write and Exec protection";
        return false;
    }
    if (len == 0) {
        return true;
    }
    if (offset > size_ || len > size_ - offset) {
        if (error) *error = "guest memory protect range out of bounds";
        return false;
    }
    const size_t ps = page_size();
    const size_t start = align_down(offset, ps);
    const size_t end = align_up(offset + len, ps);
    if (end > size_) {
        if (error) *error = "guest memory aligned protect end out of bounds";
        return false;
    }
    if (::mprotect(base_ + start, end - start, to_posix_prot(prot)) != 0) {
        if (error) *error = std::string("mprotect failed: ") + std::strerror(errno);
        return false;
    }
    return true;
}

void GuestMemoryRegion::release() {
    if (alloc_base_ && alloc_size_ > 0) {
        if (borrowed_) guest::procfs::restore_reservation(alloc_base_, alloc_size_);
        else ::munmap(alloc_base_, alloc_size_);
    }
    borrowed_ = false;
    alloc_base_ = nullptr;
    alloc_size_ = 0;
    base_ = nullptr;
    size_ = 0;
}

void GuestMemoryRegion::detach() {
    alloc_base_ = nullptr;
    alloc_size_ = 0;
}

}  // namespace artlet::pal
