#include "guest/proc_maps.hpp"
#include "guest/guest_module.hpp"
#include "guest/libdl.hpp"
#include "guest/rewriter/imports.hpp"
#include "guest/rewriter/platform.hpp"
#include "platform/pal.hpp"
#include "platform/resource_limits.hpp"
#include "platform/shared_region.hpp"
#include "guest/abi/bionic_mutex.hpp"
#include "guest/abi/arm64_signal.hpp"
#include "guest/abi/guest_process.hpp"
#include "guest/abi/bionic_system.hpp"
#include "guest/abi/bionic_files.hpp"
#include "guest/abi/bionic_iconv.hpp"
#include "guest/abi/bionic_timer.hpp"
#include "guest/abi/bionic_callbacks.hpp"
#include "guest/abi/bionic_walk.hpp"
#include "guest/abi/bionic_netdb.hpp"
#include "guest/rewriter/loader.hpp"
#include "guest/translate/aapcs64.hpp"

#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <regex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <time.h>
#include <utility>
#include <vector>

namespace artlet::guest::a64 {
thread_local int guest_errno;
namespace {
std::atomic<uint32_t> logical_uid_value{10000};
std::mutex mappings_mu;

enum class HostBacking : uint8_t {
    Anonymous,
    PrivateFile,
    SharedFile,
};

enum class GuestKind : uint8_t {
    Anonymous,
    PrivateFile,
    SharedFile,
    Hole,
    Padding,
};

struct FileIdentity {
    dev_t dev = 0;
    ino_t ino = 0;
    bool is_shared_region = false;
    bool operator==(const FileIdentity&) const = default;
};

struct HostRun {
    uintptr_t end = 0;
    HostBacking backing = HostBacking::Anonymous;
    FileIdentity file{};
    uint64_t file_offset = 0;
    int host_prot = 0;
};

struct GuestExtent {
    uintptr_t end = 0;
    GuestKind kind = GuestKind::Anonymous;
    int prot = 0;
    int max_prot = 7;
    bool locked = false;
    bool ever_writable = false;
    FileIdentity file{};
    uint64_t file_offset = 0;
};

// Authoritative dynamic VM metadata:
// - `host_runs`: disjoint host-page-aligned Darwin mappings owned by the guest VM.
// - `guest_extents`: disjoint guest-page-aligned logical intervals covering `host_runs`.
// Lock ordering: always `mappings_mu` -> `procfs::mapping_mutex()` -> `Rewriter::Impl::mu`.
std::map<uintptr_t, HostRun> host_runs;
std::map<uintptr_t, GuestExtent> guest_extents;

// Loaded guest ELF image ranges [start, end) eligible for guest mprotect/madvise
// (e.g. GOT/PLT RELRO protection updates or self-modifying code). Tracked
// separately from dynamic `host_runs` so guest munmap/MAP_FIXED can never
// unmap or replace a live ELF image.
constexpr size_t kLegacyElfPage = 4096;
enum PageKind : uint8_t { kUnmapped = 0, kFileBacked = 1, kAnonBss = 2 };
enum PageFlag : uint8_t {
    kOrigExec = 1u << 0,
    kRelro = 1u << 1,
    kEverWritable = 1u << 2,
    kLocked = 1u << 3,
};
struct ImageMapping {
    uintptr_t start = 0;
    uintptr_t end = 0;
    size_t logical_page = kLegacyElfPage;
    const GuestModule* owner = nullptr;
    dl::State* linker = nullptr;
    std::vector<uint8_t> page_prot;
    std::vector<uint8_t> page_kind;
    std::vector<uint8_t> page_flags;
    // Disjoint [start, end) ranges currently registered as executable in Rewriter for this image.
    std::map<uintptr_t, uintptr_t> code_ranges;
};
std::map<uintptr_t, ImageMapping> image_mappings;

struct VmResult {
    int linux_err = 0;
    uint64_t value = 0;
};

inline size_t host_page_size() { return pal::page_size(); }
inline size_t guest_page_size() { return procfs::guest_page_size(); }
inline bool is_live_kind(GuestKind kind) {
    return kind == GuestKind::Anonymous || kind == GuestKind::PrivateFile ||
           kind == GuestKind::SharedFile;
}
inline bool is_file_kind(GuestKind kind) {
    return kind == GuestKind::PrivateFile || kind == GuestKind::SharedFile;
}
inline int guest_to_host_prot(int prot) {
    return (prot & ~PROT_EXEC) | ((prot & PROT_EXEC) ? PROT_READ : 0);
}
inline uintptr_t align_down_addr(uintptr_t addr, size_t gran) {
    return addr & ~uintptr_t(gran - 1);
}
inline bool align_up_size(size_t len, size_t gran, size_t* out) {
    const size_t mask = gran - 1;
    if (len > SIZE_MAX - mask) return false;
    *out = (len + mask) & ~mask;
    return true;
}
inline bool align_up_addr(uintptr_t addr, size_t gran, uintptr_t* out) {
    const uintptr_t mask = gran - 1;
    if (addr > UINTPTR_MAX - mask) return false;
    *out = (addr + mask) & ~mask;
    return true;
}

bool regular_file(int fd) {
    struct stat st{};
    return fd > STDERR_FILENO && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
}

auto split_host_run(uintptr_t pos) {
    auto next = host_runs.lower_bound(pos);
    if (next == host_runs.begin() || (next != host_runs.end() && next->first == pos)) return next;
    auto prev = std::prev(next);
    if (prev->second.end <= pos) return next;
    HostRun right = prev->second;
    if (right.backing != HostBacking::Anonymous) {
        right.file_offset += pos - prev->first;
    }
    prev->second.end = pos;
    return host_runs.emplace_hint(next, pos, right);
}

auto split_guest_extent(uintptr_t pos) {
    auto next = guest_extents.lower_bound(pos);
    if (next == guest_extents.begin() || (next != guest_extents.end() && next->first == pos)) return next;
    auto prev = std::prev(next);
    if (prev->second.end <= pos) return next;
    GuestExtent right = prev->second;
    if (is_file_kind(right.kind)) {
        right.file_offset += pos - prev->first;
    }
    prev->second.end = pos;
    return guest_extents.emplace_hint(next, pos, right);
}

bool host_runs_mergeable(uintptr_t a_start, const HostRun& a, uintptr_t b_start, const HostRun& b) {
    if (a.end != b_start || a.backing != b.backing || a.host_prot != b.host_prot || a.file != b.file) {
        return false;
    }
    if (a.backing != HostBacking::Anonymous &&
        a.file_offset + (a.end - a_start) != b.file_offset) {
        return false;
    }
    return true;
}

bool guest_extents_mergeable(uintptr_t a_start, const GuestExtent& a,
                             uintptr_t b_start, const GuestExtent& b) {
    if (a.end != b_start || a.kind != b.kind || a.prot != b.prot || a.max_prot != b.max_prot ||
        a.locked != b.locked || a.ever_writable != b.ever_writable || a.file != b.file) {
        return false;
    }
    if (is_file_kind(a.kind) && a.file_offset + (a.end - a_start) != b.file_offset) {
        return false;
    }
    return true;
}

void coalesce_host_runs(uintptr_t start, uintptr_t end) {
    auto it = host_runs.lower_bound(start);
    if (it != host_runs.begin()) --it;
    while (it != host_runs.end() && it->first <= end) {
        auto next = std::next(it);
        if (next != host_runs.end() &&
            host_runs_mergeable(it->first, it->second, next->first, next->second)) {
            it->second.end = next->second.end;
            host_runs.erase(next);
            continue;
        }
        ++it;
    }
}

void coalesce_guest_extents(uintptr_t start, uintptr_t end) {
    auto it = guest_extents.lower_bound(start);
    if (it != guest_extents.begin()) --it;
    while (it != guest_extents.end() && it->first <= end) {
        auto next = std::next(it);
        if (next != guest_extents.end() &&
            guest_extents_mergeable(it->first, it->second, next->first, next->second)) {
            it->second.end = next->second.end;
            guest_extents.erase(next);
            continue;
        }
        ++it;
    }
}

void set_host_run(uintptr_t start, uintptr_t end, HostRun run) {
    if (start >= end) return;
    auto first = split_host_run(start);
    auto last = split_host_run(end);
    auto hint = host_runs.erase(first, last);
    run.end = end;
    host_runs.emplace_hint(hint, start, run);
    coalesce_host_runs(start, end);
}

void set_host_prot_metadata(uintptr_t start, uintptr_t end, int host_prot) {
    if (start >= end) return;
    auto first = split_host_run(start);
    auto last = split_host_run(end);
    for (auto it = first; it != last; ++it) {
        it->second.host_prot = host_prot;
    }
    coalesce_host_runs(start, end);
}

void erase_host_run(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    auto first = split_host_run(start);
    auto last = split_host_run(end);
    host_runs.erase(first, last);
}

void set_guest_extent(uintptr_t start, uintptr_t end, GuestExtent ext) {
    if (start >= end) return;
    auto first = split_guest_extent(start);
    auto last = split_guest_extent(end);
    auto hint = guest_extents.erase(first, last);
    ext.end = end;
    guest_extents.emplace_hint(hint, start, ext);
    coalesce_guest_extents(start, end);
}

void erase_guest_extent(uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    auto first = split_guest_extent(start);
    auto last = split_guest_extent(end);
    guest_extents.erase(first, last);
}

bool host_covers(uintptr_t start, uintptr_t end) {
    if (start >= end) return false;
    auto it = host_runs.upper_bound(start);
    if (it == host_runs.begin()) return false;
    --it;
    uintptr_t cursor = start;
    while (cursor < end) {
        if (it == host_runs.end() || it->first > cursor || it->second.end <= cursor) return false;
        cursor = it->second.end;
        ++it;
    }
    return true;
}

bool host_intersects(uintptr_t start, uintptr_t end) {
    if (start >= end || host_runs.empty()) return false;
    auto it = host_runs.lower_bound(start);
    if (it != host_runs.end() && it->first < end) return true;
    return it != host_runs.begin() && std::prev(it)->second.end > start;
}

bool guest_covers_live(uintptr_t start, uintptr_t end) {
    if (start >= end) return false;
    auto it = guest_extents.upper_bound(start);
    if (it == guest_extents.begin()) return false;
    --it;
    uintptr_t cursor = start;
    while (cursor < end) {
        if (it == guest_extents.end() || it->first > cursor || it->second.end <= cursor ||
            !is_live_kind(it->second.kind)) {
            return false;
        }
        cursor = it->second.end;
        ++it;
    }
    return true;
}

bool guest_covers_no_padding(uintptr_t start, uintptr_t end) {
    if (start >= end) return false;
    auto it = guest_extents.upper_bound(start);
    if (it == guest_extents.begin()) return false;
    --it;
    uintptr_t cursor = start;
    while (cursor < end) {
        if (it == guest_extents.end() || it->first > cursor || it->second.end <= cursor ||
            it->second.kind == GuestKind::Padding) {
            return false;
        }
        cursor = it->second.end;
        ++it;
    }
    return true;
}

int host_page_merged_prot(uintptr_t hp, size_t H) {
    const uintptr_t hp_end = hp + H;
    int merged = 0;
    auto it = guest_extents.upper_bound(hp);
    if (it != guest_extents.begin()) --it;
    for (; it != guest_extents.end() && it->first < hp_end; ++it) {
        if (it->second.end <= hp) continue;
        if (is_live_kind(it->second.kind)) {
            merged |= guest_to_host_prot(it->second.prot);
        }
    }
    return merged;
}

bool host_page_has_live(uintptr_t hp, size_t H) {
    const uintptr_t hp_end = hp + H;
    auto it = guest_extents.upper_bound(hp);
    if (it != guest_extents.begin()) --it;
    for (; it != guest_extents.end() && it->first < hp_end; ++it) {
        if (it->second.end <= hp) continue;
        if (is_live_kind(it->second.kind)) return true;
    }
    return false;
}

bool host_page_has_locked(uintptr_t hp, size_t H) {
    const uintptr_t hp_end = hp + H;
    auto it = guest_extents.upper_bound(hp);
    if (it != guest_extents.begin()) --it;
    for (; it != guest_extents.end() && it->first < hp_end; ++it) {
        if (it->second.end <= hp) continue;
        if (is_live_kind(it->second.kind) && it->second.locked) return true;
    }
    return false;
}

std::vector<std::pair<uintptr_t, uintptr_t>> collect_exec_ranges(uintptr_t start, uintptr_t end) {
    std::vector<std::pair<uintptr_t, uintptr_t>> out;
    if (start >= end) return out;
    auto it = guest_extents.upper_bound(start);
    if (it != guest_extents.begin()) --it;
    for (; it != guest_extents.end() && it->first < end; ++it) {
        if (it->second.end <= start) continue;
        if (is_live_kind(it->second.kind) && (it->second.prot & PROT_EXEC)) {
            const uintptr_t s = std::max(start, it->first);
            const uintptr_t e = std::min(end, it->second.end);
            if (!out.empty() && out.back().second == s) {
                out.back().second = e;
            } else {
                out.emplace_back(s, e);
            }
        }
    }
    return out;
}

std::vector<std::pair<uintptr_t, uintptr_t>> subtract_ranges(
    uintptr_t start, uintptr_t end, const std::vector<std::pair<uintptr_t, uintptr_t>>& excluded) {
    std::vector<std::pair<uintptr_t, uintptr_t>> gaps;
    uintptr_t cursor = start;
    for (const auto& [es, ee] : excluded) {
        if (ee <= cursor) continue;
        if (es >= end) break;
        if (es > cursor) gaps.emplace_back(cursor, std::min(es, end));
        cursor = std::max(cursor, std::min(ee, end));
    }
    if (cursor < end) gaps.emplace_back(cursor, end);
    return gaps;
}

bool register_exec_ranges(Rewriter& engine,
                          const std::vector<std::pair<uintptr_t, uintptr_t>>& ranges) {
    if (ranges.empty()) return true;
    std::vector<std::span<const std::byte>> spans;
    spans.reserve(ranges.size());
    for (const auto& [s, e] : ranges) {
        if (e > s) spans.emplace_back(reinterpret_cast<const std::byte*>(s), e - s);
    }
    if (spans.empty()) return true;
    std::string why;
    return engine.add_code_batch(spans, why);
}

void unregister_exec_ranges(Rewriter& engine,
                            const std::vector<std::pair<uintptr_t, uintptr_t>>& ranges) {
    for (const auto& [s, e] : ranges) {
        if (e > s) engine.remove_code(s, e);
    }
}

struct SavedExtent {
    uintptr_t start;
    GuestExtent ext;
};

std::vector<SavedExtent> snapshot_guest_extents(uintptr_t start, uintptr_t end) {
    std::vector<SavedExtent> saved;
    auto it = guest_extents.upper_bound(start);
    if (it != guest_extents.begin()) --it;
    for (; it != guest_extents.end() && it->first < end; ++it) {
        if (it->second.end <= start) continue;
        const uintptr_t s = std::max(start, it->first);
        const uintptr_t e = std::min(end, it->second.end);
        GuestExtent ext = it->second;
        if (is_file_kind(ext.kind)) {
            ext.file_offset += s - it->first;
        }
        ext.end = e;
        saved.push_back({s, ext});
    }
    return saved;
}

void restore_guest_extents(uintptr_t start, uintptr_t end, const std::vector<SavedExtent>& saved) {
    erase_guest_extent(start, end);
    for (const auto& item : saved) {
        guest_extents.emplace(item.start, item.ext);
    }
    coalesce_guest_extents(start, end);
}

// Recompute and apply Darwin host protections across [host_start, host_end) in O(log N + K),
// processing homogeneous multi-page extents in bulk and merging only mixed boundary host pages.
int sync_host_prots_range(uintptr_t host_start, uintptr_t host_end, uintptr_t* committed_end = nullptr,
                          int trace_req_host_prot = -1) {
    const size_t H = host_page_size();
    struct ProtSpan {
        uintptr_t start;
        uintptr_t end;
        int prot;
    };
    std::vector<ProtSpan> desired;
    auto push_desired = [&](uintptr_t s, uintptr_t e, int p) {
        if (s >= e) return;
        if (!desired.empty() && desired.back().end == s && desired.back().prot == p) {
            desired.back().end = e;
        } else {
            desired.push_back({s, e, p});
        }
    };

    const bool trace = trace_req_host_prot >= 0 && std::getenv("ARTLET_TRACE_SYSCALLS") != nullptr;
    for (uintptr_t cur = host_start; cur < host_end;) {
        auto it = guest_extents.upper_bound(cur);
        if (it != guest_extents.begin()) --it;
        if (it != guest_extents.end() && it->first <= cur && it->second.end >= cur + H) {
            const uintptr_t bulk_end = std::min(host_end, align_down_addr(it->second.end, H));
            const int p = is_live_kind(it->second.kind) ? guest_to_host_prot(it->second.prot) : PROT_NONE;
            push_desired(cur, bulk_end, p);
            cur = bulk_end;
        } else {
            const int p = host_page_merged_prot(cur, H);
            if (trace && (p & ~trace_req_host_prot) != 0) {
                std::fprintf(stderr,
                             "[mprotect] compat-4k merged host page %lx prot=%d (requested=%d)\n",
                             static_cast<unsigned long>(cur), p, trace_req_host_prot);
            }
            push_desired(cur, cur + H, p);
            cur += H;
        }
    }

    uintptr_t done_end = host_start;
    for (const auto& span : desired) {
        auto it = host_runs.upper_bound(span.start);
        if (it != host_runs.begin()) --it;
        std::vector<std::pair<uintptr_t, uintptr_t>> to_change;
        for (; it != host_runs.end() && it->first < span.end; ++it) {
            if (it->second.end <= span.start) continue;
            const uintptr_t s = std::max(span.start, it->first);
            const uintptr_t e = std::min(span.end, it->second.end);
            if (it->second.host_prot != span.prot) {
                if (!to_change.empty() && to_change.back().second == s) {
                    to_change.back().second = e;
                } else {
                    to_change.emplace_back(s, e);
                }
            }
        }
        for (const auto& [cs, ce] : to_change) {
            if (::mprotect(reinterpret_cast<void*>(cs), ce - cs, span.prot) != 0) {
                if (committed_end) *committed_end = done_end;
                return errno;
            }
            set_host_prot_metadata(cs, ce, span.prot);
            done_end = ce;
        }
        done_end = std::max(done_end, span.end);
    }
    if (committed_end) *committed_end = host_end;
    return 0;
}

int compute_file_max_prot(int fd, bool is_shared_map, int64_t offset, int64_t count,
                          bool* is_shared_region_out, int* max_prot_out) {
    const int fl = ::fcntl(fd, F_GETFL);
    if (fl < 0) return errno;
    const int acc = fl & O_ACCMODE;
    if (acc == O_WRONLY) return EACCES;

    const bool is_ashmem = shared::size(fd) >= 0;
    if (is_shared_region_out) *is_shared_region_out = is_ashmem;

    int max_p = (is_shared_map && acc != O_RDWR) ? (PROT_READ | PROT_EXEC) : 7;
    if (is_ashmem) {
        int ashmem_max = 0;
        for (int bit : {PROT_READ, PROT_WRITE, PROT_EXEC}) {
            if (shared::check(fd, bit, offset, count) == 0) ashmem_max |= bit;
        }
        max_p &= ashmem_max;
    }
    *max_prot_out = max_p;
    return 0;
}

bool pread_range(int fd, uint64_t offset, uint8_t* dst, size_t len, size_t* bytes_read, int* err_out) {
    size_t done = 0;
    while (done < len) {
        const size_t chunk = std::min<size_t>(len - done, 1u << 20);
        const ssize_t n = ::pread(fd, dst + done, chunk, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err_out) *err_out = errno;
            return false;
        }
        if (n == 0) break;
        done += static_cast<size_t>(n);
    }
    if (bytes_read) *bytes_read = done;
    return true;
}

struct ScopedFd {
    int fd = -1;
    ~ScopedFd() {
        if (fd >= 0) ::close(fd);
    }
};

struct ScopedMmap {
    void* ptr = MAP_FAILED;
    size_t len = 0;
    ~ScopedMmap() {
        if (ptr != MAP_FAILED && len > 0) ::munmap(ptr, len);
    }
};

bool host_vm_range_mapped(uintptr_t start, uintptr_t end) {
    uintptr_t cur = start;
    while (cur < end) {
        mach_vm_address_t addr = cur;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object_name = MACH_PORT_NULL;
        const kern_return_t kr = mach_vm_region(
            mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
            reinterpret_cast<vm_region_info_t>(&info), &count, &object_name);
        if (object_name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object_name);
        if (kr != KERN_SUCCESS || addr > cur || size == 0) return false;
        if (size >= end - addr) return true;
        cur = static_cast<uintptr_t>(addr + size);
    }
    return true;
}

bool host_vm_range_has_any(uintptr_t start, uintptr_t end) {
    if (start >= end) return false;
    mach_vm_address_t addr = start;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object_name = MACH_PORT_NULL;
    const kern_return_t kr = mach_vm_region(
        mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
        reinterpret_cast<vm_region_info_t>(&info), &count, &object_name);
    if (object_name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object_name);
    return kr == KERN_SUCCESS && size > 0 && addr < end;
}

// Return coalesced host-page-aligned spans inside [host_start, host_end) whose physical host page
// lock state (`host_page_has_locked`) equals `want_locked`, in O(log N + K).
std::vector<std::pair<uintptr_t, uintptr_t>> collect_host_lock_spans(uintptr_t host_start,
                                                                     uintptr_t host_end,
                                                                     bool want_locked) {
    const size_t H = host_page_size();
    std::vector<std::pair<uintptr_t, uintptr_t>> spans;
    auto push = [&](uintptr_t s, uintptr_t e) {
        if (s >= e) return;
        if (!spans.empty() && spans.back().second == s) {
            spans.back().second = e;
        } else {
            spans.emplace_back(s, e);
        }
    };
    for (uintptr_t cur = host_start; cur < host_end;) {
        auto it = guest_extents.upper_bound(cur);
        if (it != guest_extents.begin()) --it;
        if (it != guest_extents.end() && it->first <= cur && it->second.end >= cur + H) {
            const uintptr_t bulk_end = std::min(host_end, align_down_addr(it->second.end, H));
            const bool page_locked = is_live_kind(it->second.kind) && it->second.locked;
            if (page_locked == want_locked) push(cur, bulk_end);
            cur = bulk_end;
        } else {
            if (host_page_has_locked(cur, H) == want_locked) push(cur, cur + H);
            cur += H;
        }
    }
    return spans;
}

// Only mark true GuestKind::Anonymous extents as reservation-claimable in procfs.
void set_anon_claimable_for_range(uintptr_t start, uintptr_t end, bool claimable) {
    auto it = guest_extents.upper_bound(start);
    if (it != guest_extents.begin()) --it;
    for (; it != guest_extents.end() && it->first < end; ++it) {
        if (it->second.end <= start) continue;
        if (it->second.kind == GuestKind::Anonymous) {
            const uintptr_t s = std::max(start, it->first);
            const uintptr_t e = std::min(end, it->second.end);
            procfs::set_anonymous_claimable(s, e, claimable);
        }
    }
}

bool image_intersects(uintptr_t start, uintptr_t end) {
    if (start >= end || image_mappings.empty()) return false;
    auto it = image_mappings.lower_bound(start);
    if (it != image_mappings.end() && it->first < end) return true;
    return it != image_mappings.begin() && std::prev(it)->second.end > start;
}

VmResult map_data_impl(Rewriter& engine, uint64_t raw_addr, uint64_t raw_len,
                       uint64_t raw_prot, uint64_t raw_flags, uint64_t raw_fd, uint64_t raw_off) {
    constexpr unsigned kShared = 1, kPrivate = 2, kFixed = 16, kAnon = 0x20;
    constexpr unsigned kNoReserve = 0x4000, kPopulate = 0x8000;
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_addr = translate::strip_a64_tbi(raw_addr);
    const unsigned prot = static_cast<unsigned>(raw_prot);
    const unsigned flags = static_cast<unsigned>(raw_flags) & ~(kPopulate | kNoReserve | kFixed);
    const bool fixed = (raw_flags & kFixed) != 0;
    const bool shared_anon = flags == (kShared | kAnon);
    const bool anonymous = flags == (kPrivate | kAnon) || shared_anon;
    const bool exec = (prot & PROT_EXEC) != 0;
    const int caller_fd = anonymous ? -1 : static_cast<int>(raw_fd);
    auto fail = [&](int darwin_err) -> VmResult {
        std::fprintf(stderr, "[io] mmap %llx %llx prot=%llx flags=%llx fd=%d error=%d\n",
                     raw_addr, raw_len, raw_prot, raw_flags, caller_fd, darwin_err);
        return {darwin_to_linux_errno(darwin_err), UINT64_MAX};
    };

    size_t logical_len = 0;
    if (raw_len == 0 || !align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) ||
        logical_len == 0) {
        return fail(EINVAL);
    }
    if ((prot & ~7u) != 0) return fail(EINVAL);
    if (anonymous && raw_off != 0) return fail(EINVAL);
    if (!anonymous && flags != kShared && flags != kPrivate) return fail(EINVAL);
    if (!anonymous && (static_cast<int64_t>(raw_off) < 0 || (raw_off % gp) != 0)) {
        return fail(EINVAL);
    }

