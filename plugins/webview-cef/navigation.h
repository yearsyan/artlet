#pragma once

#include "include/cef_parser.h"
#include "include/cef_request.h"
#include "include/cef_resource_handler.h"
#include "include/cef_response.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace navigation {

inline std::string canonical(const std::string& url) {
    CefURLParts parts;
    if (!CefParseURL(url, parts)) return {};
    auto spec = CefString(&parts.spec).ToString();
    return spec.substr(0, spec.find('#'));
}

// A loadDataWithBaseURL document is supplied only to the intended GET
// navigation. Its subresources, including same-URL fetches, use normal CEF IO.
class Document : public CefResourceHandler {
public:
    Document(const std::string& mime, const std::string& body) : mime_(mime), body_(body) {}

    bool Open(CefRefPtr<CefRequest>, bool& handle, CefRefPtr<CefCallback>) override {
        handle = true;
        return true;
    }

    void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override {
        response->SetStatus(200);
        response->SetStatusText("OK");
        response->SetMimeType(mime_);
        response->SetCharset("UTF-8");
        response->SetHeaderByName("Cache-Control", "no-store", true);
        length = static_cast<int64_t>(body_.size());
    }

    bool Read(void* dst, int size, int& count, CefRefPtr<CefResourceReadCallback>) override {
        count = std::min(size, static_cast<int>(body_.size() - offset_));
        if (count <= 0) return false;
        std::memcpy(dst, body_.data() + offset_, count);
        offset_ += count;
        return true;
    }

    void Cancel() override {}

private:
    const std::string mime_, body_;
    size_t offset_ = 0;
    IMPLEMENT_REFCOUNTING(Document);
};

class PendingDocument {
public:
    void set(std::string url = {}, CefRefPtr<Document> doc = nullptr) {
        std::lock_guard lock(mutex_);
        url_ = std::move(url);
        doc_ = std::move(doc);
    }

    bool matches(CefRefPtr<CefRequest> request) {
        if (request->GetResourceType() != RT_MAIN_FRAME) return false;
        std::lock_guard lock(mutex_);
        return doc_ && canonical(request->GetURL().ToString()) == url_;
    }

    CefRefPtr<Document> take(CefRefPtr<CefRequest> request) {
        if (request->GetResourceType() != RT_MAIN_FRAME || request->GetMethod() != "GET")
            return nullptr;
        std::lock_guard lock(mutex_);
        if (!doc_ || canonical(request->GetURL().ToString()) != url_) return nullptr;
        return std::move(doc_);
    }

private:
    std::mutex mutex_;
    std::string url_;
    CefRefPtr<Document> doc_;
};

using Fields = CefRefPtr<CefDictionaryValue>;

inline std::string encode(Fields fields) {
    auto value = CefValue::Create();
    value->SetDictionary(fields);
    return CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
}

inline Fields headers(const CefRequest::HeaderMap& list) {
    auto result = CefDictionaryValue::Create();
    size_t remaining = 64 * 1024;
    for (const auto& [key, value] : list) {
        auto name = key.ToString();
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (name == "cookie" || name == "set-cookie" || name == "authorization"
                || name == "proxy-authorization") continue;
        if (key.length() + value.length() > remaining) break;
        remaining -= key.length() + value.length();
        result->SetString(key, value);
    }
    return result;
}

inline Fields details(const CefString& url, bool main, bool gesture = false, bool redirect = false,
                      CefRefPtr<CefRequest> request = nullptr) {
    auto info = CefDictionaryValue::Create();
    info->SetString("url", url);
    info->SetBool("main", main);
    info->SetBool("gesture", gesture);
    info->SetBool("redirect", redirect);
    if (request) {
        info->SetString("method", request->GetMethod());
        CefRequest::HeaderMap list;
        request->GetHeaderMap(list);
        info->SetDictionary("headers", headers(list));
    }
    return info;
}

// OnBeforeBrowse requires an immediate decision. The socket reader handles
// replies directly, even when the CEF UI thread is waiting. Never replay a
// permitted navigation as LoadURL (it would lose the initiator and frame).
class Decisions {
public:
    template<typename Send>
    bool cancel(Fields request, Send send) {
        std::unique_lock lock(mutex_);
        if (closed_) return true;
        const int id = ++next_;
        waiting_ = id;
        cancel_ = true;
        request->SetInt("id", id);
        send("Q" + encode(request));
        ready_.wait_for(lock, std::chrono::seconds(2), [&] { return closed_ || waiting_ == 0; });
        waiting_ = 0;
        return closed_ || cancel_;
    }

    void reply(int id, bool cancel) {
        std::lock_guard lock(mutex_);
        if (id != waiting_) return;
        cancel_ = cancel;
        waiting_ = 0;
        ready_.notify_one();
    }

    void stop() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_one();
    }

private:
    std::mutex mutex_;
    std::condition_variable ready_;
    int next_ = 0, waiting_ = 0;
    bool cancel_ = true, closed_ = false;
};

}  // namespace navigation
