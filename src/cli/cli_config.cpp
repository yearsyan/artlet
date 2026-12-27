#include "cli/cli_config.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "artlet/runtime_api.h"
#include "graphics/vulkan_capabilities.hpp"
#include "platform/pal.hpp"

namespace artlet::cli {
namespace {

namespace fs = std::filesystem;

std::string to_lower_ascii(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

uint64_t fnv1a_64(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string sanitize_stem(std::string_view raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 40));
    for (unsigned char c : raw) {
        if (out.size() >= 40) break;
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else if (out.empty() || out.back() != '_') {
            out.push_back('_');
        }
    }
    while (!out.empty() && (out.front() == '.' || out.front() == '_')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '.' || out.back() == '_')) out.pop_back();
    if (out.empty()) out = "app";
    return out;
}

bool is_live_unix_socket(const fs::path& sock_path) {
    std::string s = sock_path.string();
    sockaddr_un addr{};
    if (s.empty() || s.size() >= sizeof(addr.sun_path)) return false;
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, s.c_str(), s.size() + 1);
    bool alive = (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    ::close(fd);
    return alive;
}

bool is_valid_webview_choice(std::string_view choice) {
    if (choice.empty() || choice.size() > 64) return false;
    if (choice.front() == '-' || choice.front() == '_') return false;
    for (unsigned char c : choice) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<std::string> process_env_get(const char* name) {
    if (!name || !*name) return std::nullopt;
    const char* val = std::getenv(name);
    if (!val || !*val) return std::nullopt;
    return std::string(val);
}

bool parse_uint32(std::string_view text, uint32_t* out, uint32_t min_val, uint32_t max_val) {
    if (!out || text.empty()) return false;
    unsigned long long parsed = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) return false;
    if (parsed < min_val || parsed > max_val) return false;
    *out = static_cast<uint32_t>(parsed);
    return true;
}

bool parse_int(std::string_view text, int* out, int min_val, int max_val) {
    if (!out || text.empty()) return false;
    long long parsed = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) return false;
    if (parsed < min_val || parsed > max_val) return false;
    *out = static_cast<int>(parsed);
    return true;
}

bool parse_size_wxh(std::string_view text, uint32_t* out_w, uint32_t* out_h) {
    if (!out_w || !out_h) return false;
    size_t sep = text.find('x');
    if (sep == std::string_view::npos) sep = text.find('X');
    if (sep == std::string_view::npos || sep == 0 || sep + 1 >= text.size()) return false;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!parse_uint32(text.substr(0, sep), &w, 240u, 4096u)) return false;
    if (!parse_uint32(text.substr(sep + 1), &h, 240u, 4096u)) return false;
    *out_w = w;
    *out_h = h;
    return true;
}

bool parse_bool_flag(std::string_view text, bool* out) {
    if (!out) return false;
    std::string low = to_lower_ascii(text);
    if (low == "1" || low == "true" || low == "yes" || low == "on") {
        *out = true;
        return true;
    }
    if (low == "0" || low == "false" || low == "no" || low == "off") {
        *out = false;
        return true;
    }
    return false;
}

bool parse_memory_limit(std::string_view text, std::optional<uint64_t>* out_bytes) {
    if (!out_bytes || text.empty()) return false;
    std::string low = to_lower_ascii(text);
    if (low == "auto") {
        *out_bytes = std::nullopt;
        return true;
    }
    if (low == "0" || low == "off" || low == "none" || low == "unlimited") {
        *out_bytes = uint64_t{0};
        return true;
    }
    size_t digits = 0;
    while (digits < low.size() && std::isdigit(static_cast<unsigned char>(low[digits]))) {
        ++digits;
    }
    if (digits == 0 || digits == low.size()) return false;
    uint64_t value = 0;
    auto res = std::from_chars(low.data(), low.data() + digits, value);
    if (res.ec != std::errc{} || res.ptr != low.data() + digits || value == 0) return false;

    std::string_view unit(low.data() + digits, low.size() - digits);
    uint64_t mult = 0;
    if (unit == "k" || unit == "kb" || unit == "kib") {
        mult = 1024ull;
    } else if (unit == "m" || unit == "mb" || unit == "mib") {
        mult = 1024ull * 1024ull;
    } else if (unit == "g" || unit == "gb" || unit == "gib") {
        mult = 1024ull * 1024ull * 1024ull;
    } else {
        return false;
    }
    constexpr uint64_t kMinBytes = 64ull * 1024ull * 1024ull;               // 64 MiB
    constexpr uint64_t kMaxBytes = 1024ull * 1024ull * 1024ull * 1024ull;   // 1 TiB
    if (value > kMaxBytes / mult) return false;
    const uint64_t bytes = value * mult;
    if (bytes < kMinBytes) return false;
    *out_bytes = bytes;
    return true;
}

std::string host_abi_tag() {
#if defined(__APPLE__)
    return "darwin-arm64";
#elif defined(__aarch64__)
    return "linux-arm64";
#elif defined(__x86_64__)
    return "linux-x86_64";
#else
    return "linux-unknown";
#endif
}

