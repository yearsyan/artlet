#pragma once
#include <algorithm>
#include <array>
#include <string_view>

namespace artlet::shell {
// Sorted for lookup and shared with the guest /system/bin view.
inline constexpr std::array<std::string_view, 64> kBuiltinList = {{"[",
                                                                   "am",
                                                                   "app_process",
                                                                   "app_process32",
                                                                   "app_process64",
                                                                   "cat",
                                                                   "cd",
                                                                   "chmod",
                                                                   "cmd",
                                                                   "cp",
                                                                   "cut",
                                                                   "date",
                                                                   "df",
                                                                   "dumpsys",
                                                                   "echo",
                                                                   "env",
                                                                   "exec",
                                                                   "export",
                                                                   "false",
                                                                   "getenforce",
                                                                   "getprop",
                                                                   "grep",
                                                                   "head",
                                                                   "id",
                                                                   "ifconfig",
                                                                   "input",
                                                                   "ip",
                                                                   "logcat",
                                                                   "ls",
                                                                   "mkdir",
                                                                   "monkey",
                                                                   "mount",
                                                                   "mv",
                                                                   "netstat",
                                                                   "ping",
                                                                   "pm",
                                                                   "printf",
                                                                   "ps",
                                                                   "pwd",
                                                                   "rm",
                                                                   "rmdir",
                                                                   "screencap",
                                                                   "service",
                                                                   "setenforce",
                                                                   "setprop",
                                                                   "settings",
                                                                   "sh",
                                                                   "sleep",
                                                                   "sort",
                                                                   "stat",
                                                                   "svc",
                                                                   "tail",
                                                                   "test",
                                                                   "touch",
                                                                   "toybox",
                                                                   "tr",
                                                                   "true",
                                                                   "uiautomator",
                                                                   "uname",
                                                                   "uniq",
                                                                   "wc",
                                                                   "which",
                                                                   "whoami",
                                                                   "wm"}};
static_assert(std::is_sorted(kBuiltinList.begin(), kBuiltinList.end()));

// These commands are handled only by the shell and have no Android executable.
inline bool has_executable(std::string_view name) {
    return name != "cd" && name != "exec" && name != "export" &&
           std::binary_search(kBuiltinList.begin(), kBuiltinList.end(), name);
}
}  // namespace artlet::shell
