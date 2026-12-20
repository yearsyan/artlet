#pragma once
#include <optional>
#include <string>
#include <vector>

namespace artlet::vfs::documents {
// Only host control requests and native file dialogs supply selections.
// Never derive grants from app-writable URI preferences or Intent extras.
void install(const std::string& data);
void enqueue(std::string entry);
void clear();
std::optional<std::vector<std::string>> take();
std::string select(const std::string& mode, const std::string& chosen);
std::string resolve(const std::string& path);
}  // namespace artlet::vfs::documents
