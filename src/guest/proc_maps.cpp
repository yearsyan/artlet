#include "guest/proc_maps.hpp"
#include "guest/guest_module.hpp"
#include "platform/app_paths.hpp"
#include "platform/process_metrics.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <limits.h>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::guest::procfs {
namespace {

struct Region {
    uintptr_t end;
    int prot;
    bool shared;
    uint64_t offset;
    uint64_t inode;
    std::string path;
    bool anonymous_private = false;
};
using Regions = std::map<uintptr_t, Region>;

struct Paths {
    std::string app, apk, data, pack, user;
};
std::recursive_mutex mu;
std::map<uintptr_t, uintptr_t> reservations;
std::map<uintptr_t, uintptr_t> physical_spans;
std::map<uintptr_t, uintptr_t> image_spans;
std::atomic<bool> compat_4k_enabled{false};
std::atomic<bool> compat_4k_frozen{false};
Paths paths{"/data/app", {}, {}, {}, {}};
Regions regions;

void insert_span(std::map<uintptr_t, uintptr_t>& spans, uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    auto it = spans.lower_bound(start);
    if (it != spans.begin()) {
        auto prev = std::prev(it);
        if (prev->second >= start) {
            start = prev->first;
            end = std::max(end, prev->second);
            it = spans.erase(prev);
        }
    }
    while (it != spans.end() && it->first <= end) {
        end = std::max(end, it->second);
        it = spans.erase(it);
    }
    spans.emplace_hint(it, start, end);
}

void erase_span(std::map<uintptr_t, uintptr_t>& spans, uintptr_t start, uintptr_t end) {
    if (start >= end) return;
    auto it = spans.lower_bound(start);
    if (it != spans.begin() && std::prev(it)->second > start) {
        --it;
    }
    while (it != spans.end() && it->first < end) {
        const uintptr_t s = it->first;
        const uintptr_t e = it->second;
        it = spans.erase(it);
        if (s < start) {
            spans.emplace_hint(it, s, start);
        }
        if (e > end) {
            spans.emplace_hint(it, end, e);
            break;
        }
    }
}

uintptr_t up(uintptr_t value, size_t page) { return (value + page - 1) & ~(page - 1); }
uintptr_t down(uintptr_t value, size_t page) { return value & ~(page - 1); }

// Split at guest page boundaries. A MAP_FIXED replacement, partial unmap
// or permission change must retain both unaffected pieces and file offsets.
auto split(Regions& ranges, uintptr_t pos) {
    auto next = ranges.lower_bound(pos);
    if (next == ranges.begin() || (next != ranges.end() && next->first == pos)) return next;
    auto& [start, original] = *std::prev(next);
    if (original.end <= pos) return next;
    auto right = original;
    if (right.inode || right.path.starts_with('/')) right.offset += pos - start;
    original.end = pos;
    return ranges.emplace_hint(next, pos, std::move(right));
}

void erase(Regions& ranges, uintptr_t start, uintptr_t end) {
    auto first = split(ranges, start);
    auto last = split(ranges, end);
    ranges.erase(first, last);
}

void protect(uintptr_t start, uintptr_t end, int prot) {
    auto first = split(regions, start);
    auto last = split(regions, end);
    for (; first != last; ++first) first->second.prot = prot;
}

std::string canonical(const std::string& path) {
    if (path.empty()) return {};
    std::error_code ec;
    auto resolved = std::filesystem::canonical(path, ec);
    return ec ? path : resolved.string();
}

// Name only files owned by this Android instance. The host loader, native
// translation cache, unrelated files and the host process environment are
// deliberately outside this address space.
std::string android_path(const Paths& p, std::string_view file) {
    if (file.empty()) return {};
    if (file == p.apk) return p.app + "/base.apk";
    if (auto provider = vfs::paths::webview_guest_path(file); !provider.empty())
        return std::string(provider);
    if (!p.pack.empty() && file.starts_with(p.pack)) {
        auto rel = file.substr(p.pack.size());
        if (rel.starts_with("bootclasspath/") || rel.starts_with("framework/"))
            return "/system/framework/" + std::string(rel.substr(rel.find('/') + 1));
        if (rel.starts_with("fonts/")) return "/system/" + std::string(rel);
    }
    if (!p.data.empty() && file.starts_with(p.data)) {
        auto rel = file.substr(p.data.size());
        constexpr std::string_view arm64_prefix = "host/code/lib/arm64-v8a/";
        constexpr std::string_view x86_prefix = "host/code/lib/x86_64/";
        constexpr std::string_view dex_nested_prefix = "host/code/dex/code_cache/artlet-dex/";
        constexpr std::string_view dex_prefix = "host/code/dex/";
        if (rel.starts_with(arm64_prefix))
            return p.app + "/lib/arm64/" + std::string(rel.substr(arm64_prefix.size()));
        if (rel.starts_with(x86_prefix))
            return p.app + "/lib/x86_64/" + std::string(rel.substr(x86_prefix.size()));
        if (rel.starts_with(dex_nested_prefix))
            return p.user + "code_cache/artlet-dex/" + std::string(rel.substr(dex_nested_prefix.size()));
        if (rel.starts_with(dex_prefix))
            return p.user + "code_cache/artlet-dex/" + std::string(rel.substr(dex_prefix.size()));
        if (rel.starts_with("app/"))
            return p.user + std::string(rel.substr(4));
        return {};
    }
    return {};
}

// ART maps the APK, fonts and boot jars outside NativeBridge. Select just
// these file-backed regions, then overlay authoritative guest ELF/mmap data.
void runtime_files(const Paths& p, Regions& out) {
    if (p.apk.empty() && p.pack.empty()) return;
    auto add = [&](uintptr_t start, uintptr_t end, int prot, bool shared, uint64_t offset,
                   uint64_t inode, const char* file) {
        if (!file || !*file || start >= end) return;
        auto name = android_path(p, file);
        if (!name.empty()) out.emplace(start, Region{end, prot, shared, offset, inode, std::move(name)});
    };
    metrics::visit_mapped_files(add);
}

}  // namespace

