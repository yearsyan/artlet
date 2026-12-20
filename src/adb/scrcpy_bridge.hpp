#pragma once

#include <string>
#include <vector>

#include "shell/shell_context.hpp"

namespace artlet::adb {

class AdbDeviceServer;

// Runs an in-process, zero-Java-daemon scrcpy 2.x/3.x protocol session when
// `app_process / com.genymobile.scrcpy.Server ...` is invoked via adb shell.
// Strictly lazy: zero overhead unless a scrcpy client connects.
int run_scrcpy_server_session(AdbDeviceServer& adb_server,
                              const shell::ShellEnvConfig& env_config,
                              const std::vector<std::string>& argv,
                              const shell::ShellStreams& streams);

}  // namespace artlet::adb
