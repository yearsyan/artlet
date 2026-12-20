#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace artlet::runtime {
class IRuntimeBackend;
}

namespace artlet::shell {

enum class CallerRole : uint8_t {
    App = 0,       // In-app Runtime.exec / ProcessBuilder / NDK popen / system (AID_APP_START+)
    AdbShell = 1,  // External adb shell / adb sync (AID_SHELL, uid 2000)
    Root = 2,      // Explicit debug root override (uid 0, off by default)
};

enum ShellCap : uint32_t {
    kCapNone = 0u,
    kCapBasicInfo = 1u << 0,     // id, uname, echo, public getprop, text filters
    kCapAppFs = 1u << 1,         // App sandbox data + /sdcard + read-only /system & /proc
    kCapTmpFs = 1u << 2,         // /data/local/tmp read/write (adb shell)
    kCapAllProps = 1u << 3,      // Full getprop + setprop
    kCapUiControl = 1u << 4,     // input, screencap, uiautomator, wm
    kCapDeviceAdmin = 1u << 5,   // am, pm admin, dumpsys, svc, settings
    kCapOwnLogs = 1u << 6,       // logcat scoped to own process
    kCapAllLogs = 1u << 7,       // global logcat + logcat -c
    kCapNetworkProbe = 1u << 8,  // ping (obeying simulated network state)
};

inline constexpr uint32_t kAppDefaultCaps =
    kCapBasicInfo | kCapAppFs | kCapOwnLogs | kCapNetworkProbe;

inline constexpr uint32_t kAdbShellCaps =
    kCapBasicInfo | kCapAppFs | kCapTmpFs | kCapAllProps | kCapUiControl |
    kCapDeviceAdmin | kCapOwnLogs | kCapAllLogs | kCapNetworkProbe;

inline constexpr uint32_t kRootCaps = 0xFFFFFFFFu;

struct CallerIdentity {
    CallerRole role = CallerRole::App;
    uint32_t uid = 10000;
    uint32_t gid = 10000;
    uint32_t caps = kAppDefaultCaps;
    std::string user_name = "u0_a0";
    std::string package_name;

    bool has_cap(uint32_t cap) const { return (caps & cap) == cap; }

    const char* role_tag() const {
        switch (role) {
            case CallerRole::App: return "app";
            case CallerRole::AdbShell: return "adb";
            case CallerRole::Root: return "root";
        }
        return "app";
    }

    static CallerIdentity adb_shell(std::string pkg = {}) {
        CallerIdentity id;
        id.role = CallerRole::AdbShell;
        id.uid = 2000;
        id.gid = 2000;
        id.caps = kAdbShellCaps;
        id.user_name = "shell";
        id.package_name = std::move(pkg);
        return id;
    }

    static CallerIdentity app(uint32_t logical_uid, std::string pkg = {}) {
        CallerIdentity id;
        id.role = CallerRole::App;
        id.uid = logical_uid >= 10000u ? logical_uid : 10000u;
        id.gid = id.uid;
        id.caps = kAppDefaultCaps;
        id.user_name = "u0_a" + std::to_string(id.uid - 10000u);
        id.package_name = std::move(pkg);
        return id;
    }
};

struct ShellStreams;

struct ShellEnvConfig {
    std::filesystem::path data_dir;
    std::filesystem::path runtime_pack_dir;
    std::filesystem::path packages_dir;
    std::string package_name;
    uint32_t logical_uid = 10000;
    runtime::IRuntimeBackend* backend = nullptr;
    std::function<void()> on_stop_requested;
    // Optional lazy hook installed by AdbDeviceServer for intercepting scrcpy.Server.
    std::function<int(const std::vector<std::string>&, const ShellStreams&)> scrcpy_handler;
};

struct ShellStreams {
    std::string stdin_data;
    std::function<void(const char*, size_t)> write_stdout;
    std::function<void(const char*, size_t)> write_stderr;
    std::atomic<bool>* cancelled = nullptr;

    void out(const std::string& s) const {
        if (write_stdout && !s.empty()) write_stdout(s.data(), s.size());
    }
    void out_bytes(const void* data, size_t len) const {
        if (write_stdout && data && len > 0) {
            write_stdout(static_cast<const char*>(data), len);
        }
    }
    void err(const std::string& s) const {
        if (write_stderr && !s.empty()) write_stderr(s.data(), s.size());
    }
    bool is_cancelled() const {
        return cancelled && cancelled->load(std::memory_order_acquire);
    }
};

struct ShellSessionState {
    std::string cwd = "/";
    int last_exit_code = 0;
    std::unordered_map<std::string, std::string> env;
};

}  // namespace artlet::shell
