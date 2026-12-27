#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#if defined(__linux__)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#endif

#include "adb/adb_device_server.hpp"
#include "agent/control_server.hpp"
#include "agent/ui_selector.hpp"
#include "cli/cli_config.hpp"
#include "shell/shell_host.hpp"
#include "agent/json.hpp"
#include "artlet/runtime_api.h"
#include "graphics/frame_telemetry.hpp"
#include "graphics/framebuffer.hpp"
#include "graphics/host_vsync.hpp"
#include "graphics/snapshot_image.hpp"
#include "guest/proc_maps.hpp"
#if defined(ARTLET_ENABLE_SDL)
#include "graphics/sdl_window.hpp"
#include "audio/pcm.hpp"
#endif
#include "platform/memory_watchdog.hpp"
#include "platform/pal.hpp"
#include "platform/startup_trace.hpp"
#include "runtime/art_backend.hpp"
#include "runtime/camera/camera_frame_source.hpp"
#include "runtime/camera/camera_ingest.hpp"
#if defined(__APPLE__)
#include "cli/prepare_macos.hpp"
#include <algorithm>
#include <sys/resource.h>
#endif

namespace {

std::atomic<bool> g_sigint_received{false};

#if defined(__linux__) && defined(SYS_membarrier)
// ART's fault handler and JIT register these process-wide barriers. Register
// before any workers share the address space to avoid the kernel's expensive
// synchronization on the first registration (particularly on WSL2). This is
// best effort. ART still registers and checks each command independently.
void prepare_art_barriers() {
    artlet::startup::mark("barriers_begin");
    ::syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0);
    ::syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0);
    artlet::startup::mark("barriers_ready");
}
#endif

void handle_signal(int) {
    g_sigint_received.store(true, std::memory_order_release);
}

artlet::cli::BuildInfo current_build_info() {
    artlet::cli::BuildInfo info;
#if defined(ARTLET_VERSION_STRING)
    info.version = ARTLET_VERSION_STRING;
#endif
#if defined(ARTLET_ENABLE_SDL)
    info.sdl_enabled = true;
#endif
#if defined(__APPLE__) || defined(ARTLET_BUILD_ARM64_TRANSLATION)
    info.arm64_translation = true;
#endif
#if defined(ARTLET_BUILD_HW_VIDEO) && ARTLET_BUILD_HW_VIDEO
    info.hw_video = true;
#endif
#if defined(ARTLET_BUILD_AUDIO_DECODING) && ARTLET_BUILD_AUDIO_DECODING
    info.audio_decoding = true;
#endif
    return info;
}

