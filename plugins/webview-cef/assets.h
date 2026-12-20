#pragma once

#include "include/cef_parser.h"
#include "include/cef_resource_handler.h"
#include "include/cef_stream.h"
#include "include/cef_zip_reader.h"

#include <algorithm>
#include <cstring>
#include <string>

namespace assets {
inline constexpr std::string_view prefix = "file:///android_asset/";

// Never map a file: URL to a host path. The only backing file here is the APK
// selected by the application host, and only assets/ entries can be served.
class Resource final : public CefResourceHandler {
public:
    explicit Resource(std::string apk) : apk_(std::move(apk)) {}

    bool Open(CefRefPtr<CefRequest> request, bool& handle, CefRefPtr<CefCallback>) override {
        handle = true;
        const auto url = request->GetURL().ToString();
        if (!url.starts_with(prefix) || request->GetMethod() != "GET") return false;
        auto path = url.substr(0, url.find_first_of("?#")).substr(prefix.size());
        path = CefURIDecode(path, true, static_cast<cef_uri_unescape_rule_t>(
                UU_NORMAL | UU_SPACES | UU_URL_SPECIAL_CHARS_EXCEPT_PATH_SEPARATORS)).ToString();
        if (path.empty() || path.find('\0') != std::string::npos ||
            path.find('\\') != std::string::npos || ("/" + path + "/").find("/../") != std::string::npos)
            return false;
        auto dot = path.rfind('.');
        if (dot != std::string::npos) mime_ = CefGetMimeType(path.substr(dot + 1));
        // Open runs on a CEF worker sequence. Finish all ZIP operations here
        // since the reader cannot move between threads.
        auto stream = CefStreamReader::CreateForFile(apk_);
        auto zip = stream ? CefZipReader::Create(stream) : nullptr;
        if (!zip) return false;
        if (zip->MoveToFile("assets/" + path, true) && zip->GetFileSize() >= 0 &&
            zip->GetFileSize() <= 16 * 1024 * 1024 && zip->OpenFile("")) {
            body_.resize(static_cast<size_t>(zip->GetFileSize()));
            size_t n = 0;
            while (n < body_.size()) {
                int step = zip->ReadFile(body_.data() + n, body_.size() - n);
                if (step <= 0) break;
                n += step;
            }
            found_ = zip->CloseFile() && n == body_.size();
        }
        zip->Close();
        if (!found_) body_.clear();
        return true;
    }

    void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override {
        response->SetStatus(found_ ? 200 : 404);
        response->SetMimeType(mime_.empty() ? CefString("application/octet-stream") : mime_);
        length = static_cast<int64_t>(body_.size());
    }

    bool Read(void* out, int size, int& read, CefRefPtr<CefResourceReadCallback>) override {
        read = std::min<int>(size, static_cast<int>(body_.size() - offset_));
        if (read <= 0) return false;
        std::memcpy(out, body_.data() + offset_, read);
        offset_ += read;
        return true;
    }

    void Cancel() override {}

private:
    const std::string apk_;
    CefString mime_;
    std::string body_;
    size_t offset_ = 0;
    bool found_ = false;
    IMPLEMENT_REFCOUNTING(Resource);
};
}  // namespace assets