RuntimePackResolution resolve_runtime_pack(const std::string& cli_path,
                                           const fs::path& exe_dir,
                                           const EnvGetter& env) {
    RuntimePackResolution res;

    auto try_explicit = [&](const std::string& raw, const char* source, const char* label) {
        fs::path candidate(raw);
        std::string err;
        if (runtime::load_runtime_pack_manifest(candidate, &res.manifest, &err)) {
            res.ok = true;
            res.found = true;
            res.path = res.manifest.root_dir;
            res.source = source;
            res.searched.push_back(std::string(label) + ": " + res.path.string() + " (ok)");
            return;
        }
        res.ok = false;
        res.found = false;
        res.source = source;
        res.searched.push_back(std::string(label) + ": " + candidate.string() + " (" + err + ")");
        res.error = "Invalid Runtime Pack from " + std::string(label) + " (" + candidate.string() +
                    "): " + err;
    };

    // 1. Explicit CLI --runtime-pack (strict fail-fast, never silently fall back).
    if (!cli_path.empty()) {
        try_explicit(cli_path, "cli", "--runtime-pack");
        return res;
    }

    // 2. Explicit env ARTLET_RUNTIME_PACK (strict fail-fast, never silently fall back).
    if (auto env_pack = env("ARTLET_RUNTIME_PACK"); env_pack && !env_pack->empty()) {
        try_explicit(*env_pack, "env", "ARTLET_RUNTIME_PACK");
        return res;
    }

    // 3. Bundled adjacent directory: <exe_dir>/runtime
    if (!exe_dir.empty()) {
        fs::path bundled = exe_dir / "runtime";
        std::string err;
        if (runtime::load_runtime_pack_manifest(bundled, &res.manifest, &err)) {
            res.ok = true;
            res.found = true;
            res.path = res.manifest.root_dir;
            res.source = "bundled";
            res.searched.push_back("bundled: " + res.path.string() + " (ok)");
            return res;
        }
        std::error_code ec;
        bool dir_exists = fs::exists(bundled, ec);
        std::string detail = dir_exists ? err : "not found";
        res.searched.push_back("bundled: " + bundled.string() + " (" + detail + ")");
        std::ostringstream msg;
        msg << "Runtime Pack not found (host ABI: " << host_abi_tag()
            << ", runtime API v" << ARTLET_RUNTIME_API_VERSION << ").\n"
            << "  Checked: " << bundled.string() << " (" << detail << ")\n"
            << "  Hint: place the Runtime Pack at " << bundled.string()
            << ", pass --runtime-pack <dir>, or set ARTLET_RUNTIME_PACK=<dir>.";
        res.error = msg.str();
        return res;
    }

    res.error = "Runtime Pack not found: pass --runtime-pack <dir> or set ARTLET_RUNTIME_PACK=<dir>.";
    return res;
}

RuntimePackResolution resolve_optional_runtime_pack(const std::string& cli_path,
                                                    const fs::path& exe_dir,
                                                    const EnvGetter& env) {
    if (!cli_path.empty()) {
        return resolve_runtime_pack(cli_path, exe_dir, env);
    }
    if (auto env_pack = env("ARTLET_RUNTIME_PACK"); env_pack && !env_pack->empty()) {
        return resolve_runtime_pack("", exe_dir, env);
    }
    if (!exe_dir.empty()) {
        std::error_code ec;
        fs::path bundled = exe_dir / "runtime";
        if (fs::exists(bundled / "manifest.json", ec)) {
            return resolve_runtime_pack("", exe_dir, env);
        }
    }
    RuntimePackResolution none;
    none.ok = true;
    none.found = false;
    return none;
}

WebViewPluginsResolution resolve_webview_plugins(const std::string& cli_path,
                                                 const fs::path& exe_dir,
                                                 const EnvGetter& env) {
    WebViewPluginsResolution res;
    auto check_explicit = [&](const std::string& raw, const char* source, const char* label) {
        std::error_code ec;
        fs::path dir = fs::canonical(raw, ec);
        if (ec || !fs::is_directory(dir, ec)) {
            res.ok = false;
            res.found = false;
            res.source = source;
            res.error = std::string(label) + " requires an existing directory: " + raw;
            return;
        }
        res.ok = true;
        res.found = true;
        res.path = dir;
        res.source = source;
    };

    if (!cli_path.empty()) {
        check_explicit(cli_path, "cli", "--webview-plugins");
        return res;
    }
    if (auto env_dir = env("ARTLET_WEBVIEW_PLUGINS"); env_dir && !env_dir->empty()) {
        check_explicit(*env_dir, "env", "ARTLET_WEBVIEW_PLUGINS");
        return res;
    }
    if (!exe_dir.empty()) {
        std::error_code ec;
        fs::path adjacent = exe_dir / "plugins";
        if (fs::is_directory(adjacent, ec)) {
            res.found = true;
            res.path = fs::weakly_canonical(adjacent, ec);
            res.source = "bundled";
            return res;
        }
        fs::path parent = exe_dir.parent_path() / "plugins";
        if (fs::is_directory(parent, ec)) {
            res.found = true;
            res.path = fs::weakly_canonical(parent, ec);
            res.source = "bundled-parent";
            return res;
        }
    }
    return res;
}

fs::path default_state_root(const EnvGetter& env) {
    if (auto xdg = env("XDG_DATA_HOME"); xdg && !xdg->empty()) {
        fs::path p(*xdg);
        if (p.is_absolute()) return p / "artlet";
    }
    if (auto home = env("HOME"); home && !home->empty()) {
        fs::path p(*home);
        if (p.is_absolute()) return p / ".local" / "share" / "artlet";
    }
    return {};
}

fs::path default_apps_root(const EnvGetter& env) {
    fs::path root = default_state_root(env);
    return root.empty() ? fs::path{} : (root / "apps");
}

fs::path derive_default_data_dir(const fs::path& apk_path, const EnvGetter& env) {
    fs::path apps = default_apps_root(env);
    if (apps.empty()) return {};
    std::error_code ec;
    fs::path key_path = fs::canonical(apk_path, ec);
    if (ec) key_path = fs::absolute(apk_path, ec).lexically_normal();
    std::string stem = sanitize_stem(apk_path.stem().string());
    uint64_t hash = fnv1a_64(key_path.string());
    std::ostringstream oss;
    oss << stem << '-' << std::hex << std::setw(12) << std::setfill('0')
        << (hash & 0x0000FFFFFFFFFFFFULL);
    return apps / oss.str();
}

bool create_ephemeral_data_dir(fs::path* out_dir, std::string* error) {
    if (!out_dir) return false;
    std::error_code ec;
    fs::path base = fs::temp_directory_path(ec);
    if (ec || base.empty()) base = "/tmp";
    std::string tmpl = (base / "artlet-ephemeral-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!::mkdtemp(buf.data())) {
        if (error) {
            *error = std::string("failed to create ephemeral data dir: ") + std::strerror(errno);
        }
        return false;
    }
    *out_dir = fs::path(buf.data());
    return true;
}

