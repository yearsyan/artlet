#include "platform/file_policy.hpp"
#include "platform/virtual_files.hpp"

#include <algorithm>
#include <filesystem>
#include <unistd.h>

namespace artlet::vfs::policy {
namespace {
bool under(std::string_view path, std::string_view prefix) {
    return path.starts_with(prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/');
}
}  // namespace

// This policy belongs to the Artlet guest. It never changes a host label or
// the host's security configuration. Unknown classes and permissions are denied.
std::string_view label(std::string_view path) {
    // Some Android directories permit traversal and getattr, but not enumeration.
    if (path == "/system/bin" || path == "/vendor/bin") return "u:object_r:system_bin_dir:s0";
    if (path == "/sys/kernel/debug") return "u:object_r:debugfs:s0";
    if (under(path, "/sys/fs/selinux")) return "u:object_r:selinuxfs:s0";
    if (under(path, "/sys/devices/system/cpu")) return "u:object_r:sysfs_devices_system_cpu:s0";
    if (under(path, "/sys/bus/usb/devices")) return "u:object_r:sysfs_usb:s0";
    if (path.starts_with("/sys/class/net/") || path.starts_with("/sys/devices/virtual/net/"))
        return "u:object_r:sysfs_net:s0";
    if (path.starts_with("/sys/class/thermal/") ||
        (path.starts_with("/sys/class/power_supply/") && path != "/sys/class/power_supply/battery") ||
        path.starts_with("/sys/fs/cgroup/") || path.starts_with("/sys/fs/f2fs/") ||
        path.starts_with("/sys/fs/ext4/") || path == "/sys/devices/soc0/soc_id" ||
        path == "/sys/devices/soc0/machine")
        return "u:object_r:sysfs_restricted:s0";
    if (under(path, "/sys")) return "u:object_r:sysfs:s0";
    if (path == "/proc/meminfo") return "u:object_r:proc_meminfo:s0";
    if (path == "/proc/cpuinfo") return "u:object_r:proc_cpuinfo:s0";
    if (under(path, "/proc")) {
        auto rest = path.substr(std::min(path.size(), size_t(6)));
        auto pid = rest.substr(0, rest.find('/'));
        if (!pid.empty() && pid.find_first_not_of("0123456789") == pid.npos &&
            pid != std::to_string(getpid()))
            return "u:object_r:proc_other:s0";
        if (auto net = path.rfind("/net/"); net != path.npos) {
            for (auto table : restricted_net_tables)
                if (path.substr(net + 5) == table) return "u:object_r:proc_net:s0";
        }
        if (rest.ends_with("/mem") || rest.ends_with("/environ") || rest.ends_with("/io") ||
            rest.ends_with("/auxv") || rest.ends_with("/ns"))
            return "u:object_r:proc_sensitive:s0";
        if (rest.ends_with("/pagemap") || rest == "kcore" || rest == "kallsyms" ||
            rest == "iomem" || rest == "misc" || rest == "stat" || rest == "filesystems" ||
            rest == "devices" || rest == "interrupts" || rest == "modules" || rest == "diskstats" ||
            rest == "sys/vm/overcommit_memory" ||
            rest == "loadavg" || rest == "uptime" || rest == "version" ||
            rest == "sys/kernel/hostname" || rest == "sys/kernel/ostype" ||
            rest == "sys/kernel/osrelease")
            return "u:object_r:proc_restricted:s0";
        return "u:object_r:proc:s0";
    }
    if (path == "/" || under(path, "/apex") || under(path, "/odm") || under(path, "/product") ||
        under(path, "/system_ext") || under(path, "/vendor") || under(path, "/etc"))
        return "u:object_r:system_file:s0";
    if (under(path, "/system")) return "u:object_r:system_file:s0";
    if (under(path, "/data/app")) return "u:object_r:apk_data_file:s0";
    if (under(path, "/storage") || under(path, "/sdcard") || under(path, "/mnt/sdcard") ||
        under(path, "/data/user_de") || under(path, "/data/user") || under(path, "/data/data"))
        return "u:object_r:app_data_file:s0";
    return {};
}

bool allows(std::string_view subject,
            std::string_view target,
            std::string_view cls,
            std::string_view permission) {
    if (subject != domain) return false;
    if (cls == "process") return target == domain && permission == "getattr";
    if (cls != "dir" && cls != "file" && cls != "lnk_file") return false;
    if (target == "u:object_r:system_bin_dir:s0" || target == "u:object_r:sysfs:s0" ||
        target == "u:object_r:debugfs:s0" || target == "u:object_r:selinuxfs:s0" ||
        target == "u:object_r:proc_sensitive:s0")
        return permission == "getattr" || (cls == "dir" && permission == "search");
    bool data = target == "u:object_r:app_data_file:s0";
    if (!data && target != "u:object_r:system_file:s0" && target != "u:object_r:apk_data_file:s0" &&
        target != "u:object_r:proc:s0" && target != "u:object_r:proc_cpuinfo:s0" &&
        target != "u:object_r:proc_meminfo:s0" && target != "u:object_r:sysfs_devices_system_cpu:s0" &&
        target != "u:object_r:sysfs_usb:s0")
        return false;
    if (permission == "getattr" || permission == "open" || permission == "read") return true;
    if (cls == "dir" && permission == "search") return true;
    return data && (permission == "write" || permission == "append" || permission == "create" ||
                    permission == "unlink" || permission == "setattr");
}
}  // namespace artlet::vfs::policy
