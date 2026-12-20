#pragma once

#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "include/cef_browser.h"
#include "include/cef_parser.h"

namespace messaging {

// Register against the Chromium page target rather than a snapshot carried by
// a particular renderer. A cross-site navigation inherits the registrations.
// Out-of-process iframes are separate targets and must be prepared before resume.
class Worlds {
public:
    const std::string& enable() {
        std::random_device random;
        for (int i = 0; i < 6; ++i) key_ += std::to_string(random()) + "-";
        return key_;
    }

    void start(CefRefPtr<CefBrowserHost> host, int& counter) {
        if (!key_.empty()) attach(host, counter, "");
    }

    bool busy() const { return !pending_.empty(); }

    void replace(CefRefPtr<CefBrowserHost> host, int& counter, const std::string& bindings) {
        if (key_.empty()) return;
        auto value = CefParseJSON(bindings, JSON_PARSER_RFC);
        if (!value || value->GetType() != VTYPE_DICTIONARY) return;
        auto groups = value->GetDictionary();
        CefDictionaryValue::KeyList ids;
        groups->GetKeys(ids);
        sources_.clear();
        for (const auto& id : ids) {
            auto world = id.ToString();
            if (world.empty() || world.find_first_not_of("0123456789") != std::string::npos) continue;
            // The registration only passes inert data to the native installer.
            // Quote the entire configuration, including names and script text.
            auto literal = CefValue::Create();
            literal->SetString(CefWriteJSON(groups->GetValue(id), JSON_WRITER_DEFAULT));
            sources_[world] = "globalThis.__artletInstall('" + key_ + "'," + world + ","
                    + CefWriteJSON(literal, JSON_WRITER_DEFAULT).ToString() + ");";
        }
        for (auto& [session, identifiers] : sessions_) {
            for (const auto& id : identifiers) {
                auto remove = CefDictionaryValue::Create();
                remove->SetString("identifier", id);
                send(host, ++counter, session, "Page.removeScriptToEvaluateOnNewDocument", remove);
            }
            identifiers.clear();
            publish(host, counter, session);
        }
    }

    // Flattened DevTools replies from OOPIFs include a sessionId. Handle the
    // raw envelope here before CEF's ordinary method-result dispatch.
    bool receive(CefRefPtr<CefBrowserHost> host, int& counter, const void* data, size_t size) {
        if (key_.empty()) return false;
        std::string_view raw(static_cast<const char*>(data), size);
        if (raw.substr(0, 96).find("Target.") == std::string_view::npos &&
                (pending_.empty() || raw.substr(0, 96).find("\"id\"") == std::string_view::npos)) return false;
        auto value = CefParseJSON(data, size, JSON_PARSER_RFC);
        if (!value || value->GetType() != VTYPE_DICTIONARY) return false;
        auto event = value->GetDictionary();
        auto method = event->GetString("method");
        if (method == "Target.attachedToTarget" || method == "Target.detachedFromTarget") {
            auto params = event->GetDictionary("params");
            if (!params) return false;
            auto session = params->GetString("sessionId").ToString();
            if (session.empty()) return false;
            if (method == "Target.attachedToTarget") {
                attach(host, counter, session);
            } else {
                sessions_.erase(session);
                std::erase_if(pending_, [&](const auto& it) { return it.second == session; });
            }
            return true;
        }
        auto it = pending_.find(event->GetInt("id"));
        if (it == pending_.end()) return false;
        auto target = sessions_.find(it->second);
        auto result = event->GetDictionary("result");
        if (target != sessions_.end() && result && result->HasKey("identifier")) {
            target->second.push_back(result->GetString("identifier"));
        }
        pending_.erase(it);
        return true;
    }

private:
    static bool send(CefRefPtr<CefBrowserHost> host, int id, const std::string& session,
                     const char* method, CefRefPtr<CefDictionaryValue> params = nullptr) {
        if (session.empty()) return host->ExecuteDevToolsMethod(id, method, params) > 0;
        auto command = CefDictionaryValue::Create();
        command->SetInt("id", id);
        command->SetString("sessionId", session);
        command->SetString("method", method);
        if (params) command->SetDictionary("params", params);
        auto value = CefValue::Create();
        value->SetDictionary(command);
        auto json = CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
        return host->SendDevToolsMessage(json.data(), json.size());
    }

    void attach(CefRefPtr<CefBrowserHost> host, int& counter, const std::string& session) {
        sessions_.try_emplace(session);
        send(host, ++counter, session, "Page.enable");
        auto options = CefParseJSON(
                R"({"autoAttach":true,"waitForDebuggerOnStart":true,"flatten":true,"filter":[{"type":"iframe"}]})",
                JSON_PARSER_RFC);
        send(host, ++counter, session, "Target.setAutoAttach", options->GetDictionary());
        publish(host, counter, session);
        if (!session.empty()) send(host, ++counter, session, "Runtime.runIfWaitingForDebugger");
    }

    void publish(CefRefPtr<CefBrowserHost> host, int& counter, const std::string& session) {
        for (const auto& [world, source] : sources_) {
            auto params = CefDictionaryValue::Create();
            params->SetString("source", source);
            if (world != "0") params->SetString("worldName", "artlet-" + world);
            int id = ++counter;
            pending_[id] = session;
            if (!send(host, id, session, "Page.addScriptToEvaluateOnNewDocument", params)) pending_.erase(id);
        }
    }

    std::string key_;
    std::map<std::string, std::string> sources_;
    std::map<std::string, std::vector<CefString>> sessions_;
    std::map<int, std::string> pending_;
};
}  // namespace messaging