    // Pin the file descriptor across validation, mapping, copying, and procfs publication
    // so concurrent close/reuse cannot mix file identities or contents.
    ScopedFd pinned_fd;
    FileIdentity file_id{};
    int max_prot = 7;
    struct stat file_st{};
    if (!anonymous) {
        if (caller_fd <= STDERR_FILENO) return fail(EBADF);
        pinned_fd.fd = ::fcntl(caller_fd, F_DUPFD_CLOEXEC, 3);
        if (pinned_fd.fd < 0) return fail(EBADF);
        if (::fstat(pinned_fd.fd, &file_st) != 0 || !S_ISREG(file_st.st_mode)) return fail(EBADF);
        const uint64_t max_off = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        if (raw_len > max_off || raw_off > max_off || logical_len > max_off - raw_off) {
            return fail(EOVERFLOW);
        }
        if (int error = shared::check(pinned_fd.fd, static_cast<int>(prot),
                                      static_cast<int64_t>(raw_off),
                                      static_cast<int64_t>(raw_len))) {
            return fail(error);
        }
        bool is_shared_reg = false;
        if (int err = compute_file_max_prot(pinned_fd.fd, flags == kShared,
                                            static_cast<int64_t>(raw_off),
                                            static_cast<int64_t>(raw_len),
                                            &is_shared_reg, &max_prot)) {
            return fail(err);
        }
        if ((static_cast<int>(prot) & ~max_prot) != 0) return fail(EACCES);
        file_id = {file_st.st_dev, file_st.st_ino, is_shared_reg};
    }
    const int use_fd = anonymous ? -1 : pinned_fd.fd;

