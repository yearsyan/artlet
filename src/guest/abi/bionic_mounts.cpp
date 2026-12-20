#include "guest/abi/bionic_files.hpp"

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace artlet::guest::files {
struct Mount {
    char *source, *directory, *type, *options;
    int frequency, pass;
};
static_assert(sizeof(Mount) == 40 && offsetof(Mount, frequency) == 32);

FILE* open_mounts(const char* path, const char* mode, int& error) {
    FILE* stream = vfs::open_file(path, mode);
    if (!stream) error = linux_error(errno);
    return stream;
}

int close_mounts(FILE* stream) {
    if (stream) std::fclose(stream);
    return 1;
}

namespace {
bool integer(const char* str, int& value) {
    const char* end = str + std::strlen(str);
    auto rc = std::from_chars(str, end, value);
    return rc.ec == std::errc{} && rc.ptr == end;
}

// Like Bionic, preserve mount-table escapes (e.g. backslash-040) and
// return pointers into the caller's buffer, including the options list.
bool parse(char* line, Mount& out) {
    char* fields[6];
    for (auto& field : fields) {
        constexpr char separators[] = " \t\r\n";
        line += std::strspn(line, separators);
        if (!*line || *line == '#') return false;
        field = line;
        line += std::strcspn(line, separators);
        if (*line) *line++ = '\0';
    }
    int frequency, pass;
    if (!integer(fields[4], frequency) || !integer(fields[5], pass)) return false;
    out = {fields[0], fields[1], fields[2], fields[3], frequency, pass};
    return true;
}
}  // namespace

Mount* read_mount(FILE* stream, Mount* entry, char* buf, int n, int& error) {
    if (!stream || !entry || !buf) {
        error = EINVAL;
        return nullptr;
    }
    *entry = {};
    if (n <= 1) {
        error = ERANGE;
        return nullptr;
    }
    while (std::fgets(buf, n, stream)) {
        if (!std::strchr(buf, '\n')) {
            int next = std::fgetc(stream);
            if (next != '\n' && next != EOF) {
                // Never interpret the tail of an overlong row as another mount.
                do {
                    next = std::fgetc(stream);
                } while (next != '\n' && next != EOF);
                error = ERANGE;
                return nullptr;
            }
        }
        if (parse(buf, *entry)) return entry;
    }
    if (std::ferror(stream)) error = linux_error(errno);
    return nullptr;
}

Mount* next_mount(FILE* stream, int& error) {
    thread_local Mount entry;
    thread_local char text[4096];
    return read_mount(stream, &entry, text, sizeof(text), error);
}

char* mount_option(const Mount* entry, const char* name) {
    if (!entry || !entry->options || !name || !*name) return nullptr;
    std::string_view wanted(name);
    for (char* token = entry->options; *token;) {
        auto length = std::strcspn(token, ",");
        std::string_view option(token, length);
        if (option == wanted || (option.starts_with(wanted) && option.size() > wanted.size() &&
                                 option[wanted.size()] == '='))
            return token;
        token += length;
        if (*token) ++token;
    }
    return nullptr;
}
}  // namespace artlet::guest::files
