#include "platform/obb.hpp"

#include <dlfcn.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::vfs::obb {
namespace {
// Use the system ZIP decoder when present. Never ask it to extract paths,
// links or special files. Android expansion ZIPs need no host mount service.
struct Archive;
struct Entry;
struct Zip {
#ifdef __APPLE__
    void* lib = dlopen("/usr/lib/libarchive.2.dylib", RTLD_LOCAL | RTLD_NOW);
#else
    void* lib = dlopen("libarchive.so.13", RTLD_LOCAL | RTLD_NOW);
#endif
    template<class F> F symbol(const char* name) {
        return lib ? reinterpret_cast<F>(dlsym(lib, name)) : nullptr;
    }
    Archive* (*create)() = symbol<decltype(create)>("archive_read_new");
    int (*destroy)(Archive*) = symbol<decltype(destroy)>("archive_read_free");
    int (*enable)(Archive*) = symbol<decltype(enable)>("archive_read_support_format_zip");
    int (*open)(Archive*, int, size_t) = symbol<decltype(open)>("archive_read_open_fd");
    int (*next)(Archive*, Entry**) = symbol<decltype(next)>("archive_read_next_header");
    const char* (*path)(Entry*) = symbol<decltype(path)>("archive_entry_pathname");
    int64_t (*size)(Entry*) = symbol<decltype(size)>("archive_entry_size");
    mode_t (*type)(Entry*) = symbol<decltype(type)>("archive_entry_filetype");
    ssize_t (*read)(Archive*, void*, size_t) = symbol<decltype(read)>("archive_read_data");
};
}  // namespace

bool unpack_zip(int fd, const Emit& emit) {
    static const Zip api;
    if (!api.create || !api.destroy || !api.enable || !api.open || !api.next ||
        !api.path || !api.size || !api.type || !api.read) return false;
    std::unique_ptr<Archive, decltype(api.destroy)> archive(api.create(), api.destroy);
    auto* a = archive.get();
    if (!a || api.enable(a) || api.open(a, fd, 32768)) return false;
    Entry* entry = nullptr;
    int status;
    while ((status = api.next(a, &entry)) == 0) {
        const char* path = api.path(entry);
        mode_t type = api.type(entry);
        int64_t size = api.size(entry);
        if (!path || size < 0 || (type != S_IFDIR && type != S_IFREG)) return false;
        if (!emit(path, type == S_IFDIR, size, [a](void* out, size_t n) {
            return api.read(a, out, n) == ssize_t(n);
        })) return false;
        char end;
        if (type == S_IFREG && api.read(a, &end, 1) != 0) return false;
    }
    return status == 1;  // ARCHIVE_EOF
}
}  // namespace artlet::vfs::obb
