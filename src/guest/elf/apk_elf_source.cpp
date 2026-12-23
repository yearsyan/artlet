#include "platform/app_paths.hpp"
#include "guest/elf/apk_elf_source.hpp"
#include "guest/proc_maps.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>

#include "guest/elf/elf_format.hpp"

namespace artlet::guest::elf {

namespace {

constexpr uint32_t kZipEocdSig = 0x06054b50u;
constexpr uint32_t kZipCdSig = 0x02014b50u;
constexpr uint32_t kZipLfhSig = 0x04034b50u;
constexpr uint32_t kZip64LocatorSig = 0x07064b50u;
constexpr uint32_t kZip64EocdSig = 0x06064b50u;
constexpr uint16_t kZipMethodStored = 0;
constexpr uint64_t kMaxElfImageBytes = static_cast<uint64_t>(INT32_MAX);

uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* p) {
    return static_cast<uint64_t>(read_u32_le(p)) |
           (static_cast<uint64_t>(read_u32_le(p + 4)) << 32);
}

bool validate_elf64_header(const uint8_t* data, size_t size, std::string* error, uint16_t machine) {
    if (size < sizeof(Elf64Ehdr)) {
        if (error) *error = "ELF image smaller than ELF64 header";
        return false;
    }
    Elf64Ehdr eh{};
    std::memcpy(&eh, data, sizeof(eh));
    if (eh.e_ident[0] != kElfMag0 || eh.e_ident[1] != kElfMag1 ||
        eh.e_ident[2] != kElfMag2 || eh.e_ident[3] != kElfMag3) {
        if (error) *error = "invalid ELF magic";
        return false;
    }
    if (eh.e_ident[4] != kElfClass64 || eh.e_ident[5] != kElfData2Lsb ||
        eh.e_ident[6] != kEvCurrent) {
        if (error) *error = "unsupported ELF class/endianness (expected ELF64 little-endian)";
        return false;
    }
    if (eh.e_type != kEtDyn) {
        if (error) *error = "unsupported ELF type (expected ET_DYN shared object)";
        return false;
    }
    if (eh.e_machine != machine) {
        if (error) *error = "unsupported ELF machine ABI";
        return false;
    }
    if (eh.e_phentsize != sizeof(Elf64Phdr) || eh.e_phnum == 0) {
        if (error) *error = "invalid ELF64 program header table";
        return false;
    }
    if (eh.e_phoff > size || static_cast<uint64_t>(eh.e_phnum) * sizeof(Elf64Phdr) > size - eh.e_phoff) {
        if (error) *error = "ELF64 program header table exceeds file bounds";
        return false;
    }
    return true;
}

bool read_directory(std::ifstream& file, uint64_t file_size,
                    std::vector<uint8_t>& cd, std::string* error) {
    if (file_size < 22) {
        if (error) *error = "APK archive too small to contain ZIP EOCD";
        return false;
    }

    const size_t tail_len = static_cast<size_t>(std::min<uint64_t>(file_size, 65557));
    const uint64_t tail_start = file_size - tail_len;
    std::vector<uint8_t> tail(tail_len);
    file.seekg(static_cast<std::streamoff>(tail_start), std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(tail_len))) {
        if (error) *error = "failed to read APK ZIP EOCD tail";
        return false;
    }