bool resolve_ctl_data_dir(const fs::path& cli_data_dir,
                          fs::path* out_dir,
                          std::string* error,
                          const EnvGetter& env) {
    if (!out_dir) return false;
    if (!cli_data_dir.empty()) {
        *out_dir = cli_data_dir;
        return true;
    }
    if (auto env_dir = env("ARTLET_DATA_DIR"); env_dir && !env_dir->empty()) {
        *out_dir = fs::path(*env_dir);
        return true;
    }

    fs::path apps = default_apps_root(env);
    std::vector<fs::path> live;
    if (!apps.empty()) {
        std::error_code ec;
        if (fs::is_directory(apps, ec)) {
            for (const auto& entry : fs::directory_iterator(apps, ec)) {
                if (ec) break;
                if (!entry.is_directory(ec)) continue;
                fs::path sock = entry.path() / "artlet.sock";
                if (fs::exists(sock, ec) && is_live_unix_socket(sock)) {
                    live.push_back(entry.path());
                }
            }
        }
    }
    std::sort(live.begin(), live.end());
    if (live.size() == 1) {
        *out_dir = live.front();
        return true;
    }
    if (live.size() > 1) {
        std::ostringstream oss;
        oss << "multiple running Artlet instances found; specify --data-dir <dir> or ARTLET_DATA_DIR:\n";
        for (const auto& p : live) {
            oss << "  - " << p.string() << "\n";
        }
        if (error) *error = oss.str();
        return false;
    }
    if (error) {
        *error = "`artlet ctl` requires --data-dir <dir> (or env ARTLET_DATA_DIR, or a single running default instance).";
    }
    return false;
}

