#include "platform/obb.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <unordered_set>
#include <unistd.h>
#include <vector>

namespace artlet::vfs::obb {
namespace {
using Byte = uint8_t;
uint32_t le16(const Byte* p) { return p[0] | (uint32_t(p[1]) << 8); }
uint32_t le32(const Byte* p) { return le16(p) | (le16(p + 2) << 16); }

// FAT12/16/32 reader for unencrypted Android jobb images. Do not mount a
// guest filesystem in the host kernel. Reject cross-linked cluster chains.
struct Fat {
    int fd;
    uint64_t length, table, table_size, data;
    uint32_t clusters, bytes, bits;
    std::unordered_set<uint32_t> used;

    bool read(uint64_t pos, void* out, size_t n) const {
        return pos <= length && n <= length - pos && pread(fd, out, n, pos) == ssize_t(n);
    }

    bool advance(uint32_t& cluster, uint64_t& offset) {
        uint32_t c = cluster;
        if (c < 2 || c - 2 >= clusters || !used.insert(c).second) return false;
        offset = data + uint64_t(c - 2) * bytes;
        uint64_t index = uint64_t(c) * bits / 8;
        size_t n = bits == 32 ? 4 : 2;
        Byte word[4]{};
        if (index + n > table_size || !read(table + index, word, n)) return false;
        cluster = le32(word);
        if (bits == 12) cluster = (cluster >> (c % 2 ? 4 : 0)) & 0xfff;
        if (bits == 32) cluster &= 0xfffffff;
        if (cluster >= (bits == 32 ? 0xffffff8u : (1u << bits) - 8)) cluster = 0;
        else if (cluster < 2 || cluster - 2 >= clusters) return false;
        return true;
    }

    static std::string long_name(const std::u16string& value) {
        std::string out;
        for (size_t i = 0; i < value.size(); ++i) {
            uint32_t c = value[i];
            if (!c || c == 0xffff) break;
            if (c >= 0xd800 && c <= 0xdbff && i + 1 < value.size() &&
                value[i+1] >= 0xdc00 && value[i+1] <= 0xdfff)
                c = 0x10000 + ((c - 0xd800) << 10) + value[++i] - 0xdc00;
            if (c >= 0xd800 && c <= 0xdfff) return {};
            if (c < 128) { out += char(c); continue; }
            if (c >= 65536) {
                out += char(0xf0 | (c >> 18));
                out += char(0x80 | ((c >> 12) & 63));
            } else if (c >= 2048) out += char(0xe0 | (c >> 12));
            if (c >= 2048) out += char(0x80 | ((c >> 6) & 63));
            else out += char(0xc0 | (c >> 6));
            out += char(0x80 | (c & 63));
        }
        return out;
    }

    bool directory(uint32_t first, const std::string& prefix, const Emit& emit,
                   unsigned depth, uint64_t fixed = 0, size_t size = 0) {
        if (depth > 48 || (!first && !size)) return false;
        std::u16string lfn;
        unsigned expected = 0;
        do {
            uint64_t pos = fixed;
            if (!fixed) {
                if (!advance(first, pos)) return false;
                size = bytes;
            }
            std::vector<Byte> block(size);
            if (!read(pos, block.data(), size)) return false;
            for (size_t off = 0; off + 32 <= size; off += 32) {
                const Byte* e = block.data() + off;
                if (!e[0]) return true;
                if (e[0] == 0xe5) { lfn.clear(); continue; }
                if (e[11] == 15) {
                    unsigned part = e[0] & 63;
                    if (!part || part > 20) return false;
                    if (e[0] & 64) { expected = part; lfn.assign(part * 13, 0); }
                    if (lfn.empty() || part != expected) return false;
                    size_t i = --expected * 13;
                    for (auto k : {1,3,5,7,9,14,16,18,20,22,24,28,30}) lfn[i++] = le16(e + k);
                    continue;
                }
                std::string leaf = long_name(lfn);
                lfn.clear();
                if ((e[11] & 8) || e[0] == '.') continue;
                if (leaf.empty()) {
                    for (int i = 0; i < 11; ++i) {
                        if (e[i] == ' ') continue;
                        if (i == 8) leaf += '.';
                        char c = char(e[i]);
                        if ((e[12] & (i < 8 ? 8 : 16)) && c >= 'A' && c <= 'Z') c += 32;
                        leaf += c;
                    }
                }
                if (leaf.empty() || leaf == "." || leaf == ".." || leaf.find('/') != leaf.npos)
                    return false;
                auto path = prefix + leaf;
                uint32_t cluster = le16(e + 26);
                if (bits == 32) cluster |= le16(e + 20) << 16;
                if (e[11] & 16) {
                    if (!emit(path, true, 0, {}) ||
                        !directory(cluster, path + "/", emit, depth + 1)) return false;
                    continue;
                }
                uint64_t file = 0;
                size_t available = 0;
                if (!emit(path, false, le32(e + 28), [&](void* out, size_t n) {
                    while (n) {
                        if (!available) {
                            if (!advance(cluster, file)) return false;
                            available = bytes;
                        }
                        auto take = std::min(n, available);
                        if (!read(file, out, take)) return false;
                        file += take;
                        available -= take;
                        out = static_cast<Byte*>(out) + take;
                        n -= take;
                    }
                    return true;
                })) return false;
            }
        } while (first);
        return true;
    }

    bool run(const Emit& emit) {
        Byte boot[512];
        if (!read(0, boot, 512) || le16(boot + 510) != 0xaa55) return false;
        uint32_t sector = le16(boot + 11), spc = boot[13], copies = boot[16];
        if (!std::has_single_bit(sector) || sector < 512 || sector > 4096 ||
            !std::has_single_bit(spc) || !copies || copies > 2) return false;
        bytes = sector * spc;
        uint64_t sectors = le16(boot + 19) ? le16(boot + 19) : le32(boot + 32);
        uint64_t fat = le16(boot + 22) ? le16(boot + 22) : le32(boot + 36);
        table = le16(boot + 14) * sector;
        table_size = fat * sector;
        auto root = table + copies * table_size;
        uint32_t root_size = le16(boot + 17) * 32;
        data = root + ((root_size + sector - 1) / sector) * sector;
        if (!table || !fat || sectors * sector > length || data >= sectors * sector) return false;
        clusters = (sectors * sector - data) / bytes;
        bits = clusters < 4085 ? 12 : clusters < 65525 ? 16 : 32;
        if (bits == 32) return directory(le32(boot + 44), "", emit, 0);
        return directory(0, "", emit, 0, root, root_size);
    }
};
}  // namespace

bool unpack_fat(int fd, uint64_t length, const Emit& emit) {
    Fat image{};
    image.fd = fd;
    image.length = length;
    return image.run(emit);
}
}  // namespace artlet::vfs::obb
