#pragma once

#include "navigation.h"

#include <map>
#include <set>

namespace resources {

// Runtime options carried in the V packet. Keep in sync with WebResources.
enum Option {
    kIntercept = 1, kNotifyLoad = 2, kBlockImages = 4, kNoCache = 8,
    kCacheOnly = 16, kChromeClient = 32, kDownload = 64, kAllowFileFromFile = 128,
};

// Metadata is UTF-8 JSON, payload is binary. Never turn a POST into a GET
// just because its body is empty or contains NUL bytes.
struct Packet {
    navigation::Fields fields;
    std::string body;

    bool parse(const std::string& message, size_t start) {
        size_t end = message.find('\0', start);
        if (end == std::string::npos || end - start > 256 * 1024) return false;
        auto value = CefParseJSON(message.substr(start, end - start), JSON_PARSER_RFC);
        if (!value || value->GetType() != VTYPE_DICTIONARY) return false;
        fields = value->GetDictionary();
        body = message.substr(end + 1);
        return true;
    }

    template<class Set>
    void headers(Set set) const {
        auto h = fields->GetDictionary("headers");
        if (!h) return;
        CefDictionaryValue::KeyList names;
        h->GetKeys(names);
        for (const auto& name : names) set(name, h->GetString(name));
    }
};

class Response final : public navigation::Document {
public:
    explicit Response(const Packet& data)
        : navigation::Document(data.fields->GetString("type").ToString(), data.body),
          fields_(data.fields) {}

    void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& size, CefString& redirect) override {
        Document::GetResponseHeaders(response, size, redirect);
        response->SetStatus(fields_->GetInt("status"));
        response->SetStatusText(fields_->GetString("reason"));
        response->SetCharset(fields_->GetString("encoding"));
        Packet{fields_, {}}.headers([&](const auto& name, const auto& value) {
            response->SetHeaderByName(name, value, true);
        });
    }
private:
    navigation::Fields fields_;
};

// The UI thread supplies at most one set of app-specified headers or POST
// bytes. Consume them once, on the original main request, never on redirects.
class MainRequest {
public:
    void set(std::string url = {}, Packet data = {}) {
        std::lock_guard lock(mutex_);
        url_ = std::move(url);
        data_ = std::move(data);
    }

    void apply(CefRefPtr<CefRequest> request) {
        if (request->GetResourceType() != RT_MAIN_FRAME) return;
        const auto id = request->GetIdentifier();
        // Chromium copies arbitrary headers to redirects, even cross-origin.
        // Strip the app-added fields on subsequent hops of this request.
        if (auto previous = extra_.find(id); previous != extra_.end()) {
            CefRequest::HeaderMap fields;
            request->GetHeaderMap(fields);
            const auto& names = previous->second;
            std::erase_if(fields, [&](const auto& field) {
                return names.contains(lower(field.first.ToString()));
            });
            request->SetHeaderMap(fields);
            if (names.contains("referer")) request->SetReferrer("", REFERRER_POLICY_DEFAULT);
            return;
        }
        Packet data;
        {
            std::lock_guard lock(mutex_);
            if (!data_.fields || navigation::canonical(request->GetURL().ToString()) != url_) return;
            data = std::move(data_);
        }
        data.headers([&](const auto& name, const auto& value) {
            extra_[id].insert(lower(name.ToString()));
            if (name == "Referer") request->SetReferrer(value, REFERRER_POLICY_DEFAULT);
            else request->SetHeaderByName(name, value, true);
        });
        if (data.fields->GetBool("post")) {
            auto body = CefPostData::Create();
            auto element = CefPostDataElement::Create();
            element->SetToBytes(data.body.size(), data.body.data());
            body->AddElement(element);
            request->SetMethod("POST");
            request->SetPostData(body);
            request->SetHeaderByName("Content-Type", "application/x-www-form-urlencoded", true);
        }
    }

    void completed(uint64_t key) { extra_.erase(key); }

private:
    static std::string lower(std::string name) {
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return name;
    }

    // Only apply() and completed() access this map, both on the IO thread.
    std::map<uint64_t, std::set<std::string>> extra_;
    std::mutex mutex_;
    std::string url_;
    Packet data_;
};

// IO-thread only. The Android client reads each response on a worker. Keep
// the original Chromium request suspended so headers, redirects and cookies
// are still handled by the network stack if the client returns null.
class Interceptions {
public:
    int begin(uint64_t key, CefRefPtr<CefCallback> callback) {
        if (pending_.size() >= 64) return 0;
        int id = ++sequence_;
        pending_.emplace(id, Pending{key, callback});
        return id;
    }

    void finish(int id, const std::string& packet) {
        auto node = pending_.extract(id);
        if (!node) return;
        auto& pending = node.mapped();
        if (packet.size() > 5) {
            Packet data;
            if (!data.parse(packet, 5)) {
                pending.callback->Cancel();
                return;
            }
            responses_[pending.key] = new Response(data);
        }
        if (packet.empty()) pending.callback->Cancel();
        else pending.callback->Continue();
    }

    CefRefPtr<Response> take(uint64_t key) {
        auto node = responses_.extract(key);
        if (!node) return nullptr;
        return std::move(node.mapped());
    }

    void completed(uint64_t key) {
        responses_.erase(key);
        redirected_.erase(key);
        // The page may have been stopped while Java was reading the stream.
        std::erase_if(pending_, [key](const auto& entry) { return entry.second.key == key; });
    }

    void redirected(uint64_t key) { redirected_.insert(key); }
    bool isRedirect(uint64_t key) const { return redirected_.contains(key); }

private:
    struct Pending { uint64_t key; CefRefPtr<CefCallback> callback; };
    int sequence_ = 0;
    std::map<int, Pending> pending_;
    std::map<uint64_t, CefRefPtr<Response>> responses_;
    std::set<uint64_t> redirected_;
};
}  // namespace resources
