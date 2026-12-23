#include "guest/elf/elf_format.hpp"
#include "guest/proc_maps.hpp"
#include "platform/file_policy.hpp"
#include "platform/process_metrics.hpp"
#include "platform/guest_session.hpp"
#include "platform/thread_scheduling.hpp"
#include "platform/virtual_files.hpp"
#include "platform/resource_limits.hpp"
#include "shell/builtins.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <sstream>
#include <sys/resource.h>
#include <unistd.h>
#include <utility>
#if defined(__APPLE__)
#include <libproc.h>
#include <pthread.h>
#else
#include <sys/syscall.h>
#endif

namespace artlet::vfs::detail {
namespace {
constexpr mode_t dir = S_IFDIR | 0555, file = S_IFREG | 0444, link = S_IFLNK | 0777;
using namespace std::string_literals;

void append_affinity(std::string& text, int tid) {
    threads::CpuMask mask;
    if (threads::get_affinity(tid, mask)) return;
    auto allowed = [&](unsigned cpu) { return (mask[cpu / 64] >> (cpu % 64)) & 1; };
    const auto count = threads::cpu_count();
    text += "Cpus_allowed:\t";
    for (unsigned group = (count - 1) / 32;; --group) {
        char digits[9];
        auto bits = static_cast<unsigned>(mask[group / 2] >> (32 * (group % 2)));
        std::snprintf(digits, sizeof(digits), "%08x", bits);
        text += digits;
        if (!group) break;
        text += ',';
    }
    text += "\nCpus_allowed_list:\t";
    for (unsigned i = 0; i < count; ++i) {
        if (!allowed(i)) continue;
        if (text.back() != '\t') text += ',';
        const unsigned first = i;
        while (i + 1 < count && allowed(i + 1)) ++i;
        text += std::to_string(first);
        if (first != i) text += "-" + std::to_string(i);
    }
    text += '\n';
}

int number(std::string_view part) {
    int value = -1;
    if (part.empty() || part.size() > 10 || (part.size() > 1 && part[0] == '0')) return -1;
    auto end = part.data() + part.size();
    auto [p, ec] = std::from_chars(part.data(), end, value);
    return ec == std::errc{} && p == end && value >= 0 ? value : -1;
}

int current_tid() {
#if defined(__APPLE__)
    uint64_t tid = 0;
    return pthread_threadid_np(nullptr, &tid) == 0 ? static_cast<int>(tid) : getpid();
#else
    return static_cast<int>(syscall(SYS_gettid));
#endif
}

std::vector<int> ids(bool threads) {
    std::vector<int> result;
#if defined(__APPLE__)
    const int flavor = threads ? PROC_PIDLISTTHREADS : PROC_PIDLISTFDS;
    int size = proc_pidinfo(getpid(), flavor, 0, nullptr, 0);
    if (size > 0) {
        if (threads) {
            std::vector<uint64_t> list(size / sizeof(uint64_t) + 16);
            int bytes =
                proc_pidinfo(getpid(), flavor, 0, list.data(), list.size() * sizeof(uint64_t));
            for (int i = 0; i < bytes / int(sizeof(uint64_t)); ++i)
                result.push_back(int(list[i]));
        } else {
            std::vector<proc_fdinfo> list(size / sizeof(proc_fdinfo) + 16);
            int bytes =
                proc_pidinfo(getpid(), flavor, 0, list.data(), list.size() * sizeof(proc_fdinfo));
            for (int i = 0; i < bytes / int(sizeof(proc_fdinfo)); ++i)
                result.push_back(list[i].proc_fd);
        }
    }
#else
    if (DIR* d = opendir(threads ? "/proc/self/task" : "/proc/self/fd")) {
        while (dirent* entry = readdir(d)) {
            int id = number(entry->d_name);
            if (id >= 0 && (threads || id != dirfd(d))) result.push_back(id);
        }
        closedir(d);
    }
#endif
    if (threads) {
        for (int tid : {getpid(), current_tid()}) {
            if (std::find(result.begin(), result.end(), tid) == result.end()) result.push_back(tid);
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

int directory(Node& node, std::initializer_list<Entry> entries = {}) {
    node.mode = dir;
    node.children = entries;
    return 0;
}

int network_directory(Node& node) {
    directory(node);
    for (auto table : policy::restricted_net_tables)
        node.children.push_back({std::string(table), file});
    return 0;
}

// A single virtual policy in kHz. Do not sample the host's power management
// state. Enumeration and lookups must describe exactly the same attributes.
int cpu_frequency(std::string_view leaf, Node& node, bool contents) {
    static constexpr std::pair<std::string_view, unsigned> attributes[] = {
        {"cpuinfo_min_freq", 400000}, {"cpuinfo_max_freq", 2400000}, {"cpuinfo_cur_freq", 1800000},
        {"scaling_min_freq", 400000}, {"scaling_max_freq", 2400000}, {"scaling_cur_freq", 1800000},
    };
    if (leaf == "cpufreq") {
        directory(node);
        if (contents)
            for (auto attr : attributes) node.children.push_back({std::string(attr.first), file});
        return 0;
    }
    if (!leaf.starts_with("cpufreq/")) return ENOENT;
    for (auto [name, khz] : attributes) {
        if (leaf.substr(8) != name) continue;
        if (contents) node.data = std::to_string(khz) + "\n";
        return 0;
    }
    return ENOENT;
}

// Native shell commands are dispatched by VirtualShell. Expose their guest ABI
// to readers of /system/bin without shipping executable code or a host binary.
// The sole segment is an Artlet note identifying the virtual command.
std::string builtin_image(const Device& device, std::string_view name) {
    using namespace guest::elf;
    Elf64Ehdr header{};
    const uint8_t ident[] = {kElfMag0, kElfMag1, kElfMag2, kElfMag3,
                             kElfClass64, kElfData2Lsb, kEvCurrent};
    std::memcpy(header.e_ident, ident, sizeof(ident));
    header.e_type = kEtDyn;
    header.e_machine = device.abi.starts_with("arm") ? kEmAArch64 : kEmX86_64;
    header.e_version = kEvCurrent;
    header.e_ehsize = sizeof(header);
    header.e_phoff = sizeof(header);
    header.e_phentsize = sizeof(Elf64Phdr);
    header.e_phnum = 1;

    constexpr char owner[8] = "Artlet";
    Elf64Nhdr note{7, static_cast<uint32_t>(name.size() + 1), 1};
    Elf64Phdr segment{};
    segment.p_type = kPtNote;
    segment.p_flags = kPfR;
    segment.p_offset = sizeof(header) + sizeof(segment);
    segment.p_align = 4;
    segment.p_filesz = sizeof(note) + sizeof(owner) + ((note.n_descsz + 3u) & ~3u);
    std::string image(reinterpret_cast<const char*>(&header), sizeof(header));
    image.append(reinterpret_cast<const char*>(&segment), sizeof(segment));
    image.append(reinterpret_cast<const char*>(&note), sizeof(note));
    image.append(owner, sizeof(owner));
    image.append(name);
    image.resize(segment.p_offset + segment.p_filesz, '\0');
    return image;
}

std::string cpu_info(const Device& device, unsigned cores) {
    std::string result;
    bool arm = device.abi.starts_with("arm");
    for (unsigned i = 0; i < cores; ++i) {
        result += "processor\t: " + std::to_string(i) + "\n";
        result += arm ? "CPU architecture: 8\n\n"
                      : "vendor_id\t: Artlet\nmodel name\t: Artlet Virtual CPU\ncpu cores\t: "s +
                            std::to_string(cores) + "\n\n";
    }
    return result + "Hardware\t: Artlet Virtual Android\n";
}

std::string random_uuid() {
    std::random_device random;
    std::string value = "00000000-0000-0000-0000-000000000000";
    constexpr auto hex = "0123456789abcdef";
    for (char& c : value)
        if (c != '-') c = hex[random() & 15];
    value[14] = '4';
    value[19] = hex[8 + (random() & 3)];
    return value + "\n";
}

constexpr auto mounts = "rootfs / rootfs ro 0 0\nproc /proc proc ro,nosuid,nodev,noexec 0 0\n"
                        "sysfs /sys sysfs ro,nosuid,nodev,noexec 0 0\nartlet /data artlet rw 0 0\n";
constexpr auto mountinfo =
    "1 1 0:1 / / ro - rootfs rootfs ro\n2 1 0:2 / /proc ro - proc proc ro\n"
    "3 1 0:3 / /sys ro - sysfs sysfs ro\n4 1 0:4 / /data rw - artlet artlet rw\n";
}  // namespace

int proc_node(std::string_view path, const Device& device, Node& node, bool contents,
              Source source) {
    const auto pid = std::to_string(getpid());
    const auto cores = threads::cpu_count();
    if (path == "/system/bin") {
        directory(node);
        for (auto name : shell::kBuiltinList)
            if (shell::has_executable(name))
                node.children.push_back({std::string(name), S_IFREG | 0555});
        return 0;
    }
    if (path.starts_with("/system/bin/")) {
        auto name = path.substr(12);
        if (!shell::has_executable(name)) return ENOENT;
        node.mode = S_IFREG | 0555;
        if (contents) {
            if (name == "am" || name == "pm" || name == "wm" || name == "app_process32")
                node.data = "#!/system/bin/sh\n# artlet builtin: " + std::string(name) + "\n";
            else
                node.data = builtin_image(device, name);
        }
        return 0;
    }
    if (path == "/system/build.prop") {
        if (contents) node.data = device.properties;
        return 0;
    }
    if (path == "/sys")
        return directory(node, {{"devices", dir}, {"class", dir}, {"fs", dir}, {"bus", dir},
                                {"kernel", dir}, {"block", dir}, {"module", dir}});
    if (path == "/sys/bus") return directory(node, {{"usb", dir}, {"platform", dir}});
    if (path == "/sys/bus/platform") return directory(node, {{"devices", dir}});
    if (path == "/sys/bus/usb") return directory(node, {{"devices", dir}});
    if (path == "/sys/bus/usb/devices") return directory(node);
    if (path == "/sys/kernel") return directory(node, {{"debug", S_IFDIR | 0700}});
    if (path == "/sys/fs")
        return directory(node, {{"selinux", dir}, {"cgroup", dir}, {"ext4", dir}, {"f2fs", dir}});
    if (path == "/sys/fs/selinux") return directory(node, {{"enforce", file}});
    if (path == "/sys/fs/selinux/enforce") {
        node.data = "1";
        return 0;
    }
    if (path == "/sys/fs/selinux/policy") return EACCES;
    if (path == "/sys/class")
        return directory(node, {{"net", dir}, {"misc", dir}, {"power_supply", dir}, {"thermal", dir},
                                {"android_usb", dir}, {"block", dir}, {"input", dir}, {"bluetooth", dir}});
    if (path == "/sys/class/power_supply") return directory(node, {{"battery", dir}});
    if (path == "/sys/devices")
        return directory(node, {{"system", dir}, {"soc0", dir}, {"platform", dir}, {"virtual", dir}});
    if (path == "/sys/devices/virtual") return directory(node, {{"net", dir}});
    // Guest-only empty directories. Child visibility is checked by file_policy.
    for (auto dir_path : {"/sys/block", "/sys/module", "/sys/bus/platform/devices",
                          "/sys/devices/virtual/net", "/sys/devices/soc0", "/sys/devices/platform",
                          "/sys/kernel/debug", "/sys/fs/cgroup", "/sys/fs/f2fs", "/sys/fs/ext4",
                          "/sys/class/android_usb", "/sys/class/block", "/sys/class/bluetooth",
                          "/sys/class/input", "/sys/class/misc", "/sys/class/net",
                          "/sys/class/power_supply/battery", "/sys/class/thermal"})
        if (path == dir_path) return directory(node);
    if (path == "/sys/devices/system") return directory(node, {{"cpu", dir}});
    if (path == "/sys/devices/system/cpu") {
        directory(node, {{"online", file}, {"present", file}, {"possible", file}, {"kernel_max", file}});
        if (contents)
            for (unsigned i = 0; i < cores; ++i)
                node.children.push_back({"cpu" + std::to_string(i), dir});
        return 0;
    }
    if (path == "/sys/devices/system/cpu/kernel_max") {
        node.data = std::to_string(cores - 1) + "\n";
        return 0;
    }
    constexpr std::string_view cpu = "/sys/devices/system/cpu/cpu";
    if (path.starts_with(cpu)) {
        auto rest = path.substr(cpu.size());
        auto slash = rest.find('/');
        int index = number(rest.substr(0, slash));
        if (index < 0 || unsigned(index) >= cores) return ENOENT;
        if (slash == rest.npos) return directory(node, {{"online", file}, {"cpufreq", dir}});
        auto leaf = rest.substr(slash + 1);
        if (leaf != "online") return cpu_frequency(leaf, node, contents);
        node.data = "1\n";
        return 0;
    }
    if (path == "/sys/devices/system/cpu/online" || path == "/sys/devices/system/cpu/present" ||
        path == "/sys/devices/system/cpu/possible") {
        node.data = cores == 1 ? "0\n" : "0-" + std::to_string(cores - 1) + "\n";
        return 0;
    }
    if (path == "/proc")
        return directory(node, {{"self", link},
                                {"thread-self", link},
                                {pid, dir},
                                {"cpuinfo", file},
                                {"meminfo", file},
                                {"stat", file},
                                {"iomem", file},
                                {"misc", file},
                                {"devices", file},
                                {"modules", file},
                                {"diskstats", file},
                                {"interrupts", file},
                                {"loadavg", file},
                                {"filesystems", file},
                                {"uptime", file},
                                {"version", file},
                                {"mounts", link},
                                {"sys", dir},
                                {"net", dir}});
    if (path == "/proc/net") return network_directory(node);
    if (path == "/proc/sys") return directory(node, {{"kernel", dir}, {"vm", dir}});
    if (path == "/proc/sys/vm") return directory(node, {{"overcommit_memory", file}});
    if (path == "/proc/sys/kernel")
        return directory(
            node, {{"ostype", file}, {"osrelease", file}, {"hostname", file}, {"random", dir}});
    if (path == "/proc/sys/kernel/random")
        return directory(node, {{"boot_id", file}, {"uuid", file}});
    constexpr auto kernel = kernel_release;
    if (path == "/proc/sys/kernel/random/boot_id") {
        // One virtual boot per APK process. Never return a persistent host identifier.
        static const std::string boot_id = random_uuid();
        node.data = boot_id;
    } else if (path == "/proc/sys/kernel/random/uuid") {
        if (contents) node.data = random_uuid();
    } else if (path == "/proc/sys/kernel/hostname")
        node.data = std::string(hostname) + "\n";
    else if (path == "/proc/sys/kernel/ostype")
        node.data = "Linux\n";
    else if (path == "/proc/sys/kernel/osrelease")
        node.data = std::string(kernel) + "\n";
    else if (path == "/proc/version")
        node.data = "Linux version "s + kernel + " (Artlet userspace)\n";
    else if (path == "/proc/uptime") {
        struct timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        node.data = std::to_string(now.tv_sec) + "." +
                    std::to_string(100 + now.tv_nsec / 10000000).substr(1) + " 0.00\n";
    } else if (path == "/proc/cpuinfo") {
        if (contents) node.data = cpu_info(device, cores);
    } else if (path == "/proc/meminfo") {
        if (contents) node.data = metrics::memory().proc_text();
    } else if (path == "/proc/mounts") {
        node.link = "self/mounts";
        if (contents) node.data = mounts;
    } else {
        if (!path.starts_with("/proc/")) return ENOENT;
        path.remove_prefix(6);
        auto slash = path.find('/');
        auto who = path.substr(0, slash);
        if (who != "self" && who != "thread-self" && who != pid) return ENOENT;
        auto leaf = slash == path.npos ? std::string_view{} : path.substr(slash + 1);
        bool thread = who == "thread-self";
        int tid = thread ? current_tid() : getpid();
        if (leaf.empty() && who != pid) {
            node.link = thread ? pid + "/task/" + std::to_string(tid) : pid;
        }
        if (!thread && leaf == "task") {
            directory(node);
            if (contents)
                for (auto n : ids(true))
                    node.children.push_back({std::to_string(n), dir});
            return 0;
        }
        if (!thread && leaf.starts_with("task/")) {
            leaf.remove_prefix(5);
            auto end = leaf.find('/');
            tid = number(leaf.substr(0, end));
            if (tid != getpid() && tid != current_tid()) {
                auto list = ids(true);
                if (!std::binary_search(list.begin(), list.end(), tid)) return ENOENT;
            }
            leaf = end == leaf.npos ? std::string_view{} : leaf.substr(end + 1);
            thread = true;
        }
        if (leaf.empty()) {
            directory(node, {{"cmdline", file},
                             {"comm", file},
                             {"status", file},
                             {"wchan", file},
                             {"net", dir},
                             {"stat", file},
                             {"statm", file},
                             {"maps", file},
                             {"smaps", file},
                             {"smaps_rollup", file},
                             {"sched", file},
                             {"schedstat", file},
                             {"oom_adj", file},
                             {"oom_score", file},
                             {"oom_score_adj", file},
                             {"loginuid", file},
                             {"environ", file},
                             {"io", file},
                             {"mem", file},
                             {"auxv", file},
                             {"ns", dir},
                             {"limits", file},
                             {"mounts", file},
                             {"mountinfo", file},
                             {"cgroup", file},
                             {"fd", dir},
                             {"fdinfo", dir},
                             {"cwd", link},
                             {"root", link},
                             {"exe", link},
                             {"attr", dir}});
            if (!thread) node.children.push_back({"task", dir});
            return 0;
        }
        if (leaf == "net") return network_directory(node);
        if (leaf == "ns") return directory(node);
        if (leaf == "environ" || leaf == "mem" || leaf == "io" || leaf == "auxv")
            return contents ? EACCES : 0;
        if (leaf == "wchan") {
            node.data = "0";  // No guest kernel wait symbol is available.
            return 0;
        }
        if (leaf == "attr") return directory(node, {{"current", file}, {"prev", file}});
        // Artlet starts in the app domain and has no exec-time domain transition.
        if (leaf == "attr/current" || leaf == "attr/prev") {
            node.data = policy::domain;
            return 0;
        }
        if (leaf == "fd" || leaf == "fdinfo") {
            directory(node);
            if (contents)
                for (int fd : ids(false)) {
                    if (!descriptor_name(fd).empty())
                        node.children.push_back({std::to_string(fd), leaf == "fd" ? link : file});
                }
            return 0;
        }
        if (leaf.starts_with("fdinfo/")) {
            int fd = number(leaf.substr(7));
            if (fd < 0 || descriptor_name(fd).empty()) return ENOENT;
            auto offset = lseek(fd, 0, SEEK_CUR);
            int flags = fcntl(fd, F_GETFL);
            if (flags < 0) return ENOENT;
            std::ostringstream out;
            out << "pos:\t" << std::max<off_t>(offset, 0) << "\nflags:\t0" << std::oct
                << (flags & O_ACCMODE) << "\n";
            node.data = out.str();
            return 0;
        }
        if (leaf.starts_with("fd/")) {
            int fd = number(leaf.substr(3));
            node.link = fd >= 0 ? descriptor_name(fd) : "";
            return node.link.empty() ? ENOENT : 0;
        }
        const auto& name = device.process;
        auto id = std::to_string(tid);
        std::string comm;
        int nice = 0;
        if (contents && (leaf == "comm" || leaf == "status" || leaf == "stat" || leaf == "sched")) {
            if (!thread || threads::get_thread_name(tid, comm)) comm = name;
            if (leaf == "stat" || leaf == "sched") threads::get_thread_nice(tid, nice);
        }
        auto uid = std::to_string(device.uid);
        if (leaf == "cmdline")
            node.data = name + '\0';
        else if (leaf == "comm")
            node.data = comm + "\n";
        else if (leaf == "cwd")
            node.link = "/data/user/0/" + name.substr(0, name.find(':'));
        else if (leaf == "root")
            node.link = "/";
        else if (leaf == "exe")
            node.link = "/system/bin/artlet";
        else if (leaf == "loginuid")
            node.data = "4294967295";  // Unset audit login UID.
        else if (leaf == "oom_adj" || leaf == "oom_score" || leaf == "oom_score_adj")
            node.data = "0\n";
        else if (leaf == "schedstat")
            node.data = "0 0 0\n";
        else if (leaf == "sched") {
            if (contents)
                node.data = comm + " (" + id + ", #threads: " + std::to_string(ids(true).size()) +
                            ")\n-----------------------------------\npolicy : 0\nprio : " +
                            std::to_string(120 + nice) + "\n";
        } else if (leaf == "maps" || leaf == "smaps" || leaf == "smaps_rollup") {
            using guest::procfs::MapFormat;
            if (contents)
                node.data = guest::procfs::maps(leaf == "maps" ? MapFormat::Maps :
                                                leaf == "smaps" ? MapFormat::Smaps : MapFormat::Rollup);
        } else if (leaf == "limits")
            node.data = resource_limits::describe();
        else if (leaf == "mounts")
            node.data = mounts;
        else if (leaf == "mountinfo")
            node.data = mountinfo;
        else if (leaf == "cgroup")
            node.data = "0::/\n";
        else if (leaf == "status" || leaf == "stat" || leaf == "statm") {
            if (!contents) return 0;
            auto mem = metrics::resident();
            const bool guest_view = source == Source::Native || source == Source::Syscall;
            const int64_t page_bytes = guest_view
                ? static_cast<int64_t>(artlet::guest::procfs::guest_page_size())
                : static_cast<int64_t>(getpagesize());
            auto pages = [page_bytes](int64_t kb) { return std::to_string(kb * 1024 / page_bytes); };
            if (leaf == "statm") {
                node.data = pages(mem.size) + " " + pages(mem.rss) + " " +
                            pages(mem.file + mem.shmem) + " 0 0 0 0\n";
                return 0;
            }
            auto threads = std::to_string(ids(true).size());
            const auto view = session::snapshot();
            if (leaf == "status") {
                auto group = uid + "\t" + uid + "\t" + uid + "\t" + uid + "\n";
                node.data = "Name:\t" + comm + "\nState:\tR (running)\nTgid:\t" + pid + "\nPid:\t" +
                            id + "\nPPid:\t" + std::to_string(view.parent) + "\nUid:\t" + group + "Gid:\t" + group + "Threads:\t" +
                            threads + "\n";
                auto add = [&](const char* key, int64_t kb) {
                    node.data += key + std::to_string(kb) + " kB\n";
                };
                add("VmSize:\t", mem.size);
                add("VmRSS:\t", mem.rss);
                add("RssFile:\t", mem.file);
                add("RssAnon:\t", mem.anon);
                add("RssShmem:\t", mem.shmem);
                add("VmSwap:\t", mem.swap);
                append_affinity(node.data, tid);
            } else {
                node.data = id + " (" + comm + ") R " + std::to_string(view.parent) +
                            " " + std::to_string(view.group) + " " + std::to_string(view.sid) +
                            " " + std::to_string(view.tty) + " " + std::to_string(view.foreground);
                // proc_pid_stat has 52 fields. Unavailable kernel counters stay zero.
                for (int field = 9; field <= 52; ++field) {
                    if (field == 18) node.data += " " + std::to_string(20 + nice);
                    else if (field == 19) node.data += " " + std::to_string(nice);
                    else if (field == 20) node.data += " " + threads;
                    else if (field == 23) node.data += " " + std::to_string(mem.size * 1024);
                    else if (field == 24) node.data += " " + pages(mem.rss);
                    else node.data += " 0";
                }
                node.data += '\n';
            }
        } else
            return ENOENT;
    }
    return 0;
}
}  // namespace artlet::vfs::detail

std::vector<int> artlet::metrics::open_descriptors() {
    return vfs::detail::ids(false);
}
