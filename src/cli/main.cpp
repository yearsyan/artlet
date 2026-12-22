#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <iostream>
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
#include "cli/cli_config.hpp"
#include "shell/shell_host.hpp"
#include "agent/json.hpp"
#include "artlet/runtime_api.h"
#include "graphics/frame_telemetry.hpp"
#include "graphics/framebuffer.hpp"
#include "graphics/host_vsync.hpp"
#if defined(ARTLET_ENABLE_SDL)
#include "graphics/sdl_window.hpp"
#include "audio/pcm.hpp"
#endif
#include "platform/memory_watchdog.hpp"
#include "platform/pal.hpp"
#include "platform/startup_trace.hpp"
#include "runtime/art_backend.hpp"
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

int run_ctl(int argc, char** argv) {
    std::filesystem::path data_dir;
    std::vector<std::string> pos;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--data-dir" && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (arg.rfind("--data-dir=", 0) == 0) {
            data_dir = arg.substr(std::strlen("--data-dir="));
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else {
            pos.push_back(std::move(arg));
        }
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

    if (cmd == "compat") {
        if (pos.size() != 1) {
            std::cerr << "Error: compat takes no arguments.\n";
            return 2;
        }
    } else if (cmd == "status" || cmd == "stop") {
        // No extra params required.
    } else if (cmd == "tree") {
        if (pos.size() >= 2 && pos[1] == "--unmerged") {
            params["unmerged"] = true;
        }
    } else if (cmd == "advance-clock") {
        if (pos.size() != 2) {
            std::cerr << "Error: advance-clock expects `<ms>`.\n";
            return 2;
        }
        rpc_method = "advance_clock";
        params["deltaMs"] = static_cast<int64_t>(std::stoll(pos[1]));
    } else if (cmd == "tap") {
        if (pos.size() == 3 && pos[1] == "--tag") {
            params["tag"] = pos[2];
        } else if (pos.size() == 3) {
            params["x"] = static_cast<int64_t>(std::stoll(pos[1]));
            params["y"] = static_cast<int64_t>(std::stoll(pos[2]));
        } else {
            std::cerr << "Error: tap expects `<x> <y>` or `--tag <testTag>`.\n";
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
            if (pos.size() != 4) {
                std::cerr << "Error: touch " << action << " expects `<x> <y>`.\n";
                return 2;
            }
            params["x"] = static_cast<int64_t>(std::stoll(pos[2]));
            params["y"] = static_cast<int64_t>(std::stoll(pos[3]));
        } else {
            std::cerr << "Error: unknown touch action: " << action << " (expected down|move|up|cancel).\n";
            return 2;
        }
    } else if (cmd == "swipe") {
        if (pos.size() != 5 && pos.size() != 6) {
            std::cerr << "Error: swipe expects `<x1> <y1> <x2> <y2> [duration_ms]`.\n";
            return 2;
        }
        params["x1"] = static_cast<int64_t>(std::stoll(pos[1]));
        params["y1"] = static_cast<int64_t>(std::stoll(pos[2]));
        params["x2"] = static_cast<int64_t>(std::stoll(pos[3]));
        params["y2"] = static_cast<int64_t>(std::stoll(pos[4]));
        if (pos.size() == 6) {
            params["durationMs"] = static_cast<int64_t>(std::stoll(pos[5]));
        }
    } else if (cmd == "long-press") {
        rpc_method = "long_press";
        if (pos.size() >= 3 && pos[1] == "--tag" && (pos.size() == 3 || pos.size() == 4)) {
            params["tag"] = pos[2];
            if (pos.size() == 4) {
                params["durationMs"] = static_cast<int64_t>(std::stoll(pos[3]));
            }
        } else if (pos.size() == 3 || pos.size() == 4) {
            params["x"] = static_cast<int64_t>(std::stoll(pos[1]));
            params["y"] = static_cast<int64_t>(std::stoll(pos[2]));
            if (pos.size() == 4) {
                params["durationMs"] = static_cast<int64_t>(std::stoll(pos[3]));
            }
        } else {
            std::cerr << "Error: long-press expects `<x> <y> [duration_ms]` or `--tag <testTag> [duration_ms]`.\n";
            return 2;
        }
    } else if (cmd == "scroll") {
        std::string tag;
        std::string direction;
        int64_t distance = 0;
        int64_t duration = 320;
        for (size_t i = 1; i < pos.size(); ++i) {
            const std::string& a = pos[i];
            if (a == "--tag" && i + 1 < pos.size()) {
                tag = pos[++i];
            } else if (a == "--down" || a == "down") {
                direction = "down";
            } else if (a == "--up" || a == "up") {
                direction = "up";
            } else if (a == "--left" || a == "left") {
                direction = "left";
            } else if (a == "--right" || a == "right") {
                direction = "right";
            } else if (a == "--distance" && i + 1 < pos.size()) {
                distance = static_cast<int64_t>(std::stoll(pos[++i]));
            } else if (a == "--duration" && i + 1 < pos.size()) {
                duration = static_cast<int64_t>(std::stoll(pos[++i]));
            } else {
                std::cerr << "Error: invalid scroll argument: " << a << "\n";
                return 2;
            }
        }
        if (direction.empty()) {
            std::cerr << "Error: scroll requires one of --down, --up, --left, --right.\n";
            return 2;
        }
        if (!tag.empty()) params["tag"] = tag;
        params["direction"] = direction;
        if (distance > 0) params["distance"] = distance;
        params["durationMs"] = duration;
    } else if (cmd == "key") {
        if (pos.size() != 2) {
            std::cerr << "Error: key expects `<android_keycode>`.\n";
            return 2;
        }
        params["keycode"] = static_cast<int64_t>(std::stoll(pos[1]));
    } else if (cmd == "text") {
        if (pos.size() < 2) {
            std::cerr << "Error: text expects `<string>`.\n";
            return 2;
        }
        std::string combined;
        for (size_t i = 1; i < pos.size(); ++i) {
            if (i > 1) combined.push_back(' ');
            combined += pos[i];
        }
        params["text"] = combined;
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
        if (pos.size() < 2) {
            std::cerr << "Error: snapshot requires `<out.png>`.\n";
            return 2;
        }
        png_out = pos[1];
        params["includeImage"] = true;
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

    const auto& result = resp.payload.get("result");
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
        if (!artlet::gfx::write_png_rgba(png_out, w, h, stride, shm.data(), &err)) {
            std::cerr << "Error writing PNG: " << err << "\n";
            return 1;
        }
    } else if (resp.attached_fd >= 0) {
        ::close(resp.attached_fd);
    }

    std::cout << result.dump() << "\n";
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
        memory_watchdog.disarm_trim();
        return stop_backend(*backend, code, ephemeral_cleanup_dir);
    };

    artlet::startup::mark("backend_begin");
    auto prepare_window = [&]() {
#if defined(ARTLET_ENABLE_SDL)
        // Runs on the CLI main thread, including on Cocoa. Show only after
        // the VM and control server are ready in SdlWindow::run().
        if (window) window_ok = window->prepare(/*hidden=*/true, &sdl_err);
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
        window.reset();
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