    const int mode = (anonymous ? MAP_ANON : 0)
                   | (shared_anon || flags == kShared ? MAP_SHARED : MAP_PRIVATE);
    // Never put PROT_EXEC on a guest mapping. Keep executable guest pages readable
    // (and writable when requested) on the host, and translate them via the rewriter.
    const int host_prot = guest_to_host_prot(static_cast<int>(prot));

    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());

    if (!fixed) {
        if (anonymous) {
            size_t host_len = 0;
            if (!align_up_size(logical_len, H, &host_len)) return fail(ENOMEM);
            void* hint = req_addr ? reinterpret_cast<void*>(align_down_addr(req_addr, H)) : nullptr;
            void* p = ::mmap(hint, host_len, host_prot, mode, -1, 0);
            if (p == MAP_FAILED) return fail(errno);
            const uintptr_t base = reinterpret_cast<uintptr_t>(p);
            const uintptr_t guest_end = base + logical_len;
            const uintptr_t host_end = base + host_len;
            if (exec && !register_exec_ranges(engine, {{base, guest_end}})) {
                ::munmap(p, host_len);
                return fail(EACCES);
            }
            set_host_run(base, host_end, HostRun{host_end, HostBacking::Anonymous, {}, 0, host_prot});
            set_guest_extent(base, guest_end,
                             GuestExtent{guest_end, GuestKind::Anonymous, static_cast<int>(prot),
                                         max_prot, false, (prot & PROT_WRITE) != 0, {}, 0});
            if (host_end > guest_end) {
                set_guest_extent(guest_end, host_end,
                                 GuestExtent{host_end, GuestKind::Padding, PROT_NONE, 0, false, false, {}, 0});
            }
            procfs::owned_host_span_added(base, host_end);
            procfs::mapped(p, logical_len, static_cast<int>(prot), mode, -1, 0, gp);
            return {0, base};
        }

        // Non-fixed file-backed mapping: align offset down to host page size so both
        // MAP_PRIVATE and MAP_SHARED preserve file coherency at 4 KiB-aligned guest VAs.
        const uint64_t file_base = raw_off & ~uint64_t(H - 1);
        const size_t slack = static_cast<size_t>(raw_off - file_base);
        if (slack > SIZE_MAX - logical_len) return fail(ENOMEM);
        size_t host_len = 0;
        if (!align_up_size(slack + logical_len, H, &host_len)) return fail(ENOMEM);
        void* hint = (req_addr >= slack)
                         ? reinterpret_cast<void*>(align_down_addr(req_addr - slack, H))
                         : nullptr;
        void* p = ::mmap(hint, host_len, host_prot, mode, use_fd, static_cast<off_t>(file_base));
        if (p == MAP_FAILED) return fail(errno);
        const uintptr_t host_base = reinterpret_cast<uintptr_t>(p);
        const uintptr_t host_end = host_base + host_len;
        const uintptr_t guest_va = host_base + slack;
        const uintptr_t guest_end = guest_va + logical_len;
        if (exec && !register_exec_ranges(engine, {{guest_va, guest_end}})) {
            ::munmap(p, host_len);
            return fail(EACCES);
        }
        const HostBacking hb = (flags == kShared) ? HostBacking::SharedFile : HostBacking::PrivateFile;
        const GuestKind gk = (flags == kShared) ? GuestKind::SharedFile : GuestKind::PrivateFile;
        set_host_run(host_base, host_end, HostRun{host_end, hb, file_id, file_base, host_prot});
        if (slack > 0) {
            set_guest_extent(host_base, guest_va,
                             GuestExtent{guest_va, GuestKind::Padding, PROT_NONE, 0, false, false, {}, 0});
        }
        set_guest_extent(guest_va, guest_end,
                         GuestExtent{guest_end, gk, static_cast<int>(prot), max_prot, false,
                                     (prot & PROT_WRITE) != 0, file_id, raw_off});
        if (host_end > guest_end) {
            set_guest_extent(guest_end, host_end,
                             GuestExtent{host_end, GuestKind::Padding, PROT_NONE, 0, false, false, {}, 0});
        }
        procfs::owned_host_span_added(host_base, host_end);
        procfs::mapped(reinterpret_cast<void*>(guest_va), logical_len, static_cast<int>(prot),
                       mode, use_fd, static_cast<off_t>(raw_off), gp);
        return {0, guest_va};
    }

    // MAP_FIXED within guest-owned dynamic VM space.
    if (req_addr == 0 || (req_addr % gp) != 0 || req_addr > UINTPTR_MAX - logical_len) {
        return fail(EINVAL);
    }
    const uintptr_t req_end = req_addr + logical_len;
    const uintptr_t host_start = align_down_addr(req_addr, H);
    uintptr_t host_end = 0;
    if (!align_up_addr(req_end, H, &host_end)) return fail(EINVAL);
    if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
        return fail(EACCES);
    }
    if (!host_covers(host_start, host_end) || !guest_covers_no_padding(req_addr, req_end)) {
        return fail(EINVAL);
    }

    const bool whole_host_pages = (req_addr == host_start) && (req_end == host_end);
    const bool native_fixed_ok = whole_host_pages && (anonymous || ((raw_off % H) == 0));

    if (native_fixed_ok) {
        const auto old_exec = collect_exec_ranges(req_addr, req_end);
        unregister_exec_ranges(engine, old_exec);
        void* p = ::mmap(reinterpret_cast<void*>(req_addr), logical_len, host_prot,
                         mode | MAP_FIXED, use_fd, static_cast<off_t>(raw_off));
        if (p == MAP_FAILED) {
            const int err = errno;
            (void)register_exec_ranges(engine, old_exec);
            return fail(err);
        }
        const HostBacking hb = anonymous ? HostBacking::Anonymous
                                         : (flags == kShared ? HostBacking::SharedFile : HostBacking::PrivateFile);
        const GuestKind gk = anonymous ? GuestKind::Anonymous
                                       : (flags == kShared ? GuestKind::SharedFile : GuestKind::PrivateFile);
        int committed_prot = static_cast<int>(prot);
        bool exec_failed = false;
        if (exec && !register_exec_ranges(engine, {{req_addr, req_end}})) {
            committed_prot &= ~PROT_EXEC;
            exec_failed = true;
        }
        set_host_run(req_addr, req_end, HostRun{req_end, hb, file_id, anonymous ? 0 : raw_off, host_prot});
        set_guest_extent(req_addr, req_end,
                         GuestExtent{req_end, gk, committed_prot, max_prot, false,
                                     (committed_prot & PROT_WRITE) != 0, file_id,
                                     anonymous ? 0 : raw_off});
        procfs::mapped(reinterpret_cast<void*>(req_addr), logical_len, committed_prot,
                       mode, use_fd, static_cast<off_t>(raw_off), gp);
        if (exec_failed) return fail(EACCES);
        return {0, req_addr};
    }

    // Partial host-page replacement or non-host-aligned MAP_PRIVATE | MAP_FIXED file copy.
    if (shared_anon || flags == kShared) {
        // Shared mappings cannot safely share a physical host page with unrelated siblings
        // or maintain coherency when va % H != offset % H.
        return fail(EINVAL);
    }
    // Require anonymous physical backing across all affected host pages.
    {
        auto it = host_runs.upper_bound(host_start);
        if (it == host_runs.begin()) return fail(EINVAL);
        --it;
        for (; it != host_runs.end() && it->first < host_end; ++it) {
            if (it->second.end <= host_start) continue;
            if (it->second.backing != HostBacking::Anonymous) return fail(EINVAL);
        }
    }

    // Stage ALL fallible file reads before mutating destination memory so read failures leave
    // existing mappings and executable registrations completely untouched.
    std::vector<uint8_t> staged_vec;
    ScopedMmap staged_map;
    const uint8_t* staged_ptr = nullptr;
    size_t staged_bytes = 0;
    const uint64_t file_size = (!anonymous && file_st.st_size > 0)
                                   ? static_cast<uint64_t>(file_st.st_size)
                                   : 0;
    const size_t file_avail = (!anonymous && raw_off < file_size)
                                  ? static_cast<size_t>(std::min<uint64_t>(logical_len, file_size - raw_off))
                                  : 0;
    constexpr size_t kMaxHeapStagedBytes = 16u << 20;
    if (!anonymous && file_avail > 0) {
        uint8_t* stage_dst = nullptr;
        if (file_avail <= kMaxHeapStagedBytes) {
            staged_vec.resize(file_avail);
            stage_dst = staged_vec.data();
        } else {
            size_t stage_len = 0;
            if (!align_up_size(file_avail, H, &stage_len)) return fail(ENOMEM);
            void* buf = ::mmap(nullptr, stage_len, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANON, -1, 0);
            if (buf == MAP_FAILED) return fail(errno);
            staged_map = {buf, stage_len};
            stage_dst = static_cast<uint8_t*>(buf);
        }
        int read_err = 0;
        if (!pread_range(use_fd, raw_off, stage_dst, file_avail, &staged_bytes, &read_err)) {
            return fail(read_err);
        }
        staged_ptr = stage_dst;
    }

    const auto old_exec = collect_exec_ranges(req_addr, req_end);
    const auto old_locked_spans = collect_host_lock_spans(host_start, host_end, true);

    unregister_exec_ranges(engine, old_exec);

    auto make_host_rw = [&](uintptr_t s, uintptr_t e) -> int {
        if (s >= e) return 0;
        if (::mprotect(reinterpret_cast<void*>(s), e - s, PROT_READ | PROT_WRITE) != 0) {
            return errno;
        }
        set_host_prot_metadata(s, e, PROT_READ | PROT_WRITE);
        return 0;
    };

    uintptr_t native_replaced_s = 0;
    uintptr_t native_replaced_e = 0;
    if (anonymous) {
        uintptr_t int_s = 0;
        const bool has_int_s = align_up_addr(req_addr, H, &int_s);
        const uintptr_t int_e = align_down_addr(req_end, H);
        if (has_int_s && int_s < int_e) {
            // Prepare fallible host RW permissions and fallible interior MAP_FIXED BEFORE
            // zeroing either partial boundary slice so any failure leaves bytes intact.
            if (req_addr < int_s) {
                if (int err = make_host_rw(host_start, int_s)) {
                    (void)sync_host_prots_range(host_start, host_end);
                    (void)register_exec_ranges(engine, old_exec);
                    return fail(err);
                }
            }
            if (int_e < req_end) {
                if (int err = make_host_rw(int_e, host_end)) {
                    (void)sync_host_prots_range(host_start, host_end);
                    (void)register_exec_ranges(engine, old_exec);
                    return fail(err);
                }
            }
            if (::mmap(reinterpret_cast<void*>(int_s), int_e - int_s, host_prot,
                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
                const int err = errno;
                (void)sync_host_prots_range(host_start, host_end);
                (void)register_exec_ranges(engine, old_exec);
                return fail(err);
            }
            set_host_prot_metadata(int_s, int_e, host_prot);
            native_replaced_s = int_s;
            native_replaced_e = int_e;
            if (req_addr < int_s) {
                std::memset(reinterpret_cast<void*>(req_addr), 0, int_s - req_addr);
            }
            if (int_e < req_end) {
                std::memset(reinterpret_cast<void*>(int_e), 0, req_end - int_e);
            }
        } else {
            if (int err = make_host_rw(host_start, host_end)) {
                (void)sync_host_prots_range(host_start, host_end);
                (void)register_exec_ranges(engine, old_exec);
                return fail(err);
            }
            std::memset(reinterpret_cast<void*>(req_addr), 0, logical_len);
        }
    } else {
        if (int err = make_host_rw(host_start, host_end)) {
            (void)sync_host_prots_range(host_start, host_end);
            (void)register_exec_ranges(engine, old_exec);
            return fail(err);
        }
        auto* dst = reinterpret_cast<uint8_t*>(req_addr);
        if (staged_bytes > 0) {
            std::memcpy(dst, staged_ptr, staged_bytes);
        }
        if (staged_bytes < logical_len) {
            std::memset(dst + staged_bytes, 0, logical_len - staged_bytes);
        }
    }

    const GuestKind gk = anonymous ? GuestKind::Anonymous : GuestKind::PrivateFile;
    set_guest_extent(req_addr, req_end,
                     GuestExtent{req_end, gk, static_cast<int>(prot), max_prot, false,
                                 (prot & PROT_WRITE) != 0, file_id, anonymous ? 0 : raw_off});

    if (int err = sync_host_prots_range(host_start, host_end)) {
        // Destination bytes were already replaced; keep metadata honest and non-executable.
        set_guest_extent(req_addr, req_end,
                         GuestExtent{req_end, gk, static_cast<int>(prot & ~unsigned(PROT_EXEC)),
                                     max_prot, false, (prot & PROT_WRITE) != 0, file_id,
                                     anonymous ? 0 : raw_off});
        procfs::mapped(reinterpret_cast<void*>(req_addr), logical_len,
                       static_cast<int>(prot & ~unsigned(PROT_EXEC)),
                       mode, use_fd, static_cast<off_t>(raw_off), gp);
        return fail(err);
    }

    // Unlock any previously locked host page that was not natively replaced by Darwin MAP_FIXED
    // and now has zero remaining locked logical siblings.
    for (const auto& [ls, le] : old_locked_spans) {
        const auto unlocked_now = collect_host_lock_spans(ls, le, false);
        for (const auto& [us, ue] : unlocked_now) {
            const auto parts = (native_replaced_s < native_replaced_e)
                                   ? subtract_ranges(us, ue, {{native_replaced_s, native_replaced_e}})
                                   : std::vector<std::pair<uintptr_t, uintptr_t>>{{us, ue}};
            for (const auto& [ps, pe] : parts) {
                (void)::munlock(reinterpret_cast<const void*>(ps), pe - ps);
            }
        }
    }

    int committed_prot = static_cast<int>(prot);
    bool exec_failed = false;
    if (exec && !register_exec_ranges(engine, {{req_addr, req_end}})) {
        committed_prot &= ~PROT_EXEC;
        exec_failed = true;
        set_guest_extent(req_addr, req_end,
                         GuestExtent{req_end, gk, committed_prot, max_prot, false,
                                     (committed_prot & PROT_WRITE) != 0, file_id,
                                     anonymous ? 0 : raw_off});
    }
    procfs::mapped(reinterpret_cast<void*>(req_addr), logical_len, committed_prot,
                   mode, use_fd, static_cast<off_t>(raw_off), gp);
    if (exec_failed) return fail(EACCES);
    return {0, req_addr};
}

VmResult unmap_data_impl(Rewriter& engine, uint64_t raw_addr, uint64_t raw_len) {
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_addr = translate::strip_a64_tbi(raw_addr);
    size_t logical_len = 0;
    if (req_addr == 0 || (req_addr % gp) != 0 || raw_len == 0 ||
        !align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) ||
        logical_len == 0 || req_addr > UINTPTR_MAX - logical_len) {
        return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
    }
    const uintptr_t req_end = req_addr + logical_len;
    const uintptr_t host_start = align_down_addr(req_addr, H);
    uintptr_t host_end = 0;
    if (!align_up_addr(req_end, H, &host_end)) {
        return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
    }

    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());
    if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
        return {darwin_to_linux_errno(EACCES), UINT64_MAX};
    }
    if (image_intersects(host_start, host_end)) {
        return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
    }

    // Collect owned sub-spans intersecting [req_addr, req_end), skipping previously released
    // physically-unmapped gaps while rejecting padding or unrelated host memory.
    std::vector<std::pair<uintptr_t, uintptr_t>> owned_slices;
    uintptr_t cursor = req_addr;
    auto hr_it = host_runs.upper_bound(req_addr);
    if (hr_it != host_runs.begin()) --hr_it;
    for (; hr_it != host_runs.end() && hr_it->first < req_end; ++hr_it) {
        if (hr_it->second.end <= req_addr) continue;
        const uintptr_t s = std::max(req_addr, hr_it->first);
        const uintptr_t e = std::min(req_end, hr_it->second.end);
        if (s > cursor) {
            const uintptr_t gs = align_down_addr(cursor, H);
            uintptr_t ge = 0;
            if (!align_up_addr(s, H, &ge) || host_vm_range_has_any(gs, ge)) {
                return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
            }
        }
        if (!guest_covers_no_padding(s, e)) {
            return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
        }
        if (!owned_slices.empty() && owned_slices.back().second == s) {
            owned_slices.back().second = e;
        } else {
            owned_slices.emplace_back(s, e);
        }
        cursor = e;
    }
    if (cursor < req_end) {
        const uintptr_t gs = align_down_addr(cursor, H);
        uintptr_t ge = 0;
        if (!align_up_addr(req_end, H, &ge) || host_vm_range_has_any(gs, ge)) {
            return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
        }
    }
    if (owned_slices.empty()) {
        return {0, 0};
    }

    struct SlicePlan {
        uintptr_t start;
        uintptr_t end;
        uintptr_t h_start;
        uintptr_t h_end;
        std::vector<SavedExtent> saved;
        std::vector<std::pair<uintptr_t, uintptr_t>> old_exec;
        std::vector<std::pair<uintptr_t, uintptr_t>> old_locked_spans;
    };
    std::vector<SlicePlan> plans;
    plans.reserve(owned_slices.size());
    for (const auto& [s, e] : owned_slices) {
        const uintptr_t hs = align_down_addr(s, H);
        uintptr_t he = 0;
        (void)align_up_addr(e, H, &he);
        plans.push_back({s, e, hs, he,
                         snapshot_guest_extents(s, e),
                         collect_exec_ranges(s, e),
                         collect_host_lock_spans(hs, he, true)});
    }

    for (const auto& plan : plans) {
        unregister_exec_ranges(engine, plan.old_exec);
        set_guest_extent(plan.start, plan.end,
                         GuestExtent{plan.end, GuestKind::Hole, PROT_NONE, 0, false, false, {}, 0});

        std::vector<std::pair<uintptr_t, uintptr_t>> dead_host_spans;
        auto push_dead = [&](uintptr_t s, uintptr_t e) {
            if (s >= e) return;
            if (!dead_host_spans.empty() && dead_host_spans.back().second == s) {
                dead_host_spans.back().second = e;
            } else {
                dead_host_spans.emplace_back(s, e);
            }
        };

        std::vector<uintptr_t> surviving_boundary_pages;
        for (uintptr_t cur = plan.h_start; cur < plan.h_end;) {
            auto it = guest_extents.upper_bound(cur);
            if (it != guest_extents.begin()) --it;
            if (it != guest_extents.end() && it->first <= cur && it->second.end >= cur + H) {
                const uintptr_t bulk_end = std::min(plan.h_end, align_down_addr(it->second.end, H));
                if (!is_live_kind(it->second.kind)) push_dead(cur, bulk_end);
                cur = bulk_end;
            } else {
                if (!host_page_has_live(cur, H)) {
                    push_dead(cur, cur + H);
                } else {
                    surviving_boundary_pages.push_back(cur);
                }
                cur += H;
            }
        }

        // Release completely dead host spans; on failure restore only uncommitted slices.
        std::vector<std::pair<uintptr_t, uintptr_t>> committed_dead;
        for (const auto& [ds, de] : dead_host_spans) {
            if (::munmap(reinterpret_cast<void*>(ds), de - ds) != 0) {
                const int err = errno;
                // Restore extents and exec registrations outside already-unmapped spans.
                const auto uncommitted = subtract_ranges(plan.start, plan.end, committed_dead);
                for (const auto& [us, ue] : uncommitted) {
                    std::vector<SavedExtent> clipped;
                    for (const auto& item : plan.saved) {
                        if (item.ext.end <= us || item.start >= ue) continue;
                        const uintptr_t cs = std::max(us, item.start);
                        const uintptr_t ce = std::min(ue, item.ext.end);
                        GuestExtent ext = item.ext;
                        if (is_file_kind(ext.kind)) ext.file_offset += cs - item.start;
                        ext.end = ce;
                        clipped.push_back({cs, ext});
                    }
                    restore_guest_extents(us, ue, clipped);
                }
                for (const auto& [es, ee] : plan.old_exec) {
                    const auto restore_exec = subtract_ranges(es, ee, committed_dead);
                    (void)register_exec_ranges(engine, restore_exec);
                }
                return {darwin_to_linux_errno(err), UINT64_MAX};
            }
            erase_host_run(ds, de);
            erase_guest_extent(ds, de);
            procfs::owned_host_span_removed(ds, de);
            procfs::unmapped(reinterpret_cast<void*>(ds), de - ds, gp);
            committed_dead.emplace_back(ds, de);
        }

        for (uintptr_t hp : surviving_boundary_pages) {
            if (int err = sync_host_prots_range(hp, hp + H)) {
                return {darwin_to_linux_errno(err), UINT64_MAX};
            }
            bool was_locked = false;
            for (const auto& [ls, le] : plan.old_locked_spans) {
                if (hp >= ls && hp < le) {
                    was_locked = true;
                    break;
                }
            }
            if (was_locked && !host_page_has_locked(hp, H)) {
                (void)::munlock(reinterpret_cast<const void*>(hp), H);
            }
        }
        procfs::unmapped(reinterpret_cast<void*>(plan.start), plan.end - plan.start, gp);
    }

    return {0, 0};
}

