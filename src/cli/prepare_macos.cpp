#include "cli/prepare_macos.hpp"

#include <cerrno>
#include <crt_externs.h>
#include <spawn.h>
#include <sys/wait.h>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "cli/cli_config.hpp"
#include "platform/pal.hpp"
#include "runtime/runtime_pack.hpp"

namespace artlet::cli {

int prepare_macos(int argc, char** argv) {
    const bool worker = argc >= 4 && std::string_view(argv[2]) == "--group";
    const int first = worker ? 4 : 2;
    std::string cli_pack;
    for (int i = first; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            std::cout << "Usage: artlet prepare [--runtime-pack <dir>]\n"
                      << "  Uses --runtime-pack, ARTLET_RUNTIME_PACK, or <exe_dir>/runtime if present.\n";
            return 0;
        } else if (arg == "--runtime-pack" && i + 1 < argc && *argv[i + 1]) {
            cli_pack = argv[++i];
        } else if (arg.rfind("--runtime-pack=", 0) == 0 && arg.size() > 15) {
            cli_pack = std::string(arg.substr(15));
        } else {
            std::cerr << "Usage: artlet prepare [--runtime-pack <dir>]\n";
            return 2;
        }
    }
    auto exe = pal::executable_path().string();
    if (exe.empty()) {
        std::cerr << "Cannot resolve Artlet executable path\n";
        return 1;
    }
    const auto dir = std::filesystem::path(exe).parent_path();
    std::string error;
    std::vector<std::filesystem::path> images;
    auto resolved = resolve_optional_runtime_pack(cli_pack, dir);
    if (!resolved.ok) {
        std::cerr << "[prepare] " << resolved.error << '\n';
        return 1;
    }
    const bool has_pack = resolved.found;
    std::string resolved_pack_str;
    if (has_pack) {
        const auto& pack = resolved.manifest;
        resolved_pack_str = pack.root_dir.string();
        images.push_back(pack.libart_path);
        if (!pack.libandroid_runtime_path.empty()) images.push_back(pack.libandroid_runtime_path);
        for (const auto* name : {"libjavacore.so", "libopenjdk.so", "libicu_jni.so",
                                "libjavacrypto.dylib", "libEGL.dylib", "libGLESv2.dylib"}) {
            const auto path = pack.root_dir / "lib64" / name;
            std::error_code ec;
            if (std::filesystem::exists(path, ec)) images.push_back(path);
            if (ec) {
                std::cerr << "[prepare] " << path << " failed: " << ec.message() << '\n';
                return 1;
            }
        }
    }
    for (const auto* name : {"libmedia_jni.dylib", "libsoundpool.dylib", "libstats_jni.dylib",
                            "librs_jni.dylib",
                            "libaudioeffect_jni.dylib",
                            "libframework-connectivity-jni.dylib",
                            "libframework-connectivity-tiramisu-jni.dylib", "libartlet_nb.dylib"}) {
        images.push_back(dir / name);
    }
    // dyld serializes dlopen within a process. Use a bounded number of independent
    // loaders at install time, and wait for every check even on partial failure.
    const size_t groups = has_pack ? 4 : 3;
    auto load_group = [&](size_t group) {
        std::vector<pal::DynamicLibrary> libraries;
        for (size_t i = group; i < images.size(); i += groups) {
            const auto& path = images[i];
            const auto start = std::chrono::steady_clock::now();
            if (!libraries.emplace_back().open(path, false, &error)) {
                std::cerr << "[prepare] " << path << " failed: " << error << '\n';
                return false;
            }
            const std::chrono::duration<double, std::milli> elapsed =
                    std::chrono::steady_clock::now() - start;
            std::cout << "[prepare] " << path.filename().string() << ' ' << elapsed.count() << " ms\n";
        }
        return true;
    };

    if (worker) {
        const std::string_view id(argv[3]);
        if (id.size() != 1 || id[0] < '1' || id[0] >= '0' + static_cast<int>(groups)) return 2;
        return load_group(static_cast<size_t>(id[0] - '0')) ? 0 : 1;
    }
    std::vector<pid_t> children;
    bool ok = true;
    for (size_t i = 1; i < groups; ++i) {
        pid_t pid;
        char option[] = "--group";
        char pack_flag[] = "--runtime-pack";
        auto id = std::to_string(i);
        char* args[] = {exe.data(), argv[1], option, id.data(),
                        has_pack ? pack_flag : nullptr,
                        has_pack ? resolved_pack_str.data() : nullptr, nullptr};
        if (posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, *_NSGetEnviron()) == 0) {
            children.push_back(pid);
        } else {
            ok &= load_group(i);
        }
    }
    ok &= load_group(0);
    for (pid_t pid : children) {
        int status = 0;
        pid_t result;
        do {
            result = waitpid(pid, &status, 0);
        } while (result < 0 && errno == EINTR);
        if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) ok = false;
    }
    return ok ? 0 : 1;
}

}  // namespace artlet::cli