    size_t eocd_pos = std::string::npos;
    for (size_t i = tail_len - 22 + 1; i-- > 0;) {
        if (read_u32_le(tail.data() + i) == kZipEocdSig) {
            uint16_t comment_len = read_u16_le(tail.data() + i + 20);
            if (i + 22 + comment_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos == std::string::npos) {
        if (error) *error = "ZIP EOCD signature not found in APK";
        return false;
    }

    uint64_t cd_size = read_u32_le(tail.data() + eocd_pos + 12);
    uint64_t cd_offset = read_u32_le(tail.data() + eocd_pos + 16);

    // Handle ZIP64 EOCD if standard fields are saturated.
    if ((cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) && eocd_pos >= 20) {
        const size_t loc_pos = eocd_pos - 20;
        if (read_u32_le(tail.data() + loc_pos) == kZip64LocatorSig) {
            uint64_t z64_off = read_u64_le(tail.data() + loc_pos + 8);
            if (z64_off + 56 <= file_size) {
                uint8_t z64[56]{};
                file.seekg(static_cast<std::streamoff>(z64_off), std::ios::beg);
                if (file.read(reinterpret_cast<char*>(z64), sizeof(z64)) &&
                    read_u32_le(z64) == kZip64EocdSig) {
                    cd_size = read_u64_le(z64 + 40);
                    cd_offset = read_u64_le(z64 + 48);
                }
            }
        }
    }

    if (cd_offset > file_size || cd_size > file_size - cd_offset || cd_size > 64 * 1024 * 1024) {
        if (error) *error = "invalid APK ZIP central directory bounds";
        return false;
    }

    cd.resize(static_cast<size_t>(cd_size));
    file.seekg(static_cast<std::streamoff>(cd_offset), std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cd_size))) {
        if (error) *error = "failed to read APK ZIP central directory";
        return false;
    }

    return true;
}

bool locate_stored_zip_entry(std::ifstream& file,
                             uint64_t file_size,
                             const std::string& entry_name,
                             uint64_t* out_data_offset,
                             uint64_t* out_data_size,
                             std::string* error) {
    std::vector<uint8_t> cd;
    if (!read_directory(file, file_size, cd, error)) return false;
    size_t pos = 0;
    while (pos + 46 <= cd.size()) {
        if (read_u32_le(cd.data() + pos) != kZipCdSig) {
            break;
        }
        const uint16_t method = read_u16_le(cd.data() + pos + 10);
        uint64_t comp_size = read_u32_le(cd.data() + pos + 20);
        uint64_t uncomp_size = read_u32_le(cd.data() + pos + 24);
        const uint16_t name_len = read_u16_le(cd.data() + pos + 28);
        const uint16_t extra_len = read_u16_le(cd.data() + pos + 30);
        const uint16_t comment_len = read_u16_le(cd.data() + pos + 32);
        uint64_t lfh_offset = read_u32_le(cd.data() + pos + 42);

        const size_t total_rec = 46u + name_len + extra_len + comment_len;
        if (total_rec > cd.size() - pos) {
            break;
        }

        if (name_len == entry_name.size() &&
            std::memcmp(cd.data() + pos + 46, entry_name.data(), name_len) == 0) {
            if (method != kZipMethodStored) {
                if (error) {
                    *error = "APK entry '" + entry_name +
                             "' is compressed (method=" + std::to_string(method) +
                             "); expected STORED entry for extractNativeLibs=false";
                }
                return false;
            }
            if (comp_size != uncomp_size) {
                if (error) *error = "APK STORED entry has mismatched compressed/uncompressed size";
                return false;
            }

            // Parse ZIP64 extra field if needed.
            if (comp_size == 0xFFFFFFFFu || uncomp_size == 0xFFFFFFFFu || lfh_offset == 0xFFFFFFFFu) {
                const uint8_t* ex = cd.data() + pos + 46 + name_len;
                size_t ex_pos = 0;
                while (ex_pos + 4 <= extra_len) {
                    uint16_t hdr_id = read_u16_le(ex + ex_pos);
                    uint16_t data_sz = read_u16_le(ex + ex_pos + 2);
                    if (ex_pos + 4 + data_sz > extra_len) break;
                    if (hdr_id == 0x0001u) {
                        size_t f = ex_pos + 4;
                        if (uncomp_size == 0xFFFFFFFFu && f + 8 <= ex_pos + 4 + data_sz) {
                            uncomp_size = read_u64_le(ex + f);
                            f += 8;
                        }
                        if (comp_size == 0xFFFFFFFFu && f + 8 <= ex_pos + 4 + data_sz) {
                            comp_size = read_u64_le(ex + f);
                            f += 8;
                        }
                        if (lfh_offset == 0xFFFFFFFFu && f + 8 <= ex_pos + 4 + data_sz) {
                            lfh_offset = read_u64_le(ex + f);
                        }
                        break;
                    }
                    ex_pos += 4 + data_sz;
                }
            }

            if (lfh_offset + 30 > file_size) {
                if (error) *error = "APK local file header out of bounds";
                return false;
            }
            uint8_t lfh[30]{};
            file.seekg(static_cast<std::streamoff>(lfh_offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char*>(lfh), sizeof(lfh)) ||
                read_u32_le(lfh) != kZipLfhSig) {
                if (error) *error = "invalid APK local file header signature";
                return false;
            }
            const uint16_t lfh_name_len = read_u16_le(lfh + 26);
            const uint16_t lfh_extra_len = read_u16_le(lfh + 28);
            const uint64_t data_off = lfh_offset + 30u + lfh_name_len + lfh_extra_len;
            if (data_off > file_size || uncomp_size > file_size - data_off) {
                if (error) *error = "APK entry payload out of bounds";
                return false;
            }
            *out_data_offset = data_off;
            *out_data_size = uncomp_size;
            return true;
        }
        pos += total_rec;
    }

    if (error) *error = "APK entry not found: " + entry_name;
    return false;
}

}  // namespace