void cleanup_ephemeral_dir(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Standalone CLI owns the entire OS process. Wait for clean Java lifecycle teardown first
// (fail with 124 if teardown itself hangs), then allow a 1s grace window for full DestroyJavaVM().
// If only long-lived SDK non-daemon threads remain after clean app teardown, terminate cleanly
// with the app's real exit status (0 or 1 on uncaught errors), matching Android process semantics.
int stop_backend(artlet::runtime::ArtRuntimeBackend& backend,
                 int exit_code,
                 const std::filesystem::path& ephemeral_dir = {}) {
    std::promise<void> stopped;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    std::thread watchdog([deadline, done = stopped.get_future()] {
        if (done.wait_until(deadline) == std::future_status::timeout) {
            constexpr char message[] =
                "[Artlet] ART shutdown timed out after 4s. Forcing process exit (124).\n";
            [[maybe_unused]] auto written = ::write(STDERR_FILENO, message, sizeof(message) - 1);
            std::_Exit(124);
        }
    });

    bool app_teardown_done = false;
    std::string diag;
    const bool full_vm_destroyed = backend.stop_for_cli(
        std::chrono::milliseconds(1000),
        std::chrono::milliseconds(3000),
        &app_teardown_done,
        &diag);

    const int final_code = (exit_code == 0 && backend.has_uncaught_error()) ? 1 : exit_code;
    if (full_vm_destroyed) {
        stopped.set_value();
        watchdog.join();
        cleanup_ephemeral_dir(ephemeral_dir);
        return final_code;
    }
    if (!app_teardown_done) {
        std::string msg = "[Artlet] Shutdown hang (" + diag + "). Forcing process exit (124).\n";
        [[maybe_unused]] auto written = ::write(STDERR_FILENO, msg.data(), msg.size());
        std::_Exit(124);
    }
    // Keep the watchdog armed across stdio flush so a surviving native worker holding a
    // stream lock cannot stall process exit indefinitely.
    cleanup_ephemeral_dir(ephemeral_dir);
    std::fflush(stdout);
    std::fflush(stderr);
    std::string outcome = final_code == 0 ? "cleanly" : "with status " + std::to_string(final_code);
    std::string note = "[Artlet] Standalone app process exited " + outcome +
                       " after lifecycle teardown (" + diag + ").\n";
    [[maybe_unused]] auto written = ::write(STDERR_FILENO, note.data(), note.size());
    std::_Exit(final_code);
}

void print_usage() {
    artlet::cli::print_usage(std::cout);
}

bool parse_i64_strict(const std::string& s, int64_t* out) {
    if (s.empty() || !out) return false;
    int64_t v = 0;
    const char* begin = s.data();
    const char* end = begin + s.size();
    auto [ptr, ec] = std::from_chars(begin, end, v);
    if (ec != std::errc{} || ptr != end) return false;
    *out = v;
    return true;
}

bool parse_double_strict(const std::string& s, double* out) {
    if (s.empty() || !out) return false;
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (!end || end != s.c_str() + s.size() || !std::isfinite(v)) return false;
    *out = v;
    return true;
}

void split_flag_inline(const std::string& raw,
                       std::string* out_flag,
                       std::string* out_val,
                       bool* out_has_inline) {
    *out_has_inline = false;
    out_val->clear();
    if (raw.rfind("--", 0) == 0) {
        size_t eq = raw.find('=');
        if (eq != std::string::npos) {
            *out_flag = raw.substr(0, eq);
            *out_val = raw.substr(eq + 1);
            *out_has_inline = true;
            return;
        }
    }
    *out_flag = raw;
}

bool is_idle_mode_name(const std::string& s) {
    return s == "main" || s == "frame" || s == "ui" || s == "test" || s == "stable";
}

// Returns 1 if consumed, 0 if unrecognized, -1 on validation error.
int try_parse_selector_flag(const std::vector<std::string>& pos,
                            size_t& i,
                            artlet::json::Value::Object* params,
                            bool* has_selector,
                            std::string* err) {
    std::string flag, inline_val;
    bool has_inline = false;
    split_flag_inline(pos[i], &flag, &inline_val, &has_inline);

    auto take_str = [&](std::string* dst) -> bool {
        if (has_inline) {
            *dst = inline_val;
            return true;
        }
        if (i + 1 < pos.size()) {
            *dst = pos[++i];
            return true;
        }
        if (err) *err = flag + " requires a value";
        return false;
    };

    if (flag == "--node" || flag == "--node-id") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = flag + " must not be empty"; return -1; }
        (*params)["nodeId"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--tag") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = "--tag must not be empty"; return -1; }
        (*params)["tag"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--resource-id" || flag == "--id") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = flag + " must not be empty"; return -1; }
        (*params)["resourceId"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--text") {
        std::string v;
        if (!take_str(&v)) return -1;
        (*params)["text"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--text-contains") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = "--text-contains must not be empty"; return -1; }
        (*params)["textContains"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--desc") {
        std::string v;
        if (!take_str(&v)) return -1;
        (*params)["desc"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--desc-contains") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = "--desc-contains must not be empty"; return -1; }
        (*params)["descContains"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--hint") {
        std::string v;
        if (!take_str(&v)) return -1;
        (*params)["hint"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--hint-contains") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = "--hint-contains must not be empty"; return -1; }
        (*params)["hintContains"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--role") {
        std::string v;
        if (!take_str(&v)) return -1;
        if (v.empty()) { if (err) *err = "--role must not be empty"; return -1; }
        (*params)["role"] = v;
        *has_selector = true;
        return 1;
    }
    if (flag == "--ref") {
        std::string v;
        int64_t n = 0;
        if (!take_str(&v) || !parse_i64_strict(v, &n) ||
            n < 1 || n > std::numeric_limits<int32_t>::max()) {
            if (err && err->empty()) *err = "--ref requires a 32-bit integer >= 1";
            return -1;
        }
        (*params)["ref"] = n;
        *has_selector = true;
        return 1;
    }
    if (flag == "--nth") {
        std::string v;
        int64_t n = 0;
        if (!take_str(&v) || !parse_i64_strict(v, &n) ||
            n < std::numeric_limits<int32_t>::min() || n > std::numeric_limits<int32_t>::max()) {
            if (err && err->empty()) *err = "--nth requires a 32-bit integer";
            return -1;
        }
        (*params)["nth"] = n;
        return 1;
    }
    if (flag == "--window") {
        std::string v;
        int64_t n = 0;
        if (!take_str(&v) || !parse_i64_strict(v, &n) ||
            n < 0 || n > std::numeric_limits<int32_t>::max()) {
            if (err && err->empty()) *err = "--window requires a non-negative 32-bit integer";
            return -1;
        }
        (*params)["windowIndex"] = n;
        *has_selector = true;
        return 1;
    }
    if (flag == "--tree-version") {
        std::string v;
        int64_t n = 0;
        if (!take_str(&v) || !parse_i64_strict(v, &n) || n < 0) {
            if (err && err->empty()) *err = "--tree-version requires a non-negative integer";
            return -1;
        }
        (*params)["treeVersion"] = n;
        return 1;
    }
    if (flag == "--enabled" && !has_inline) {
        (*params)["enabled"] = true;
        *has_selector = true;
        return 1;
    }
    if (flag == "--disabled" && !has_inline) {
        (*params)["enabled"] = false;
        *has_selector = true;
        return 1;
    }
    if (flag == "--clickable" && !has_inline) {
        (*params)["clickable"] = true;
        *has_selector = true;
        return 1;
    }
    if (flag == "--checked" && !has_inline) {
        (*params)["checked"] = true;
        *has_selector = true;
        return 1;
    }
    if (flag == "--unchecked" && !has_inline) {
        (*params)["checked"] = false;
        *has_selector = true;
        return 1;
    }
    if (flag == "--focused" && !has_inline) {
        (*params)["focused"] = true;
        *has_selector = true;
        return 1;
    }
    if ((flag == "--ignore-case" || flag == "-i") && !has_inline) {
        (*params)["ignoreCase"] = true;
        return 1;
    }
    if (flag == "--unmerged" && !has_inline) {
        (*params)["unmerged"] = true;
        return 1;
    }
    return 0;
}

int try_parse_wait_idle_flag(const std::vector<std::string>& pos,
                             size_t& i,
                             artlet::json::Value::Object* params,
                             std::string* err) {
    std::string flag, inline_val;
    bool has_inline = false;
    split_flag_inline(pos[i], &flag, &inline_val, &has_inline);

    if (flag == "--wait-idle") {
        if (has_inline) {
            if (!is_idle_mode_name(inline_val)) {
                if (err) *err = "invalid --wait-idle mode: " + inline_val;
                return -1;
            }
            (*params)["waitIdle"] = inline_val;
        } else if (i + 1 < pos.size() && is_idle_mode_name(pos[i + 1])) {
            (*params)["waitIdle"] = pos[++i];
        } else {
            (*params)["waitIdle"] = std::string("ui");
        }
        return 1;
    }
    if (flag == "--wait-idle-timeout" || flag == "--wait-idle-timeout-ms") {
        std::string v;
        if (has_inline) {
            v = inline_val;
        } else if (i + 1 < pos.size()) {
            v = pos[++i];
        } else {
            if (err) *err = flag + " requires milliseconds";
            return -1;
        }
        int64_t tms = 0;
        if (!parse_i64_strict(v, &tms) || tms <= 0 || tms > 600000) {
            if (err) *err = flag + " must be between 1 and 600000 ms";
            return -1;
        }
        (*params)["waitIdleTimeoutMs"] = tms;
        return 1;
    }
    return 0;
}

bool is_ctl_value_flag(const std::string& arg) {
    return arg == "--node" || arg == "--node-id" || arg == "--tag" ||
           arg == "--resource-id" || arg == "--id" || arg == "--text" ||
           arg == "--text-contains" || arg == "--desc" || arg == "--desc-contains" ||
           arg == "--hint" || arg == "--hint-contains" || arg == "--role" ||
           arg == "--ref" || arg == "--nth" || arg == "--window" ||
           arg == "--tree-version" || arg == "--wait-idle-timeout" ||
           arg == "--wait-idle-timeout-ms" || arg == "--duration" ||
           arg == "--duration-ms" || arg == "--distance" || arg == "--ime-action" ||
           arg == "--activity" || arg == "--timeout" || arg == "--timeout-ms" ||
           arg == "--interval" || arg == "--interval-ms" ||
           arg == "--since-tree-version" || arg == "--since-frame" ||
           arg == "--after-input" || arg == "--max-dim" || arg == "--scale";
}

int run_ctl(int argc, char** argv) {
    std::filesystem::path data_dir;
    std::vector<std::string> pos;

    bool past_ddash = false;
    bool expect_flag_value = false;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (expect_flag_value) {
            expect_flag_value = false;
            pos.push_back(std::move(arg));
            continue;
        }
        if (!past_ddash && arg == "--") {
            past_ddash = true;
            pos.push_back(std::move(arg));
            continue;
        }
        if (!past_ddash) {
            if (arg == "--data-dir" && i + 1 < argc) {
                data_dir = argv[++i];
                continue;
            }
            if (arg.rfind("--data-dir=", 0) == 0) {
                data_dir = arg.substr(std::strlen("--data-dir="));
                continue;
            }
            if ((arg == "-h" || arg == "--help") && (pos.empty() || pos[0] != "text")) {
                print_usage();
                return 0;
            }
            if (is_ctl_value_flag(arg)) {
                expect_flag_value = true;
            }
        }
        pos.push_back(std::move(arg));
    }

    if (pos.empty()) {
        std::cerr << "Error: `artlet ctl` requires a subcommand.\n";
        return 2;
    }
    std::string resolve_err;
    if (!artlet::cli::resolve_ctl_data_dir(data_dir, &data_dir, &resolve_err)) {
        std::cerr << "Error: " << resolve_err << "\n";
        return 2;
    }

    std::filesystem::path sock_path = data_dir / "artlet.sock";
    const std::string& cmd = pos[0];
    artlet::json::Value::Object params;
    std::string rpc_method = cmd;
    std::filesystem::path png_out;
    uint32_t snapshot_max_dim = 0;
    double snapshot_scale = 0.0;
    bool snapshot_annotate = false;

    if (cmd == "compat") {
        if (pos.size() != 1) {
            std::cerr << "Error: compat takes no arguments.\n";
            return 2;
        }
    } else if (cmd == "status" || cmd == "stop") {
        // No extra params required.
    } else if (cmd == "tree") {
        for (size_t i = 1; i < pos.size(); ++i) {
            const std::string& a = pos[i];
            if (a == "--unmerged") {
                params["unmerged"] = true;
            } else if (a == "--compact") {
                params["compact"] = true;
            } else if (a == "--interactive") {
                params["interactiveOnly"] = true;
            } else if (a == "--annotate") {
                params["annotate"] = true;
            } else {
                std::cerr << "Error: invalid tree argument: " << a << "\n";
                return 2;
            }
        }
    } else if (cmd == "advance-clock") {
        int64_t ms = 0;
        if (pos.size() != 2 || !parse_i64_strict(pos[1], &ms)) {
            std::cerr << "Error: advance-clock expects `<ms>`.\n";
            return 2;
        }
        rpc_method = "advance_clock";
        params["deltaMs"] = ms;
    } else if (cmd == "tap") {
        bool has_selector = false;
        std::vector<std::string> coords;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_selector_flag(pos, i, &params, &has_selector, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            if (!pos[i].empty() && pos[i][0] == '-' && pos[i].rfind("--", 0) == 0) {
                std::cerr << "Error: invalid tap argument: " << pos[i] << "\n";
                return 2;
            }
            coords.push_back(pos[i]);
        }
        if (has_selector) {
            if (!coords.empty()) {
                std::cerr << "Error: tap cannot combine coordinates with a node selector.\n";
                return 2;
            }
        } else if (coords.size() == 2) {
            int64_t x = 0, y = 0;
            if (!parse_i64_strict(coords[0], &x) || !parse_i64_strict(coords[1], &y)) {
                std::cerr << "Error: tap coordinates must be integers.\n";
                return 2;
            }
            params["x"] = x;
            params["y"] = y;
        } else {
            std::cerr << "Error: tap expects `<x> <y>` or a selector (`--tag`, `--node`, `--text`, `--text-contains`, `--resource-id`, `--desc`, `--hint`, `--role`, `--ref`).\n";
            return 2;
        }
    } else if (cmd == "touch") {
        if (pos.size() < 2) {
            std::cerr << "Error: touch expects `<down|move|up> <x> <y>` or `cancel`.\n";
            return 2;
        }
        const std::string& action = pos[1];
        params["action"] = action;
        if (action == "cancel") {
            if (pos.size() != 2) {
                std::cerr << "Error: touch cancel takes no extra arguments.\n";
                return 2;
            }
        } else if (action == "down" || action == "move" || action == "up") {
            int64_t x = 0, y = 0;
            if (pos.size() != 4 || !parse_i64_strict(pos[2], &x) || !parse_i64_strict(pos[3], &y)) {
                std::cerr << "Error: touch " << action << " expects `<x> <y>`.\n";
                return 2;
            }
            params["x"] = x;
            params["y"] = y;
        } else {
            std::cerr << "Error: unknown touch action: " << action << " (expected down|move|up|cancel).\n";
            return 2;
        }
    } else if (cmd == "swipe") {
        std::vector<std::string> nums;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            nums.push_back(pos[i]);
        }
        int64_t x1 = 0, y1 = 0, x2 = 0, y2 = 0, dur = 0;
        if ((nums.size() != 4 && nums.size() != 5) ||
            !parse_i64_strict(nums[0], &x1) || !parse_i64_strict(nums[1], &y1) ||
            !parse_i64_strict(nums[2], &x2) || !parse_i64_strict(nums[3], &y2) ||
            (nums.size() == 5 && !parse_i64_strict(nums[4], &dur))) {
            std::cerr << "Error: swipe expects `<x1> <y1> <x2> <y2> [duration_ms]`.\n";
            return 2;
        }
        params["x1"] = x1;
        params["y1"] = y1;
        params["x2"] = x2;
        params["y2"] = y2;
        if (nums.size() == 5) {
            params["durationMs"] = dur;
        }
    } else if (cmd == "long-press") {
        rpc_method = "long_press";
        bool has_selector = false;
        std::vector<std::string> rest;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_selector_flag(pos, i, &params, &has_selector, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            std::string flag, inline_val;
            bool has_inline = false;
            split_flag_inline(pos[i], &flag, &inline_val, &has_inline);
            if (flag == "--duration" || flag == "--duration-ms") {
                std::string v = has_inline ? inline_val : (i + 1 < pos.size() ? pos[++i] : "");
                int64_t dur = 0;
                if (!parse_i64_strict(v, &dur) || dur <= 0) {
                    std::cerr << "Error: --duration requires a positive integer ms.\n";
                    return 2;
                }
                params["durationMs"] = dur;
                continue;
            }
            if (!pos[i].empty() && pos[i].rfind("--", 0) == 0) {
                std::cerr << "Error: invalid long-press argument: " << pos[i] << "\n";
                return 2;
            }
            rest.push_back(pos[i]);
        }
        if (has_selector) {
            if (rest.size() == 1) {
                int64_t dur = 0;
                if (!parse_i64_strict(rest[0], &dur) || dur <= 0) {
                    std::cerr << "Error: long-press duration must be a positive integer.\n";
                    return 2;
                }
                params["durationMs"] = dur;
            } else if (!rest.empty()) {
                std::cerr << "Error: long-press with a selector accepts at most `[duration_ms]`.\n";
                return 2;
            }
        } else if (rest.size() == 2 || rest.size() == 3) {
            int64_t x = 0, y = 0, dur = 0;
            if (!parse_i64_strict(rest[0], &x) || !parse_i64_strict(rest[1], &y) ||
                (rest.size() == 3 && (!parse_i64_strict(rest[2], &dur) || dur <= 0))) {
                std::cerr << "Error: long-press expects `<x> <y> [duration_ms]` or a selector.\n";
                return 2;
            }
            params["x"] = x;
            params["y"] = y;
            if (rest.size() == 3) params["durationMs"] = dur;
        } else {
            std::cerr << "Error: long-press expects `<x> <y> [duration_ms]` or a selector (`--tag`, `--text`, `--node`, `--ref`, ...).\n";
            return 2;
        }
    } else if (cmd == "scroll") {
        bool has_selector = false;
        std::string direction;
        int64_t distance = 0;
        int64_t duration = 320;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_selector_flag(pos, i, &params, &has_selector, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            std::string flag, inline_val;
            bool has_inline = false;
            split_flag_inline(pos[i], &flag, &inline_val, &has_inline);
            if (flag == "--down" || flag == "down") {
                direction = "down";
            } else if (flag == "--up" || flag == "up") {
                direction = "up";
            } else if (flag == "--left" || flag == "left") {
                direction = "left";
            } else if (flag == "--right" || flag == "right") {
                direction = "right";
            } else if (flag == "--distance") {
                std::string v = has_inline ? inline_val : (i + 1 < pos.size() ? pos[++i] : "");
                if (!parse_i64_strict(v, &distance) || distance <= 0) {
                    std::cerr << "Error: --distance requires a positive integer.\n";
                    return 2;
                }
            } else if (flag == "--duration" || flag == "--duration-ms") {
                std::string v = has_inline ? inline_val : (i + 1 < pos.size() ? pos[++i] : "");
                if (!parse_i64_strict(v, &duration) || duration <= 0) {
                    std::cerr << "Error: --duration requires a positive integer.\n";
                    return 2;
                }
            } else {
                std::cerr << "Error: invalid scroll argument: " << pos[i] << "\n";
                return 2;
            }
        }
        if (direction.empty()) {
            std::cerr << "Error: scroll requires one of --down, --up, --left, --right.\n";
            return 2;
        }
        params["direction"] = direction;
        if (distance > 0) params["distance"] = distance;
        params["durationMs"] = duration;
    } else if (cmd == "key") {
        std::vector<std::string> keys;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            keys.push_back(pos[i]);
        }
        if (keys.size() != 1) {
            std::cerr << "Error: key expects `<keycode|name>` (e.g. `back`, `home`, `enter`, `del`, `66`).\n";
            return 2;
        }
        int32_t resolved_key = 0;
        std::string kerr;
        if (!artlet::agent::resolve_android_keycode(keys[0], &resolved_key, &kerr)) {
            std::cerr << "Error: " << kerr << "\n";
            return 2;
        }
        params["keycode"] = static_cast<int64_t>(resolved_key);
    } else if (cmd == "text") {
        artlet::json::Value::Object selector_params;
        bool has_selector = false;
        bool has_clear = false;
        bool has_ime = false;
        bool after_ddash = false;
        std::vector<std::string> words;
        for (size_t i = 1; i < pos.size(); ++i) {
            if (!after_ddash && pos[i] == "--") {
                after_ddash = true;
                continue;
            }
            if (!after_ddash) {
                std::string perr;
                int r = try_parse_selector_flag(pos, i, &selector_params, &has_selector, &perr);
                if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
                if (r > 0) continue;
                r = try_parse_wait_idle_flag(pos, i, &params, &perr);
                if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
                if (r > 0) continue;
                std::string flag, inline_val;
                bool has_inline = false;
                split_flag_inline(pos[i], &flag, &inline_val, &has_inline);
                if ((flag == "--clear" || flag == "--replace") && !has_inline) {
                    params["clear"] = true;
                    has_clear = true;
                    continue;
                }
                if (flag == "--submit" && !has_inline) {
                    params["submit"] = true;
                    has_ime = true;
                    continue;
                }
                if (flag == "--ime-action") {
                    std::string v = has_inline ? inline_val : (i + 1 < pos.size() ? pos[++i] : "");
                    int32_t act = 0;
                    std::string ierr;
                    if (!artlet::agent::resolve_ime_action(v, &act, &ierr)) {
                        std::cerr << "Error: " << ierr << "\n";
                        return 2;
                    }
                    params["imeAction"] = v;
                    has_ime = true;
                    continue;
                }
                if (pos[i].rfind("--", 0) == 0) {
                    std::cerr << "Error: unknown text option: " << pos[i] << " (use `--` before text starting with `--`).\n";
                    return 2;
                }
            }
            words.push_back(pos[i]);
        }
        if (has_selector) {
            params["selector"] = artlet::json::Value(std::move(selector_params));
        }
        if (words.empty() && !has_clear && !has_ime) {
            std::cerr << "Error: text expects `[selector flags] [--clear] [--submit|--ime-action <act>] <string>`.\n";
            return 2;
        }
        if (!words.empty()) {
            std::string combined;
            for (size_t i = 0; i < words.size(); ++i) {
                if (i > 0) combined.push_back(' ');
                combined += words[i];
            }
            params["text"] = combined;
        }
    } else if (cmd == "clear-text") {
        rpc_method = "clear_text";
        bool has_selector = false;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_selector_flag(pos, i, &params, &has_selector, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            std::cerr << "Error: invalid clear-text argument: " << pos[i] << "\n";
            return 2;
        }
    } else if (cmd == "ime-action") {
        rpc_method = "ime_action";
        bool has_selector = false;
        std::string action = "auto";
        bool action_set = false;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_selector_flag(pos, i, &params, &has_selector, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            r = try_parse_wait_idle_flag(pos, i, &params, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            if (!action_set && !pos[i].empty() && pos[i][0] != '-') {
                action = pos[i];
                action_set = true;
                continue;
            }
            std::cerr << "Error: invalid ime-action argument: " << pos[i] << "\n";
            return 2;
        }
        int32_t act = 0;
        std::string ierr;
        if (!artlet::agent::resolve_ime_action(action, &act, &ierr)) {
            std::cerr << "Error: " << ierr << "\n";
            return 2;
        }
        params["action"] = action;
    } else if (cmd == "wait-for") {
        rpc_method = "wait_for";
        bool has_selector = false;
        bool has_activity = false;
        bool has_change = false;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string perr;
            int r = try_parse_selector_flag(pos, i, &params, &has_selector, &perr);
            if (r < 0) { std::cerr << "Error: " << perr << "\n"; return 2; }
            if (r > 0) continue;
            std::string flag, inline_val;
            bool has_inline = false;
            split_flag_inline(pos[i], &flag, &inline_val, &has_inline);
            auto take_val = [&](std::string* dst) -> bool {
                if (has_inline) { *dst = inline_val; return true; }
                if (i + 1 < pos.size()) { *dst = pos[++i]; return true; }
                return false;
            };
            if (flag == "--gone" && !has_inline) {
                params["gone"] = true;
            } else if (flag == "--change" && !has_inline) {
                params["change"] = true;
                has_change = true;
            } else if (flag == "--activity") {
                std::string v;
                if (!take_val(&v) || v.empty()) {
                    std::cerr << "Error: --activity requires an Activity class name or substring.\n";
                    return 2;
                }
                params["activity"] = v;
                has_activity = true;
            } else if (flag == "--timeout-ms" || flag == "--timeout") {
                std::string v;
                int64_t tms = 0;
                if (!take_val(&v) || !parse_i64_strict(v, &tms) || tms <= 0 || tms > 600000) {
                    std::cerr << "Error: wait-for timeout must be between 1 and 600000 ms.\n";
                    return 2;
                }
                params["timeoutMs"] = tms;
            } else if (flag == "--interval-ms" || flag == "--interval") {
                std::string v;
                int64_t ims = 0;
                if (!take_val(&v) || !parse_i64_strict(v, &ims) || ims < 16 || ims > 5000) {
                    std::cerr << "Error: --interval-ms must be between 16 and 5000 ms.\n";
                    return 2;
                }
                params["intervalMs"] = ims;
            } else if (flag == "--since-tree-version") {
                std::string v;
                int64_t ver = 0;
                if (!take_val(&v) || !parse_i64_strict(v, &ver) || ver < 0) {
                    std::cerr << "Error: --since-tree-version must be a non-negative integer.\n";
                    return 2;
                }
                params["sinceTreeVersion"] = ver;
                params["change"] = true;
                has_change = true;
            } else if (flag == "--since-frame") {
                std::string v;
                int64_t fid = 0;
                if (!take_val(&v) || !parse_i64_strict(v, &fid) || fid < 0) {
                    std::cerr << "Error: --since-frame must be a non-negative integer.\n";
                    return 2;
                }
                params["sinceFrameId"] = fid;
                params["change"] = true;
                has_change = true;
            } else if (flag == "--include-tree" && !has_inline) {
                params["includeTree"] = true;
            } else if (flag == "--compact" && !has_inline) {
                params["compact"] = true;
            } else if (flag == "--interactive" && !has_inline) {
                params["interactiveOnly"] = true;
            } else {
                std::cerr << "Error: invalid wait-for argument: " << pos[i] << "\n";
                return 2;
            }
        }
        if (!has_selector && !has_activity && !has_change) {
            std::cerr << "Error: wait-for requires a selector (`--text`, `--text-contains`, `--tag`, `--node`, `--role`, ...), `--activity <name>`, or `--change`.\n";
            return 2;
        }
    } else if (cmd == "resize") {
        if (pos.size() != 3 && pos.size() != 4) {
            std::cerr << "Error: resize expects `<width> <height> [dpi]`.\n";
            return 2;
        }
        auto parse_int_range = [](const std::string& s, int min_v, int max_v, int* out) -> bool {
            int val = 0;
            const auto end = s.data() + s.size();
            auto [ptr, ec] = std::from_chars(s.data(), end, val);
            if (ec != std::errc{} || ptr != end || val < min_v || val > max_v) {
                return false;
            }
            *out = val;
            return true;
        };
        int rw = 0, rh = 0, rdpi = 0;
        if (!parse_int_range(pos[1], 240, 4096, &rw) || !parse_int_range(pos[2], 240, 4096, &rh)) {
            std::cerr << "Error: resize width and height must be integers from 240 to 4096.\n";
            return 2;
        }
        params["width"] = static_cast<int64_t>(rw);
        params["height"] = static_cast<int64_t>(rh);
        if (pos.size() == 4) {
            if (!parse_int_range(pos[3], 120, 640, &rdpi)) {
                std::cerr << "Error: resize dpi must be an integer from 120 to 640.\n";
                return 2;
            }
            params["dpi"] = static_cast<int64_t>(rdpi);
        }
    } else if (cmd == "network") {
        if (pos.size() < 2) {
            std::cerr << "Error: network expects `offline`, `online`, `latency <ms>`, or `status`.\n";
            return 2;
        }
        const std::string& sub = pos[1];
        if (sub == "offline" && pos.size() == 2) {
            params["online"] = false;
        } else if (sub == "online" && pos.size() == 2) {
            params["online"] = true;
        } else if (sub == "latency" && pos.size() == 3) {
            int latency = 0;
            const auto& value = pos[2];
            const auto end = value.data() + value.size();
            auto [ptr, ec] = std::from_chars(value.data(), end, latency);
            if (ec != std::errc{} || ptr != end || latency < 0 || latency > 30000) {
                std::cerr << "Error: latency must be an integer from 0 to 30000 ms.\n";
                return 2;
            }
            params["latencyMs"] = latency;
        } else if (sub == "status" && pos.size() == 2) {
            // Query-only RPC.
        } else {
            std::cerr << "Error: network expects `offline`, `online`, `latency <ms>`, or `status`.\n";
            return 2;
        }
    } else if (cmd == "picker") {
        if (pos.size() < 2) {
            std::cerr << "Error: picker expects `set <path1> [path2...]`, `cancel`, or `clear`.\n";
            return 2;
        }
        const std::string& sub = pos[1];
        if (sub == "cancel" && pos.size() == 2) {
            params["action"] = "cancel";
        } else if (sub == "clear" && pos.size() == 2) {
            params["action"] = "clear";
        } else if (sub == "set" && pos.size() >= 3) {
            params["action"] = "set";
            artlet::json::Value::Array paths;
            for (size_t i = 2; i < pos.size(); ++i) {
                paths.emplace_back(pos[i]);
            }
            params["paths"] = artlet::json::Value(std::move(paths));
        } else {
            std::cerr << "Error: picker expects `set <path1> [path2...]`, `cancel`, or `clear`.\n";
            return 2;
        }
    } else if (cmd == "device") {
        if (pos.size() == 2 && pos[1] == "reload") {
            rpc_method = "device_reload";
        } else {
            std::cerr << "Error: device expects `reload`.\n";
            return 2;
        }
    } else if (cmd == "camera") {
        if (pos.size() == 2 && pos[1] == "status") {
            rpc_method = "camera_status";
        } else {
            std::cerr << "Error: camera expects `status`.\n";
            return 2;
        }
    } else if (cmd == "wait-idle") {
        rpc_method = "wait_idle";
        std::string mode = "ui";
        bool mode_set = false;
        for (size_t i = 1; i < pos.size(); ++i) {
            const std::string& a = pos[i];
            if ((a == "--timeout-ms" || a == "--timeout") && i + 1 < pos.size()) {
                int64_t tms = static_cast<int64_t>(std::stoll(pos[++i]));
                if (tms <= 0 || tms > 600000) {
                    std::cerr << "Error: wait-idle timeout must be between 1 and 600000 ms.\n";
                    return 2;
                }
                params["timeoutMs"] = tms;
            } else if (a == "--after-input" && i + 1 < pos.size()) {
                int64_t seq = static_cast<int64_t>(std::stoll(pos[++i]));
                if (seq < 0) {
                    std::cerr << "Error: --after-input must be non-negative.\n";
                    return 2;
                }
                params["afterInput"] = seq;
            } else if (!mode_set && !a.empty() && a[0] != '-') {
                mode = a;
                mode_set = true;
            } else {
                std::cerr << "Error: invalid wait-idle argument: " << a << "\n";
                return 2;
            }
        }
        params["mode"] = mode;
    } else if (cmd == "snapshot") {
        params["includeImage"] = true;
        for (size_t i = 1; i < pos.size(); ++i) {
            std::string flag, inline_val;
            bool has_inline = false;
            split_flag_inline(pos[i], &flag, &inline_val, &has_inline);
            auto take_val = [&](std::string* dst) -> bool {
                if (has_inline) { *dst = inline_val; return true; }
                if (i + 1 < pos.size()) { *dst = pos[++i]; return true; }
                return false;
            };
            if (flag == "--unmerged" && !has_inline) {
                params["unmerged"] = true;
            } else if (flag == "--compact" && !has_inline) {
                params["compact"] = true;
            } else if (flag == "--interactive" && !has_inline) {
                params["interactiveOnly"] = true;
            } else if (flag == "--annotate" && !has_inline) {
                params["annotate"] = true;
                snapshot_annotate = true;
            } else if (flag == "--max-dim") {
                std::string v;
                int64_t md = 0;
                if (!take_val(&v) || !parse_i64_strict(v, &md) || md < 128 || md > 4096) {
                    std::cerr << "Error: --max-dim must be an integer from 128 to 4096.\n";
                    return 2;
                }
                snapshot_max_dim = static_cast<uint32_t>(md);
            } else if (flag == "--scale") {
                std::string v;
                double sc = 0.0;
                if (!take_val(&v) || !parse_double_strict(v, &sc) || sc < 0.1 || sc > 1.0) {
                    std::cerr << "Error: --scale must be a number from 0.1 to 1.0.\n";
                    return 2;
                }
                snapshot_scale = sc;
            } else if (!pos[i].empty() && pos[i][0] != '-' && png_out.empty()) {
                png_out = pos[i];
            } else {
                std::cerr << "Error: invalid snapshot argument: " << pos[i] << "\n";
                return 2;
            }
        }
        if (png_out.empty()) {
            std::cerr << "Error: snapshot requires `<out.png>`.\n";
            return 2;
        }
    } else if (cmd == "frame-stats") {
        rpc_method = "frame_stats";
        for (size_t i = 1; i < pos.size(); ++i) {
            if (pos[i] == "--reset") {
                params["reset"] = true;
            } else if (pos[i] == "--samples") {
                params["includeSamples"] = true;
            } else {
                std::cerr << "Error: invalid frame-stats argument: " << pos[i] << "\n";
                return 2;
            }
        }
    } else {
        std::cerr << "Error: unknown ctl command: " << cmd << "\n";
        return 2;
    }

    artlet::agent::RpcResponse resp;
    std::string err;
    if (!artlet::agent::send_rpc(sock_path, rpc_method, artlet::json::Value(std::move(params)),
                                   &resp, &err)) {
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    if (resp.payload.has("error")) {
        std::cerr << "RPC error: " << resp.payload.get("error").dump() << "\n";
        if (resp.attached_fd >= 0) ::close(resp.attached_fd);
        return 1;
    }

    artlet::json::Value result = resp.payload.get("result");
    if (cmd == "snapshot") {
        if (resp.attached_fd < 0 || !result.has("image")) {
            std::cerr << "Error: snapshot response did not include shared-memory framebuffer\n";
            if (resp.attached_fd >= 0) ::close(resp.attached_fd);
            return 1;
        }
        const auto& img = result.get("image");
        uint32_t w = static_cast<uint32_t>(img.get("width").as_int());
        uint32_t h = static_cast<uint32_t>(img.get("height").as_int());
        uint32_t stride = static_cast<uint32_t>(img.get("stride").as_int());
        size_t byte_size = static_cast<size_t>(img.get("byteSize").as_int());

        auto shm = artlet::pal::SharedMemory::from_fd(resp.attached_fd, byte_size, /*read_only=*/true, &err);
        if (!shm.valid()) {
            std::cerr << "Error mapping snapshot SHM: " << err << "\n";
            ::close(resp.attached_fd);
            return 1;
        }

        uint32_t out_w = w;
        uint32_t out_h = h;
        artlet::gfx::compute_scaled_dimensions(w, h, snapshot_max_dim, snapshot_scale, &out_w, &out_h);
        const bool needs_transform = (out_w != w || out_h != h || snapshot_annotate);

        if (!needs_transform) {
            if (!artlet::gfx::write_png_rgba(png_out, w, h, stride, shm.data(), &err)) {
                std::cerr << "Error writing PNG: " << err << "\n";
                return 1;
            }
        } else {
            std::vector<uint8_t> rgba;
            if (!artlet::gfx::downscale_rgba_area(shm.data(), w, h, stride, out_w, out_h, &rgba)) {
                std::cerr << "Error scaling snapshot image\n";
                return 1;
            }
            if (snapshot_annotate && result.has("annotations") && result.get("annotations").is_array()) {
                std::vector<artlet::gfx::SomDrawBox> boxes;
                const auto& anns = result.get("annotations").as_array();
                boxes.reserve(anns.size());
                for (const auto& item : anns) {
                    if (!item.is_object() || !item.has("bounds") || !item.get("bounds").is_array()) continue;
                    const auto& b = item.get("bounds").as_array();
                    if (b.size() != 4) continue;
                    artlet::gfx::SomDrawBox box;
                    box.ref = static_cast<int32_t>(item.get("ref").as_int(0));
                    box.left = static_cast<int32_t>(b[0].as_int(0));
                    box.top = static_cast<int32_t>(b[1].as_int(0));
                    box.right = static_cast<int32_t>(b[2].as_int(0));
                    box.bottom = static_cast<int32_t>(b[3].as_int(0));
                    boxes.push_back(box);
                }
                artlet::gfx::draw_som_overlay(rgba.data(), out_w, out_h, out_w * 4u, w, h, boxes);
            }
            if (!artlet::gfx::write_png_rgba(png_out, out_w, out_h, out_w * 4u, rgba.data(), &err)) {
                std::cerr << "Error writing PNG: " << err << "\n";
                return 1;
            }
            if (result.is_object() && result.has("image") && result.get("image").is_object()) {
                auto& img_obj = result.as_object()["image"].as_object();
                img_obj["sourceWidth"] = static_cast<uint64_t>(w);
                img_obj["sourceHeight"] = static_cast<uint64_t>(h);
                img_obj["width"] = static_cast<uint64_t>(out_w);
                img_obj["height"] = static_cast<uint64_t>(out_h);
                img_obj["stride"] = static_cast<uint64_t>(out_w * 4u);
                img_obj["byteSize"] = static_cast<uint64_t>(rgba.size());
                img_obj["scale"] = (w > 0) ? (static_cast<double>(out_w) / static_cast<double>(w)) : 1.0;
                if (snapshot_annotate) img_obj["annotated"] = true;
            }
        }
    } else if (resp.attached_fd >= 0) {
        ::close(resp.attached_fd);
    }

    std::cout << result.dump() << "\n";
    if (cmd == "wait-for" && !result.get("matched").as_bool(false)) {
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 2;
    }
#if defined(__APPLE__)
    if (std::strcmp(argv[1], "prepare") == 0) {
        return artlet::cli::prepare_macos(argc, argv);
    }
#endif
    if (std::strcmp(argv[1], "ctl") == 0) {
        return run_ctl(argc, argv);
    }
    if (std::strcmp(argv[1], "doctor") == 0) {
        return artlet::cli::run_doctor(argc, argv, current_build_info());
    }

    artlet::cli::RunCliOptions cli_opts;
    std::string parse_err;
    if (!artlet::cli::parse_run_args(argc, argv, &cli_opts, &parse_err)) {
        std::cerr << "Error: " << parse_err << "\n";
        return 2;
    }
    if (cli_opts.show_help) {
        print_usage();
        return 0;
    }
    if (cli_opts.show_version) {
        std::cout << artlet::cli::format_version_string(current_build_info()) << "\n";
        return 0;
    }

    artlet::startup::mark("main");
#if defined(__APPLE__)
    // Each Android Looper needs a wake pipe and a kqueue. A login shell's
    // default of 256 descriptors can run out during concurrent SDK startup.
    rlimit files{};
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 4096) {
        files.rlim_cur = std::min<rlim_t>(4096, files.rlim_max);
        if (setrlimit(RLIMIT_NOFILE, &files) != 0)
            std::perror("Artlet: setrlimit(RLIMIT_NOFILE)");
    }
#endif
    const std::string& apk_path = cli_opts.apk_path;
    const std::string& packages_dir = cli_opts.packages_dir;
    const std::string& entry_class = cli_opts.entry_class;
    std::filesystem::path data_dir = cli_opts.data_dir;
    std::filesystem::path ephemeral_cleanup_dir;
    const std::string& runtime_pack_dir = cli_opts.runtime_pack_dir;
    const uint32_t width = cli_opts.width;
    const uint32_t height = cli_opts.height;
    const uint32_t dpi = cli_opts.dpi;
    const uint32_t logical_uid = cli_opts.logical_uid;
    const std::string& clock_choice = cli_opts.clock_choice;
    const std::string& renderer_choice = cli_opts.renderer_choice;
    const std::string& compat_mode = cli_opts.compat_mode;
    const std::string& webview_choice = cli_opts.webview_choice;
    const std::string& webview_plugins = cli_opts.webview_plugins;
    const std::string& window_mode_choice = cli_opts.window_mode_choice;
    const std::string& adb_port_choice = cli_opts.adb_port_choice;
    const uint32_t refresh_hz_override = cli_opts.refresh_hz_override;
    const uint32_t max_fps_cap = cli_opts.max_fps_cap;
    const bool headless = cli_opts.headless;
    const bool vsync_diag = cli_opts.vsync_diag;

    if (cli_opts.ephemeral) {
        std::string tmp_err;
        if (!artlet::cli::create_ephemeral_data_dir(&data_dir, &tmp_err)) {
            std::cerr << "Error: " << tmp_err << "\n";
            return 1;
        }
        ephemeral_cleanup_dir = data_dir;
    }

    if (!cli_opts.device_config.empty()) {
        ::setenv("ARTLET_DEVICE_CONFIG", cli_opts.device_config.c_str(), 1);
    }
    if (!cli_opts.audio_choice.empty()) {
        ::setenv("ARTLET_AUDIO", cli_opts.audio_choice.c_str(), 1);
    }
    if (!cli_opts.hw_video_choice.empty()) {
        ::setenv("ARTLET_HW_VIDEO", cli_opts.hw_video_choice.c_str(), 1);
    }
    if (cli_opts.virtual_status_bar) {
        ::setenv("ARTLET_VIRTUAL_STATUS_BAR", "1", 1);
    }
    if (cli_opts.virtual_nav_bar) {
        ::setenv("ARTLET_VIRTUAL_NAV_BAR", "1", 1);
    }
    if (cli_opts.status_bar_dp.has_value()) {
        ::setenv("ARTLET_STATUS_BAR_DP", std::to_string(*cli_opts.status_bar_dp).c_str(), 1);
    }
    if (cli_opts.nav_bar_dp.has_value()) {
        ::setenv("ARTLET_NAV_BAR_DP", std::to_string(*cli_opts.nav_bar_dp).c_str(), 1);
    }

#if defined(__APPLE__) && !defined(ARTLET_ENABLE_SDL)
    if (!headless) {
        cleanup_ephemeral_dir(ephemeral_cleanup_dir);
        std::cerr << "Error: this macOS build requires --headless for APKs. Rebuild with -DARTLET_ENABLE_SDL=ON for a window.\n";
        return 1;
    }
#endif

    std::string err;
    if (!artlet::pal::ensure_directory(data_dir, &err)) {
        cleanup_ephemeral_dir(ephemeral_cleanup_dir);
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    uint32_t camera_rtmp_mask = 0;
    if (cli_opts.camera_rtmp_choice == "back") {
        camera_rtmp_mask = 1u;
    } else if (cli_opts.camera_rtmp_choice == "front") {
        camera_rtmp_mask = 2u;
    } else if (cli_opts.camera_rtmp_choice == "both") {
        camera_rtmp_mask = 3u;
    }

    artlet::runtime::art::camera::CameraIngestConfig camera_ingest_cfg;
    camera_ingest_cfg.rtmp_slots_mask = camera_rtmp_mask;
    if (cli_opts.camera_port_choice == "auto") {
        camera_ingest_cfg.port = 0;
    } else {
        uint32_t parsed_cam_port = 1935;
        (void)artlet::cli::parse_uint32(cli_opts.camera_port_choice, &parsed_cam_port, 1u, 65535u);
        camera_ingest_cfg.port = static_cast<uint16_t>(parsed_cam_port);
    }
    camera_ingest_cfg.fit = (cli_opts.camera_fit_choice == "contain")
                                ? artlet::runtime::art::camera::CameraFitMode::Contain
                                : artlet::runtime::art::camera::CameraFitMode::Cover;
    if (cli_opts.camera_rotation_choice == "0") {
        camera_ingest_cfg.rotation = artlet::runtime::art::camera::CameraRotationMode::Deg0;
    } else if (cli_opts.camera_rotation_choice == "90") {
        camera_ingest_cfg.rotation = artlet::runtime::art::camera::CameraRotationMode::Deg90;
    } else if (cli_opts.camera_rotation_choice == "180") {
        camera_ingest_cfg.rotation = artlet::runtime::art::camera::CameraRotationMode::Deg180;
    } else if (cli_opts.camera_rotation_choice == "270") {
        camera_ingest_cfg.rotation = artlet::runtime::art::camera::CameraRotationMode::Deg270;
    } else {
        camera_ingest_cfg.rotation = artlet::runtime::art::camera::CameraRotationMode::Auto;
    }

    struct ScopedCameraIngestStop {
        ~ScopedCameraIngestStop() {
            artlet::runtime::art::camera::CameraIngestService::instance().stop();
        }
    } camera_ingest_guard;

    if (camera_rtmp_mask != 0) {
        ::setenv("ARTLET_CAMERA_DEFAULT_SLOTS", cli_opts.camera_rtmp_choice.c_str(), 1);
        auto& cam_reg = artlet::runtime::art::camera::CameraSourceRegistry::instance();
        cam_reg.set_default_enabled_slots(camera_rtmp_mask);
        cam_reg.set_data_dir(data_dir);
        std::string cam_cfg_err;
        (void)cam_reg.reload(&cam_cfg_err);
        if (!artlet::runtime::art::camera::CameraIngestService::instance().start(
                camera_ingest_cfg, &err)) {
            cleanup_ephemeral_dir(ephemeral_cleanup_dir);
            std::cerr << "Error starting RTMP camera ingest: " << err << "\n";
            return 1;
        }
    } else {
        ::unsetenv("ARTLET_CAMERA_DEFAULT_SLOTS");
        artlet::runtime::art::camera::CameraSourceRegistry::instance().set_live_transform(
            camera_ingest_cfg.fit, camera_ingest_cfg.rotation);
    }

    artlet::runtime::RendererMode renderer_mode = artlet::runtime::RendererMode::Auto;
    if (renderer_choice == "cpu") {
        renderer_mode = artlet::runtime::RendererMode::Cpu;
    } else if (renderer_choice == "gpu") {
        renderer_mode = artlet::runtime::RendererMode::Gpu;
    }

#if defined(__linux__) && defined(SYS_membarrier)
    prepare_art_barriers();
#endif

    if (vsync_diag) {
        artlet::gfx::FrameTelemetry::instance().set_enabled(true);
    }
    artlet::guest::procfs::configure_compat_4k_pages(cli_opts.compat_4k_pages);
    artlet::gfx::HostVsyncEngine::instance().set_refresh_rate_override(refresh_hz_override, 1);
    artlet::gfx::HostVsyncEngine::instance().set_max_fps_cap(max_fps_cap);

    bool freeform_mode = !headless;
    if (!window_mode_choice.empty()) {
        if (window_mode_choice == "freeform") {
            freeform_mode = true;
        } else if (window_mode_choice == "fixed") {
            freeform_mode = false;
        } else {
            std::cerr << "Error: invalid --window-mode value '" << window_mode_choice
                      << "' (expected freeform or fixed).\n";
            return 2;
        }
    }

    const uint64_t max_memory_bytes =
        cli_opts.max_memory_bytes.value_or(artlet::platform::default_memory_limit_bytes());

#if defined(ARTLET_ENABLE_SDL)
    artlet::audio::SdlAudio audio(headless);
    std::string sdl_err;
    bool window_ok = true;
    std::unique_ptr<artlet::gfx::SdlWindow> window;
    if (!headless) {
        artlet::gfx::SdlWindowOptions opts;
        opts.display_width = width;
        opts.display_height = height;
        opts.display_dpi = dpi;
        opts.freeform = freeform_mode;
        opts.gpu_allowed = renderer_choice != "cpu";
        opts.debug_info = cli_opts.debug_info;
        opts.memory_limit_bytes = max_memory_bytes;
#if defined(__APPLE__)
        opts.guest_backend = "ARM64-RW";
#elif defined(ARTLET_BUILD_ARM64_TRANSLATION)
        opts.guest_backend = "Dynarmic";
#else
        opts.guest_backend = "x86_64";
#endif
        window = std::make_unique<artlet::gfx::SdlWindow>(opts);
    }
#endif
    auto backend = std::make_unique<artlet::runtime::ArtRuntimeBackend>(packages_dir);
    backend->set_standalone_process(true);
    backend->set_renderer_mode(renderer_mode);
    backend->set_compat_mode(compat_mode);
    backend->set_webview(webview_choice, webview_plugins);
    backend->set_freeform_mode(freeform_mode);
#if defined(ARTLET_ENABLE_SDL)
    if (window) {
        const char* vdrv_env = std::getenv("SDL_VIDEODRIVER");
        const bool dummy_env = vdrv_env && std::strcmp(vdrv_env, "dummy") == 0;
        backend->set_wants_app_icon(!dummy_env);
    }
#endif

    artlet_runtime_config_t cfg{};
    cfg.api_version = ARTLET_RUNTIME_API_VERSION;
    cfg.runtime_pack_dir = runtime_pack_dir.empty() ? nullptr : runtime_pack_dir.c_str();
    std::string data_dir_str = data_dir.string();
    cfg.data_dir = data_dir_str.c_str();
    cfg.target_path = apk_path.c_str();
    cfg.entry_class = entry_class.empty() ? nullptr : entry_class.c_str();
    cfg.display_width = width;
    cfg.display_height = height;
    cfg.display_dpi = dpi;
    cfg.logical_uid = logical_uid;
    cfg.headless = headless ? 1u : 0u;
    cfg.clock_mode = (clock_choice == "controlled")
                         ? ARTLET_CLOCK_CONTROLLED
                         : ARTLET_CLOCK_REALTIME;

    bool adb_enabled = false;
    uint16_t adb_port_num = 0;
    if (!adb_port_choice.empty() && adb_port_choice != "off" && adb_port_choice != "none") {
        adb_enabled = true;
        if (adb_port_choice == "auto") {
            adb_port_num = 0;
        } else {
            uint32_t parsed_port = 0;
            if (!artlet::cli::parse_uint32(adb_port_choice, &parsed_port, 1u, 65535u)) {
                cleanup_ephemeral_dir(ephemeral_cleanup_dir);
                std::cerr << "Error: invalid --adb-port value '" << adb_port_choice
                          << "' (expected off, auto, or 1..65535).\n";
                return 2;
            }
            adb_port_num = static_cast<uint16_t>(parsed_port);
        }
    }

    // Lazily register process-wide VirtualShellHost metadata (zero allocation until used).
    // Log capture stays off unless --adb-port is enabled or `logcat` is invoked.
    {
        artlet::shell::ShellEnvConfig shell_cfg;
        shell_cfg.data_dir = data_dir;
        shell_cfg.runtime_pack_dir = runtime_pack_dir;
        shell_cfg.packages_dir = packages_dir;
        shell_cfg.logical_uid = logical_uid;
        shell_cfg.backend = backend.get();
        artlet::shell::VirtualShellHost::instance().configure(std::move(shell_cfg));
        if (adb_enabled) {
            artlet::shell::VirtualShellHost::instance().enable_log_capture(true);
        }
    }

    artlet::platform::MemoryWatchdog memory_watchdog;
    if (max_memory_bytes > 0) {
        memory_watchdog.start(
            max_memory_bytes,
            [backend_ptr = backend.get()](int32_t level) {
                backend_ptr->trim_memory(level);
            });
    }
    auto finish_backend = [&](int code) {
        artlet::runtime::art::camera::CameraIngestService::instance().stop();
        memory_watchdog.disarm_trim();
        return stop_backend(*backend, code, ephemeral_cleanup_dir);
    };

    artlet::startup::mark("backend_begin");
    auto prepare_window = [&]() {
#if defined(ARTLET_ENABLE_SDL)
        // Runs on the CLI main thread, including on Cocoa. Show only after
        // the VM and control server are ready in SdlWindow::run().
        if (window) {
            window_ok = window->prepare(/*hidden=*/true, &sdl_err);
            backend->set_wants_app_icon(window_ok && window->supports_window_icon());
        }
#endif
    };
    if (backend->start_with_task(cfg, &err, prepare_window) != ARTLET_OK) {
        std::cerr << "Error starting backend '" << backend->name() << "': " << err << "\n";
        artlet::shell::VirtualShellHost::instance().reset();
        return finish_backend(1);
    }

    std::filesystem::path sock_path = data_dir / "artlet.sock";
    artlet::agent::ControlServer server(sock_path, *backend);

    // Refresh metadata with resolved packageName and stop hook (still zero allocation).
    {
        artlet::shell::ShellEnvConfig shell_cfg;
        shell_cfg.data_dir = data_dir;
        shell_cfg.runtime_pack_dir = runtime_pack_dir;
        shell_cfg.packages_dir = packages_dir;
        shell_cfg.package_name = backend->status_json().get("packageName").as_string();
        shell_cfg.logical_uid = logical_uid;
        shell_cfg.backend = backend.get();
        shell_cfg.on_stop_requested = [&server]() { server.request_stop(); };
        artlet::shell::VirtualShellHost::instance().configure(std::move(shell_cfg));
    }

    std::unique_ptr<artlet::adb::AdbDeviceServer> adb_server;
    if (adb_enabled) {
        artlet::adb::AdbServerConfig adb_cfg;
        adb_cfg.port = adb_port_num;
        adb_cfg.use_shared_host = true;
        adb_cfg.shell_env.data_dir = data_dir;
        adb_cfg.shell_env.runtime_pack_dir = runtime_pack_dir;
        adb_cfg.shell_env.packages_dir = packages_dir;
        adb_cfg.shell_env.package_name = backend->status_json().get("packageName").as_string();
        adb_cfg.shell_env.logical_uid = logical_uid;
        adb_cfg.shell_env.backend = backend.get();
        adb_cfg.shell_env.on_stop_requested = [&server]() { server.request_stop(); };
        adb_server = std::make_unique<artlet::adb::AdbDeviceServer>();
        if (!adb_server->start(adb_cfg, &err)) {
            std::cerr << "Error starting ADB device server: " << err << "\n";
            artlet::shell::VirtualShellHost::instance().reset();
            return finish_backend(1);
        }
        server.set_aux_listener(adb_server->listen_fd(),
                                [&adb_server]() { adb_server->on_listen_readable(); });
    }

    if (!server.start(&err)) {
        std::cerr << "Error starting control server: " << err << "\n";
        if (adb_server) adb_server->stop();
        return finish_backend(1);
    }

    artlet::startup::mark("control_ready");
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::cout << "artlet running (backend=" << backend->name()
              << ", headless=" << (headless ? "true" : "false")
              << ", runtime=" << runtime_pack_dir << "[" << cli_opts.runtime_pack_source << "]"
              << ", data=" << data_dir.string() << "[" << cli_opts.data_dir_source << "]"
              << ", socket=" << sock_path.string();
    if (adb_server) {
        std::cout << ", adb=127.0.0.1:" << adb_server->bound_port();
    }
    if (auto& cam_ingest = artlet::runtime::art::camera::CameraIngestService::instance();
        cam_ingest.is_configured()) {
        if (cam_ingest.is_listening()) {
            const uint32_t mask = cam_ingest.rtmp_slots_mask();
            const char* keys = (mask == 3u) ? "back,front" : (mask == 1u ? "back" : "front");
            std::cout << ", camera_rtmp=rtmp://127.0.0.1:" << cam_ingest.bound_port()
                      << "/live[" << keys << "]";
        } else if (cam_ingest.is_decoder_unavailable()) {
            std::cout << ", camera_rtmp=decoder_unavailable";
        }
    }
    std::cout << ")\n" << std::flush;

    int exit_code = 0;
    if (!headless) {
#if defined(ARTLET_ENABLE_SDL)
        if (!window_ok || !window->run(
                *backend,
                [&]() {
                    // A dead main looper can no longer service a window, even if ART
                    // still has worker threads. Keep headless diagnostics available.
                    return g_sigint_received.load(std::memory_order_acquire) ||
                           server.stop_requested() || !backend->is_running();
                },
                &sdl_err)) {
            std::cerr << "SDL3 window error: " << sdl_err
                      << "\nHint: pass --headless when running without a desktop display.\n";
            exit_code = 1;
        }
        artlet::gfx::FrameTelemetry::instance().shutdown();
#if defined(__linux__)
        // A display-local EGLImage is only valid until SDL terminates its
        // EGLDisplay. Keep that window alive through HWUI and guest teardown.
        if (!artlet::gfx::WindowImage::sdl_display.load()) window.reset();
#else
        window.reset();
#endif
#else
        std::cerr << "Note: built without SDL3 (-DARTLET_ENABLE_SDL=ON); running in headless control-socket mode.\n";
        while (!g_sigint_received.load(std::memory_order_acquire) && !server.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
#endif
    } else {
        while (!g_sigint_received.load(std::memory_order_acquire) && !server.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }

    server.stop();
    if (adb_server) {
        adb_server->stop();
    }
    artlet::shell::VirtualShellHost::instance().reset();
    return finish_backend(exit_code);
}
