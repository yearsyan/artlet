// Copyright 2010 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Host adaptation of frameworks/base/libs/androidfw/ObbFile.cpp and the
// IMountService boundary. Only a completed private snapshot enters the VFS.
#include "platform/obb.hpp"
#include "platform/app_paths.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace artlet::vfs::obb {
namespace {
namespace fs = std::filesystem;
std::string package;
std::mutex lock;
std::atomic<uint64_t> serial{1};

struct Volume {
    std::string name, root;
    ~Volume() {
        std::error_code ec;
        if (!root.empty()) fs::remove_all(root, ec);
    }
};
std::map<std::string, std::unique_ptr<Volume>> volumes;

struct Source {
    explicit Source(const char* name) {
        fd = paths::open_host(AT_FDCWD, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK, 0);
        struct stat st{};
        if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0)
            length = st.st_size;
    }
    ~Source() { if (fd >= 0) close(fd); }
    int fd;
    uint64_t length = 0;
    bool signature = false;
    std::optional<Info> info() {
        // Little-endian footer: version, package version, flags, eight byte
        // salt, length-prefixed package, footer size and signature.
        uint32_t tag[2]{};
        if (length < 8 || pread(fd, tag, 8, length - 8) != 8 || tag[1] != 0x01059983)
            return {};
        signature = true;
        if (tag[0] < 25 || tag[0] > 32768 || tag[0] > length - 8) return {};
        length -= tag[0] + 8;
        uint32_t header[6];
        if (pread(fd, header, 24, length) != 24 || header[0] != 1 ||
            !header[5] || header[5] > tag[0] - 24) return {};
        std::string owner(header[5], '\0');
        if (pread(fd, owner.data(), owner.size(), length + 24) != ssize_t(owner.size()) ||
            owner.find('\0') != owner.npos) return {};
        return Info{owner, int32_t(header[1]), int32_t(header[2])};
    }
};

// No guest paths, links, permissions or devices are passed to an extractor.
// Every destination is a fresh file below a directory private to this mount.
bool extract(Source& source, const std::string& root) {
    uint64_t remaining = 4ull << 30;
    size_t count = 0;
    Emit emit = [&](const std::string& path, bool dir, uint64_t size, const Reader& read) {
        if (path.empty() || path.size() > 2048 || path.front() == '/' ||
            path.find('\\') != path.npos || path.find('\0') != path.npos ||
            ++count > 65536 || size > remaining) return false;
        fs::path target = root;
        for (const auto& part : fs::path(path)) {
            if (part == "..") return false;
            if (!part.empty() && part != ".") target /= part;
        }
        std::error_code ec;
        fs::create_directories(dir ? target : target.parent_path(), ec);
        if (ec || dir) return !ec;
        remaining -= size;
        int out = open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
        if (out < 0) return false;
        std::array<char, 32768> chunk;
        while (size) {
            size_t n = std::min<uint64_t>(chunk.size(), size);
            if (!read(chunk.data(), n) || write(out, chunk.data(), n) != ssize_t(n)) {
                close(out);
                return false;
            }
            size -= n;
        }
        return close(out) == 0;
    };
    uint8_t magic[2]{};
    if (pread(source.fd, magic, 2, 0) != 2) return false;
    if (magic[0] == 'P' && magic[1] == 'K') return unpack_zip(source.fd, emit);
    return source.signature && unpack_fat(source.fd, source.length, emit);
}
}  // namespace

void configure(std::string p) { package = std::move(p); }

std::optional<Info> scan(const char* name) {
    if (!name || !paths::installed()) return {};
    return Source(name).info();
}

int mount(const std::string& name, bool keyed) {
    if (!paths::installed() || keyed) return 21;
    auto file = paths::resolve(AT_FDCWD, name.c_str());
    if (file.empty()) return 25;
    {
        std::lock_guard guard(lock);
        if (volumes.contains(file)) return 24;
    }
    Source source(name.c_str());
    if (!source.length) return 21;
    auto info = source.info();
    if (source.signature && (!info || (info->flags & 2))) return 21;
    if (info && info->package != package) return 25;
    auto volume = std::make_unique<Volume>();
    char dir[] = "/tmp/artlet-obb-XXXXXX";
    if (!mkdtemp(dir)) return 20;
    // /tmp is a symlink on Darwin. VFS walks canonical components with
    // O_NOFOLLOW, including the private staging directory's ancestors.
    std::error_code ec;
    volume->root = fs::canonical(dir, ec).string();
    if (ec) { rmdir(dir); return 20; }
    if (!extract(source, dir)) return 21;
    volume->name = "/mnt/obb/" + std::to_string(serial++);
    std::lock_guard guard(lock);
    return volumes.try_emplace(file, std::move(volume)).second ? 1 : 24;
}

int unmount(const std::string& name) {
    auto file = paths::resolve(AT_FDCWD, name.c_str());
    std::unique_ptr<Volume> old;
    {
        std::lock_guard guard(lock);
        auto node = volumes.extract(file);
        if (!node) return 23;
        old = std::move(node.mapped());
    }
    return 2;
}

std::string mounted(const char* name) {
    auto file = paths::resolve(AT_FDCWD, name);
    std::lock_guard guard(lock);
    auto it = volumes.find(file);
    return it == volumes.end() ? std::string{} : it->second->name;
}

std::string resolve(const std::string& path) {
    std::lock_guard guard(lock);
    for (auto& [file, vol] : volumes) {
        if (path == vol->name || path.starts_with(vol->name + "/"))
            return vol->root + path.substr(vol->name.size());
    }
    return {};
}
}  // namespace artlet::vfs::obb
