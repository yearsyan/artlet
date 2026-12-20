#pragma once

#include <memory>

#include "include/cef_parser.h"
#include "include/cef_v8.h"

namespace bridge {
// Normal CEF frame messages are asynchronous and may be queued until after
// the first inline script completes. Use Chromium's synchronous dialog IPC
// for calls into Java. Capture the original function before any page scripts,
// and never expose the per-browser routing key on the window.
constexpr size_t kLimit = 256 * 1024;

struct Endpoint {
    CefString key;
    CefRefPtr<CefV8Value> prompt;
};

inline CefRefPtr<CefValue> argument(CefRefPtr<CefV8Value> value) {
    auto result = CefValue::Create();
    if (value->IsString()) result->SetString(value->GetStringValue());
    else if (value->IsBool()) result->SetBool(value->GetBoolValue());
    else if (value->IsDouble()) result->SetDouble(value->GetDoubleValue());
    else if (value->IsNull() || value->IsUndefined()) result->SetNull();
    else return nullptr;
    return result;
}

class Method final : public CefV8Handler {
public:
    Method(const CefString& object, std::shared_ptr<Endpoint> endpoint)
        : object_(object), endpoint_(std::move(endpoint)) {}

    bool Execute(const CefString& name, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
                 CefRefPtr<CefV8Value>& result, CefString& exception) override {
        auto frame = CefV8Context::GetCurrentContext()->GetFrame();
        if (!frame || !frame->IsMain() || args.size() > 64) return false;
        auto params = CefListValue::Create();
        params->SetString(0, object_);
        params->SetString(1, name);
        for (size_t i = 0; i < args.size(); ++i) {
            auto arg = argument(args[i]);
            if (!arg) {
                exception = "Unsupported Java argument";
                return true;
            }
            params->SetValue(i + 2, arg);
        }
        auto packet = CefValue::Create();
        packet->SetList(params);
        auto json = CefWriteJSON(packet, JSON_WRITER_DEFAULT);
        if (json.empty() || json.length() > kLimit || !endpoint_->prompt) {
            exception = "Invalid Java invocation";
            return true;
        }
        auto response = endpoint_->prompt->ExecuteFunction(
                CefV8Context::GetCurrentContext()->GetGlobal(),
                {CefV8Value::CreateString(endpoint_->key), CefV8Value::CreateString(json)});
        auto value = response && response->IsString()
                ? CefParseJSON(response->GetStringValue(), JSON_PARSER_RFC) : nullptr;
        if (!value || value->GetType() != VTYPE_LIST || value->GetList()->GetSize() == 0) {
            exception = "Java method unavailable";
            return true;
        }
        auto list = value->GetList();
        if (list->GetSize() > 1 && list->GetBool(1)) {
            result = CefV8Value::CreateUndefined();
            return true;
        }
        switch (list->GetType(0)) {
            case VTYPE_INT: result = CefV8Value::CreateInt(list->GetInt(0)); break;
            case VTYPE_DOUBLE: result = CefV8Value::CreateDouble(list->GetDouble(0)); break;
            case VTYPE_STRING: result = CefV8Value::CreateString(list->GetString(0)); break;
            case VTYPE_BOOL: result = CefV8Value::CreateBool(list->GetBool(0)); break;
            default: result = CefV8Value::CreateNull(); break;
        }
        return true;
    }

private:
    const CefString object_;
    std::shared_ptr<Endpoint> endpoint_;
    IMPLEMENT_REFCOUNTING(Method);
};

inline void install(CefRefPtr<CefV8Context> context, const CefString& description,
                    const std::shared_ptr<Endpoint>& endpoint) {
    auto value = CefParseJSON(description, JSON_PARSER_RFC);
    if (!value || value->GetType() != VTYPE_LIST) return;
    auto objects = value->GetList();
    for (size_t i = 0; i < objects->GetSize(); ++i) {
        auto methods = objects->GetList(i);
        if (!methods || methods->GetSize() < 2) continue;
        auto name = methods->GetString(0);
        auto obj = CefV8Value::CreateObject(nullptr, nullptr);
        for (size_t j = 1; j < methods->GetSize(); ++j) {
            auto method = methods->GetString(j);
            obj->SetValue(method, CefV8Value::CreateFunction(method, new Method(name, endpoint)),
                          V8_PROPERTY_ATTRIBUTE_READONLY);
        }
        context->GetGlobal()->SetValue(name, obj, V8_PROPERTY_ATTRIBUTE_NONE);
    }
}
}  // namespace bridge
