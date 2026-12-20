#include "guest/libdl.hpp"
#include "guest/proc_maps.hpp"
#include "platform/app_paths.hpp"
#include "platform/pal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::guest::dl {
namespace {
bool fail(std::string* error, const char* reason) {
    if (error) *error = std::string("android_dlopen_ext: ") + reason;
    return false;
}
}  // namespace

LoadPlan::~LoadPlan() {
    if (fd != -1) ::close(fd);
}

bool LoadPlan::configure(const ExtInfo& ext, std::string& error) {
    recursive = ext.flags & ExtInfo::recursive;
    mandatory = ext.flags & ExtInfo::reserve;
    if (ext.flags & (ExtInfo::reserve | ExtInfo::hint)) {
        cursor = uintptr_t(ext.reserved_addr);
        remaining = ext.reserved_size;
        if (!cursor || cursor % pal::page_size() || remaining > UINTPTR_MAX - cursor) {
            if (mandatory) return fail(&error, "invalid reserved address");
            remaining = 0;
        }
    }
    if (!(ext.flags & (ExtInfo::use_relro | ExtInfo::write_relro))) return true;
    write_relro = ext.flags & ExtInfo::write_relro;
    fd = fcntl(ext.relro_fd, F_DUPFD_CLOEXEC, 3);
    int mode = fd == -1 ? -1 : fcntl(fd, F_GETFL);
    if (mode < 0 || (mode & O_ACCMODE) == O_WRONLY ||
        (write_relro && ((mode & O_ACCMODE) != O_RDWR || (mode & O_APPEND))) ||
        vfs::paths::readable_file_path(fd, write_relro).empty())
        return fail(&error, "invalid or inaccessible RELRO descriptor");
    return true;
}

bool reserve_image(LoadPlan* plan, size_t size, size_t alignment,
                   pal::GuestMemoryRegion* out, std::string* error) {
    if (plan && plan->cursor && size <= plan->remaining) {
        // Bionic consumes the reservation in mapping order. The address is
        // supplied by the caller and must be aligned to the host page size.
        if (pal::GuestMemoryRegion::reserve(size, pal::page_size(), out, error,
                                            reinterpret_cast<void*>(plan->cursor))) {
            plan->cursor += size;
            plan->remaining -= size;
            return true;
        }
        if (plan->mandatory) return false;
        if (error) error->clear();
    } else if (plan && plan->mandatory) {
        return fail(error, "reserved address range too small");
    }
    return pal::GuestMemoryRegion::reserve(size, alignment, out, error);
}

// Work only on fully protected host pages. The backing file is in the same
// deterministic order as the newly mapped images, independent of ctor order.
bool LoadPlan::finish(const Modules& batch, std::string* error) {
    if (fd == -1) return true;
    const size_t page = pal::page_size();
    std::vector<uint8_t> compare(page);
    off_t offset = 0;
    for (const auto& m : batch) {
        if (!recursive && m != batch.front()) break;
        if (!m->has_relro || !m->relro_memsz) continue;
        const auto begin = m->load_bias + m->relro_vaddr;
        const auto end = begin + m->relro_memsz;
        if (begin < m->map_start || end < begin || end > m->map_end)
            return fail(error, "invalid RELRO bounds");
        const auto start = begin & ~(page - 1);
        const auto stop = (end + page - 1) & ~(page - 1);
        for (auto p = start; p < stop; p += page, offset += page) {
            // Reject holes or mixed mutable pages rather than copying them
            // into a read-only, file-backed mapping.
            bool covered = false;
            for (const auto& r : m->load_ranges) {
                if (r.end <= p || r.start >= p + page) continue;
                covered = true;
                if ((r.elf_flags & elf::kPfW) &&
                    (std::max(p, r.start) < (begin & ~uintptr_t(4095)) ||
                     std::min(p + page, r.end) > ((end + 4095) & ~uintptr_t(4095))))
                    return fail(error, "RELRO shares a page with mutable data");
            }
            if (!covered) return fail(error, "unmapped RELRO page");
            auto* data = reinterpret_cast<void*>(p);
            ssize_t n;
            if (write_relro) {
                do { n = pwrite(fd, data, page, offset); } while (n < 0 && errno == EINTR);
                if (n != ssize_t(page)) return fail(error, "RELRO write failed");
            } else {
                do { n = pread(fd, compare.data(), page, offset); } while (n < 0 && errno == EINTR);
                if (n < 0) return fail(error, "RELRO read failed");
                if (n != ssize_t(page) || std::memcmp(data, compare.data(), page)) continue;
            }
            if (!mappings.empty()) {
                auto& last = mappings.back();
                if (uintptr_t(last.start) + last.length == p &&
                    last.offset + off_t(last.length) == offset) {
                    last.length += page;
                    continue;
                }
            }
            mappings.push_back({data, page, offset});
        }
    }
    // Only replace verified pages in the loader's own unpublished images.
    for (const auto& run : mappings) {
        if (mmap(run.start, run.length, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, run.offset) == MAP_FAILED)
            return fail(error, "RELRO mapping failed");
    }
    return true;
}

void LoadPlan::publish() const {
    for (const auto& run : mappings)
        procfs::mapped(run.start, run.length, PROT_READ, MAP_PRIVATE, fd, run.offset);
}

}  // namespace artlet::guest::dl
