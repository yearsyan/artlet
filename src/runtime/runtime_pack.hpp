#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace artlet::runtime {

struct RuntimePackGraphicsInfo {
    uint32_t bridge_version = 0;
    uint32_t minimum_gles_version = 0;
    bool native_window = false;
    std::string hardware_buffer;
    std::vector<std::string> backends;

    bool supports_backend(const std::string& name) const {
        return std::find(backends.begin(), backends.end(), name) != backends.end();
    }
};

struct RuntimePackManifest {
    uint32_t runtime_api_version = 0;
    uint32_t android_api_level = 0;
    std::string artlet_version;
    std::string aosp_tag;
    std::string host_abi;
    std::filesystem::path root_dir;
    std::filesystem::path libart_path;
    std::filesystem::path libandroid_runtime_path;
    std::filesystem::path framework_res_path;
    std::filesystem::path icu_dir;
    std::filesystem::path icu_data_file;
    std::filesystem::path tzdata_dir;
    std::filesystem::path fonts_dir;
    std::vector<std::filesystem::path> bootclasspath;
    std::vector<std::string> capabilities;
    std::vector<std::string> core_native_classes;
    std::vector<std::string> graphics_native_classes;
    std::vector<std::string> extra_vm_args;
    RuntimePackGraphicsInfo graphics;

    bool has_graphics_class(const std::string& cls) const {
        return std::find(graphics_native_classes.begin(), graphics_native_classes.end(), cls) !=
               graphics_native_classes.end();
    }

    std::string join_bootclasspath() const;
    static std::string join_csv(const std::vector<std::string>& items);
};

bool load_runtime_pack_manifest(const std::filesystem::path& pack_dir,
                                RuntimePackManifest* out_manifest,
                                std::string* error = nullptr);

}  // namespace artlet::runtime
