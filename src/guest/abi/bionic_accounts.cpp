#include "guest/abi/bionic_accounts.hpp"
#include "platform/virtual_files.hpp"

#include <charconv>
#include <iterator>

namespace artlet::guest::process {
namespace {
// Platform AIDs from Android 17 system/core/libcutils/include/private/android_filesystem_config.h.
// Exclude OEM reservations and range markers. App IDs are synthesized per Android user below.
constexpr struct {
    int id;
    std::string_view name;
} platform_ids[] = {
    {0, "root"},
    {1, "daemon"},
    {2, "bin"},
    {3, "sys"},
    {1000, "system"},
    {1001, "radio"},
    {1002, "bluetooth"},
    {1003, "graphics"},
    {1004, "input"},
    {1005, "audio"},
    {1006, "camera"},
    {1007, "log"},
    {1008, "compass"},
    {1009, "mount"},
    {1010, "wifi"},
    {1011, "adb"},
    {1012, "install"},
    {1013, "media"},
    {1014, "dhcp"},
    {1015, "sdcard_rw"},
    {1016, "vpn"},
    {1017, "keystore"},
    {1018, "usb"},
    {1019, "drm"},
    {1020, "mdnsr"},
    {1021, "gps"},
    {1022, "unused1"},
    {1023, "media_rw"},
    {1024, "mtp"},
    {1025, "unused2"},
    {1026, "drmrpc"},
    {1027, "nfc"},
    {1028, "sdcard_r"},
    {1029, "clat"},
    {1030, "loop_radio"},
    {1031, "media_drm"},
    {1032, "package_info"},
    {1033, "sdcard_pics"},
    {1034, "sdcard_av"},
    {1035, "sdcard_all"},
    {1036, "logd"},
    {1037, "shared_relro"},
    {1038, "dbus"},
    {1039, "tlsdate"},
    {1040, "media_ex"},
    {1041, "audioserver"},
    {1042, "metrics_coll"},
    {1043, "metricsd"},
    {1044, "webserv"},
    {1045, "debuggerd"},
    {1046, "media_codec"},
    {1047, "cameraserver"},
    {1048, "firewall"},
    {1049, "trunks"},
    {1050, "nvram"},
    {1051, "dns"},
    {1052, "dns_tether"},
    {1053, "webview_zygote"},
    {1054, "vehicle_network"},
    {1055, "media_audio"},
    {1056, "media_video"},
    {1057, "media_image"},
    {1058, "tombstoned"},
    {1059, "media_obb"},
    {1060, "ese"},
    {1061, "ota_update"},
    {1062, "automotive_evs"},
    {1063, "lowpan"},
    {1064, "hsm"},
    {1066, "statsd"},
    {1067, "incidentd"},
    {1068, "secure_element"},
    {1069, "lmkd"},
    {1070, "llkd"},
    {1071, "iorapd"},
    {1072, "gpu_service"},
    {1073, "network_stack"},
    {1074, "gsid"},
    {1075, "fsverity_cert"},
    {1076, "credstore"},
    {1077, "external_storage"},
    {1078, "ext_data_rw"},
    {1079, "ext_obb_rw"},
    {1080, "context_hub"},
    {1081, "virtualizationservice"},
    {1082, "artd"},
    {1083, "uwb"},
    {1084, "thread_network"},
    {1085, "diced"},
    {1086, "dmesgd"},
    {1087, "jc_weaver"},
    {1088, "jc_strongbox"},
    {1089, "jc_identitycred"},
    {1090, "sdk_sandbox"},
    {1091, "security_log_writer"},
    {1092, "prng_seeder"},
    {1093, "uprobestats"},
    {1094, "cros_ec"},
    {1095, "mmd"},
    {1096, "update_engine_log"},
    {1097, "ap_firmware"},
    {1098, "pmgd"},
    {1099, "sdv_sd_agent"},
    {1100, "sdv_dt_agent"},
    {1101, "sdv_rpc_agent"},
    {1102, "sdv_init_open_dice"},
    {1103, "aoad"},
    {1104, "profcollectd"},
    {2000, "shell"},
    {2001, "cache"},
    {2002, "diag"},
    {3001, "net_bt_admin"},
    {3002, "net_bt"},
    {3003, "inet"},
    {3004, "net_raw"},
    {3005, "net_admin"},
    {3006, "net_bw_stats"},
    {3007, "net_bw_acct"},
    {3009, "readproc"},
    {3010, "wakelock"},
    {3011, "uhid"},
    {3012, "readtracefs"},
    {3013, "virtualmachine"},
    {9997, "everybody"},
    {9998, "misc"},
    {9999, "nobody"},
};

int decimal(std::string_view text) {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) return -1;
    int value;
    auto end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    return ptr == end && ec == std::errc{} && value >= 0 ? value : -1;
}

bool secondary(uint32_t id) {
    switch (id) {
        case 1000:
        case 1001:
        case 1002:
        case 1007:
        case 1027:
        case 1068:
        case 1073:
        case 2000: return true;
        default: return false;
    }
}
}  // namespace

uint32_t app_uid() {
    return vfs::process_uid();
}

int supplementary_groups(int size, void* list) {
    if (size < 0) return -EINVAL;
    if (size) {
        if (!list) return -EFAULT;
        auto gid = app_uid();
        std::memcpy(list, &gid, sizeof(gid));
    }
    return 1;
}