bool parse_run_args(int argc,
                    const char* const* argv,
                    RunCliOptions* out_opts,
                    std::string* error,
                    const EnvGetter& env,
                    const fs::path& exe_dir) {
    if (!out_opts) return false;
    RunCliOptions opts;

    auto fail = [&](std::string msg) {
        if (error) *error = std::move(msg);
        return false;
    };

    // Seed defaults from environment variables (CLI flags override below).
    if (auto v = env("ARTLET_RENDERER")) opts.renderer_choice = *v;
    if (auto v = env("ARTLET_WEBVIEW")) opts.webview_choice = *v;
    if (auto v = env("ARTLET_PACKAGES_DIR")) opts.packages_dir = *v;
    if (auto v = env("ARTLET_ADB_PORT")) opts.adb_port_choice = *v;
    if (auto v = env("ARTLET_DEVICE_CONFIG")) opts.device_config = *v;
    if (auto v = env("ARTLET_AUDIO")) opts.audio_choice = *v;
    if (auto v = env("ARTLET_HW_VIDEO")) opts.hw_video_choice = *v;
    if (auto v = env("ARTLET_CAMERA_RTMP")) opts.camera_rtmp_choice = to_lower_ascii(*v);
    if (auto v = env("ARTLET_CAMERA_PORT")) opts.camera_port_choice = to_lower_ascii(*v);
    if (auto v = env("ARTLET_CAMERA_FIT")) opts.camera_fit_choice = to_lower_ascii(*v);
    if (auto v = env("ARTLET_CAMERA_ROTATION")) opts.camera_rotation_choice = to_lower_ascii(*v);
    if (auto v = env("ARTLET_HEADLESS")) {
        bool b = false;
        if (!parse_bool_flag(*v, &b)) {
            return fail("invalid ARTLET_HEADLESS value '" + *v + "' (expected 0/1/true/false).");
        }
        opts.headless = b;
    }
    if (auto v = env("ARTLET_VSYNC_DIAG")) {
        bool b = false;
        if (!parse_bool_flag(*v, &b)) {
            return fail("invalid ARTLET_VSYNC_DIAG value '" + *v + "' (expected 0/1/true/false).");
        }
        opts.vsync_diag = b;
    }
    if (auto v = env("ARTLET_COMPAT_4K_PAGES")) {
        bool b = false;
        if (!parse_bool_flag(*v, &b)) {
            return fail("invalid ARTLET_COMPAT_4K_PAGES value '" + *v +
                        "' (expected 0/1/true/false).");
        }
        opts.compat_4k_pages = b;
    }
    if (auto v = env("ARTLET_DEBUG_INFO")) {
        if (!gfx::parse_debug_overlay_mode(*v, &opts.debug_info)) {
            return fail("invalid ARTLET_DEBUG_INFO value '" + *v +
                        "' (expected compact, full, or off).");
        }
    }
    if (auto v = env("ARTLET_VIRTUAL_STATUS_BAR")) {
        bool b = false;
        if (parse_bool_flag(*v, &b)) opts.virtual_status_bar = b;
    }
    if (auto v = env("ARTLET_VIRTUAL_NAV_BAR")) {
        bool b = false;
        if (parse_bool_flag(*v, &b)) opts.virtual_nav_bar = b;
    }
    if (auto v = env("ARTLET_STATUS_BAR_DP")) {
        int dp = 0;
        if (!parse_int(*v, &dp, 0, 200)) {
            return fail("invalid ARTLET_STATUS_BAR_DP value '" + *v + "' (expected 0..200).");
        }
        opts.status_bar_dp = dp;
    }
    if (auto v = env("ARTLET_NAV_BAR_DP")) {
        int dp = 0;
        if (!parse_int(*v, &dp, 0, 200)) {
            return fail("invalid ARTLET_NAV_BAR_DP value '" + *v + "' (expected 0..200).");
        }
        opts.nav_bar_dp = dp;
    }
    if (auto v = env("ARTLET_MAX_MEMORY")) {
        if (!parse_memory_limit(*v, &opts.max_memory_bytes)) {
            return fail("invalid ARTLET_MAX_MEMORY value '" + *v +
                        "' (expected auto, off, or a size >= 64M like 512M or 4G).");
        }
    }

    std::string cli_data_dir;
    std::string cli_webview_plugins;

    for (int i = 1; i < argc; ++i) {
        std::string raw = argv[i];
        std::string arg = raw;
        std::string val;
        bool has_inline_val = false;
        if (arg.rfind("--", 0) == 0) {
            size_t eq = arg.find('=');
            if (eq != std::string::npos) {
                val = arg.substr(eq + 1);
                arg = arg.substr(0, eq);
                has_inline_val = true;
            }
        }
        auto take_val = [&](std::string& dst, const char* flag_name) -> bool {
            if (has_inline_val) {
                dst = val;
                return true;
            }
            if (i + 1 < argc) {
                dst = argv[++i];
                return true;
            }
            if (error) *error = std::string(flag_name) + " requires a value.";
            return false;
        };

        std::string tmp;
        if (arg == "-h" || arg == "--help") {
            opts.show_help = true;
            *out_opts = std::move(opts);
            return true;
        } else if (arg == "-V" || arg == "--version") {
            opts.show_version = true;
            *out_opts = std::move(opts);
            return true;
        } else if (arg == "--apk") {
            if (!take_val(tmp, "--apk") || tmp.empty()) return fail("--apk requires a file path.");
            if (!opts.apk_path.empty()) return fail("multiple APK paths specified.");
            opts.apk_path = std::move(tmp);
        } else if (arg == "--entry") {
            if (!take_val(opts.entry_class, "--entry")) return false;
        } else if (arg == "--data-dir") {
            if (!take_val(cli_data_dir, "--data-dir") || cli_data_dir.empty()) {
                return fail("--data-dir requires a directory path.");
            }
        } else if (arg == "--ephemeral") {
            opts.ephemeral = true;
        } else if (arg == "--runtime-pack") {
            if (!take_val(opts.runtime_pack_cli, "--runtime-pack") || opts.runtime_pack_cli.empty()) {
                return fail("--runtime-pack requires a directory path.");
            }
        } else if (arg == "--packages-dir") {
            if (!take_val(opts.packages_dir, "--packages-dir") || opts.packages_dir.empty()) {
                return fail("--packages-dir requires a directory.");
            }
        } else if (arg == "--width") {
            if (!take_val(tmp, "--width")) return false;
            if (!parse_uint32(tmp, &opts.width, 240u, 4096u)) {
                return fail("--width must be an integer between 240 and 4096.");
            }
        } else if (arg == "--height") {
            if (!take_val(tmp, "--height")) return false;
            if (!parse_uint32(tmp, &opts.height, 240u, 4096u)) {
                return fail("--height must be an integer between 240 and 4096.");
            }
        } else if (arg == "--size") {
            if (!take_val(tmp, "--size")) return false;
            if (!parse_size_wxh(tmp, &opts.width, &opts.height)) {
                return fail("--size must have format <width>x<height> (240..4096 each), e.g. 1080x2400.");
            }
        } else if (arg == "--dpi") {
            if (!take_val(tmp, "--dpi")) return false;
            if (!parse_uint32(tmp, &opts.dpi, 120u, 640u)) {
                return fail("--dpi must be an integer between 120 and 640.");
            }
        } else if (arg == "--uid") {
            if (!take_val(tmp, "--uid")) return false;
            if (!parse_uint32(tmp, &opts.logical_uid, 10000u, 19999u)) {
                return fail("--uid must be an integer between 10000 and 19999.");
            }
        } else if (arg == "--clock") {
            if (!take_val(opts.clock_choice, "--clock")) return false;
        } else if (arg == "--compat") {
            if (!take_val(opts.compat_mode, "--compat")) return false;
        } else if (arg == "--compat-4k-pages") {
            if (has_inline_val) {
                bool b = false;
                if (!parse_bool_flag(val, &b)) {
                    return fail("invalid --compat-4k-pages value '" + val +
                                "' (expected 0/1/true/false).");
                }
                opts.compat_4k_pages = b;
            } else {
                bool consumed_val = false;
                if (i + 1 < argc) {
                    bool b = false;
                    if (parse_bool_flag(argv[i + 1], &b)) {
                        opts.compat_4k_pages = b;
                        ++i;
                        consumed_val = true;
                    }
                }
                if (!consumed_val) {
                    opts.compat_4k_pages = true;
                }
            }
        } else if (arg == "--webview") {
            if (!take_val(opts.webview_choice, "--webview")) return false;
        } else if (arg == "--webview-plugins") {
            if (!take_val(cli_webview_plugins, "--webview-plugins") || cli_webview_plugins.empty()) {
                return fail("--webview-plugins requires a directory.");
            }
        } else if (arg == "--renderer") {
            if (!take_val(opts.renderer_choice, "--renderer")) return false;
        } else if (arg == "--refresh-hz") {
            if (!take_val(tmp, "--refresh-hz")) return false;
            if (!parse_uint32(tmp, &opts.refresh_hz_override, 15u, 360u)) {
                return fail("--refresh-hz must be an integer between 15 and 360.");
            }
        } else if (arg == "--max-fps") {
            if (!take_val(tmp, "--max-fps")) return false;
            if (!parse_uint32(tmp, &opts.max_fps_cap, 0u, 360u)) {
                return fail("--max-fps must be an integer between 0 and 360.");
            }
        } else if (arg == "--vsync-diag") {
            opts.vsync_diag = true;
        } else if (arg == "--debug-info") {
            if (has_inline_val) {
                if (!gfx::parse_debug_overlay_mode(val, &opts.debug_info)) {
                    return fail("invalid --debug-info value '" + val +
                                "' (expected compact, full, or off).");
                }
            } else {
                // Bare `--debug-info` defaults to compact; consume a following token only when
                // it is an explicit mode keyword so `artlet --debug-info app.apk` still works.
                bool consumed_mode = false;
                if (i + 1 < argc) {
                    const std::string next_low = to_lower_ascii(argv[i + 1]);
                    if (next_low == "compact" || next_low == "basic" || next_low == "mini" ||
                        next_low == "short" || next_low == "full" || next_low == "detail" ||
                        next_low == "detailed" || next_low == "verbose" || next_low == "off") {
                        gfx::parse_debug_overlay_mode(next_low, &opts.debug_info);
                        ++i;
                        consumed_mode = true;
                    }
                }
                if (!consumed_mode) {
                    opts.debug_info = gfx::DebugOverlayMode::Compact;
                }
            }
        } else if (arg == "--max-memory") {
            if (!take_val(tmp, "--max-memory")) return false;
            if (!parse_memory_limit(tmp, &opts.max_memory_bytes)) {
                return fail("invalid --max-memory value '" + tmp +
                            "' (expected auto, off, or a size >= 64M like 512M or 4G).");
            }
        } else if (arg == "--window-mode") {
            if (!take_val(opts.window_mode_choice, "--window-mode")) return false;
        } else if (arg == "--device-config") {
            if (!take_val(opts.device_config, "--device-config") || opts.device_config.empty()) {
                return fail("--device-config requires a JSON file path.");
            }
        } else if (arg == "--audio") {
            if (!take_val(opts.audio_choice, "--audio") || opts.audio_choice.empty()) {
                return fail("--audio requires a value (e.g. auto, off).");
            }
        } else if (arg == "--hw-video") {
            if (!take_val(opts.hw_video_choice, "--hw-video") || opts.hw_video_choice.empty()) {
                return fail("--hw-video requires a value (e.g. 1, 0, auto, off).");
            }
        } else if (arg == "--camera-rtmp") {
            if (!take_val(tmp, "--camera-rtmp") || tmp.empty()) {
                return fail("--camera-rtmp requires a value (off, back, front, or both).");
            }
            opts.camera_rtmp_choice = to_lower_ascii(tmp);
        } else if (arg == "--camera-port") {
            if (!take_val(tmp, "--camera-port") || tmp.empty()) {
                return fail("--camera-port requires a value (auto or 1..65535).");
            }
            opts.camera_port_choice = to_lower_ascii(tmp);
        } else if (arg == "--camera-fit") {
            if (!take_val(tmp, "--camera-fit") || tmp.empty()) {
                return fail("--camera-fit requires cover or contain.");
            }
            opts.camera_fit_choice = to_lower_ascii(tmp);
        } else if (arg == "--camera-rotation") {
            if (!take_val(tmp, "--camera-rotation") || tmp.empty()) {
                return fail("--camera-rotation requires auto, 0, 90, 180, or 270.");
            }
            opts.camera_rotation_choice = to_lower_ascii(tmp);
        } else if (arg == "--virtual-status-bar") {
            opts.virtual_status_bar = true;
        } else if (arg == "--virtual-nav-bar") {
            opts.virtual_nav_bar = true;
        } else if (arg == "--status-bar-dp") {
            if (!take_val(tmp, "--status-bar-dp")) return false;
            int dp = 0;
            if (!parse_int(tmp, &dp, 0, 200)) {
                return fail("--status-bar-dp must be an integer between 0 and 200.");
            }
            opts.status_bar_dp = dp;
        } else if (arg == "--nav-bar-dp") {
            if (!take_val(tmp, "--nav-bar-dp")) return false;
            int dp = 0;
            if (!parse_int(tmp, &dp, 0, 200)) {
                return fail("--nav-bar-dp must be an integer between 0 and 200.");
            }
            opts.nav_bar_dp = dp;
        } else if (arg == "--adb-port") {
            if (!take_val(opts.adb_port_choice, "--adb-port")) return false;
        } else if (arg == "--headless") {
            opts.headless = true;
        } else if (!raw.empty() && raw[0] != '-') {
            if (!opts.apk_path.empty()) {
                return fail("unexpected positional argument '" + raw + "' (APK already set to '" +
                            opts.apk_path + "').");
            }
            opts.apk_path = raw;
        } else {
            return fail("unknown argument: " + raw);
        }
    }

    if (opts.ephemeral && !cli_data_dir.empty()) {
        return fail("--ephemeral cannot be combined with --data-dir.");
    }
    if (opts.apk_path.empty()) {
        return fail("APK path is required (`artlet <app.apk>` or `--apk <app.apk>`).");
    }

    if (opts.clock_choice != "realtime" && opts.clock_choice != "controlled") {
        return fail("invalid --clock value '" + opts.clock_choice + "' (expected realtime or controlled).");
    }
    if (opts.compat_mode != "trace" && opts.compat_mode != "counts" && opts.compat_mode != "off") {
        return fail("--compat requires trace, counts or off.");
    }
    if (!is_valid_webview_choice(opts.webview_choice)) {
        return fail("--webview requires auto, none or a plugin id.");
    }
    if (opts.renderer_choice != "cpu" && opts.renderer_choice != "gpu" && opts.renderer_choice != "auto") {
        return fail("invalid --renderer value '" + opts.renderer_choice + "' (expected cpu, gpu, or auto).");
    }
    if (!opts.window_mode_choice.empty() &&
        opts.window_mode_choice != "freeform" && opts.window_mode_choice != "fixed") {
        return fail("invalid --window-mode value '" + opts.window_mode_choice +
                    "' (expected freeform or fixed).");
    }
    if (opts.camera_rtmp_choice != "off" && opts.camera_rtmp_choice != "back" &&
        opts.camera_rtmp_choice != "front" && opts.camera_rtmp_choice != "both") {
        return fail("invalid --camera-rtmp value '" + opts.camera_rtmp_choice +
                    "' (expected off, back, front, or both).");
    }
    if (opts.camera_port_choice != "auto") {
        uint32_t parsed_cam_port = 0;
        if (!parse_uint32(opts.camera_port_choice, &parsed_cam_port, 1u, 65535u)) {
            return fail("invalid --camera-port value '" + opts.camera_port_choice +
                        "' (expected auto or 1..65535).");
        }
    }
    if (opts.camera_fit_choice != "cover" && opts.camera_fit_choice != "contain") {
        return fail("invalid --camera-fit value '" + opts.camera_fit_choice +
                    "' (expected cover or contain).");
    }
    if (opts.camera_rotation_choice != "auto" && opts.camera_rotation_choice != "0" &&
        opts.camera_rotation_choice != "90" && opts.camera_rotation_choice != "180" &&
        opts.camera_rotation_choice != "270") {
        return fail("invalid --camera-rotation value '" + opts.camera_rotation_choice +
                    "' (expected auto, 0, 90, 180, or 270).");
    }

    // Resolve data_dir: CLI > --ephemeral > ARTLET_DATA_DIR > per-APK default.
    if (!cli_data_dir.empty()) {
        opts.data_dir = fs::path(cli_data_dir);
        opts.data_dir_source = "cli";
    } else if (opts.ephemeral) {
        opts.data_dir_source = "ephemeral";
    } else if (auto env_data = env("ARTLET_DATA_DIR"); env_data && !env_data->empty()) {
        opts.data_dir = fs::path(*env_data);
        opts.data_dir_source = "env";
    } else {
        fs::path derived = derive_default_data_dir(opts.apk_path, env);
        if (derived.empty()) {
            return fail("cannot derive default data dir (HOME/XDG_DATA_HOME unset); pass --data-dir <dir> or --ephemeral.");
        }
        opts.data_dir = std::move(derived);
        opts.data_dir_source = "auto";
    }

    // Resolve Runtime Pack: CLI > ARTLET_RUNTIME_PACK > <exe_dir>/runtime.
    fs::path effective_exe_dir = exe_dir.empty() ? pal::executable_dir() : exe_dir;
    auto pack_res = resolve_runtime_pack(opts.runtime_pack_cli, effective_exe_dir, env);
    if (!pack_res.ok) {
        return fail(pack_res.error);
    }
    opts.runtime_pack_dir = pack_res.path.string();
    opts.runtime_pack_source = pack_res.source;

    // Resolve WebView plugins: CLI > ARTLET_WEBVIEW_PLUGINS > <exe_dir>/plugins > <exe_dir>/../plugins.
    auto wv_res = resolve_webview_plugins(cli_webview_plugins, effective_exe_dir, env);
    if (!wv_res.ok) {
        return fail(wv_res.error);
    }
    if (wv_res.found) {
        opts.webview_plugins = wv_res.path.string();
        opts.webview_plugins_source = wv_res.source;
    }

    if (!opts.packages_dir.empty()) {
        std::error_code ec;
        auto dir = fs::canonical(opts.packages_dir, ec);
        if (ec || !fs::is_directory(dir, ec)) {
            return fail("--packages-dir requires an existing directory: " + opts.packages_dir);
        }
        opts.packages_dir = dir.string();
    }

    if (!opts.device_config.empty()) {
        std::error_code ec;
        opts.device_config = fs::absolute(opts.device_config, ec).lexically_normal().string();
    }

    *out_opts = std::move(opts);
    return true;
}

