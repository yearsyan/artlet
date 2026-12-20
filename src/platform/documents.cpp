#include "platform/documents.hpp"

#include <cstdio>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace artlet::vfs::documents {
namespace {
namespace fs = std::filesystem;
std::mutex mu;
std::deque<std::string> queue;
std::string root;
struct Grant {
    std::string guest, host;
    bool tree;
};
std::vector<Grant> grants;
}  // namespace

void enqueue(std::string entry) {
    std::lock_guard lock(mu);
    queue.push_back(std::move(entry));
}
void clear() {
    std::lock_guard lock(mu);
    queue.clear();
}

void install(const std::string& data) {
    // Consume the launcher test queue once before the application runs. Live
    // selections arrive via the control channel and never go through app data.
    root = data;
    const char* name = "picker-queue.txt";
    for (const std::string& system : {root + "/host/system", root + "/system"}) {
        int dir = open(system.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) continue;
        int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0) {
            struct stat st{};
            if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                st.st_size <= 1024 * 1024) {
                std::string text(st.st_size, '\0');
                ssize_t count = read(fd, text.data(), text.size());
                if (count == st.st_size && !unlinkat(dir, name, 0)) {
                    std::istringstream lines(text);
                    for (std::string line; std::getline(lines, line);)
                        if (!line.empty()) enqueue(line);
                }
            }
            close(fd);
        }
        close(dir);
    }
}

std::optional<std::vector<std::string>> take() {
    std::lock_guard lock(mu);
    if (queue.empty()) return std::nullopt;
    auto line = std::move(queue.front());
    queue.pop_front();
    std::vector<std::string> paths;
    if (line != "CANCEL") {
        std::istringstream input(line);
        for (std::string path; std::getline(input, path, '|');)
            if (!path.empty()) paths.push_back(path);
    }
    return paths;
}

std::string select(const std::string& mode, const std::string& chosen) {
    fs::path raw(chosen);
    if (root.empty() || !raw.is_absolute() || raw.filename().empty() || raw.filename() == "." ||
        raw.filename() == "..")
        return {};
    std::error_code ec;
    auto parent = fs::canonical(raw.parent_path(), ec);
    if (ec) return {};
    auto file = parent / raw.filename();
    auto type = fs::symlink_status(file, ec);
    if (mode == "tree") {
        if (!fs::is_directory(type)) return {};
    } else if (!fs::is_regular_file(type) &&
               !(mode == "save" && type.type() == fs::file_type::not_found))
        return {};

    std::string imports_dir = root + "/host/imports";
    ::mkdir((root + "/host").c_str(), 0700);
    ::mkdir(imports_dir.c_str(), 0700);
    auto temp = imports_dir + "/import-XXXXXX";
    if (!mkdtemp(temp.data())) return {};
    if (mode == "open" || mode == "open_multiple") {
        // Persist only a private copy. Restoring a document URI cannot grant a
        // new path on the host, even if the app changes its own preferences.
        auto dest = fs::path(temp) / raw.filename();
        if (fs::copy_file(file, dest, fs::copy_options::none, ec)) return dest.string();
        rmdir(temp.c_str());
        return {};
    }
    rmdir(temp.c_str());
    if (mode != "save" && mode != "tree") return {};
    auto guest =
        "/mnt/documents/" + fs::path(temp).filename().string() + "/" + raw.filename().string();
    std::lock_guard lock(mu);
    grants.push_back({guest, file.string(), mode == "tree"});
    return guest;
}

std::string resolve(const std::string& path) {
    std::lock_guard lock(mu);
    for (const auto& grant : grants) {
        if (path == grant.guest || (grant.tree && path.starts_with(grant.guest + "/")))
            return grant.host + path.substr(grant.guest.size());
    }
    return {};
}
}  // namespace artlet::vfs::documents
