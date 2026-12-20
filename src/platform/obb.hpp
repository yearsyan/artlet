#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace artlet::vfs::obb {

struct Info {
    std::string package;
    int32_t version, flags;
};
using Reader = std::function<bool(void*, size_t)>;
using Emit = std::function<bool(const std::string&, bool, uint64_t, const Reader&)>;
bool unpack_zip(int fd, const Emit&);
bool unpack_fat(int fd, uint64_t length, const Emit&);

std::optional<Info> scan(const char* name);
int mount(const std::string& name, bool keyed);
int unmount(const std::string& name);
std::string mounted(const char* name);
std::string resolve(const std::string& path);
void configure(std::string package);

}  // namespace artlet::vfs::obb
