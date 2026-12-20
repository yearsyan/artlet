#include "runtime/runtime_pack.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string_view>

#include "agent/json.hpp"
#include "artlet/runtime_api.h"

namespace artlet::runtime {

namespace {

bool parse_major_minor(std::string_view ver, std::string* out) {
    if (!ver.empty() && (ver.front() == 'v' || ver.front() == 'V')) {
        ver.remove_prefix(1);
    }
    size_t dot1 = ver.find('.');
    if (dot1 == std::string_view::npos || dot1 == 0) return false;
    size_t dot2 = ver.find_first_not_of("0123456789", dot1 + 1);
    if (dot2 == dot1 + 1) return false;
    for (size_t i = 0; i < dot1; ++i) {
        if (ver[i] < '0' || ver[i] > '9') return false;
    }
    std::string_view minor = (dot2 == std::string_view::npos)
                                 ? ver.substr(dot1 + 1)
                                 : ver.substr(dot1 + 1, dot2 - (dot1 + 1));
    if (minor.empty()) return false;
    *out = std::string(ver.substr(0, dot1)) + "." + std::string(minor);
    return true;
}

}  // namespace

std::string RuntimePackManifest::join_bootclasspath() const {
    std::ostringstream oss;
    for (size_t i = 0; i < bootclasspath.size(); ++i) {
        if (i > 0) oss << ':';
        oss << bootclasspath[i].string();
    }
    return oss.str();
}

std::string RuntimePackManifest::join_csv(const std::vector<std::string>& items) {
    std::ostringstream oss;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << ',';
        oss << items[i];
    }
    return oss.str();
}

