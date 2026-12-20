#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace artlet::gfx {

struct FileDialogResult {
    bool handled = false;
    std::vector<std::string> paths;
};

using FileDialogHandler = std::function<FileDialogResult(
    const std::string& mode,
    const std::string& mime_type,
    const std::string& default_name)>;

inline std::mutex& file_dialog_mutex() {
    static std::mutex mu;
    return mu;
}

inline FileDialogHandler& file_dialog_handler_slot() {
    static FileDialogHandler handler;
    return handler;
}

inline void set_file_dialog_handler(FileDialogHandler handler) {
    std::lock_guard<std::mutex> lock(file_dialog_mutex());
    file_dialog_handler_slot() = std::move(handler);
}

inline FileDialogResult show_file_dialog(const std::string& mode,
                                         const std::string& mime_type,
                                         const std::string& default_name) {
    FileDialogHandler handler;
    {
        std::lock_guard<std::mutex> lock(file_dialog_mutex());
        handler = file_dialog_handler_slot();
    }
    if (!handler) {
        return {};
    }
    return handler(mode, mime_type, default_name);
}

}  // namespace artlet::gfx
