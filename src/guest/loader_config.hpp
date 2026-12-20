#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace artlet::guest {

struct GuestLoaderConfig {
    uint32_t logical_uid = 10000;
    uint32_t android_api_level = 37;
    std::string runtime_pack_lib64;
    std::vector<std::string> search_paths;
};

}  // namespace artlet::guest
