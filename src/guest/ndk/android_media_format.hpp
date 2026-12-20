#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <variant>
#include <vector>

namespace artlet::guest::ndk_media {

constexpr int32_t ok = 0, unknown = -10000, unsupported = -10002, invalid_object = -10003,
                  invalid_parameter = -10004, invalid_operation = -10005;

using Bytes = std::vector<uint8_t>;
struct Rect { int32_t left, top, right, bottom; };
using Value = std::variant<int32_t, int64_t, float, double, size_t, std::string, Bytes, Rect>;
struct Format {
    // node storage keeps borrowed strings and buffers valid when unrelated keys change
    std::map<std::string, Value, std::less<>> items;
    std::string text;
};

} // namespace artlet::guest::ndk_media