auto find_image(uintptr_t addr) {
    auto it = image_mappings.upper_bound(addr);
    if (it == image_mappings.begin()) return image_mappings.end();
    --it;
    return (addr >= it->second.start && addr < it->second.end) ? it : image_mappings.end();
}

bool image_code_intersects(const ImageMapping& img, uintptr_t start, uintptr_t end) {
    if (start >= end || img.code_ranges.empty()) return false;
    auto it = img.code_ranges.lower_bound(start);
    if (it != img.code_ranges.end() && it->first < end) return true;
    return it != img.code_ranges.begin() && std::prev(it)->second > start;
}

void remove_image_code(Rewriter& engine, ImageMapping& img, uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    auto& cr = img.code_ranges;
    auto it = cr.lower_bound(start);
    if (it != cr.begin() && std::prev(it)->second > start) {
        --it;
    }
    bool changed = false;
    while (it != cr.end() && it->first < end) {
        const uintptr_t r_start = it->first;
        const uintptr_t r_end = it->second;
        it = cr.erase(it);
        if (r_start < start) {
            cr.emplace_hint(it, r_start, start);
        }
        if (r_end > end) {
            it = cr.emplace_hint(it, end, r_end);
            changed = true;
            break;
        }
        changed = true;
    }
    if (changed) {
        engine.remove_code(start, end);
        if (img.linker) {
            img.linker->remove_exec_range(start, end);
        }
    }
}

bool add_image_code(Rewriter& engine, ImageMapping& img, uintptr_t start, uintptr_t end) {
    if (start >= end) return true;
    // Invalidate any stale translated blocks already inside [start, end).
    if (image_code_intersects(img, start, end)) {
        engine.invalidate_code(start, end);
    }

    // Register only gaps not already present in img.code_ranges so add_code never sees overlaps.
    std::vector<std::pair<uintptr_t, uintptr_t>> gaps;
    uintptr_t cursor = start;
    auto it = img.code_ranges.lower_bound(start);
    if (it != img.code_ranges.begin() && std::prev(it)->second > start) {
        --it;
    }
    for (; it != img.code_ranges.end() && it->first < end; ++it) {
        if (it->first > cursor) {
            gaps.emplace_back(cursor, std::min(it->first, end));
        }
        cursor = std::max(cursor, std::min(it->second, end));
    }
    if (cursor < end) {
        gaps.emplace_back(cursor, end);
    }

    for (const auto& [g_s, g_e] : gaps) {
        const uintptr_t a_s = (g_s + 3u) & ~uintptr_t(3);
        const uintptr_t a_e = g_e & ~uintptr_t(3);
        if (a_e <= a_s || a_e - a_s < 4) continue;
        std::string why;
        if (!engine.add_code({reinterpret_cast<const std::byte*>(a_s), a_e - a_s}, why)) {
            return false;
        }
        img.code_ranges.emplace(a_s, a_e);
        if (img.linker && img.owner) {
            img.linker->add_exec_range(*img.owner, a_s, a_e);
        }
    }
    return true;
}

VmResult protect_image_data(Rewriter& engine, ImageMapping& img, uintptr_t req_start,
                            uint64_t raw_len, int op, bool advice) {
    const size_t host_page = host_page_size();
    const size_t lp = img.logical_page;
    const size_t req_len = static_cast<size_t>(raw_len);
    const bool compat_4k = procfs::compat_4k_pages();
    auto fail = [&](int darwin_err) -> VmResult {
        if (std::getenv("ARTLET_TRACE_SYSCALLS")) {
            std::fprintf(stderr, "[mprotect] image %lx+%llx op=%d advice=%d error=%d\n",
                         static_cast<unsigned long>(req_start), raw_len, op, advice ? 1 : 0,
                         darwin_err);
        }
        return {darwin_to_linux_errno(darwin_err), UINT64_MAX};
    };

    if (req_start % lp != 0 || req_start < img.start || req_start >= img.end) {
        return fail(EINVAL);
    }

    auto all_pages_mapped = [&](uintptr_t s, uintptr_t e) {
        const size_t i0 = (s - img.start) / lp;
        const size_t i1 = (e - img.start) / lp;
        for (size_t i = i0; i < i1; ++i) {
            if (img.page_kind[i] == kUnmapped) return false;
        }
        return true;
    };

    auto merged_host_prot_for = [&](uintptr_t hp, uintptr_t override_s, uintptr_t override_e,
                                    uint8_t override_prot) -> int {
        uint8_t merged = 0;
        const size_t base_idx = (hp - img.start) / lp;
        const size_t sub_count = host_page / lp;
        for (size_t k = 0; k < sub_count && base_idx + k < img.page_prot.size(); ++k) {
            if (img.page_kind[base_idx + k] == kUnmapped) continue;
            const uintptr_t sp_addr = hp + k * lp;
            const uint8_t p = (sp_addr >= override_s && sp_addr < override_e)
                                  ? override_prot
                                  : img.page_prot[base_idx + k];
            merged |= p;
        }
        return static_cast<int>(merged & ~PROT_EXEC) | ((merged & PROT_EXEC) ? PROT_READ : 0);
    };

    auto host_page_all_bss = [&](uintptr_t hp) {
        const size_t base_idx = (hp - img.start) / lp;
        const size_t sub_count = host_page / lp;
        for (size_t k = 0; k < sub_count && base_idx + k < img.page_kind.size(); ++k) {
            if (img.page_kind[base_idx + k] != kAnonBss) return false;
        }
        return true;
    };

    if (advice) {
        int host_op = op;
        if (op == 8) {  // Linux MADV_FREE (8) -> Darwin MADV_FREE (5)
            host_op = MADV_FREE;
        } else if (op < 0 || op > 4) {
            return fail(EINVAL);
        }
        if (req_len == 0) {
            return {0, 0};
        }
        const size_t logical_size =
            req_len > SIZE_MAX - (lp - 1) ? 0 : ((req_len + (lp - 1)) & ~(lp - 1));
        if (!logical_size || req_start > UINTPTR_MAX - logical_size || req_start + logical_size > img.end) {
            return fail(EINVAL);
        }
        const uintptr_t req_end = req_start + logical_size;
        if (!all_pages_mapped(req_start, req_end)) return fail(ENOMEM);

        const uintptr_t host_start = req_start & ~(host_page - 1);
        const uintptr_t host_end = (req_end + host_page - 1) & ~(host_page - 1);
        if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
            return fail(EACCES);
        }

        if (op == 8) {
            // Linux MADV_FREE is valid only on unlocked private anonymous memory.
            for (uintptr_t a = req_start; a < req_end; a += lp) {
                const size_t idx = (a - img.start) / lp;
                if (img.page_kind[idx] != kAnonBss || (img.page_flags[idx] & kLocked) != 0) {
                    return fail(EINVAL);
                }
            }
            if (req_start != host_start || req_end != host_end ||
                image_code_intersects(img, host_start, host_end)) {
                // Advisory: preserve sibling sub-pages and cached translations.
                return {0, 0};
            }
            if (madvise(reinterpret_cast<void*>(host_start), host_end - host_start, host_op) != 0) {
                return fail(errno);
            }
            return {0, 0};
        }

        if (op == 4) {
            // Linux MADV_DONTNEED drops dirty private modifications on file-backed pages (reverting
            // to the backing file) and zero-fills private anonymous BSS on demand.
            // Untouched read-only file-backed pages already match their backing file; reject
            // locked pages and file-backed pages that may have been modified rather than silently
            // preserving dirty bytes.
            bool any_bss = false;
            for (uintptr_t a = req_start; a < req_end; a += lp) {
                const size_t idx = (a - img.start) / lp;
                if (img.page_flags[idx] & kLocked) return fail(EINVAL);
                if (img.page_kind[idx] == kFileBacked && (img.page_flags[idx] & kEverWritable) != 0) {
                    return fail(EINVAL);
                }
                if (img.page_kind[idx] == kAnonBss) any_bss = true;
            }
            // Untouched read-only file-backed pages need no mutation; never disturb live .text
            // or CFI registrations for clean file-backed ranges.
            if (!any_bss) return {0, 0};

            // Exclude concurrent decoding ONLY on executable kAnonBss sub-ranges that are about
            // to be zeroed, without withdrawing linker CFI ownership of the image.
            std::vector<std::pair<uintptr_t, uintptr_t>> bss_exec;
            for (uintptr_t a = req_start; a < req_end; a += lp) {
                if (img.page_kind[(a - img.start) / lp] != kAnonBss) continue;
                auto it = img.code_ranges.lower_bound(a);
                if (it != img.code_ranges.begin() && std::prev(it)->second > a) --it;
                for (; it != img.code_ranges.end() && it->first < a + lp; ++it) {
                    const uintptr_t s = std::max(a, it->first);
                    const uintptr_t e = std::min(a + lp, it->second);
                    if (s >= e) continue;
                    if (!bss_exec.empty() && bss_exec.back().second == s) {
                        bss_exec.back().second = e;
                    } else {
                        bss_exec.emplace_back(s, e);
                    }
                }
            }
            unregister_exec_ranges(engine, bss_exec);
            auto restore_code = [&]() {
                (void)register_exec_ranges(engine, bss_exec);
            };

            for (uintptr_t hp = host_start; hp < host_end;) {
                const uintptr_t z_s = std::max(hp, req_start);
                const uintptr_t z_e = std::min(hp + host_page, req_end);
                const bool full_bss =
                    (z_s == hp && z_e == hp + host_page) && host_page_all_bss(hp);
                if (full_bss) {
                    // Coalesce contiguous full-host-page anonymous BSS runs with identical host
                    // protection and decommit them lazily via MAP_FIXED anonymous zero-fill.
                    const int run_prot = merged_host_prot_for(hp, 0, 0, 0);
                    uintptr_t run_end = hp + host_page;
                    while (run_end < host_end &&
                           run_end + host_page <= req_end &&
                           host_page_all_bss(run_end) &&
                           merged_host_prot_for(run_end, 0, 0, 0) == run_prot) {
                        run_end += host_page;
                    }
                    if (mmap(reinterpret_cast<void*>(hp), run_end - hp, run_prot,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
                        const int err = errno;
                        restore_code();
                        return fail(err);
                    }
                    hp = run_end;
                    continue;
                }

                bool has_bss = false;
                for (uintptr_t a = z_s; a < z_e; a += lp) {
                    if (img.page_kind[(a - img.start) / lp] == kAnonBss) {
                        has_bss = true;
                        break;
                    }
                }
                if (has_bss) {
                    const int cur_prot = merged_host_prot_for(hp, 0, 0, 0);
                    const bool need_temp_rw = (cur_prot & PROT_WRITE) == 0;
                    if (need_temp_rw &&
                        mprotect(reinterpret_cast<void*>(hp), host_page, PROT_READ | PROT_WRITE) != 0) {
                        const int err = errno;
                        restore_code();
                        return fail(err);
                    }
                    for (uintptr_t a = z_s; a < z_e; a += lp) {
                        if (img.page_kind[(a - img.start) / lp] == kAnonBss) {
                            std::memset(reinterpret_cast<void*>(a), 0, lp);
                        }
                    }
                    if (need_temp_rw &&
                        mprotect(reinterpret_cast<void*>(hp), host_page, cur_prot) != 0) {
                        const int err = errno;
                        restore_code();
                        return fail(err);
                    }
                }
                hp += host_page;
            }
            restore_code();
            return {0, 0};
        }

        if (madvise(reinterpret_cast<void*>(host_start), host_end - host_start, host_op) != 0) {
            return fail(errno);
        }
        return {0, 0};
    }

    if (op & ~7) return fail(EINVAL);
    if (req_len == 0) {
        return {0, 0};
    }

    // ELF protection metadata may use 4 KiB units even for a 16 KiB-aligned
    // DSO (e.g. an unaligned RELRO boundary). mprotect on an aligned PT_LOAD
    // still rounds a byte length up to the page size seen by the caller.
    size_t granule = lp;
    if (lp < host_page && !compat_4k && req_start % host_page == 0) {
        for (const auto& ph : img.owner->phdrs) {
            if (ph.p_type != elf::kPtLoad || ph.p_align < host_page) continue;
            const auto start = img.owner->load_bias + ph.p_vaddr;
            if (req_start >= start && req_start - start < ph.p_memsz &&
                req_len <= ph.p_memsz - (req_start - start)) {
                granule = host_page;
                break;
            }
        }
    }
    const size_t logical_size =
        req_len > SIZE_MAX - (granule - 1) ? 0 : ((req_len + (granule - 1)) & ~(granule - 1));
    if (!logical_size || req_start > UINTPTR_MAX - logical_size || req_start + logical_size > img.end) {
        return fail(EINVAL);
    }
    const uintptr_t req_end = req_start + logical_size;
    if (!all_pages_mapped(req_start, req_end)) return fail(ENOMEM);

    const uintptr_t host_start = req_start & ~(host_page - 1);
    const uintptr_t host_end = (req_end + host_page - 1) & ~(host_page - 1);
    if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
        return fail(EACCES);
    }

    // By default reject sub-page restrictions (e.g., PROT_NONE or PROT_READ on one 4 KiB BSS
    // sub-page while a sibling on the same 16 KiB host page remains RW) that the host MMU cannot
    // enforce. In opt-in --compat-4k-pages mode, allow merged host protection union with a trace.
    const int req_host_prot = (op & ~PROT_EXEC) | ((op & PROT_EXEC) ? PROT_READ : 0);
    for (uintptr_t hp = host_start; hp < host_end; hp += host_page) {
        const int hp_prot = merged_host_prot_for(hp, req_start, req_end, static_cast<uint8_t>(op));
        if ((hp_prot & ~req_host_prot) != 0) {
            if (!compat_4k) {
                return fail(EINVAL);
            }
            if (std::getenv("ARTLET_TRACE_SYSCALLS")) {
                std::fprintf(stderr,
                             "[mprotect] compat-4k image merged host page %lx prot=%d (requested=%d)\n",
                             static_cast<unsigned long>(hp), hp_prot, req_host_prot);
            }
        }
    }

    if (std::getenv("ARTLET_TRACE_SYSCALLS") &&
        (req_start % host_page != 0 || logical_size % host_page != 0)) {
        std::fprintf(stderr, "[mprotect] sub-page ELF range %lx+%zx (prot=%d) -> host %lx+%zx\n",
                     static_cast<unsigned long>(req_start), logical_size, op,
                     static_cast<unsigned long>(host_start), static_cast<size_t>(host_end - host_start));
    }

    // Snapshot previous per-page permissions in [req_start, req_end).
    const size_t first_idx = (req_start - img.start) / lp;
    const size_t page_count = (req_end - req_start) / lp;
    std::vector<uint8_t> prev_prot(page_count);
    for (size_t i = 0; i < page_count; ++i) {
        prev_prot[i] = img.page_prot[first_idx + i];
    }

    // On a legacy 4 KiB ELF loaded onto a 16 KiB host (outside --compat-4k-pages mode),
    // .text and PT_GNU_RELRO can share one 16 KiB host page. When a 16 KiB-aligned RELRO hook
    // toggles that shared page between RW and R (keeping it readable), preserve execution
    // (and /proc/self/maps r-x/rwx metadata) on sibling .text sub-pages that were already executable.
    auto host_page_has_relro = [&](uintptr_t hp) {
        const size_t base_idx = (hp - img.start) / lp;
        const size_t sub_count = host_page / lp;
        for (size_t k = 0; k < sub_count && base_idx + k < img.page_flags.size(); ++k) {
            if (img.page_flags[base_idx + k] & kRelro) return true;
        }
        return false;
    };

    auto effective_page_prot = [&](size_t idx) -> uint8_t {
        uint8_t p = static_cast<uint8_t>(op);
        if (!compat_4k && (p & PROT_EXEC) == 0 && (p & PROT_READ) != 0 &&
            lp < host_page &&
            (img.page_flags[idx] & kOrigExec) != 0 &&
            (prev_prot[idx - first_idx] & PROT_EXEC) != 0) {
            const uintptr_t a = img.start + idx * lp;
            const uintptr_t hp = a & ~(host_page - 1);
            if (req_start <= hp && req_end >= hp + host_page && host_page_has_relro(hp)) {
                p |= PROT_EXEC;
            }
        }
        return p;
    };

    auto sync_committed_range = [&](uintptr_t commit_end) -> bool {
        if (commit_end <= req_start) return true;
        if (op & PROT_EXEC) {
            if (!add_image_code(engine, img, req_start, commit_end)) return false;
        } else {
            for (uintptr_t a = req_start; a < commit_end; a += lp) {
                const size_t idx = (a - img.start) / lp;
                const uint8_t eff_p = img.page_prot[idx];
                if (eff_p & PROT_EXEC) {
                    if ((eff_p & PROT_WRITE) != 0 || (prev_prot[idx - first_idx] & PROT_WRITE) != 0) {
                        engine.invalidate_code(a, a + lp);
                    }
                } else {
                    remove_image_code(engine, img, a, a + lp);
                }
            }
        }
        // Publish per-subpage permissions consistent with the executable ranges actually kept.
        for (uintptr_t a = req_start; a < commit_end;) {
            const uint8_t run_p = img.page_prot[(a - img.start) / lp];
            uintptr_t run_e = a + lp;
            while (run_e < commit_end && img.page_prot[(run_e - img.start) / lp] == run_p) {
                run_e += lp;
            }
            procfs::protected_range(reinterpret_cast<void*>(a), run_e - a, run_p, lp);
            a = run_e;
        }
        return true;
    };

    uintptr_t committed_req_end = req_start;
    for (uintptr_t hp = host_start; hp < host_end;) {
        const int run_prot = merged_host_prot_for(hp, req_start, req_end, static_cast<uint8_t>(op));
        uintptr_t run_end = hp + host_page;
        while (run_end < host_end &&
               merged_host_prot_for(run_end, req_start, req_end, static_cast<uint8_t>(op)) == run_prot) {
            run_end += host_page;
        }
        const uintptr_t upd_s = std::max(hp, req_start);
        const uintptr_t upd_e = std::min(run_end, req_end);
        // Never leave a PROT_NONE host page registered as executable code while Rewriter::resolve()
        // could decode from it on another thread.
        std::vector<std::pair<uintptr_t, uintptr_t>> removed_code;
        if ((run_prot & PROT_READ) == 0) {
            auto it = img.code_ranges.lower_bound(hp);
            if (it != img.code_ranges.begin() && std::prev(it)->second > hp) {
                --it;
            }
            for (; it != img.code_ranges.end() && it->first < run_end; ++it) {
                removed_code.emplace_back(std::max(it->first, hp), std::min(it->second, run_end));
            }
            if (!removed_code.empty()) {
                remove_image_code(engine, img, hp, run_end);
            }
        }
        if (mprotect(reinterpret_cast<void*>(hp), run_end - hp, run_prot) != 0) {
            const int err = errno;
            for (const auto& [r_s, r_e] : removed_code) {
                (void)add_image_code(engine, img, r_s, r_e);
            }
            (void)sync_committed_range(committed_req_end);
            return fail(err);
        }
        for (uintptr_t a = upd_s; a < upd_e; a += lp) {
            const size_t idx = (a - img.start) / lp;
            const uint8_t eff_p = effective_page_prot(idx);
            img.page_prot[idx] = eff_p;
            if (eff_p & PROT_WRITE) {
                img.page_flags[idx] |= kEverWritable;
            }
        }
        committed_req_end = std::max(committed_req_end, upd_e);
        hp = run_end;
    }

    if (!sync_committed_range(committed_req_end)) {
        return fail(EACCES);
    }
    return {0, 0};
}