void configure(std::string package, std::string apk, std::string data, std::string pack) {
    std::lock_guard lock(mu);
    paths = {"/data/app/" + package, canonical(apk), data.empty() ? "" : canonical(data) + "/",
             pack.empty() ? "" : canonical(pack) + "/", "/data/user/0/" + package + "/"};
}

void configure_compat_4k_pages(bool enabled) {
    if (compat_4k_frozen.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
#if defined(__APPLE__) && defined(__aarch64__)
    const int raw_page = getpagesize();
    const size_t host_page = raw_page > 0 ? static_cast<size_t>(raw_page) : 4096u;
    compat_4k_enabled.store(enabled && host_page > 4096u, std::memory_order_release);
#else
    (void)enabled;
    compat_4k_enabled.store(false, std::memory_order_release);
#endif
}

bool compat_4k_pages() {
    return compat_4k_enabled.load(std::memory_order_acquire);
}

size_t guest_page_size() {
    if (compat_4k_pages()) return 4096u;
    const int raw_page = getpagesize();
    return raw_page > 0 ? static_cast<size_t>(raw_page) : 4096u;
}

size_t image_page_size(const GuestModule& mod) {
    if (compat_4k_pages()) return 4096u;
    const int raw_page = getpagesize();
    const size_t host_page = raw_page > 0 ? static_cast<size_t>(raw_page) : 4096;
    if (host_page <= 4096) return host_page;
    for (const auto& ph : mod.phdrs) {
        if (ph.p_type != elf::kPtLoad || !ph.p_memsz) continue;
        if (ph.p_align < host_page) return 4096;
        const uintptr_t seg_start = mod.load_bias + ph.p_vaddr;
        if ((seg_start & (host_page - 1)) != 0) return 4096;
    }
    if (mod.has_relro && mod.relro_memsz) {
        const uintptr_t ro_start = mod.load_bias + mod.relro_vaddr;
        const uintptr_t ro_end = ro_start + mod.relro_memsz;
        const uintptr_t ro_end_4k = (ro_end + 4095u) & ~uintptr_t(4095);
        if ((ro_start & (host_page - 1)) != 0 || (ro_end_4k & (host_page - 1)) != 0) {
            return 4096;
        }
    }
    return host_page;
}

void publish(const std::shared_ptr<GuestModule>& mod, std::string_view abi) {
    // ELF pages can be 4 KiB even on a 16 KiB Darwin host (including 64 KiB
    // PT_LOAD alignments shifted by 4 KiB around RELRO). Use the same logical
    // granularity as the ELF loader, not Mach page protection.
    const size_t page = image_page_size(*mod);
    std::lock_guard lock(mu);
    const auto& file = mod->source_path.empty() ? mod->canonical_id : mod->source_path;
    auto name = android_path(paths, file);
    if (!name.empty() && (mod->source_kind == "apk-entry" || mod->source_offset)) {
        auto member = mod->canonical_id.find("!/");
        if (member != std::string::npos) name += mod->canonical_id.substr(member);
        else if (!mod->soname.empty())
            name += "!/lib/" + std::string(abi == "arm64" ? "arm64-v8a" : abi) + "/" + mod->soname;
    }
    if (name.empty()) {
        name = paths.app + "/lib/" + std::string(abi) + "/" +
               std::filesystem::path(mod->canonical_id).filename().string();
    }
    struct stat st{};
    mod->guest_path = name;
    uint64_t inode = stat(file.c_str(), &st) == 0 ? st.st_ino : 0;
    for (const auto& ph : mod->phdrs) {
        if (ph.p_type != elf::kPtLoad || !ph.p_memsz) continue;
        auto addr = mod->load_bias + ph.p_vaddr;
        auto start = down(addr, page);
        auto end = up(addr + ph.p_memsz, page);
        auto bss = ph.p_filesz ? up(addr + ph.p_filesz, page) : start;
        int prot = (ph.p_flags & elf::kPfR ? PROT_READ : 0) | (ph.p_flags & elf::kPfW ? PROT_WRITE : 0) |
                   (ph.p_flags & elf::kPfX ? PROT_EXEC : 0);
        erase(regions, start, end);
        if (bss > start) regions[start] = {bss, prot, false, down(mod->source_offset + ph.p_offset, page), inode, name};
        if (bss < end) regions[bss] = {end, prot, false, 0, 0, "[anon:.bss]"};
    }
    if (mod->has_relro && mod->relro_memsz) {
        auto start = mod->load_bias + mod->relro_vaddr;
        protect(down(start, page), up(start + mod->relro_memsz, page), PROT_READ);
    }
    if (mod->map_start < mod->map_end) {
        insert_span(image_spans, mod->map_start, mod->map_end);
    }
}

void mapped(void* address, size_t length, int prot, int flags, int fd, off_t offset,
            size_t page_size) {
    if (!length || address == MAP_FAILED) return;
    // Metadata lookup must not change guest errno after a successful mmap.
    const int saved_errno = errno;
    const size_t gran = page_size ? page_size : static_cast<size_t>(getpagesize());
    auto start = uintptr_t(address);
    auto end = up(start + length, gran);
    struct stat st{};
    char file[PATH_MAX]{};
    if (!(flags & MAP_ANONYMOUS) && fd >= 0 && fstat(fd, &st) == 0) {
#ifdef __APPLE__
        if (fcntl(fd, F_GETPATH, file) != 0) file[0] = 0;
#else
        auto link = "/proc/self/fd/" + std::to_string(fd);
        auto size = readlink(link.c_str(), file, sizeof(file) - 1);
        if (size >= 0) file[size] = 0;
#endif
    }
    errno = saved_errno;
    std::lock_guard lock(mu);
    erase(regions, start, end);
    regions[start] = {end, prot, bool(flags & MAP_SHARED), uint64_t(offset), st.st_ino,
                      android_path(paths, file), bool((flags & MAP_PRIVATE) && (flags & MAP_ANONYMOUS))};
}

std::recursive_mutex& mapping_mutex() { return mu; }

bool mutable_range(void* address, size_t length) {
    std::lock_guard lock(mu);
    const auto start = uintptr_t(address);
    if (length > UINTPTR_MAX - start) { errno = EINVAL; return false; }
    auto next = reservations.lower_bound(start + length);
    if (next != reservations.begin() && std::prev(next)->second > start) {
        errno = EACCES;
        return false;
    }
    return true;
}

bool allows_access(const void* address, size_t length, bool write) {
    if (length == 0) return true;
    const auto start = reinterpret_cast<uintptr_t>(address);
    if (!start || length > UINTPTR_MAX - start) return false;
    const uintptr_t end = start + length;
    const int required = write ? PROT_WRITE : PROT_READ;

    std::lock_guard lock(mu);

    // Every byte overlapping a tracked guest region must hold the required
    // logical permission, even if a 16 KiB host page was widened to preserve a
    // sibling 4 KiB slice under --compat-4k-pages or on a 4 KiB-aligned ELF.
    auto it = regions.lower_bound(start);
    if (it != regions.begin() && std::prev(it)->second.end > start) --it;
    for (auto cur = it; cur != regions.end() && cur->first < end; ++cur) {
        if ((cur->second.prot & required) != required) {
            return false;
        }
    }

    // Any byte inside a guest-owned physical host span (dynamic mmap or mapped
    // ELF reservation) that is not covered by a live logical region is an
    // unmapped 4 KiB hole or padding slice.
    auto check_spans_covered = [&](const std::map<uintptr_t, uintptr_t>& spans) -> bool {
        auto sp = spans.lower_bound(start);
        if (sp != spans.begin() && std::prev(sp)->second > start) --sp;
        for (; sp != spans.end() && sp->first < end; ++sp) {
            uintptr_t cursor = std::max(start, sp->first);
            const uintptr_t stop = std::min(end, sp->second);
            auto r = regions.lower_bound(cursor);
            if (r != regions.begin() && std::prev(r)->second.end > cursor) --r;
            while (cursor < stop) {
                if (r == regions.end() || r->first > cursor) {
                    return false;
                }
                if (r->second.end <= cursor) {
                    ++r;
                    continue;
                }
                cursor = std::min(stop, r->second.end);
                ++r;
            }
        }
        return true;
    };

    return check_spans_covered(physical_spans) && check_spans_covered(image_spans);
}

bool claim_reservation(void* address, size_t length) {
    const auto start = uintptr_t(address);
    const auto page = getpagesize();
    std::lock_guard lock(mu);
    if (!start || !length || start % page || length % page || !mutable_range(address, length))
        return false;
    auto next = regions.upper_bound(start);
    if (next == regions.begin()) return false;
    const auto end = start + length;
    uintptr_t cursor = start;
    for (auto it = std::prev(next); cursor < end; ++it) {
        if (it == regions.end() || it->first > cursor || it->second.end <= cursor ||
            it->second.prot != PROT_NONE || !it->second.anonymous_private) return false;
        cursor = it->second.end;
    }
    // Reinitialize previously committed anonymous pages, including ELF BSS.
    if (mmap(address, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        return false;
    reservations.emplace(start, end);
    return true;
}

void restore_reservation(void* address, size_t length) {
    std::lock_guard lock(mu);
    auto it = reservations.find(uintptr_t(address));
    if (it == reservations.end() || it->second - it->first != length) return;
    if (mmap(address, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        return;
    reservations.erase(it);
    mapped(address, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

void unmapped(void* address, size_t length, size_t page_size) {
    if (!length) return;
    std::lock_guard lock(mu);
    const size_t gran = page_size ? page_size : static_cast<size_t>(getpagesize());
    const uintptr_t start = uintptr_t(address);
    const uintptr_t end = up(start + length, gran);
    erase(regions, start, end);
    erase_span(image_spans, start, end);
}

void set_anonymous_claimable(uintptr_t start, uintptr_t end, bool claimable) {
    if (start >= end) return;
    std::lock_guard lock(mu);
    auto first = split(regions, start);
    auto last = split(regions, end);
    for (; first != last; ++first) {
        if (!first->second.shared && first->second.inode == 0 && first->second.path.empty()) {
            first->second.anonymous_private = claimable;
        }
    }
}

void owned_host_span_added(uintptr_t start, uintptr_t end) {
    std::lock_guard lock(mu);
    insert_span(physical_spans, start, end);
}

void owned_host_span_removed(uintptr_t start, uintptr_t end) {
    std::lock_guard lock(mu);
    erase_span(physical_spans, start, end);
}

void protected_range(void* address, size_t length, int prot, size_t page_size) {
    std::lock_guard lock(mu);
    const size_t gran = page_size ? page_size : static_cast<size_t>(getpagesize());
    protect(uintptr_t(address), up(uintptr_t(address) + length, gran), prot);
}

void remapped(void* old_address, size_t old_size, void* address, size_t length) {
    std::lock_guard lock(mu);
    auto start = uintptr_t(old_address);
    auto next = uintptr_t(address);
    auto it = split(regions, start);
    if (it == regions.end() || it->first != start) return;
    auto region = it->second;
    if (old_size) erase(regions, start, up(start + old_size, getpagesize()));
    region.end = up(next + length, getpagesize());
    erase(regions, next, region.end);
    regions[next] = std::move(region);
}

int set_anonymous_name(uintptr_t start, size_t length, const char* name) {
    const size_t page = guest_page_size();
    if ((start & (page - 1)) != 0) return -EINVAL;
    if (length == 0) return 0;
    if (length > UINTPTR_MAX - start || start + length > UINTPTR_MAX - (page - 1))
        return -ENOMEM;
    const uintptr_t end = up(start + length, page);
    const std::string tag =
        (name && *name) ? ("[anon:" + std::string(name) + "]") : std::string{};
    std::lock_guard lock(mu);
    auto it = regions.lower_bound(start);
    if (it != regions.begin() && std::prev(it)->second.end > start) --it;
    for (auto cur = it; cur != regions.end() && cur->first < end; ++cur) {
        const auto& r = cur->second;
        if (r.inode != 0 || (!r.path.empty() && !r.path.starts_with("[anon:"))) {
            return -EINVAL;
        }
    }
    auto first = split(regions, start);
    auto last = split(regions, end);
    for (; first != last; ++first) {
        first->second.path = tag;
    }
    return 0;
}

bool is_maps(std::string_view path) {
    return path == "/proc/self/maps" || path == "/proc/thread-self/maps" ||
        (path.starts_with("/proc/") && path == "/proc/" + std::to_string(getpid()) + "/maps");
}

// Only query pages intersecting a published guest region. A 4 KiB ELF segment
// can begin or end within a 16 KiB host page. An unmapped slice adds no RSS.
static size_t resident_bytes(uintptr_t start, uintptr_t end) {
    const size_t page = getpagesize();
#ifdef __APPLE__
    char residency[1024];
#else
    unsigned char residency[1024];
#endif
    size_t resident = 0;
    uintptr_t base = start - start % page;
    while (base < end) {
        size_t len = std::min<size_t>(end - base, page * sizeof(residency));
        if (mincore(reinterpret_cast<void*>(base), len, residency) == 0) {
            for (size_t i = 0; i * page < len; ++i) {
                if (!(residency[i] & 1)) continue;
                auto lo = std::max(start, base + i * page);
                auto hi = base + std::min(len, (i + 1) * page);
                resident += hi - lo;
            }
        }
        base += len;
    }
    return resident;
}

std::string maps(MapFormat format) {
    Paths config;
    Regions guest, out;
    std::map<uintptr_t, uintptr_t> owned_spans;
    {
        std::lock_guard lock(mu);
        config = paths;
        guest = regions;
        owned_spans = physical_spans;
    }
    runtime_files(config, out);
    for (const auto& [span_start, span_end] : owned_spans) {
        erase(out, span_start, span_end);
    }
    for (auto& [start, r] : guest) {
        erase(out, start, r.end);
        out.emplace(start, std::move(r));
    }
    std::string result;
    char line[160];
    // mincore gives an estimate of residency, not PSS, dirty or swap accounting.
    auto counters = [](const metrics::Resident& mem) {
        std::string text;
        auto kb = [&](const char* name, int64_t value) {
            text += name;
            text += ": " + std::to_string(value) + " kB\n";
        };
        kb("Rss", mem.rss);
        kb("Pss", mem.pss);
        kb("Shared_Clean", mem.shared_clean);
        kb("Shared_Dirty", mem.shared_dirty);
        kb("Private_Clean", mem.private_clean);
        kb("Private_Dirty", mem.private_dirty);
        kb("Swap", mem.swap);
        if (mem.has_swap_pss) kb("SwapPss", mem.swap_pss);
        return text;
    };
    if (format == MapFormat::Rollup) {
        if (out.empty()) return {};
        std::snprintf(line, sizeof(line), "%08lx-%08lx ---p 00000000 00:00 0           [rollup]\n",
                      (unsigned long)out.begin()->first, (unsigned long)out.rbegin()->second.end);
        return std::string(line) + counters(metrics::resident(true));
    }
    for (const auto& [start, r] : out) {
        // Logical Android mounts distinguish system files from application data.
        const char* dev = !r.inode ? "00:00" : r.path.starts_with("/system/") ? "fd:00" : "fd:01";
        std::snprintf(line, sizeof(line), "%08lx-%08lx %c%c%c%c %08llx %s %llu",
                      (unsigned long)start, (unsigned long)r.end, r.prot & PROT_READ ? 'r' : '-',
                      r.prot & PROT_WRITE ? 'w' : '-', r.prot & PROT_EXEC ? 'x' : '-', r.shared ? 's' : 'p',
                      (unsigned long long)r.offset, dev, (unsigned long long)r.inode);
        result += line;
        if (!r.path.empty()) {
            result.append(73 - std::min<size_t>(72, std::strlen(line)), ' ');
            for (char c : r.path) {
                if (c == '\n') result += "\\012";
                else result += c;
            }
        }
        result += '\n';
        if (format == MapFormat::Smaps) {
            result += "Size: " + std::to_string((r.end - start) / 1024) + " kB\n";
            metrics::Resident mem;
            mem.rss = resident_bytes(start, r.end) / 1024;
            result += counters(mem);
        }
    }
    return result;
}

int open_maps(int flags) {
    return vfs::open_at(AT_FDCWD, "/proc/self/maps", flags, 0);
}

int open_at(int dirfd, const char* path, int flags, mode_t mode) {
    return vfs::open_at(dirfd, path, flags, mode);
}

FILE* open_file(const char* path, const char* mode) {
    return vfs::open_file(path, mode);
}

std::string guest_path(std::string_view file) {
    std::lock_guard lock(mu);
    return android_path(paths, file);
}

}  // namespace artlet::guest::procfs
