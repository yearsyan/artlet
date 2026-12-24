#include "platform/process_metrics.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#else
#include <fstream>
#endif

namespace artlet::metrics {
namespace {
constexpr std::string_view fields[] = {
    "MemTotal",     "MemFree",        "Buffers",       "Cached",         "Shmem",
    "Slab",         "SReclaimable",   "SUnreclaim",    "SwapTotal",      "SwapFree",
    "Zram",         "Mapped",         "VmallocUsed",   "PageTables",     "KernelStack",
    "KReclaimable", "Active",         "Inactive",      "Unevictable",    "MemAvailable",
    "Active(anon)", "Inactive(anon)", "Active(file)",  "Inactive(file)", "CmaTotal",
    "CmaFree",      "SwapCached",     "SecPageTables", "Percpu"};
static_assert(std::size(fields) == Memory{}.kb.size());

#ifdef __linux__
template <class F>
void read_fields(const char* path, F consume) {
    std::ifstream stream(path);
    std::string line;
    while (std::getline(stream, line)) {
        auto sep = line.find(':');
        if (sep != std::string::npos)
            consume(std::string_view(line).substr(0, sep),
                    strtoll(line.c_str() + sep + 1, nullptr, 10));
    }
}
#endif
}  // namespace

std::string Memory::proc_text() const {
    std::string out;
    for (size_t i = 0; i < kb.size(); i++) {
        out += fields[i];
        out += ": " + std::to_string(kb[i]) + " kB\n";
    }
    return out;
}

Memory memory() {
    Memory result;
    auto& kb = result.kb;
#ifdef __APPLE__
    uint64_t bytes = 0;
    size_t n = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &n, nullptr, 0) == 0) kb[0] = bytes / 1024;
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    auto host = mach_host_self();
    if (host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) ==
        KERN_SUCCESS) {
        int64_t page = getpagesize() / 1024;
        kb[1] = vm.free_count * page;
        kb[3] = vm.external_page_count * page;
        kb[10] = vm.compressor_page_count * page;
        kb[16] = vm.active_count * page;
        kb[17] = vm.inactive_count * page;
        kb[18] = vm.wire_count * page;
        // Darwin reports no MemAvailable. Include reclaimable inactive pages.
        kb[19] = kb[1] + kb[17];
    }
    mach_port_deallocate(mach_task_self(), host);
    struct xsw_usage swap {};
    n = sizeof(swap);
    if (sysctlbyname("vm.swapusage", &swap, &n, nullptr, 0) == 0) {
        kb[8] = swap.xsu_total / 1024;
        kb[9] = swap.xsu_avail / 1024;
    }
#else
    read_fields("/proc/meminfo", [&](auto name, int64_t value) {
        auto it = std::find(std::begin(fields), std::end(fields), name);
        if (it != std::end(fields)) kb[it - fields] = value;
    });
#endif
    if (!kb[0]) kb[0] = 4 * 1024 * 1024;
    kb[1] = std::min(kb[1], kb[0]);
    kb[19] = std::clamp(kb[19], kb[1], kb[0]);
    return result;
}

Resident resident(bool detailed) {
    Resident r;
#ifdef __APPLE__
    (void)detailed;
    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &count) ==
        KERN_SUCCESS) {
        r.size = vm.virtual_size / 1024;
        r.rss = vm.resident_size / 1024;
        r.file = std::min<int64_t>(r.rss, vm.external / 1024);
        r.anon = r.rss - r.file;
        r.footprint = int64_t(vm.phys_footprint / 1024);
        // Mach has no proportional sharing counter. Use the resident portion
        // of the process footprint and exclude compressed pages.
        r.pss =
            std::clamp<int64_t>(int64_t(vm.phys_footprint / 1024) - vm.compressed / 1024, 0, r.rss);
        r.private_dirty = std::min(r.anon, r.pss);
    }