VmResult protect_data_impl(Rewriter& engine, uint64_t raw_addr, uint64_t raw_len, int op,
                           bool advice) {
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_start = translate::strip_a64_tbi(raw_addr);
    auto fail = [&](int darwin_err) -> VmResult {
        if (std::getenv("ARTLET_TRACE_SYSCALLS")) {
            std::fprintf(stderr, "[mprotect] %lx+%llx op=%d advice=%d error=%d\n",
                         static_cast<unsigned long>(req_start), raw_len, op, advice ? 1 : 0,
                         darwin_err);
        }
        return {darwin_to_linux_errno(darwin_err), UINT64_MAX};
    };

    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());

    // Delegate ELF image ranges directly when not inside a dynamic host run.
    if (!host_intersects(req_start, req_start < UINTPTR_MAX ? req_start + 1 : req_start)) {
        auto img_it = find_image(req_start);
        if (img_it != image_mappings.end()) {
            return protect_image_data(engine, img_it->second, req_start, raw_len, op, advice);
        }
    }

    if ((req_start % gp) != 0) return fail(EINVAL);

    if (advice) {
        if (op != 8 && (op < 0 || op > 4)) return fail(EINVAL);
        if (raw_len == 0) {
            return {0, 0};
        }
        size_t logical_len = 0;
        if (!align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) || logical_len == 0 ||
            req_start > UINTPTR_MAX - logical_len) {
            return fail(EINVAL);
        }
        const uintptr_t req_end = req_start + logical_len;
        const uintptr_t host_start = align_down_addr(req_start, H);
        uintptr_t host_end = 0;
        if (!align_up_addr(req_end, H, &host_end)) return fail(EINVAL);
        if (!host_covers(host_start, host_end) || !guest_covers_live(req_start, req_end)) {
            return fail(ENOMEM);
        }
        if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
            return fail(EACCES);
        }

        if (op == 8) {  // Linux MADV_FREE (8) -> Darwin MADV_FREE (5)
            bool any_exec = false;
            auto it = guest_extents.upper_bound(req_start);
            if (it != guest_extents.begin()) --it;
            for (; it != guest_extents.end() && it->first < req_end; ++it) {
                if (it->second.end <= req_start) continue;
                if (it->second.kind != GuestKind::Anonymous || it->second.locked) {
                    return fail(EINVAL);
                }
                if ((it->second.prot & PROT_EXEC) != 0) {
                    any_exec = true;
                }
            }
            if (any_exec) return {0, 0};
            uintptr_t int_s = 0;
            const bool has_int_s = align_up_addr(req_start, H, &int_s);
            const uintptr_t int_e = align_down_addr(req_end, H);
            if (has_int_s && int_s < int_e) {
                if (::madvise(reinterpret_cast<void*>(int_s), int_e - int_s, MADV_FREE) != 0) {
                    return fail(errno);
                }
            }
            return {0, 0};
        }

        if (op == 4) {  // Linux MADV_DONTNEED
            // Validate upfront: reject locked pages and modified or copied private-file extents.
            std::vector<std::pair<uintptr_t, uintptr_t>> anon_runs;
            std::vector<std::pair<uintptr_t, uintptr_t>> shared_runs;
            auto it = guest_extents.upper_bound(req_start);
            if (it != guest_extents.begin()) --it;
            for (; it != guest_extents.end() && it->first < req_end; ++it) {
                if (it->second.end <= req_start) continue;
                if (it->second.locked) return fail(EINVAL);
                const uintptr_t s = std::max(req_start, it->first);
                const uintptr_t e = std::min(req_end, it->second.end);
                if (it->second.kind == GuestKind::PrivateFile) {
                    if (it->second.ever_writable) return fail(EINVAL);
                    auto hr = host_runs.upper_bound(s);
                    if (hr == host_runs.begin()) return fail(EINVAL);
                    --hr;
                    for (; hr != host_runs.end() && hr->first < e; ++hr) {
                        if (hr->second.end <= s) continue;
                        if (hr->second.backing == HostBacking::Anonymous) return fail(EINVAL);
                    }
                } else if (it->second.kind == GuestKind::Anonymous) {
                    if (!anon_runs.empty() && anon_runs.back().second == s) {
                        anon_runs.back().second = e;
                    } else {
                        anon_runs.emplace_back(s, e);
                    }
                } else if (it->second.kind == GuestKind::SharedFile) {
                    if (!shared_runs.empty() && shared_runs.back().second == s) {
                        shared_runs.back().second = e;
                    } else {
                        shared_runs.emplace_back(s, e);
                    }
                }
            }

            // Exclude decoding from any executable anonymous extents while zeroing them.
            std::vector<std::pair<uintptr_t, uintptr_t>> saved_exec;
            for (const auto& [as, ae] : anon_runs) {
                auto sub = collect_exec_ranges(as, ae);
                saved_exec.insert(saved_exec.end(), sub.begin(), sub.end());
            }
            unregister_exec_ranges(engine, saved_exec);

            auto zero_partial_slice = [&](uintptr_t sub_s, uintptr_t sub_e) -> int {
                const uintptr_t hp = align_down_addr(sub_s, H);
                auto hr = host_runs.upper_bound(hp);
                if (hr == host_runs.begin()) return EINVAL;
                --hr;
                const int cur_prot = hr->second.host_prot;
                const bool need_temp_rw = (cur_prot & PROT_WRITE) == 0;
                if (need_temp_rw &&
                    ::mprotect(reinterpret_cast<void*>(hp), H, PROT_READ | PROT_WRITE) != 0) {
                    return errno;
                }
                std::memset(reinterpret_cast<void*>(sub_s), 0, sub_e - sub_s);
                if (need_temp_rw &&
                    ::mprotect(reinterpret_cast<void*>(hp), H, cur_prot) != 0) {
                    const int err = errno;
                    set_host_prot_metadata(hp, hp + H, PROT_READ | PROT_WRITE);
                    return err;
                }
                return 0;
            };

            for (const auto& [as, ae] : anon_runs) {
                uintptr_t int_s = 0;
                const bool has_int_s = align_up_addr(as, H, &int_s);
                const uintptr_t int_e = align_down_addr(ae, H);
                if (has_int_s && int_s < int_e) {
                    if (as < int_s) {
                        if (int err = zero_partial_slice(as, int_s)) {
                            (void)register_exec_ranges(engine, saved_exec);
                            return fail(err);
                        }
                    }
                    // Lazy anonymous zero-fill across whole host pages, preserving per-run host_prot.
                    auto hr = host_runs.upper_bound(int_s);
                    if (hr == host_runs.begin()) {
                        (void)register_exec_ranges(engine, saved_exec);
                        return fail(EINVAL);
                    }
                    --hr;
                    for (; hr != host_runs.end() && hr->first < int_e; ++hr) {
                        if (hr->second.end <= int_s) continue;
                        const uintptr_t rs = std::max(int_s, hr->first);
                        const uintptr_t re = std::min(int_e, hr->second.end);
                        if (::mmap(reinterpret_cast<void*>(rs), re - rs, hr->second.host_prot,
                                   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
                            const int err = errno;
                            (void)register_exec_ranges(engine, saved_exec);
                            return fail(err);
                        }
                    }
                    if (int_e < ae) {
                        if (int err = zero_partial_slice(int_e, ae)) {
                            (void)register_exec_ranges(engine, saved_exec);
                            return fail(err);
                        }
                    }
                } else {
                    for (uintptr_t p = as; p < ae;) {
                        const uintptr_t hp_end = align_down_addr(p, H) + H;
                        const uintptr_t slice_end = std::min(ae, hp_end);
                        if (int err = zero_partial_slice(p, slice_end)) {
                            (void)register_exec_ranges(engine, saved_exec);
                            return fail(err);
                        }
                        p = slice_end;
                    }
                }
            }

            // Shared-file MADV_DONTNEED is advisory deactivation on Darwin (preserves shared data).
            for (const auto& [ss, se] : shared_runs) {
                uintptr_t int_s = 0;
                const bool has_int_s = align_up_addr(ss, H, &int_s);
                const uintptr_t int_e = align_down_addr(se, H);
                if (has_int_s && int_s < int_e) {
                    (void)::madvise(reinterpret_cast<void*>(int_s), int_e - int_s, MADV_DONTNEED);
                }
            }

            (void)register_exec_ranges(engine, saved_exec);
            return {0, 0};
        }

        // Advisory ops 0..3: forward only complete interior host pages.
        uintptr_t int_s = 0;
        const bool has_int_s = align_up_addr(req_start, H, &int_s);
        const uintptr_t int_e = align_down_addr(req_end, H);
        if (has_int_s && int_s < int_e) {
            if (::madvise(reinterpret_cast<void*>(int_s), int_e - int_s, op) != 0) {
                return fail(errno);
            }
        }
        return {0, 0};
    }

    // mprotect on dynamic VM extents.
    if ((op & ~7) != 0) return fail(EINVAL);
    if (raw_len == 0) {
        return {0, 0};
    }

    size_t logical_len = 0;
    if (!align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) || logical_len == 0 ||
        req_start > UINTPTR_MAX - logical_len) {
        return fail(EINVAL);
    }
    const uintptr_t req_end = req_start + logical_len;
    const uintptr_t host_start = align_down_addr(req_start, H);
    uintptr_t host_end = 0;
    if (!align_up_addr(req_end, H, &host_end)) return fail(EINVAL);

    if (!host_covers(host_start, host_end) || !guest_covers_live(req_start, req_end)) {
        return fail(ENOMEM);
    }
    if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
        return fail(EACCES);
    }

    // Enforce per-extent max_prot ceiling (e.g. read-only ASharedMemory / O_RDONLY MAP_SHARED).
    {
        auto it = guest_extents.upper_bound(req_start);
        if (it != guest_extents.begin()) --it;
        for (; it != guest_extents.end() && it->first < req_end; ++it) {
            if (it->second.end <= req_start) continue;
            if ((op & ~it->second.max_prot) != 0) return fail(EACCES);
        }
    }

    const auto saved_extents = snapshot_guest_extents(req_start, req_end);
    const auto old_exec = collect_exec_ranges(req_start, req_end);
    const bool new_exec = (op & PROT_EXEC) != 0;

    // Remove executable ranges BEFORE dropping execution or lowering host permissions.
    if (!new_exec) {
        unregister_exec_ranges(engine, old_exec);
    }

    // Update logical protections on [req_start, req_end).
    {
        auto first = split_guest_extent(req_start);
        auto last = split_guest_extent(req_end);
        for (auto it = first; it != last; ++it) {
            it->second.prot = op;
            if (op & PROT_WRITE) it->second.ever_writable = true;
        }
        coalesce_guest_extents(req_start, req_end);
    }

    uintptr_t committed_host_end = host_start;
    const int req_host_prot = guest_to_host_prot(op);
    if (int err = sync_host_prots_range(host_start, host_end, &committed_host_end,
                                        procfs::compat_4k_pages() ? req_host_prot : -1)) {
        restore_guest_extents(req_start, req_end, saved_extents);
        if (committed_host_end > host_start) {
            (void)sync_host_prots_range(host_start, committed_host_end);
        }
        if (!new_exec) {
            (void)register_exec_ranges(engine, old_exec);
        }
        return fail(err);
    }

    if (new_exec) {
        const auto to_add = subtract_ranges(req_start, req_end, old_exec);
        if (!register_exec_ranges(engine, to_add)) {
            restore_guest_extents(req_start, req_end, saved_extents);
            (void)sync_host_prots_range(host_start, host_end);
            return fail(EACCES);
        }
        // Retire stale translations on ranges that stayed executable while writable or becoming writable.
        for (const auto& item : saved_extents) {
            if ((item.ext.prot & PROT_EXEC) != 0 &&
                ((item.ext.prot & PROT_WRITE) != 0 || (op & PROT_WRITE) != 0)) {
                engine.invalidate_code(item.start, item.ext.end);
            }
        }
    }

    procfs::protected_range(reinterpret_cast<void*>(req_start), logical_len, op, gp);
    return {0, 0};
}