bool apk_prefers_arm64(const char* path) {
    if (!path) return false;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    std::vector<uint8_t> cd;
    if (size < 0 || !read_directory(file, size, cd, nullptr)) return false;
    bool arm64 = false;
    // The Java bootstrap extracts compressed libraries after ABI selection.
    for (size_t pos = 0; pos + 46 <= cd.size();) {
        const auto* entry = cd.data() + pos;
        if (read_u32_le(entry) != kZipCdSig) return false;
        const size_t length = read_u16_le(entry + 28);
        pos += 46 + length + read_u16_le(entry + 30) + read_u16_le(entry + 32);
        if (pos > cd.size()) return false;
        std::string_view name(reinterpret_cast<const char*>(entry + 46), length);
        if (!name.ends_with(".so") || !name.starts_with("lib/")) continue;
        const auto slash = name.find('/', 4);
        if (slash == name.npos || name.find('/', slash + 1) != name.npos) continue;
        if (name.starts_with("lib/x86_64/")) return false;
        if (name.starts_with("lib/arm64-v8a/")) arm64 = true;
    }
    return arm64;
}

bool split_apk_entry_spec(const std::string& spec, std::string* apk_path, std::string* entry_path) {
    size_t sep = spec.find("!/");
    if (sep == std::string::npos) {
        return false;
    }
    if (apk_path) *apk_path = spec.substr(0, sep);
    if (entry_path) *entry_path = spec.substr(sep + 2);
    return true;
}

