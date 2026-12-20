#pragma once

#include "navigation.h"
#include "wire.h"

#include <charconv>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sites {
inline std::string origin(const std::string& url) {
    CefURLParts parts;
    if (!CefParseURL(url, parts) || (CefString(&parts.scheme) != "http"
            && CefString(&parts.scheme) != "https")) return {};
    auto site = CefString(&parts.origin).ToString();
    if (site.ends_with("/")) site.pop_back();
    return site;
}

// Chromium's native quota interface queries one origin at a time. Keep only
// origin names and the latest localStorage byte counts. No paths or values.
// Accessed on CEF's UI thread for ordinary documents, including subframes.
class Catalog {
public:
    explicit Catalog(int directory) : directory_(directory) {}

    void restore() {
        int fd = openat(directory_, "Artlet Origins", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return;
        struct stat st{};
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 16 * 1024 * 1024) {
            std::string data(st.st_size, 0);
            if (read(fd, data.data(), data.size()) == st.st_size) {
                size_t begin = 0;
                for (size_t end; (end = data.find('\n', begin)) != std::string::npos; begin = end + 1) {
                    auto line = data.substr(begin, end - begin);
                    auto tab = line.find('\t');
                    auto site = origin(line.substr(0, tab));
                    if (site.empty()) continue;
                    sites_.insert(site);
                    size_t bytes = 0;
                    if (tab != std::string::npos &&
                            std::from_chars(line.data() + tab + 1, line.data() + line.size(), bytes).ec
                                    == std::errc{} && bytes <= 64 * 1024 * 1024) local_[site] = bytes;
                }
            }
        }
        close(fd);
    }

    void observe(const std::string& url) {
        auto site = origin(url);
        if (!site.empty()) sites_.insert(std::move(site));
    }
    void forget(const std::string& site) {
        sites_.erase(site);
        local_.erase(site);
    }
    size_t local(const std::string& site) const {
        auto it = local_.find(site);
        return it != local_.end() ? it->second : 0;
    }
    void measured(const std::string& site, size_t bytes) {
        if (bytes) sites_.insert(site);
        if (sites_.contains(site)) local_[site] = bytes;
    }
    const std::set<std::string>& all() const { return sites_; }

    void save() const {
        constexpr auto file = "Artlet Origins";
        constexpr auto temp = "Artlet Origins.new";
        if (sites_.empty()) {
            unlinkat(directory_, file, 0);
            return;
        }
        unlinkat(directory_, temp, 0);
        int fd = openat(directory_, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return;
        std::string data;
        for (const auto& site : sites_)
            data.append(site).append("\t").append(std::to_string(local(site))).append("\n");
        ssize_t written = write(fd, data.data(), data.size());
        if (!close(fd) && written == static_cast<ssize_t>(data.size()))
            renameat(directory_, temp, directory_, file);
    }

private:
    int directory_;
    std::set<std::string> sites_;
    std::map<std::string, size_t> local_;
};

// Chromium's quota manager excludes DOM local storage. Measure in a live
// frame and keep only the combined UTF-16 key/value size for cold queries.
class LocalUsage {
public:
    explicit LocalUsage(Catalog& catalog) : catalog_(catalog) {}
    bool pending() const { return !requests_.empty(); }

    void request(CefRefPtr<CefBrowser> browser, int& serial, const std::string& url) {
        auto site = origin(url);
        if (site.empty()) return;
        auto params = CefDictionaryValue::Create();
        auto area = CefDictionaryValue::Create();
        area->SetString("securityOrigin", site);
        area->SetBool("isLocalStorage", true);
        params->SetDictionary("storageId", area);
        int id = ++serial;
        requests_[id] = site;
        if (!browser->GetHost()->ExecuteDevToolsMethod(id, "DOMStorage.getDOMStorageItems", params))
            requests_.erase(id);
    }