VmResult mincore_impl(uint64_t raw_addr, uint64_t raw_len, uint64_t raw_vec) {
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_addr = translate::strip_a64_tbi(raw_addr);
    const uintptr_t guest_vec_addr = translate::strip_a64_tbi(raw_vec);
    if (raw_len == 0) {
        if ((req_addr % gp) != 0) {
            std::lock_guard lock(mappings_mu);
            auto img_it = find_image(req_addr);
            if (img_it == image_mappings.end() || (req_addr % img_it->second.logical_page) != 0) {
                return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
            }
        }
        return {0, 0};
    }

    std::lock_guard lock(mappings_mu);
    if ((req_addr % gp) != 0) {
        auto img_it = find_image(req_addr);
        if (img_it == image_mappings.end() || (req_addr % img_it->second.logical_page) != 0) {
            return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
        }
    }

    size_t logical_len = 0;
    if (!align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) || logical_len == 0 ||
        req_addr > UINTPTR_MAX - logical_len) {
        return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
    }
    const size_t total_guest_pages = logical_len / gp;
    if (guest_vec_addr == 0 || guest_vec_addr > UINTPTR_MAX - total_guest_pages) {
        return {darwin_to_linux_errno(EFAULT), UINT64_MAX};
    }
    const uintptr_t req_end = req_addr + logical_len;

    // Validate continuous coverage across [req_addr, req_end):
    // - Managed dynamic runs must be live guest extents (no Hole or Padding).
    // - Managed ELF images must have no kUnmapped page.
    // - Unmanaged ranges (stack/heap) must be continuously mapped in Mach VM.
    for (uintptr_t cur = req_addr; cur < req_end;) {
        auto hr = host_runs.upper_bound(cur);
        if (hr != host_runs.begin() && std::prev(hr)->second.end > cur) --hr;
        if (hr != host_runs.end() && hr->first <= cur && hr->second.end > cur) {
            const uintptr_t seg_end = std::min(req_end, hr->second.end);
            if (!guest_covers_live(cur, seg_end)) {
                return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
            }
            cur = seg_end;
            continue;
        }
        auto img_it = find_image(cur);
        if (img_it != image_mappings.end()) {
            const auto& img = img_it->second;
            const uintptr_t seg_end = std::min(req_end, img.end);
            const size_t i0 = (cur - img.start) / img.logical_page;
            const size_t i1 = (seg_end - img.start + img.logical_page - 1) / img.logical_page;
            for (size_t i = i0; i < i1 && i < img.page_kind.size(); ++i) {
                if (img.page_kind[i] == kUnmapped) {
                    return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
                }
            }
            cur = seg_end;
            continue;
        }
        // Unmanaged span up to the next managed dynamic run, ELF image, or req_end.
        uintptr_t seg_end = req_end;
        if (hr != host_runs.end() && hr->first < seg_end) seg_end = hr->first;
        auto next_img = image_mappings.lower_bound(cur);
        if (next_img != image_mappings.end() && next_img->first < seg_end) seg_end = next_img->first;
        const uintptr_t hs = align_down_addr(cur, H);
        uintptr_t he = 0;
        if (!align_up_addr(seg_end, H, &he) || !host_vm_range_mapped(hs, he)) {
            return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        }
        cur = seg_end;
    }

    constexpr size_t kChunkHostPages = 1024;
    char host_vec[kChunkHostPages];
    std::vector<unsigned char> out_chunk;
    const size_t max_chunk_bytes = kChunkHostPages * H;
    size_t out_index = 0;
    for (uintptr_t cur = req_addr; cur < req_end;) {
        const uintptr_t hs = align_down_addr(cur, H);
        const size_t avail_from_cur = max_chunk_bytes - static_cast<size_t>(cur - hs);
        const size_t step_bytes = std::max<size_t>(gp, (avail_from_cur / gp) * gp);
        const uintptr_t max_end = (cur <= UINTPTR_MAX - step_bytes) ? (cur + step_bytes) : UINTPTR_MAX;
        const uintptr_t chunk_end = std::min(req_end, max_end);
        uintptr_t he = 0;
        if (!align_up_addr(chunk_end, H, &he)) {
            return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        }
        if (::mincore(reinterpret_cast<const void*>(hs), he - hs, host_vec) != 0) {
            return {darwin_to_linux_errno(errno), UINT64_MAX};
        }
        const size_t guest_pages = (chunk_end - cur) / gp;
        out_chunk.resize(guest_pages);
        for (size_t i = 0; i < guest_pages; ++i) {
            const size_t host_idx = (cur - hs + i * gp) / H;
            out_chunk[i] = static_cast<unsigned char>(host_vec[host_idx] & 1);
        }
        // Fault-safe kernel copyout into untrusted guest output buffer.
        const kern_return_t kr = mach_vm_write(
            mach_task_self(), static_cast<mach_vm_address_t>(guest_vec_addr + out_index),
            reinterpret_cast<vm_offset_t>(out_chunk.data()),
            static_cast<mach_msg_type_number_t>(guest_pages));
        if (kr != KERN_SUCCESS) {
            return {darwin_to_linux_errno(EFAULT), UINT64_MAX};
        }
        out_index += guest_pages;
        cur = chunk_end;
    }
    return {0, 0};
}

VmResult msync_impl(uint64_t raw_addr, uint64_t raw_len, uint64_t raw_flags) {
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_addr = translate::strip_a64_tbi(raw_addr);
    if ((raw_flags & ~7ULL) != 0 || (raw_flags & 5ULL) == 5ULL) {
        return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
    }

    const int mode = ((raw_flags & 1ULL) ? MS_ASYNC : 0) |
                     ((raw_flags & 2ULL) ? MS_INVALIDATE : 0) |
                     ((raw_flags & 4ULL) ? MS_SYNC : 0);
    const bool invalidate = (raw_flags & 2ULL) != 0;

    std::lock_guard lock(mappings_mu);
    auto img_it = find_image(req_addr);
    if (img_it != image_mappings.end()) {
        const auto& img = img_it->second;
        const size_t lp = img.logical_page;
        if ((req_addr % lp) != 0) {
            return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
        }
        if (raw_len == 0) return {0, 0};
        size_t logical_len = 0;
        if (!align_up_size(static_cast<size_t>(raw_len), lp, &logical_len) || logical_len == 0 ||
            req_addr > UINTPTR_MAX - logical_len) {
            return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        }
        const uintptr_t req_end = req_addr + logical_len;
        if (req_end > img.end) return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        const size_t i0 = (req_addr - img.start) / lp;
        const size_t i1 = (req_end - img.start) / lp;
        for (size_t i = i0; i < i1 && i < img.page_flags.size(); ++i) {
            if (invalidate && (img.page_flags[i] & kLocked) != 0) {
                return {darwin_to_linux_errno(EBUSY), UINT64_MAX};
            }
        }
        const uintptr_t host_start = align_down_addr(req_addr, H);
        uintptr_t host_end = 0;
        if (!align_up_addr(req_end, H, &host_end)) {
            return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        }
        int safe_mode = mode;
        if (invalidate && (host_start < req_addr || host_end > req_end)) {
            safe_mode &= ~MS_INVALIDATE;
        }
        if (safe_mode != 0 &&
            ::msync(reinterpret_cast<void*>(host_start), host_end - host_start, safe_mode) != 0) {
            return {darwin_to_linux_errno(errno), UINT64_MAX};
        }
        return {0, 0};
    }

    if ((req_addr % gp) != 0) {
        return {darwin_to_linux_errno(EINVAL), UINT64_MAX};
    }
    if (raw_len == 0) return {0, 0};

    size_t logical_len = 0;
    if (!align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) || logical_len == 0 ||
        req_addr > UINTPTR_MAX - logical_len) {
        return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
    }
    const uintptr_t req_end = req_addr + logical_len;
    const uintptr_t host_start = align_down_addr(req_addr, H);
    uintptr_t host_end = 0;
    if (!align_up_addr(req_end, H, &host_end)) {
        return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
    }

    if (host_covers(host_start, host_end)) {
        if (!guest_covers_live(req_addr, req_end)) {
            return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        }
        // Linux msync(MS_INVALIDATE) returns EBUSY on locked pages regardless of backing type.
        if (invalidate) {
            auto it = guest_extents.upper_bound(req_addr);
            if (it != guest_extents.begin()) --it;
            for (; it != guest_extents.end() && it->first < req_end; ++it) {
                if (it->second.end <= req_addr) continue;
                if (it->second.locked) return {darwin_to_linux_errno(EBUSY), UINT64_MAX};
            }
        }
        auto it = guest_extents.upper_bound(req_addr);
        if (it != guest_extents.begin()) --it;
        for (; it != guest_extents.end() && it->first < req_end; ++it) {
            if (it->second.end <= req_addr) continue;
            if (it->second.kind == GuestKind::Anonymous) continue;
            const uintptr_t s = std::max(req_addr, it->first);
            const uintptr_t e = std::min(req_end, it->second.end);
            // Skip anonymous-backed private file copies (no backing file to write back).
            auto hr = host_runs.upper_bound(s);
            if (hr == host_runs.begin()) continue;
            --hr;
            for (; hr != host_runs.end() && hr->first < e; ++hr) {
                if (hr->second.end <= s) continue;
                if (hr->second.backing == HostBacking::Anonymous) continue;
                const uintptr_t hs = align_down_addr(std::max(s, hr->first), H);
                uintptr_t he = 0;
                if (!align_up_addr(std::min(e, hr->second.end), H, &he)) continue;
                int safe_mode = mode;
                if (invalidate && (hs < s || he > e)) {
                    safe_mode &= ~MS_INVALIDATE;
                }
                if (safe_mode == 0) continue;
                if (::msync(reinterpret_cast<void*>(hs), he - hs, safe_mode) != 0) {
                    return {darwin_to_linux_errno(errno), UINT64_MAX};
                }
            }
        }
        return {0, 0};
    }

    if (::msync(reinterpret_cast<void*>(host_start), host_end - host_start, mode) != 0) {
        return {darwin_to_linux_errno(errno), UINT64_MAX};
    }
    return {0, 0};
}