bool read_elf_fd(int fd, int64_t offset, ElfSourceBlob* out, std::string* error, uint16_t machine) {
    auto fail = [&](const char* reason) { *error = reason; return false; };
    const int64_t align_page = static_cast<int64_t>(procfs::guest_page_size());
    if (offset < 0 || offset % align_page != 0)
        return fail("android_dlopen_ext: invalid library_fd_offset (must be page aligned)");
    // Pin the open file description across VFS checks and pread. Never seek,
    // reopen by the supplied filename, or take ownership of the caller's fd.
    struct Duplicate {
        int fd;
        ~Duplicate() { if (fd != -1) ::close(fd); }
    } file{fcntl(fd, F_DUPFD_CLOEXEC, 3)};
    if (file.fd < 0) return fail("android_dlopen_ext: invalid library_fd");
    auto path = vfs::paths::readable_file_path(file.fd);
    struct stat st{};
    if (path.empty() || fstat(file.fd, &st)) return fail("android_dlopen_ext: library_fd denied by VFS");
    if (st.st_size < offset) return fail("android_dlopen_ext: offset past end of file");
    const size_t available = st.st_size - offset;
    auto read_at = [&](void* dest, size_t pos, size_t size) {
        if (pos > available || size > available - pos) return false;
        auto* p = static_cast<uint8_t*>(dest);
        while (size) {
            ssize_t n = pread(file.fd, p, std::min<size_t>(size, 1 << 20), offset + pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
            p += n;
            size -= n;
        }
        return true;
    };
    Elf64Ehdr header{};
    if (!read_at(&header, 0, sizeof(header))) return fail("android_dlopen_ext: truncated ELF header");
    if (!validate_elf64_header(reinterpret_cast<const uint8_t*>(&header), available, error, machine))
        return false;
    // An uncompressed APK member may be followed by hundreds of MB of assets.
    // Only read the range covered by the program headers and loadable data.
    std::vector<Elf64Phdr> phdrs(header.e_phnum);
    size_t table = phdrs.size() * sizeof(Elf64Phdr);
    if (!read_at(phdrs.data(), header.e_phoff, table)) return fail("truncated ELF program headers");
    size_t end = std::max<size_t>(sizeof(header), header.e_phoff + table);
    for (const auto& ph : phdrs) {
        if (!ph.p_filesz) continue;
        if (ph.p_offset > available || ph.p_filesz > available - ph.p_offset)
            return fail("ELF segment exceeds library_fd bounds");
        end = std::max<size_t>(end, ph.p_offset + ph.p_filesz);
    }
    if (end > INT32_MAX) return fail("ELF image too large");
    out->stream.reset();
    out->bytes.resize(end);
    if (!read_at(out->bytes.data(), 0, end)) return fail("short read from library_fd");
    if (!validate_elf64_header(out->bytes.data(), end, error, machine)) return false;
    out->source_kind = "fd";
    out->container_path = path;
    out->data_offset = offset;
    out->canonical_id = offset ? path + "@" + std::to_string(offset) : path;
    return true;
}

bool ElfSourceBlob::read_at(void* dest, size_t offset, size_t count) const {
    if (offset > size() || count > size() - offset) return false;
    if (!count) return true;
    if (offset <= bytes.size() && count <= bytes.size() - offset) {
        std::memcpy(dest, bytes.data() + offset, count);
        return true;
    }
    // No file-backed guest pages. A truncated source must fail the load
    // instead of delivering SIGBUS or changing a published instruction.
    stream->seekg(static_cast<std::streamoff>(data_offset + offset), std::ios::beg);
    return static_cast<bool>(stream->read(static_cast<char*>(dest), count));
}

static bool read_image(std::ifstream& file, size_t size, uint64_t offset,
                       ElfSourceBlob* out, std::string* error, uint16_t machine) {
    // Most program headers and build-id notes fit in the first 4 KiB.
    const auto prefix = machine == kEmAArch64 ? std::min<size_t>(size, 4096) : size;
    std::vector<uint8_t> bytes(prefix);
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), prefix)) {
        if (error) *error = "failed to read ELF image";
        return false;
    }
    if (!validate_elf64_header(bytes.data(), size, error, machine)) return false;
    out->bytes = std::move(bytes);
    out->length = size;
    out->data_offset = offset;
    out->stream = prefix < size ? std::make_shared<std::ifstream>(std::move(file)) : nullptr;
    return true;
}