#else
    read_fields("/proc/self/status", [&](auto name, int64_t value) {
        if (name == "VmSize")
            r.size = value;
        else if (name == "VmRSS")
            r.rss = value;
        else if (name == "RssFile")
            r.file = value;
        else if (name == "RssAnon")
            r.anon = value;
        else if (name == "RssShmem")
            r.shmem = value;
        else if (name == "VmSwap")
            r.swap = value;
    });
    if (detailed) {
        read_fields("/proc/self/smaps_rollup", [&](auto name, int64_t value) {
            if (name == "Pss")
                r.pss = value;
            else if (name == "Rss")
                r.rss = value;
            else if (name == "Private_Dirty")
                r.private_dirty = value;
            else if (name == "Private_Clean")
                r.private_clean = value;
            else if (name == "Shared_Dirty")
                r.shared_dirty = value;
            else if (name == "Shared_Clean")
                r.shared_clean = value;
            else if (name == "Swap")
                r.swap = value;
            else if (name == "SwapPss") {
                r.has_swap_pss = true;
                r.swap_pss = value;
            }
        });
    }
#endif
    if (!r.pss) r.pss = r.rss;
    if (!r.footprint) r.footprint = r.rss + r.swap;
    return r;
}

ProcessUsage process_usage() {
    ProcessUsage u{};
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        const auto to_ns = [](const struct timeval& tv) -> uint64_t {
            if (tv.tv_sec < 0 || tv.tv_usec < 0) return 0;
            return static_cast<uint64_t>(tv.tv_sec) * 1'000'000'000ULL +
                   static_cast<uint64_t>(tv.tv_usec) * 1'000ULL;
        };
        u.cpu_time_ns = to_ns(ru.ru_utime) + to_ns(ru.ru_stime);
    }
#ifdef __APPLE__
    struct proc_taskinfo pti {};
    const int ret = proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &pti, sizeof(pti));
    if (ret == static_cast<int>(sizeof(pti)) && pti.pti_threadnum > 0) {
        u.thread_count = static_cast<uint32_t>(pti.pti_threadnum);
    }
#else
    read_fields("/proc/self/status", [&](auto name, int64_t value) {
        if (name == "Threads" && value > 0) {
            u.thread_count = static_cast<uint32_t>(value);
        }
    });
#endif
    return u;
}

void visit_mapped_files(const MappedFileVisitor& add) {
#ifdef __APPLE__
    // XNU's PROC_PIDREGIONPATHINFO2 (bsd/sys/proc_info_private.h) skips
    // anonymous regions in the kernel. Some SDKs omit the flavor from
    // libproc.h. Fall back to the public full walk if it is unavailable.
    constexpr int mapped_vnodes = 22;
    int flavor = mapped_vnodes;
    proc_regionwithpathinfo info{};
    const int pid = getpid();
    uint64_t at = 0;
    for (;;) {
        const auto bytes = proc_pidinfo(pid, flavor, at, &info, sizeof(info));
        if (bytes != sizeof(info)) {
            if (!at && flavor == mapped_vnodes) {
                flavor = PROC_PIDREGIONPATHINFO;
                continue;
            }
            break;
        }
        const auto& r = info.prp_prinfo;
        const auto end = r.pri_address + r.pri_size;
        if (end <= at) break;
        if (*info.prp_vip.vip_path)
            add(r.pri_address, end, r.pri_protection, r.pri_flags & PROC_REGION_SHARED,
                r.pri_offset, info.prp_vip.vip_vi.vi_stat.vst_ino, info.prp_vip.vip_path);
        at = end;
    }
#else
    FILE* input = std::fopen("/proc/self/maps", "re");
    if (!input) return;
    char* line = nullptr;
    size_t size = 0;
    while (getline(&line, &size, input) > 0) {
        unsigned long start, end, offset, inode;
        char flags[5]{};
        int n = 0;
        if (std::sscanf(line, "%lx-%lx %4s %lx %*s %lu %n", &start, &end, flags, &offset, &inode, &n) != 5 ||
            line[n] != '/') continue;
        line[n + std::strcspn(line + n, "\n")] = 0;
        int prot = (flags[0] == 'r' ? PROT_READ : 0) | (flags[1] == 'w' ? PROT_WRITE : 0) |
                   (flags[2] == 'x' ? PROT_EXEC : 0);
        add(start, end, prot, flags[3] == 's', offset, inode, line + n);
    }
    std::free(line);
    std::fclose(input);
#endif
}

}  // namespace artlet::metrics