VmResult mlock_impl(uint64_t raw_addr, uint64_t raw_len, bool lock_op) {
    if (raw_len == 0) return {0, 0};
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_addr = translate::strip_a64_tbi(raw_addr);
    if (req_addr > UINTPTR_MAX - static_cast<size_t>(raw_len)) {
        return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
    }
    const uintptr_t start = align_down_addr(req_addr, gp);
    uintptr_t end = 0;
    if (!align_up_addr(req_addr + static_cast<size_t>(raw_len), gp, &end) || end <= start) {
        return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
    }
    const uintptr_t host_start = align_down_addr(start, H);
    uintptr_t host_end = 0;
    if (!align_up_addr(end, H, &host_end)) {
        return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
    }

    std::lock_guard lock(mappings_mu);
    std::lock_guard vm_lock(procfs::mapping_mutex());

    if (host_covers(host_start, host_end)) {
        if (!guest_covers_live(start, end)) {
            return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
        }
        if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
            return {darwin_to_linux_errno(EACCES), UINT64_MAX};
        }
        if (lock_op) {
            // XNU maintains a user wiring refcount per page; only physically mlock host pages
            // transitioning from 0 -> >=1 locked logical sub-pages.
            const auto to_lock = collect_host_lock_spans(host_start, host_end, false);
            std::vector<std::pair<uintptr_t, uintptr_t>> locked_now;
            for (const auto& [ls, le] : to_lock) {
                if (::mlock(reinterpret_cast<const void*>(ls), le - ls) != 0) {
                    const int err = errno;
                    for (const auto& [rs, re] : locked_now) {
                        (void)::munlock(reinterpret_cast<const void*>(rs), re - rs);
                    }
                    return {darwin_to_linux_errno(err), UINT64_MAX};
                }
                locked_now.emplace_back(ls, le);
            }
            auto first = split_guest_extent(start);
            auto last = split_guest_extent(end);
            for (auto it = first; it != last; ++it) it->second.locked = true;
            coalesce_guest_extents(start, end);
            set_anon_claimable_for_range(start, end, false);
        } else {
            // Compute host pages transitioning from >=1 -> 0 locked logical sub-pages and confirm
            // physical munlock before committing metadata changes.
            const auto saved = snapshot_guest_extents(start, end);
            const auto was_locked = collect_host_lock_spans(host_start, host_end, true);
            {
                auto first = split_guest_extent(start);
                auto last = split_guest_extent(end);
                for (auto it = first; it != last; ++it) it->second.locked = false;
                coalesce_guest_extents(start, end);
            }
            std::vector<std::pair<uintptr_t, uintptr_t>> to_unlock;
            for (const auto& [ls, le] : was_locked) {
                auto now_unlocked = collect_host_lock_spans(ls, le, false);
                to_unlock.insert(to_unlock.end(), now_unlocked.begin(), now_unlocked.end());
            }
            std::vector<std::pair<uintptr_t, uintptr_t>> unlocked_now;
            for (const auto& [us, ue] : to_unlock) {
                if (::munlock(reinterpret_cast<const void*>(us), ue - us) != 0) {
                    const int err = errno;
                    // Re-lock already unlocked spans or restore metadata so host and logical state agree.
                    bool relocked_all = true;
                    for (const auto& [rs, re] : unlocked_now) {
                        if (::mlock(reinterpret_cast<const void*>(rs), re - rs) != 0) {
                            relocked_all = false;
                        }
                    }
                    if (relocked_all) {
                        restore_guest_extents(start, end, saved);
                    } else {
                        const auto uncommitted = subtract_ranges(start, end, unlocked_now);
                        for (const auto& [cs, ce] : uncommitted) {
                            std::vector<SavedExtent> clipped;
                            for (const auto& item : saved) {
                                if (item.ext.end <= cs || item.start >= ce) continue;
                                const uintptr_t s = std::max(cs, item.start);
                                const uintptr_t e = std::min(ce, item.ext.end);
                                GuestExtent ext = item.ext;
                                if (is_file_kind(ext.kind)) ext.file_offset += s - item.start;
                                ext.end = e;
                                clipped.push_back({s, ext});
                            }
                            restore_guest_extents(cs, ce, clipped);
                        }
                    }
                    return {darwin_to_linux_errno(err), UINT64_MAX};
                }
                unlocked_now.emplace_back(us, ue);
            }
            set_anon_claimable_for_range(start, end, true);
        }
        return {0, 0};
    }

    auto img_it = find_image(start);
    if (img_it != image_mappings.end() && end <= img_it->second.end) {
        auto& img = img_it->second;
        const size_t lp = img.logical_page;
        const size_t i0 = (start - img.start) / lp;
        const size_t i1 = (end - img.start) / lp;
        for (size_t i = i0; i < i1 && i < img.page_kind.size(); ++i) {
            if (img.page_kind[i] == kUnmapped) {
                return {darwin_to_linux_errno(ENOMEM), UINT64_MAX};
            }
        }
        if (!procfs::mutable_range(reinterpret_cast<void*>(host_start), host_end - host_start)) {
            return {darwin_to_linux_errno(EACCES), UINT64_MAX};
        }
        const size_t sub_count = H / lp;
        auto img_hp_locked = [&](uintptr_t hp) {
            const size_t base_idx = (hp - img.start) / lp;
            for (size_t k = 0; k < sub_count && base_idx + k < img.page_flags.size(); ++k) {
                if (img.page_kind[base_idx + k] != kUnmapped &&
                    (img.page_flags[base_idx + k] & kLocked) != 0) {
                    return true;
                }
            }
            return false;
        };
        if (lock_op) {
            std::vector<std::pair<uintptr_t, uintptr_t>> to_lock;
            for (uintptr_t hp = host_start; hp < host_end; hp += H) {
                if (!img_hp_locked(hp)) {
                    if (!to_lock.empty() && to_lock.back().second == hp) {
                        to_lock.back().second = hp + H;
                    } else {
                        to_lock.emplace_back(hp, hp + H);
                    }
                }
            }
            std::vector<std::pair<uintptr_t, uintptr_t>> locked_now;
            for (const auto& [ls, le] : to_lock) {
                if (::mlock(reinterpret_cast<const void*>(ls), le - ls) != 0) {
                    const int err = errno;
                    for (const auto& [rs, re] : locked_now) {
                        (void)::munlock(reinterpret_cast<const void*>(rs), re - rs);
                    }
                    return {darwin_to_linux_errno(err), UINT64_MAX};
                }
                locked_now.emplace_back(ls, le);
            }
            for (size_t i = i0; i < i1 && i < img.page_flags.size(); ++i) {
                img.page_flags[i] |= kLocked;
            }
        } else {
            std::vector<uint8_t> prev_flags(i1 - i0);
            for (size_t i = i0; i < i1 && i < img.page_flags.size(); ++i) {
                prev_flags[i - i0] = img.page_flags[i];
            }
            std::vector<uintptr_t> was_locked_pages;
            for (uintptr_t hp = host_start; hp < host_end; hp += H) {
                if (img_hp_locked(hp)) was_locked_pages.push_back(hp);
            }
            for (size_t i = i0; i < i1 && i < img.page_flags.size(); ++i) {
                img.page_flags[i] &= static_cast<uint8_t>(~kLocked);
            }
            std::vector<uintptr_t> unlocked_pages;
            for (uintptr_t hp : was_locked_pages) {
                if (!img_hp_locked(hp)) {
                    if (::munlock(reinterpret_cast<const void*>(hp), H) != 0) {
                        const int err = errno;
                        for (uintptr_t rp : unlocked_pages) {
                            (void)::mlock(reinterpret_cast<const void*>(rp), H);
                        }
                        for (size_t i = i0; i < i1 && i < img.page_flags.size(); ++i) {
                            img.page_flags[i] = prev_flags[i - i0];
                        }
                        return {darwin_to_linux_errno(err), UINT64_MAX};
                    }
                    unlocked_pages.push_back(hp);
                }
            }
        }
        return {0, 0};
    }

    const int rc = lock_op ? ::mlock(reinterpret_cast<const void*>(host_start), host_end - host_start)
                           : ::munlock(reinterpret_cast<const void*>(host_start), host_end - host_start);
    if (rc != 0) return {darwin_to_linux_errno(errno), UINT64_MAX};
    return {0, 0};
}

// Android Bionic posix_madvise returns a positive error code directly (preserving errno)
// and treats POSIX_MADV_DONTNEED (4) as a non-destructive no-op.
int posix_madvise_impl(uint64_t raw_addr, uint64_t raw_len, int advice) {
    if (advice < 0 || advice > 4) return darwin_to_linux_errno(EINVAL);
    const size_t gp = guest_page_size();
    const size_t H = host_page_size();
    const uintptr_t req_addr = translate::strip_a64_tbi(raw_addr);
    if ((req_addr % gp) != 0) return darwin_to_linux_errno(EINVAL);
    if (advice == 4 || raw_len == 0) return 0;
    size_t logical_len = 0;
    if (!align_up_size(static_cast<size_t>(raw_len), gp, &logical_len) || logical_len == 0 ||
        req_addr > UINTPTR_MAX - logical_len) {
        return darwin_to_linux_errno(EINVAL);
    }
    uintptr_t int_s = 0;
    const bool has_int_s = align_up_addr(req_addr, H, &int_s);
    const uintptr_t int_e = align_down_addr(req_addr + logical_len, H);
    if (has_int_s && int_s < int_e) {
        if (::madvise(reinterpret_cast<void*>(int_s), int_e - int_s, advice) != 0) {
            return darwin_to_linux_errno(errno);
        }
    }
    return 0;
}

bool apply_vm_libc(Registers& r, const VmResult& res) {
    if (res.linux_err != 0) {
        guest_errno = res.linux_err;
        r.x[0] = UINT64_MAX;
    } else {
        r.x[0] = res.value;
    }
    return true;
}

template<int (*Fn)(void*)>
bool mutex_op(Registers& r, std::string&) {
    r.x[0] = Fn(reinterpret_cast<void*>(r.x[0]));
    return true;
}
}  // namespace

void register_image_mapping(const GuestModule& mod, dl::State* linker) {
    const size_t host_page = pal::page_size();
    if (mod.map_start >= mod.map_end || ((mod.map_end - mod.map_start) % host_page) != 0) return;

    ImageMapping img;
    img.start = mod.map_start;
    img.end = mod.map_end;
    img.logical_page = procfs::image_page_size(mod);
    img.owner = &mod;
    img.linker = linker;
    const size_t lp = img.logical_page;
    const size_t count = (mod.map_end - mod.map_start) / lp;
    img.page_prot.assign(count, 0);
    img.page_kind.assign(count, kUnmapped);
    img.page_flags.assign(count, 0);

    // Mirror procfs::publish() segment & BSS boundaries so unmapped ELF holes are never
    // exposed to guest mprotect/madvise and file-backed pages stay distinct from anonymous BSS.
    for (const auto& ph : mod.phdrs) {
        if (ph.p_type != elf::kPtLoad || !ph.p_memsz) continue;
        const uintptr_t addr = mod.load_bias + ph.p_vaddr;
        const uintptr_t s = std::max<uintptr_t>(mod.map_start, addr & ~(lp - 1));
        const uintptr_t e = std::min<uintptr_t>(
            mod.map_end, (addr + static_cast<uintptr_t>(ph.p_memsz) + (lp - 1)) & ~(lp - 1));
        const uintptr_t bss = ph.p_filesz
            ? std::min<uintptr_t>(e, (addr + static_cast<uintptr_t>(ph.p_filesz) + (lp - 1)) & ~(lp - 1))
            : s;
        const uint8_t p = static_cast<uint8_t>(
            (ph.p_flags & elf::kPfR ? PROT_READ : 0) |
            (ph.p_flags & elf::kPfW ? PROT_WRITE : 0) |
            (ph.p_flags & elf::kPfX ? PROT_EXEC : 0));
        for (uintptr_t a = s; a < e; a += lp) {
            const size_t idx = (a - mod.map_start) / lp;
            img.page_prot[idx] |= p;
            const uint8_t kind = (a < bss) ? kFileBacked : kAnonBss;
            if (img.page_kind[idx] != kFileBacked) {
                img.page_kind[idx] = kind;
            }
            if (ph.p_flags & elf::kPfX) {
                img.page_flags[idx] |= kOrigExec;
            }
            if (ph.p_flags & elf::kPfW) {
                img.page_flags[idx] |= kEverWritable;
            }
        }
    }
    if (mod.has_relro && mod.relro_memsz) {
        const uintptr_t ro_begin = mod.load_bias + mod.relro_vaddr;
        const uintptr_t ro_end = ro_begin + mod.relro_memsz;
        const uintptr_t ro_s = std::max<uintptr_t>(mod.map_start, ro_begin & ~(lp - 1));
        const uintptr_t ro_e = std::min<uintptr_t>(mod.map_end, (ro_end + (lp - 1)) & ~(lp - 1));
        for (uintptr_t a = ro_s; a < ro_e; a += lp) {
            const size_t idx = (a - mod.map_start) / lp;
            img.page_prot[idx] &= static_cast<uint8_t>(~PROT_WRITE);
            img.page_flags[idx] |= kRelro | kEverWritable;
        }
    }
    // Mirror exact executable load ranges registered by Runtime::load() via add_code_batch().
    for (const auto& r : mod.load_ranges) {
        if ((r.elf_flags & elf::kPfX) && r.start < r.end) {
            img.code_ranges.emplace(r.start, r.end);
        }
    }
    std::lock_guard lock(mappings_mu);
    image_mappings[img.start] = std::move(img);
}

void unregister_image_mapping(Rewriter& engine, uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    std::lock_guard lock(mappings_mu);
    auto it = image_mappings.lower_bound(start);
    if (it != image_mappings.begin() && std::prev(it)->second.end > start) {
        --it;
    }
    while (it != image_mappings.end() && it->first < end) {
        remove_image_code(engine, it->second, it->second.start, it->second.end);
        it = image_mappings.erase(it);
    }
}

void set_rewriter_logical_uid(uint32_t uid) {
    logical_uid_value.store(uid, std::memory_order_relaxed);
}

uint32_t rewriter_logical_uid() {
    return logical_uid_value.load(std::memory_order_relaxed);
}

int64_t vm_syscall(Rewriter& engine, uint64_t number, const uint64_t* args) {
    VmResult res{};
    switch (number) {
        case 222: // mmap
            res = map_data_impl(engine, args[0], args[1], args[2], args[3], args[4], args[5]);
            break;
        case 215: // munmap
            res = unmap_data_impl(engine, args[0], args[1]);
            break;
        case 226: // mprotect
            res = protect_data_impl(engine, args[0], args[1], static_cast<int>(args[2]), false);
            break;
        case 227: // msync
            res = msync_impl(args[0], args[1], args[2]);
            break;
        case 228: // mlock
            res = mlock_impl(args[0], args[1], true);
            break;
        case 229: // munlock
            res = mlock_impl(args[0], args[1], false);
            break;
        case 232: // mincore
            res = mincore_impl(args[0], args[1], args[2]);
            break;
        case 233: // madvise
            res = protect_data_impl(engine, args[0], args[1], static_cast<int>(args[2]), true);
            break;
        default:
            return -38;
    }
    return res.linux_err != 0 ? -static_cast<int64_t>(res.linux_err)
                              : static_cast<int64_t>(res.value);
}

uint64_t guest_hwcap() {
    static const uint64_t capabilities = [] {
        int lse = 0;
        size_t size = sizeof(lse);
        sysctlbyname("hw.optional.arm.FEAT_LSE", &lse, &size, nullptr, 0);
        return 3 | (lse ? 1 << 8 : 0);
    }();
    return capabilities;
}