std::string format_version_string(const BuildInfo& info) {
    std::ostringstream oss;
    oss << "artlet " << info.version
        << " (runtime-api=" << ARTLET_RUNTIME_API_VERSION
        << ", abi=" << host_abi_tag()
        << ", sdl=" << (info.sdl_enabled ? "on" : "off")
        << ", arm64-translation=" << (info.arm64_translation ? "on" : "off")
        << ", hw-video=" << (info.hw_video ? "on" : "off")
        << ", audio-decoding=" << (info.audio_decoding ? "on" : "off") << ")";
    return oss.str();
}

void print_usage(std::ostream& out) {
    out << "Usage:\n"
        << "  artlet <app.apk> [options]\n"
        << "  artlet --apk <app.apk> [options]\n"
        << "  artlet ctl [--data-dir <dir>] <subcommand> [args]\n"
        << "  artlet doctor [--runtime-pack <dir>] [--webview-plugins <dir>]\n"
#if defined(__APPLE__)
        << "  artlet prepare [--runtime-pack <dir>]   Check installed macOS host libraries\n"
#endif
        << "  artlet --version\n"
        << "\n"
        << "Target & Paths (precedence: CLI > Env > Auto > Default):\n"
        << "  --apk <path>                 Path to Android APK (or bare positional <app.apk>)\n"
        << "  --entry <class>              Optional Activity class override\n"
        << "  --runtime-pack <dir>         Runtime Pack directory\n"
        << "                               (default: env ARTLET_RUNTIME_PACK, then <exe_dir>/runtime)\n"
        << "  --data-dir <dir>             Per-instance container directory\n"
        << "                               (default: env ARTLET_DATA_DIR, or ~/.local/share/artlet/apps/<apk>)\n"
        << "  --ephemeral                  Use a temporary container directory (cleaned up on exit)\n"
        << "  --packages-dir <dir>         Expose additional APKs to PackageManager (env ARTLET_PACKAGES_DIR)\n"
        << "  --device-config <json>       Virtual device profile JSON (env ARTLET_DEVICE_CONFIG)\n"
        << "\n"
        << "Display & Window:\n"
        << "  --width <px>                 Display width 240..4096 (default: 1080)\n"
        << "  --height <px>                Display height 240..4096 (default: 2400)\n"
        << "  --size <WxH>                 Shorthand for --width and --height (e.g. 1080x2400)\n"
        << "  --dpi <dpi>                  Display density DPI 120..640 (default: 420)\n"
        << "  --window-mode <freeform|fixed>  Resize mode (default: freeform for SDL, fixed for headless)\n"
        << "  --refresh-hz <15..360>       Override virtual display refresh rate (e.g. 60, 90, 120, 144)\n"
        << "  --max-fps <0..360>           Optional app frame cadence cap on high-refresh displays\n"
        << "  --virtual-status-bar         Render virtual status bar overlay (env ARTLET_VIRTUAL_STATUS_BAR)\n"
        << "  --virtual-nav-bar            Render virtual nav bar overlay (env ARTLET_VIRTUAL_NAV_BAR)\n"
        << "  --status-bar-dp <0..200>     Status bar inset height in dp (env ARTLET_STATUS_BAR_DP)\n"
        << "  --nav-bar-dp <0..200>        Nav bar inset height in dp (env ARTLET_NAV_BAR_DP)\n"
        << "  --headless                   Run without host GUI window (env ARTLET_HEADLESS=1)\n"
        << "\n"
        << "Rendering, Media & Capabilities:\n"
        << "  --renderer <auto|gpu|cpu>    Graphics pipeline (default: auto, env ARTLET_RENDERER)\n"
        << "  --webview <auto|none|system|id>  Android WebView or explicit plugin (env ARTLET_WEBVIEW)\n"
        << "  --webview-plugins <dir>      Trusted webview-<id> plugin directory (env ARTLET_WEBVIEW_PLUGINS)\n"
        << "  --audio <auto|off|...>       Host audio output mode (env ARTLET_AUDIO)\n"
        << "  --hw-video <1|0|auto|off>    Hardware video codec toggle (env ARTLET_HW_VIDEO)\n"
        << "  --camera-rtmp <off|back|front|both>  Loopback RTMP/H.264 live camera ingest (default: off, env ARTLET_CAMERA_RTMP)\n"
        << "  --camera-port <auto|port>    Loopback RTMP camera listen port (default: 1935, env ARTLET_CAMERA_PORT)\n"
        << "  --camera-fit <cover|contain> Live camera aspect fit mode (default: cover, env ARTLET_CAMERA_FIT)\n"
        << "  --camera-rotation <auto|0|90|180|270>  Live camera input rotation (default: auto, env ARTLET_CAMERA_ROTATION)\n"
        << "  --adb-port <off|auto|port>   Lazy loopback ADB device endpoint (default: off, env ARTLET_ADB_PORT)\n"
        << "\n"
        << "Runtime & Diagnostics:\n"
        << "  --uid <10000..19999>         Logical Android UID (default: 10000)\n"
        << "  --clock <realtime|controlled>  Runtime clock mode (default: realtime)\n"
        << "  --compat <trace|counts|off>  APK compatibility log (default: trace, saves artlet-compat.json)\n"
        << "  --compat-4k-pages[=<bool>]   Emulate 4 KiB guest VM pages on 16 KiB Apple Silicon hosts (env ARTLET_COMPAT_4K_PAGES=1)\n"
        << "  --max-memory <size|off>      Process OOM watchdog limit, e.g. 2G, 4096M, off (default: auto, env ARTLET_MAX_MEMORY)\n"
        << "  --vsync-diag                 Enable frame scheduling telemetry (env ARTLET_VSYNC_DIAG=1)\n"
        << "  --debug-info[=<compact|full|off>]  Show top-left debug HUD overlay; enables F3 toggle and Shift+F3 mode switch (env ARTLET_DEBUG_INFO)\n"
        << "  -V, --version                Print build and ABI version info\n"
        << "  -h, --help                   Show this help message\n"
        << "\n"
        << "Control subcommands (`artlet ctl [--data-dir <dir>] <cmd> [args]`):\n"
        << "  status                       Show running instance metadata\n"
        << "  compat                       Print live API coverage and compatibility report\n"
        << "  tree [--unmerged] [--compact] [--interactive] [--annotate]\n"
        << "                               Dump current View + Compose UI hierarchy JSON\n"
        << "  tap <x> <y> | <selector> [--wait-idle [mode]]\n"
        << "                               Tap coordinates or matching node (--tag/--node/--text/--text-contains/\n"
        << "                               --resource-id/--desc/--hint/--role/--ref/--nth/--ignore-case)\n"
        << "  touch <down|move|up> <x> <y> | cancel  Send continuous MotionEvent pointer action\n"
        << "  swipe <x1> <y1> <x2> <y2> [ms] [--wait-idle [mode]]\n"
        << "                               Continuous drag gesture (default 300ms)\n"
        << "  long-press (<x> <y> | <selector>) [--duration <ms>] [--wait-idle [mode]]\n"
        << "  scroll [<selector>] <--down|--up|--left|--right> [--distance <px>] [--duration <ms>] [--wait-idle [mode]]\n"
        << "  key <keycode|name> [--wait-idle [mode]]\n"
        << "                               Send Android KeyEvent (names: back, home, enter, del, tab, esc, up/down/left/right, ...)\n"
        << "  text [<selector>] [--clear] [--submit|--ime-action <act>] [--wait-idle [mode]] <string>\n"
        << "                               Type text into focused or matched input field\n"
        << "  clear-text [<selector>] [--wait-idle [mode]]\n"
        << "                               Clear text in focused or matched editor\n"
        << "  ime-action [<selector>] [auto|go|search|send|next|done|previous] [--wait-idle [mode]]\n"
        << "                               Trigger IME editor action on focused or matched field\n"
        << "  resize <w> <h> [dpi]         Resize display in Freeform mode\n"
        << "  advance-clock <ms>           Advance virtual clock and pump VSYNC ticks\n"
        << "  network <offline|online|latency <ms>|status>  Control simulated network state\n"
        << "  device reload                Reload virtual device profile\n"
        << "  camera status                Show live camera RTMP ingest status\n"
        << "  wait-idle [mode]             Wait until idle (main|frame|ui|test|stable)\n"
        << "  wait-for [<selector>] [--gone] [--activity <name>] [--change] [--timeout-ms <ms>] [--include-tree]\n"
        << "                               Wait until a UI node, Activity, or frame/tree change matches\n"
        << "  snapshot <out.png> [--unmerged] [--compact] [--interactive] [--annotate] [--max-dim <px>] [--scale <0.1..1.0>]\n"
        << "                               Capture atomic UI tree + PNG (optional Set-of-Mark boxes & downscaling)\n"
        << "  frame-stats [--reset] [--samples]      Query or reset VSync scheduling metrics\n"
        << "  stop                         Gracefully stop running instance\n";
}