    bool received(int id, bool ok, const void* buffer, size_t length) {
        auto request = requests_.extract(id);
        if (!request) return false;
        if (!ok || length > 32 * 1024 * 1024) return true;
        auto result = CefParseJSON(std::string(static_cast<const char*>(buffer), length), JSON_PARSER_RFC);
        if (!result || result->GetType() != VTYPE_DICTIONARY) return true;
        auto entries = result->GetDictionary()->GetList("entries");
        if (!entries) return true;
        size_t bytes = 0;
        for (size_t i = 0; i < entries->GetSize(); ++i) {
            auto row = entries->GetList(i);
            if (row) bytes += (row->GetString(0).length() + row->GetString(1).length()) * 2;
        }
        catalog_.measured(request.mapped(), bytes);
        return true;
    }

private:
    Catalog& catalog_;
    std::map<int, std::string> requests_;
};

// Serialize even fire-and-forget deletes. A subsequent query must observe
// completion, not the state at the time the delete was submitted.
class Requests {
public:
    explicit Requests(Catalog& catalog) : catalog_(catalog) {}

    void add(const std::string& packet) {
        if (packet.size() < 9) return;
        Task task;
        task.id = wire::number(packet, 1);
        task.remove = wire::number(packet, 5) != 0;
        if (packet.size() == 9) {
            task.sites.assign(catalog_.all().begin(), catalog_.all().end());
        } else {
            auto site = origin(packet.substr(9));
            if (!site.empty()) task.sites.push_back(site);
        }
        pending_.push_back(std::move(task));
    }

    bool empty() const { return pending_.empty(); }

    template<class Send>
    void pump(CefRefPtr<CefBrowserHost> host, int& serial, Send send) {
        if (in_flight_) return;
        while (!pending_.empty()) {
            auto& task = pending_.front();
            if (task.sites.empty()) {
                std::string message("w");
                wire::append(message, task.id);
                message += navigation::encode(task.results);
                pending_.pop_front();
                send(std::move(message));
                continue;
            }
            auto params = CefDictionaryValue::Create();
            params->SetString("origin", task.sites.back());
            if (task.remove) {
                // CookieManager and WebView.clearCache are independent Android APIs.
                params->SetString("storageTypes",
                        "local_storage,indexeddb,cache_storage,service_workers,file_systems");
            }
            in_flight_ = ++serial;
            if (host->ExecuteDevToolsMethod(in_flight_, task.remove ? "Storage.clearDataForOrigin"
                    : "Storage.getUsageAndQuota", params)) return;
            received(in_flight_, false, nullptr, 0);
        }
    }

    bool received(int id, bool ok, const void* buffer, size_t length) {
        if (!in_flight_ || in_flight_ != id) return false;
        in_flight_ = 0;
        auto& task = pending_.front();
        const std::string& site = task.sites.back();
        if (ok && task.remove) {
            catalog_.forget(site);
        } else if (ok && length < 65536) {
            auto result = CefParseJSON(std::string(static_cast<const char*>(buffer), length), JSON_PARSER_RFC);
            if (result && result->GetType() == VTYPE_DICTIONARY) {
                auto values = result->GetDictionary();
                auto size = CefDictionaryValue::Create();
                double bytes = values->GetType("usage") == VTYPE_INT
                        ? values->GetInt("usage") : values->GetDouble("usage");
                size->SetDouble("usage", bytes + catalog_.local(site));
                if (values->HasKey("quota"))
                    size->SetValue("quota", values->GetValue("quota")->Copy());
                task.results->SetDictionary(site, size);
            }
        } else {
            std::fputs("[Artlet][CEF] Site storage operation failed\n", stderr);
        }
        task.sites.pop_back();
        return true;
    }

private:
    struct Task {
        int id;
        bool remove;
        std::vector<std::string> sites;
        navigation::Fields results = CefDictionaryValue::Create();
    };
    Catalog& catalog_;
    std::deque<Task> pending_;
    int in_flight_ = 0;
};
}  // namespace sites