void add_bionic_imports(Rewriter& engine, Imports& imports) {
    auto bind = [&](const char* name, Import fn) { imports.emplace(name, engine.add_import(fn)); };
    auto add = [&](const char* name, auto fn) {
        bind(name, [fn](Registers& r, std::string&) {
            artlet_a64_host(&r, reinterpret_cast<void*>(fn), 0, 0);
            return true;
        });
    };
    register_bionic_netdb([&](const char* name, void* fn) {
        // Forward resolver arguments spilled beyond x7.
        int spill = std::strcmp(name, "res_mkquery") == 0 ? 1 :
                    std::strcmp(name, "__res_nmkquery") == 0 ? 2 :
                    std::strcmp(name, "ns_sprintrrf") == 0 ? 4 : 0;
        if (!spill) return add(name, fn);
        bind(name, [fn, spill](Registers& r, std::string&) {
            const auto* stack = reinterpret_cast<const uint64_t*>(r.guest_sp());
            if (spill == 1) artlet_a64_host(&r, fn, stack[0], 0);
            else if (spill == 2) artlet_a64_host(&r, fn, stack[0], stack[1]);
            else artlet_a64_host(&r, fn, stack[0], stack[1], stack[2], stack[3]);
            return true;
        });
    }, true);
    process::install<[](int error) { guest_errno = error; }>(add);
    bionic_system::Api<true, [](int code) { guest_errno = code; }>::install(add);
    files::Api<true, [](int code) { guest_errno = code; }>::install(add);
    charset::install<[](int code) { guest_errno = code; }>(add);
    timers::Api<[](int code) { guest_errno = code; }, [](uintptr_t pc, uintptr_t arg) {
        std::string error;
        Loader::call_native(pc, arg, 0, 0, error);
    }>::install(add);
    constexpr auto set_error = [](int code) { guest_errno = code; };
    constexpr auto invoke = [](uintptr_t pc, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
        std::string error;
        auto result = Loader::call_native4(pc, a, b, c, d, error);
        return error.empty() ? int(result) : -1;
    };
    walk::Api<set_error, invoke>::install(add);
    callbacks::Api<set_error, invoke>::install(
        add, [&](const char* name, void* ptr) { imports.emplace(name, uintptr_t(ptr)); });
    bionic_system::install_pthread_controls<true, [](pthread_t thread) {
        uint64_t tid = 0;
        return thread && !pthread_threadid_np(thread, &tid) && tid <= INT32_MAX ? int(tid) : -1;
    }>(add);
    // LP64 bionic and Darwin share the BSD regex layout and POSIX flags.
    // Reject extensions whose bit values mean something different on Darwin.
    static_assert(sizeof(regex_t) == 32 && offsetof(regex_t, re_nsub) == 8 &&
                  sizeof(regmatch_t) == 16 && sizeof(regoff_t) == 8);
    bind("regcomp", [](Registers& r, std::string&) {
        int flags = int(r.x[2]);
        constexpr int supported = REG_EXTENDED | REG_ICASE | REG_NOSUB | REG_NEWLINE | REG_NOSPEC | REG_PEND;
        r.x[0] = (flags & ~supported) ? REG_INVARG :
            regcomp(reinterpret_cast<regex_t*>(r.x[0]), reinterpret_cast<const char*>(r.x[1]), flags);
        return true;
    });
    bind("regexec", [](Registers& r, std::string&) {
        int flags = int(r.x[4]);
        r.x[0] = (flags & ~(REG_NOTBOL | REG_NOTEOL | REG_STARTEND)) ? REG_INVARG :
            regexec(reinterpret_cast<const regex_t*>(r.x[0]), reinterpret_cast<const char*>(r.x[1]),
                    r.x[2], reinterpret_cast<regmatch_t*>(r.x[3]), flags);
        return true;
    });
    bind("regerror", [](Registers& r, std::string&) {
        r.x[0] = regerror(int(r.x[0]), reinterpret_cast<const regex_t*>(r.x[1]),
                          reinterpret_cast<char*>(r.x[2]), r.x[3]);
        return true;
    });
    bind("regfree", [](Registers& r, std::string&) {
        regfree(reinterpret_cast<regex_t*>(r.x[0]));
        return true;
    });
    bind("pthread_mutex_lock", [](Registers& r, std::string&) {
        if (!r.x[0]) { r.x[0] = EINVAL; return true; }
        auto mutex = get_or_create_host_mutex(reinterpret_cast<void*>(r.x[0]));
        // Preserve native self-deadlock detection on ERRORCHECK mutexes.
        const int rc = mutex->error_check ? pthread_mutex_lock(&mutex->native)
                                          : Arm64Signals::lock_mutex(&mutex->native);
        r.x[0] = rc ? darwin_to_linux_errno(rc) : 0;
        return true;
    });
    bind("pthread_mutex_trylock", mutex_op<bionic_pthread_mutex_trylock>);
    bind("pthread_mutex_unlock", mutex_op<bionic_pthread_mutex_unlock>);
    bind("pthread_mutex_destroy", mutex_op<bionic_pthread_mutex_destroy>);
    bind("pthread_mutex_init", [](Registers& r, std::string&) {
        r.x[0] = bionic_pthread_mutex_init(reinterpret_cast<void*>(r.x[0]),
                                           reinterpret_cast<const long*>(r.x[1]));
        return true;
    });
    bind("gettid", [&engine](Registers& r, std::string&) {
        r.x[0] = engine.linux_syscall(178); return true;
    });
    bind("syscall", [&engine](Registers& r, std::string&) {
        auto result = engine.linux_syscall(r.x[0],r.x+1);
        if (result < 0) {
            if (std::getenv("ARTLET_TRACE_SYSCALLS"))
                std::fprintf(stderr, "[syscall] Linux number %llu: %lld\n", r.x[0], result);
            guest_errno = int(-result);
            result = -1;
        }
        r.x[0] = result;
        return true;
    });
    // Keep the target thread in the clock ID. Databases can sample a worker
    // from a different thread, where CLOCK_THREAD_CPUTIME_ID would be wrong.
    bind("pthread_getcpuclockid", [](Registers& r, std::string&) {
        auto thread = reinterpret_cast<pthread_t>(r.x[0]);
        auto* out = reinterpret_cast<int32_t*>(r.x[1]);
        auto port = thread ? pthread_mach_thread_np(thread) : MACH_PORT_NULL;
        if (!out) r.x[0] = EINVAL;
        else if (!MACH_PORT_VALID(port) || port > 0x0fffffff) r.x[0] = ESRCH;
        else {
            *out = int32_t((~uint32_t(port) << 3) | 6u); // Linux per-thread CPUCLOCK_SCHED
            r.x[0] = 0;
        }
        return true;
    });
    bind("clock_gettime", [](Registers& r, std::string&) {
        const auto raw = uint32_t(r.x[0]);
        if (int32_t(raw) < 0 && (raw & 7) == 6) {
            thread_basic_info_data_t info{};
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            auto* out = reinterpret_cast<timespec*>(r.x[1]);
            if (!out || thread_info((~raw) >> 3, THREAD_BASIC_INFO,
                                    reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
                guest_errno = out ? EINVAL : EFAULT;
                r.x[0] = -1;
                return true;
            }
            int us = info.user_time.microseconds + info.system_time.microseconds;
            *out = {time_t(info.user_time.seconds) + info.system_time.seconds + us / 1000000,
                    (us % 1000000) * 1000L};
            r.x[0] = 0;
            return true;
        }
        const auto id = host_clock(int(raw));
        if (!id || !r.x[1]) {
            guest_errno = id ? EFAULT : EINVAL;
            r.x[0] = UINT64_MAX;
            return true;
        }
        r.x[0] = clock_gettime(*id, reinterpret_cast<timespec*>(r.x[1]));
        if (r.x[0] != 0) guest_errno = darwin_to_linux_errno(errno);
        return true;
    });
    bind("clock_getres", [](Registers& r, std::string&) {
        const auto id = host_clock(int(r.x[0]));
        if (!id) { guest_errno = EINVAL; r.x[0] = UINT64_MAX; return true; }
        timespec ignored{};
        auto* out = r.x[1] ? reinterpret_cast<timespec*>(r.x[1]) : &ignored;
        r.x[0] = clock_getres(*id, out);
        if (r.x[0] != 0) guest_errno = darwin_to_linux_errno(errno);
        return true;
    });
    bind("atoi", [](Registers& r, std::string&) {
        r.x[0] = std::atoi(reinterpret_cast<const char*>(r.x[0])); return true;
    });
    bind("snprintf", [](Registers& r, std::string&) {
        auto args = variadic(r, 3);
        r.x[0] = translate::format_aapcs64_printf(reinterpret_cast<char*>(r.x[0]), r.x[1],
                                                 reinterpret_cast<const char*>(r.x[2]), args);
        return true;
    });
    bind("__snprintf_chk", [](Registers& r, std::string&) {
        auto args = variadic(r, 5);
        r.x[0] = translate::format_aapcs64_printf(reinterpret_cast<char*>(r.x[0]), r.x[1],
                                                 reinterpret_cast<const char*>(r.x[4]), args);
        return true;
    });
    bind("__android_log_print", [](Registers& r, std::string&) {
        auto args = variadic(r, 3);
        auto message = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[2]), args);
        auto* tag = reinterpret_cast<const char*>(r.x[1]);
        std::fprintf(stderr, "[Android][%s] %s\n", tag ? tag : "", message.c_str());
        r.x[0] = 1;
        return true;
    });
    bind("__android_log_assert", [](Registers& r, std::string& error) {
        const auto* cond = reinterpret_cast<const char*>(r.x[0]);
        const auto* tag = reinterpret_cast<const char*>(r.x[1]);
        const auto* fmt = reinterpret_cast<const char*>(r.x[2]);
        std::string msg;
        if (fmt) {
            auto args = variadic(r, 3);
            msg = translate::format_aapcs64_string(fmt, args);
        }
        std::fprintf(stderr, "[Android][ASSERT][%s] (%s) %s\n",
                     tag ? tag : "", cond ? cond : "", msg.c_str());
        error = "guest __android_log_assert failed";
        return false;
    });
    bind("__android_log_is_loggable", [](Registers& r, std::string&) {
        r.x[0] = (static_cast<int>(r.x[0]) >= static_cast<int>(r.x[2])) ? 1 : 0;
        return true;
    });
    for (auto name : {"vsnprintf", "__vsnprintf_chk"}) {
        bind(name, [checked = name[0] == '_'](Registers& r, std::string&) {
            int i = checked ? 4 : 2;
            translate::Aapcs64ArgCursor args(reinterpret_cast<translate::Aapcs64VaList*>(r.x[i+1]));
            r.x[0] = translate::format_aapcs64_printf(reinterpret_cast<char*>(r.x[0]), r.x[1],
                                                      reinterpret_cast<const char*>(r.x[i]), args);
            return true;
        });
    }
    bind("__android_log_vprint", [](Registers& r, std::string&) {
        translate::Aapcs64ArgCursor args(reinterpret_cast<translate::Aapcs64VaList*>(r.x[3]));
        auto text = translate::format_aapcs64_string(reinterpret_cast<const char*>(r.x[2]), args);
        std::fprintf(stderr, "[Android][%s] %s\n", reinterpret_cast<const char*>(r.x[1]), text.c_str());
        r.x[0] = 1; return true;
    });
    bind("__errno", [](Registers& r, std::string&) {
        r.x[0] = reinterpret_cast<uintptr_t>(&guest_errno); return true;
    });
    bind("ftruncate", [](Registers& r, std::string&) {
        const int fd = int(r.x[0]);
        if (!regular_file(fd)) { guest_errno = EBADF; r.x[0] = UINT64_MAX; return true; }
        const int rc = resource_limits::truncate_fd(fd, off_t(r.x[1]));
        if (rc == -1) guest_errno = errno;
        r.x[0] = rc;
        return true;
    });
    bind("strncmp", [](Registers& r, std::string&) {
        r.x[0] = std::strncmp(reinterpret_cast<const char*>(r.x[0]),
                              reinterpret_cast<const char*>(r.x[1]), r.x[2]);
        return true;
    });
    bind("getauxval", [](Registers& r, std::string&) {
        switch (r.x[0]) {
            case 6: r.x[0] = guest_page_size(); break; // AT_PAGESZ
            case 16: r.x[0] = guest_hwcap(); break; // AT_HWCAP
            case 26: r.x[0] = 0; break; // AT_HWCAP2
            default: r.x[0] = 0; guest_errno = ENOENT;
        }
        return true;
    });
    bind("__stack_chk_fail", [](Registers&, std::string& error) {
        error = "guest stack protector check failed"; return false;
    });
    bind("getpagesize", [](Registers& r, std::string&) { r.x[0] = guest_page_size(); return true; });
    bind("mmap", [&engine](Registers& r, std::string&) {
        return apply_vm_libc(r, map_data_impl(engine, r.x[0], r.x[1], r.x[2], r.x[3], r.x[4], r.x[5]));
    });
    imports["mmap64"] = imports.at("mmap");
    bind("munmap", [&engine](Registers& r, std::string&) {
        return apply_vm_libc(r, unmap_data_impl(engine, r.x[0], r.x[1]));
    });
    bind("mremap", [](Registers& r, std::string&) {
        guest_errno = ENOMEM;
        r.x[0] = UINT64_MAX;
        return true;
    });
    bind("gettimeofday", [](Registers& r, std::string&) {
        timeval tv{};
        struct timezone tz{};
        const int rc = gettimeofday(r.x[0] ? &tv : nullptr, r.x[1] ? &tz : nullptr);
        if (rc < 0) {
            guest_errno = darwin_to_linux_errno(errno);
            r.x[0] = UINT64_MAX;
            return true;
        }
        if (r.x[0]) {
            auto* out = reinterpret_cast<int64_t*>(r.x[0]);
            out[0] = static_cast<int64_t>(tv.tv_sec);
            out[1] = static_cast<int64_t>(tv.tv_usec);
        }
        if (r.x[1]) std::memcpy(reinterpret_cast<void*>(r.x[1]), &tz, sizeof(tz));
        r.x[0] = 0;
        return true;
    });
    bind("clock_nanosleep", [](Registers& r, std::string&) {
        const int clk = static_cast<int>(r.x[0]);
        const int flags = static_cast<int>(r.x[1]);
        const auto* req = reinterpret_cast<const timespec*>(r.x[2]);
        auto* rem = reinterpret_cast<timespec*>(r.x[3]);
        if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
            r.x[0] = EINVAL;
            return true;
        }
        timespec rel = *req;
        if (flags & 1) { // TIMER_ABSTIME
            clockid_t id = (clk == 0 || clk == 5) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
            timespec now{};
            clock_gettime(id, &now);
            rel.tv_sec -= now.tv_sec;
            rel.tv_nsec -= now.tv_nsec;
            if (rel.tv_nsec < 0) { --rel.tv_sec; rel.tv_nsec += 1000000000L; }
            if (rel.tv_sec < 0) { r.x[0] = 0; return true; }
        }
        const int rc = nanosleep(&rel, (flags & 1) ? nullptr : rem);
        r.x[0] = rc == 0 ? 0 : darwin_to_linux_errno(errno);
        return true;
    });
    bind("strlcat", [](Registers& r, std::string&) {
        r.x[0] = strlcat(reinterpret_cast<char*>(r.x[0]),
                         reinterpret_cast<const char*>(r.x[1]), r.x[2]);
        return true;
    });
    bind("mincore", [](Registers& r, std::string&) {
        return apply_vm_libc(r, mincore_impl(r.x[0], r.x[1], r.x[2]));
    });
    bind("msync", [](Registers& r, std::string&) {
        return apply_vm_libc(r, msync_impl(r.x[0], r.x[1], r.x[2]));
    });
    bind("mlock", [](Registers& r, std::string&) {
        return apply_vm_libc(r, mlock_impl(r.x[0], r.x[1], true));
    });
    bind("munlock", [](Registers& r, std::string&) {
        return apply_vm_libc(r, mlock_impl(r.x[0], r.x[1], false));
    });
    bind("posix_madvise", [](Registers& r, std::string&) {
        r.x[0] = static_cast<uint64_t>(posix_madvise_impl(r.x[0], r.x[1], static_cast<int>(r.x[2])));
        return true;
    });
    bind("mprotect", [&engine](Registers& r, std::string&) {
        return apply_vm_libc(r, protect_data_impl(engine, r.x[0], r.x[1], static_cast<int>(r.x[2]), false));
    });
    bind("madvise", [&engine](Registers& r, std::string&) {
        return apply_vm_libc(r, protect_data_impl(engine, r.x[0], r.x[1], static_cast<int>(r.x[2]), true));
    });
}
}  // namespace artlet::guest::a64