int run_doctor(int argc, char** argv, const BuildInfo& info) {
    std::string cli_pack;
    std::string cli_plugins;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        std::string val;
        bool has_inline = false;
        if (arg.rfind("--", 0) == 0) {
            size_t eq = arg.find('=');
            if (eq != std::string::npos) {
                val = arg.substr(eq + 1);
                arg = arg.substr(0, eq);
                has_inline = true;
            }
        }
        auto take = [&](std::string& dst) -> bool {
            if (has_inline) {
                dst = val;
                return true;
            }
            if (i + 1 < argc) {
                dst = argv[++i];
                return true;
            }
            return false;
        };
        if (arg == "-h" || arg == "--help") {
            std::cout << "Usage: artlet doctor [--runtime-pack <dir>] [--webview-plugins <dir>]\n";
            return 0;
        } else if (arg == "--runtime-pack") {
            if (!take(cli_pack) || cli_pack.empty()) {
                std::cerr << "Error: --runtime-pack requires a directory.\n";
                return 2;
            }
        } else if (arg == "--webview-plugins") {
            if (!take(cli_plugins) || cli_plugins.empty()) {
                std::cerr << "Error: --webview-plugins requires a directory.\n";
                return 2;
            }
        } else {
            std::cerr << "Error: unknown doctor argument: " << argv[i] << "\n";
            return 2;
        }
    }

    const fs::path exe_dir = pal::executable_dir();
    std::cout << format_version_string(info) << "\n";
    std::cout << "Executable dir:     " << (exe_dir.empty() ? "(unknown)" : exe_dir.string()) << "\n";

    auto pack = resolve_runtime_pack(cli_pack, exe_dir);
    if (pack.ok) {
        std::cout << "Runtime Pack:       " << pack.path.string() << " [source=" << pack.source << "]\n"
                  << "  hostAbi:          " << pack.manifest.host_abi << "\n"
                  << "  androidApiLevel:  " << pack.manifest.android_api_level << "\n"
                  << "  aospTag:          " << (pack.manifest.aosp_tag.empty() ? "(unset)" : pack.manifest.aosp_tag) << "\n"
                  << "  capabilities:     "
                  << (pack.manifest.capabilities.empty()
                          ? "(none)"
                          : runtime::RuntimePackManifest::join_csv(pack.manifest.capabilities))
                  << "\n";
    } else {
        std::cout << "Runtime Pack:       MISSING\n";
        for (const auto& line : pack.searched) {
            std::cout << "  checked:          " << line << "\n";
        }
    }

    const auto& vk = gfx::vulkan_capabilities();
    std::cout << "Guest Vulkan:       ";
    if (vk.api_version) {
        std::cout << (vk.api_version >> 22) << "." << ((vk.api_version >> 12) & 1023)
                  << " (" << vk.device << ", " << vk.type << ")\n"
                  << "  Android hardware: ";
        if (vk.hardware_level >= 0)
            std::cout << "level " << vk.hardware_level << "\n";
        else
            std::cout << "unadvertised (" << vk.reason << ")\n";
    } else {
        std::cout << "unavailable (" << vk.reason << ")\n";
    }

    auto wv = resolve_webview_plugins(cli_plugins, exe_dir);
    if (!wv.ok) {
        std::cout << "WebView plugins:    INVALID (" << wv.error << ")\n";
    } else if (wv.found) {
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(wv.path, ec)) {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            std::string name = entry.path().filename().string();
            if (name.rfind("webview-", 0) == 0) names.push_back(std::move(name));
        }
        std::sort(names.begin(), names.end());
        std::cout << "WebView plugins:    " << wv.path.string() << " [source=" << wv.source << "]";
        if (!names.empty()) {
            std::cout << " (" << runtime::RuntimePackManifest::join_csv(names) << ")";
        }
        std::cout << "\n";
    } else {
        std::cout << "WebView plugins:    (none found)\n";
    }

    fs::path apps_root = default_apps_root();
    std::cout << "Default apps root:  " << (apps_root.empty() ? "(unset)" : apps_root.string()) << "\n";

    static constexpr const char* kKnownEnvs[] = {
        "ARTLET_RUNTIME_PACK",     "ARTLET_DATA_DIR",         "ARTLET_RENDERER",
        "ARTLET_WEBVIEW",          "ARTLET_WEBVIEW_PLUGINS",  "ARTLET_PACKAGES_DIR",
        "ARTLET_DEVICE_CONFIG",    "ARTLET_ADB_PORT",         "ARTLET_AUDIO",
        "ARTLET_HW_VIDEO",         "ARTLET_HEADLESS",         "ARTLET_VSYNC_DIAG",
        "ARTLET_STATE_HOME",       "ARTLET_VIRTUAL_STATUS_BAR","ARTLET_VIRTUAL_NAV_BAR",
        "ARTLET_STATUS_BAR_DP",    "ARTLET_NAV_BAR_DP",       "ARTLET_ANGLE_BACKEND",
        "ARTLET_GLES_SHARING",     "ARTLET_VULKAN_SHARING",   "ARTLET_D3D12_SHADOW_FILTER",
        "ARTLET_EGL_PRESENT",      "ARTLET_DISABLE_DMABUF",   "ARTLET_VULKAN_ASYNC_CACHE",
        "ARTLET_RESIZE_BLUR",      "ARTLET_FRAMEWORK_JAR",    "ARTLET_FRAMEWORK_DEX",
        "ARTLET_MAX_MEMORY",       "ARTLET_DEBUG_INFO",       "ARTLET_COMPAT_4K_PAGES",
        "ARTLET_CAMERA_RTMP",      "ARTLET_CAMERA_PORT",      "ARTLET_CAMERA_FIT",
        "ARTLET_CAMERA_ROTATION",
    };
    bool any_env = false;
    for (const char* name : kKnownEnvs) {
        if (auto v = process_env_get(name)) {
            if (!any_env) {
                std::cout << "Active ARTLET_* env:\n";
                any_env = true;
            }
            std::cout << "  " << name << "=" << *v << "\n";
        }
    }
    if (!any_env) {
        std::cout << "Active ARTLET_* env: (none)\n";
    }
    return pack.ok ? 0 : 1;
}

}  // namespace artlet::cli
