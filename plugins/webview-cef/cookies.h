#pragma once

#include <algorithm>
#include <functional>

#include "include/cef_cookie.h"
#include "include/cef_parser.h"
#include "include/wrapper/cef_closure_task.h"

namespace cookies {
using Done = std::function<void()>;

// Chromium's cookie manager retains each callback until its write completes.
class Written final : public CefSetCookieCallback, public CefDeleteCookiesCallback {
public:
    explicit Written(Done done) : done_(std::move(done)) {}
    void OnComplete(bool) override { done_(); }
    void OnComplete(int) override { done_(); }

private:
    Done done_;
    IMPLEMENT_REFCOUNTING(Written);
};

inline bool write(CefRefPtr<CefCookieManager> manager, CefRefPtr<CefListValue> row, Done done) {
    if (!row || row->GetSize() != 8) return false;
    auto domain = row->GetString(0).ToString();
    if (domain.empty() || domain.find_first_of("/@?#") != std::string::npos) return false;
    CefCookie cookie;
    if (domain.front() == '.') {
        CefString(&cookie.domain) = domain;
        domain.erase(0, 1);
    }
    CefString(&cookie.path) = row->GetString(1);
    CefString(&cookie.name) = row->GetString(2);
    CefString(&cookie.value) = row->GetString(3);
    cookie.secure = row->GetBool(4);
    cookie.httponly = row->GetBool(5);
    cookie.same_site = static_cast<cef_cookie_same_site_t>(std::clamp(row->GetInt(6), 0, 3));
    double expires = row->GetType(7) == VTYPE_INT ? row->GetInt(7) : row->GetDouble(7);
    if (expires > 0) {
        CefTime time(expires / 1000.);
        cookie.has_expires = cef_time_to_basetime(&time, &cookie.expires);
    }
    // A host-only cookie must leave cookie.domain empty. Setting an expired
    // record removes this exact (domain,path,name), including HttpOnly cookies.
    std::string url = std::string(cookie.secure ? "https://" : "http://") + domain + "/";
    return manager->SetCookie(url, cookie, new Written(std::move(done)));
}

class Snapshot final : public CefCookieVisitor {
public:
    using Callback = base::OnceCallback<void(std::string)>;
    explicit Snapshot(Callback callback) : callback_(std::move(callback)) {}

    bool Visit(const CefCookie& c, int count, int, bool&) override {
        auto item = CefListValue::Create();
        item->SetString(0, CefString(&c.domain));
        item->SetString(1, CefString(&c.path));
        item->SetString(2, CefString(&c.name));
        item->SetString(3, CefString(&c.value));
        item->SetBool(4, c.secure);
        item->SetBool(5, c.httponly);
        item->SetInt(6, c.same_site);
        CefTime expires;
        if (c.has_expires) cef_time_from_basetime(c.expires, &expires);
        item->SetDouble(7, c.has_expires ? expires.GetDoubleT() * 1000. : 0.);
        rows_->SetList(count, item);
        return true;
    }

    void cancel() { cancelled_ = true; }

private:
    ~Snapshot() override {
        // No Visit callback is issued when the jar is empty.
        auto result = CefValue::Create();
        result->SetList(rows_);
        auto json = cancelled_ ? std::string() : CefWriteJSON(result, JSON_WRITER_DEFAULT).ToString();
        CefPostTask(TID_UI, base::BindOnce(std::move(callback_), std::move(json)));
    }

    Callback callback_;
    CefRefPtr<CefListValue> rows_ = CefListValue::Create();
    bool cancelled_ = false;
    IMPLEMENT_REFCOUNTING(Snapshot);
};
}  // namespace cookies