std::string account_name(uint32_t id, bool group) {
    if (id > INT32_MAX) return {};
    unsigned user = id / 100000, app = id % 100000;
    auto prefix = "u" + std::to_string(user) + "_";
    if (app < 10000) {
        if (user && !secondary(app)) return {};
        for (auto [aid, name] : platform_ids)
            if (unsigned(aid) == app) return (user ? prefix : "") + std::string(name);
        return {};
    }
    if (app >= 90000) return prefix + "i" + std::to_string(app - 90000);
    auto index = std::to_string(app % 10000);
    if (app < 20000) return prefix + "a" + index;
    if (!group) return {};
    if (app < 30000) return prefix + "a" + index + "_cache";
    if (app < 40000) return prefix + "a" + index + "_ext";
    if (app < 50000) return prefix + "a" + index + "_ext_cache";
    if (!user && app < 60000) return "all_a" + index;
    return {};
}

int account_id(std::string_view name, bool group) {
    for (auto [id, key] : platform_ids)
        if (name == key) return id;
    if (group && name.starts_with("all_a")) {
        int n = decimal(name.substr(5));
        return n >= 0 && n < 10000 ? 50000 + n : -1;
    }
    auto separator = name.find('_');
    if (!name.starts_with("u") || separator == name.npos) return -1;
    int user = decimal(name.substr(1, separator - 1));
    if (user < 0 || user > INT32_MAX / 100000) return -1;
    auto part = name.substr(separator + 1);
    int base = 0;
    for (auto [id, key] : platform_ids)
        if (part == key && secondary(id)) base = id;
    if (!base) {
        if (part.starts_with("i"))
            base = 90000;
        else if (part.starts_with("a"))
            base = 10000;
        else
            return -1;
        part.remove_prefix(1);
        auto pos = part.find('_');
        if (pos != part.npos) {
            if (!group || base != 10000) return -1;
            auto suffix = part.substr(pos);
            if (suffix == "_cache")
                base = 20000;
            else if (suffix == "_ext")
                base = 30000;
            else if (suffix == "_ext_cache")
                base = 40000;
            else
                return -1;
        }
        int n = decimal(part.substr(0, pos));
        if (n < 0 || n >= 10000) return -1;
        base += n;
    }
    unsigned id = user * 100000u + base;
    return account_name(id, group) == name ? int(id) : -1;
}

int passwd_for_uid(uint32_t uid, Passwd* pwd, char* buf, size_t capacity, Passwd** result) {
    if (!result) return EINVAL;
    *result = nullptr;
    if (!pwd || !buf) return EINVAL;
    auto name = account_name(uid);
    if (name.empty()) return ENOENT;
    const char* home = uid % 100000 >= 10000 ? "/data" : "/";
    constexpr char shell[] = "/bin/sh";
    if (capacity < name.size() + 1 + std::strlen(home) + 1 + sizeof(shell)) return ERANGE;
    auto copy = [&](const char* s) {
        auto* dest = buf;
        size_t n = std::strlen(s) + 1;
        std::memcpy(buf, s, n);
        buf += n;
        return dest;
    };
    *pwd = {copy(name.c_str()), nullptr, uid, uid, nullptr, copy(home), copy(shell)};
    *result = pwd;
    return 0;
}

int group_for_gid(uint32_t gid, Group* group, char* buf, size_t capacity, Group** result) {
    if (!result) return EINVAL;
    *result = nullptr;
    if (!group || !buf) return EINVAL;
    auto name = account_name(gid, true);
    if (name.empty()) return ENOENT;
    // gr_mem and its strings must stay in the caller's possibly unaligned buffer.
    size_t skip = -uintptr_t(buf) % alignof(char*);
    if (capacity < skip + 2 * sizeof(char*) + name.size() + 1) return ERANGE;
    auto** members = reinterpret_cast<char**>(buf + skip);
    char* text = buf + skip + 2 * sizeof(char*);
    std::memcpy(text, name.c_str(), name.size() + 1);
    members[0] = text;
    members[1] = nullptr;
    *group = {text, nullptr, gid, members};
    *result = group;
    return 0;
}

int passwd_for_name(const char* key, Passwd* pw, char* buf, size_t n, Passwd** out) {
    return passwd_for_uid(key ? account_id(key) : -1, pw, buf, n, out);
}

int group_for_name(const char* key, Group* gr, char* buf, size_t n, Group** out) {
    return group_for_gid(key ? account_id(key, true) : -1, gr, buf, n, out);
}

int group_list(const char*, uint32_t gid, uint32_t* groups, int* count) {
    if (!count) return -1;
    int capacity = *count;
    *count = 1;
    if (!groups || capacity < 1) return -1;
    groups[0] = gid;
    return 1;
}

int next_id(bool group, unsigned& cursor) {
    if (cursor < std::size(platform_ids)) return platform_ids[cursor++].id;
    // Bionic iterates synthetic accounts for Android user 0 only.
    unsigned offset = cursor - std::size(platform_ids);
    unsigned ordinary = group ? 50000 : 10000;
    if (offset >= ordinary + 10000) return -1;
    ++cursor;
    return offset < ordinary ? 10000 + offset : 90000 + offset - ordinary;
}
}  // namespace artlet::guest::process