bool read_elf_source(const std::string& spec, ElfSourceBlob* out, std::string* error, uint16_t machine) {
    if (!out || spec.empty()) {
        if (error) *error = "empty ELF path specification";
        return false;
    }

    std::string apk_path;
    std::string entry_path;
    if (split_apk_entry_spec(spec, &apk_path, &entry_path)) {
        std::error_code ec;
        apk_path = vfs::paths::resolve(AT_FDCWD, apk_path.c_str());
        if (apk_path.empty()) {
            if (error) *error = "APK outside application mounts";
            return false;
        }
        std::filesystem::path canon_apk = std::filesystem::weakly_canonical(apk_path, ec);
        std::string resolved_apk = ec ? apk_path : canon_apk.string();

        std::ifstream file(resolved_apk, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            if (error) *error = "cannot open APK archive: " + resolved_apk;
            return false;
        }
        const auto sz = file.tellg();
        if (sz <= 0) {
            if (error) *error = "empty APK archive: " + resolved_apk;
            return false;
        }
        const uint64_t file_size = static_cast<uint64_t>(sz);

        uint64_t data_off = 0;
        uint64_t data_size = 0;
        if (!locate_stored_zip_entry(file, file_size, entry_path, &data_off, &data_size, error)) {
            return false;
        }
        if (data_size > kMaxElfImageBytes) {
            if (error) *error = "APK ELF entry exceeds 2 GiB limit";
            return false;
        }

        if (!read_image(file, data_size, data_off, out, error, machine)) return false;
        out->canonical_id = resolved_apk + "!/" + entry_path;
        out->source_kind = "apk-entry";
        out->container_path = resolved_apk;
        out->entry_path = entry_path;
        return true;
    }

    // Regular filesystem ELF path.
    std::error_code ec;
    auto file_path = vfs::paths::resolve(AT_FDCWD, spec.c_str());
    if (file_path.empty()) {
        if (error) *error = "ELF outside application mounts";
        return false;
    }
    std::filesystem::path canon = std::filesystem::weakly_canonical(file_path, ec);
    std::string resolved = ec ? file_path : canon.string();

    std::ifstream file(resolved, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        if (error) *error = "cannot open ELF file: " + resolved;
        return false;
    }
    const auto sz = file.tellg();
    if (sz <= 0) {
        if (error) *error = "empty ELF file: " + resolved;
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(sz);
    if (file_size > kMaxElfImageBytes) {
        if (error) *error = "ELF file exceeds 2 GiB limit";
        return false;
    }

    if (!read_image(file, file_size, 0, out, error, machine)) return false;
    out->canonical_id = resolved;
    out->source_kind = "file";
    out->container_path = resolved;
    out->entry_path.clear();
    return true;
}

bool probe_elf_supported(const std::string& spec, uint16_t machine) {
    if (spec.empty()) return false;
    std::string apk_path;
    std::string entry_path;
    if (split_apk_entry_spec(spec, &apk_path, &entry_path)) {
        apk_path = vfs::paths::resolve(AT_FDCWD, apk_path.c_str());
        if (apk_path.empty()) return false;
        std::ifstream file(apk_path, std::ios::binary | std::ios::ate);
        if (!file.is_open()) return false;
        const auto sz = file.tellg();
        if (sz <= 0) return false;
        uint64_t data_off = 0;
        uint64_t data_size = 0;
        if (!locate_stored_zip_entry(file, static_cast<uint64_t>(sz), entry_path,
                                     &data_off, &data_size, nullptr)) {
            return false;
        }
        if (data_size < sizeof(Elf64Ehdr)) return false;
        uint8_t hdr[sizeof(Elf64Ehdr)]{};
        file.seekg(static_cast<std::streamoff>(data_off), std::ios::beg);
        if (!file.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) return false;
        return validate_elf64_header(hdr, data_size, nullptr, machine);
    }

    auto file_path = vfs::paths::resolve(AT_FDCWD, spec.c_str());
    if (file_path.empty()) return false;
    std::ifstream file(file_path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return false;
    const auto sz = file.tellg();
    if (sz < static_cast<std::streamoff>(sizeof(Elf64Ehdr))) return false;
    uint8_t hdr[sizeof(Elf64Ehdr)]{};
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) return false;
    return validate_elf64_header(hdr, static_cast<size_t>(sz), nullptr, machine);
}

}  // namespace artlet::guest::elf