bool load_runtime_pack_manifest(const std::filesystem::path& pack_dir,
                                RuntimePackManifest* out_manifest,
                                std::string* error) {
    if (!out_manifest) {
        if (error) *error = "null out_manifest";
        return false;
    }

    std::filesystem::path manifest_path = pack_dir / "manifest.json";
    std::ifstream ifs(manifest_path);
    if (!ifs) {
        if (error) *error = "runtime pack manifest not found: " + manifest_path.string();
        return false;
    }

    std::ostringstream ss;
    ss << ifs.rdbuf();
    json::Value root;
    std::string parse_err;
    if (!json::parse(ss.str(), root, &parse_err)) {
        if (error) *error = "invalid manifest.json: " + parse_err;
        return false;
    }

    RuntimePackManifest m;
    m.root_dir = std::filesystem::weakly_canonical(pack_dir);
    m.runtime_api_version = static_cast<uint32_t>(root.get("runtimeApiVersion").as_int(0));
    m.android_api_level = static_cast<uint32_t>(root.get("androidApiLevel").as_int(0));
    m.artlet_version = root.get("artletVersion").as_string();
    m.aosp_tag = root.get("aospTag").as_string();
    m.host_abi = root.get("hostAbi").as_string();

    if (m.runtime_api_version != ARTLET_RUNTIME_API_VERSION) {
        if (error) {
            *error = "incompatible runtimeApiVersion in manifest.json (got " +
                     std::to_string(m.runtime_api_version) + ", expected " +
                     std::to_string(ARTLET_RUNTIME_API_VERSION) + ")";
        }
        return false;
    }

#ifdef ARTLET_VERSION_STRING
    if (!m.artlet_version.empty()) {
        std::string pack_mm, cli_mm;
        if (!parse_major_minor(m.artlet_version, &pack_mm) ||
            (parse_major_minor(ARTLET_VERSION_STRING, &cli_mm) && pack_mm != cli_mm)) {
            if (error) {
                *error = "incompatible Runtime Pack version '" + m.artlet_version +
                         "' for Artlet CLI " + ARTLET_VERSION_STRING +
                         " (major.minor must match)";
            }
            return false;
        }
    }
#endif

#if defined(__APPLE__)
    if (m.host_abi != "darwin-arm64") {
        if (error) *error = "expected a darwin-arm64 Runtime Pack, got " + m.host_abi;
        return false;
    }
#else
    if (m.host_abi == "darwin-arm64") {
        if (error) *error = "darwin-arm64 Runtime Pack requires macOS on Apple Silicon";
        return false;
    }
#endif

    auto resolve = [&](const std::string& rel) -> std::filesystem::path {
        if (rel.empty()) return {};
        std::filesystem::path p(rel);
        return p.is_absolute() ? p : (m.root_dir / p);
    };

    m.libart_path = resolve(root.get("libart").as_string("lib64/libart.so"));
    m.libandroid_runtime_path = resolve(root.get("libandroidRuntime").as_string("lib64/libandroid_runtime.so"));
    m.framework_res_path = resolve(root.get("frameworkRes").as_string("framework/framework-res.apk"));
    m.icu_dir = resolve(root.get("icuDir").as_string("com.android.i18n"));
    m.icu_data_file = resolve(root.get("icuDataFile").as_string());
    m.tzdata_dir = resolve(root.get("tzdataDir").as_string("com.android.tzdata"));
    m.fonts_dir = resolve(root.get("fontsDir").as_string("fonts"));

    if (root.has("bootclasspath") && root.get("bootclasspath").is_array()) {
        for (const auto& entry : root.get("bootclasspath").as_array()) {
            std::string rel = entry.as_string();
            if (!rel.empty()) {
                m.bootclasspath.push_back(resolve(rel));
            }
        }
    }

    auto read_str_array = [&](const char* key, std::vector<std::string>& dst) {
        if (root.has(key) && root.get(key).is_array()) {
            for (const auto& elem : root.get(key).as_array()) {
                std::string s = elem.as_string();
                if (!s.empty()) dst.push_back(std::move(s));
            }
        }
    };

    read_str_array("capabilities", m.capabilities);
    read_str_array("coreNativeClasses", m.core_native_classes);
    read_str_array("graphicsNativeClasses", m.graphics_native_classes);
    read_str_array("extraVmArgs", m.extra_vm_args);

    if (root.has("graphics") && root.get("graphics").is_object()) {
        const auto& gfx = root.get("graphics");
        m.graphics.bridge_version = static_cast<uint32_t>(gfx.get("bridgeVersion").as_int(0));
        m.graphics.minimum_gles_version = static_cast<uint32_t>(gfx.get("minimumGlesVersion").as_int(0));
        m.graphics.native_window = gfx.get("nativeWindow").as_bool(false);
        m.graphics.hardware_buffer = gfx.get("hardwareBuffer").as_string("");
        if (gfx.has("backends") && gfx.get("backends").is_array()) {
            for (const auto& b : gfx.get("backends").as_array()) {
                std::string s = b.as_string();
                if (!s.empty()) m.graphics.backends.push_back(std::move(s));
            }
        }
    }

    if (!std::filesystem::exists(m.libart_path)) {
        if (error) *error = "libart not found at: " + m.libart_path.string();
        return false;
    }

    const auto supports = [&](const char* capability) {
        return std::find(m.capabilities.begin(), m.capabilities.end(), capability) != m.capabilities.end();
    };
    if (supports("ndk-resources")) {
#if defined(__APPLE__)
        auto ndk = m.root_dir / "lib64/libandroid_artlet.dylib";
#else
        auto ndk = m.root_dir / "lib64/libandroid_artlet.so";
#endif
        if (!std::filesystem::is_regular_file(ndk)) {
            if (error) *error = "Missing Runtime Pack NDK resource library: " + ndk.string();
            return false;
        }
    }
#if defined(__APPLE__)
    // Report incomplete packs before ART enters fatal boot-class loading.
    if (m.bootclasspath.empty()) {
        if (error) *error = "empty bootclasspath in Darwin Runtime Pack";
        return false;
    }
    auto files = m.bootclasspath;
    if (!m.core_native_classes.empty()) {
        files.push_back(m.libandroid_runtime_path);
        files.push_back(m.framework_res_path);
        files.push_back(m.root_dir / "lib64/libjavacrypto.dylib");
    }
    if (supports("arm64-native-bridge") && !supports("opaque-native-bridge-handles")) {
        if (error) *error = "Update the Darwin Runtime Pack: missing opaque-native-bridge-handles";
        return false;
    }
    // Older Darwin ART builds abort inside the ELF dlopen path.
    if (!supports("boot-image-verify") &&
        std::any_of(m.extra_vm_args.begin(), m.extra_vm_args.end(),
                    [](const std::string& arg) { return arg.rfind("-Ximage:", 0) == 0; })) {
        if (error) *error = "Darwin boot images require a boot-image-verify Runtime Pack";
        return false;
    }
    if (supports("offscreen-activity")) {
        const auto& core = m.core_native_classes;
        if (!supports("software-graphics") ||
            !m.has_graphics_class("android.graphics.HardwareRenderer") ||
            !m.has_graphics_class("android.graphics.ImageDecoder") ||
            std::find(core.begin(), core.end(), "android.view.MotionEvent") == core.end() ||
            std::find(core.begin(), core.end(), "android.database.sqlite.SQLiteConnection") == core.end()) {
            if (error) *error = "incomplete Darwin offscreen-activity manifest";
            return false;
        }
    }
    if (supports("software-graphics")) {
        // ART uses this list to decide whether to load the system font map.
        if (!m.graphics.supports_backend("cpu") || m.core_native_classes.empty() ||
            !m.has_graphics_class("android.graphics.Typeface") ||
            !m.has_graphics_class("android.graphics.Bitmap") ||
            !m.has_graphics_class("android.graphics.Canvas") ||
            !m.has_graphics_class("android.graphics.RenderNode")) {
            if (error) *error = "incomplete Darwin software-graphics manifest";
            return false;
        }
        for (const char* name : {"font_fallback.xml", "fonts.xml", "Roboto-Regular.ttf",
                                 "RobotoFlex-Regular.ttf", "DroidSansMono.ttf", "DroidSansFallback.ttf"}) {
            files.push_back(m.fonts_dir / name);
        }
    }
    files.push_back(m.icu_data_file);
    files.push_back(m.tzdata_dir / "etc/tz/versioned/10/tzdata");
    for (const char* name : {"libicu_jni.so", "libjavacore.so", "libopenjdk.so"}) {
        files.push_back(m.root_dir / "lib64" / name);
    }
    for (const auto& file : files) {
        if (!std::filesystem::is_regular_file(file)) {
            if (error) *error = "missing Darwin Runtime Pack file: " + file.string();
            return false;
        }
    }
#else
    if (m.android_api_level >= 37 && !supports("opaque-native-bridge-handles")) {
        if (error) *error = "Update the Linux Runtime Pack: missing opaque-native-bridge-handles";
        return false;
    }
#endif
    *out_manifest = std::move(m);
    return true;
}

}  // namespace artlet::runtime
