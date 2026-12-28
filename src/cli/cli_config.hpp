#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "graphics/debug_overlay.hpp"
#include "runtime/runtime_pack.hpp"

namespace artlet::cli {

using EnvGetter = std::function<std::optional<std::string>(const char*)>;

struct BuildInfo {
    std::string version = "0.1.21";
    bool sdl_enabled = false;
    bool arm64_translation = false;
    bool hw_video = false;
    bool audio_decoding = false;
};

struct RuntimePackResolution {
    bool ok = false;
    bool found = false;
    std::filesystem::path path;
    std::string source;  // "cli", "env", "bundled", or ""
    runtime::RuntimePackManifest manifest;
    std::vector<std::string> searched;
    std::string error;
};

struct WebViewPluginsResolution {
    bool ok = true;
    bool found = false;
    std::filesystem::path path;
    std::string source;  // "cli", "env", "bundled", "bundled-parent", or ""
    std::string error;
};

struct RunCliOptions {
    bool show_help = false;
    bool show_version = false;

    std::string apk_path;
    std::string packages_dir;
    std::string entry_class;
    std::filesystem::path data_dir;
    std::string data_dir_source;  // "cli", "env", "ephemeral", "auto"
    bool ephemeral = false;

    std::string runtime_pack_cli;
    std::string runtime_pack_dir;
    std::string runtime_pack_source;  // "cli", "env", "bundled"

    uint32_t width = 1080;
    uint32_t height = 2400;
    uint32_t dpi = 420;
    uint32_t logical_uid = 10000;
    std::string clock_choice = "realtime";
    std::string renderer_choice = "auto";
    std::string compat_mode = "trace";
    std::string webview_choice = "auto";
    std::string webview_plugins;
    std::string webview_plugins_source;
    std::string window_mode_choice;
    std::string adb_port_choice;
    std::string device_config;
    std::string audio_choice;
    std::string hw_video_choice;
    std::string camera_rtmp_choice = "off";
    std::string camera_port_choice = "1935";
    std::string camera_fit_choice = "cover";
    std::string camera_rotation_choice = "auto";
    uint32_t refresh_hz_override = 0;
    uint32_t max_fps_cap = 0;
    bool headless = false;
    bool vsync_diag = false;
    bool compat_4k_pages = false;
    gfx::DebugOverlayMode debug_info = gfx::DebugOverlayMode::Off;
    bool virtual_status_bar = false;
    bool virtual_nav_bar = false;
    std::optional<int> status_bar_dp;
    std::optional<int> nav_bar_dp;
    // nullopt = auto (clamp(host_ram / 2, 1 GiB, 4 GiB)); 0 = disabled; >0 = hard limit in bytes.
    std::optional<uint64_t> max_memory_bytes;
};

// Default environment lookup wrapping std::getenv.
std::optional<std::string> process_env_get(const char* name);

// Safe numeric and shorthand parsers (no uncaught exceptions).
bool parse_uint32(std::string_view text, uint32_t* out, uint32_t min_val, uint32_t max_val);
bool parse_int(std::string_view text, int* out, int min_val, int max_val);
bool parse_size_wxh(std::string_view text, uint32_t* out_w, uint32_t* out_h);
bool parse_bool_flag(std::string_view text, bool* out);
bool parse_memory_limit(std::string_view text, std::optional<uint64_t>* out_bytes);

// Host ABI label matching Runtime Pack manifest conventions.
std::string host_abi_tag();

// Strict 3-tier Runtime Pack resolution:
//   1. cli_path (--runtime-pack)   [fail-fast if invalid]
//   2. ARTLET_RUNTIME_PACK         [fail-fast if invalid]
//   3. <exe_dir>/runtime           [bundled adjacent directory]
RuntimePackResolution resolve_runtime_pack(const std::string& cli_path,
                                           const std::filesystem::path& exe_dir,
                                           const EnvGetter& env = process_env_get);

// Optional variant for commands like `artlet prepare`: explicit CLI/env or an existing
// bundled `<exe_dir>/runtime/manifest.json` must validate cleanly; complete absence is OK.
RuntimePackResolution resolve_optional_runtime_pack(const std::string& cli_path,
                                                    const std::filesystem::path& exe_dir,
                                                    const EnvGetter& env = process_env_get);

// WebView plugins directory resolution:
//   1. cli_path (--webview-plugins) [fail-fast if missing]
//   2. ARTLET_WEBVIEW_PLUGINS       [fail-fast if missing]
//   3. <exe_dir>/plugins            [bundled adjacent]
//   4. <exe_dir>/../plugins         [legacy build/install layout]
WebViewPluginsResolution resolve_webview_plugins(const std::string& cli_path,
                                                 const std::filesystem::path& exe_dir,
                                                 const EnvGetter& env = process_env_get);

// Persistent state & per-APK default data directory helpers.
std::filesystem::path default_state_root(const EnvGetter& env = process_env_get);
std::filesystem::path default_apps_root(const EnvGetter& env = process_env_get);
std::filesystem::path derive_default_data_dir(const std::filesystem::path& apk_path,
                                              const EnvGetter& env = process_env_get);
bool create_ephemeral_data_dir(std::filesystem::path* out_dir, std::string* error);

// Resolve `--data-dir` for `artlet ctl`:
//   1. cli_data_dir (--data-dir)
//   2. ARTLET_DATA_DIR
//   3. Auto-discover a single live artlet.sock under default_apps_root().
bool resolve_ctl_data_dir(const std::filesystem::path& cli_data_dir,
                          std::filesystem::path* out_dir,
                          std::string* error,
                          const EnvGetter& env = process_env_get);

// Parse run arguments and apply CLI > Env > Auto > Default precedence.
// Does NOT mutate process environment; callers apply env exports explicitly.
bool parse_run_args(int argc,
                    const char* const* argv,
                    RunCliOptions* out_opts,
                    std::string* error,
                    const EnvGetter& env = process_env_get,
                    const std::filesystem::path& exe_dir = {});

std::string format_version_string(const BuildInfo& info);
void print_usage(std::ostream& out);
int run_doctor(int argc, char** argv, const BuildInfo& info);

}  // namespace artlet::cli
