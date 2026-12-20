#pragma once
#include "include/cef_app.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_v8.h"

#include <map>
#include "bridge.h"
#include "messages.h"
// Visit the document in the renderer. This works with page scripting
// disabled and avoids moving document markup into the host process.
class ImageQuery final : public CefDOMVisitor {
public:
    ImageQuery(CefRefPtr<CefFrame> frame, int id) : frame_(frame), id_(id) {}

    void Visit(CefRefPtr<CefDOMDocument> document) override {
        auto node = document ? document->GetDocument() : nullptr;
        bool found = false;
        while (node) {
            if (node->IsElement() && node->GetElementTagName() == "IMG") {
                found = true;
                break;
            }
            if (auto child = node->GetFirstChild()) {
                node = child;
                continue;
            }
            while (node && !node->GetNextSibling()) node = node->GetParent();
            if (node) node = node->GetNextSibling();
        }
        auto reply = CefProcessMessage::Create("artlet.images");
        reply->GetArgumentList()->SetInt(0, id_);
        reply->GetArgumentList()->SetBool(1, found);
        if (frame_->IsValid()) frame_->SendProcessMessage(PID_BROWSER, reply);
    }

private:
    CefRefPtr<CefFrame> frame_;
    int id_;
    IMPLEMENT_REFCOUNTING(ImageQuery);
};

class Renderer final : public CefApp, public CefRenderProcessHandler {
public:
    CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }

    void OnBrowserCreated(CefRefPtr<CefBrowser> browser, CefRefPtr<CefDictionaryValue> extra) override {
        // During a navigation CEF can create the new browser before retiring
        // the old one with the same id. Do not drop the new document on that
        // late OnBrowserDestroyed, or overwrite live registration updates.
        auto& view = views_[browser->GetIdentifier()];
        if (++view.instances == 1 && extra) {
            view.interfaces = extra->GetString("interfaces");
            view.key = extra->GetString("key");
            view.documents->key = extra->GetString("installKey");
        }
    }

    void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
        auto it = views_.find(browser->GetIdentifier());
        if (it != views_.end() && --it->second.instances == 0) views_.erase(it);
    }

    void OnFocusedNodeChanged(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                              CefRefPtr<CefDOMNode> node) override {
        if (!frame) return;
        auto event = CefProcessMessage::Create("artlet.focus");
        CefString type;
        if (node && node->IsEditable()) {
            if (node->IsElement()) type = node->GetElementAttribute("type");
            if (type.empty()) type = "text";
        }
        event->GetArgumentList()->SetString(0, type);
        frame->SendProcessMessage(PID_BROWSER, event);
    }

    void OnContextCreated(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefV8Context> context) override {
        auto& view = views_[browser->GetIdentifier()];
        auto page = frame->GetV8Context();
        if (!page) return;
        bool pageWorld = page->IsSame(context);
        view.documents->prepare(frame, context, pageWorld);
        // Legacy Java interfaces belong only to the default page world.
        if (!pageWorld || !frame->IsMain() || view.key.empty()) return;
        auto prompt = context->GetGlobal()->GetValue("prompt");
        if (prompt && prompt->IsFunction()) {
            view.bridgeContext = context;
            view.endpoint = std::make_shared<bridge::Endpoint>(bridge::Endpoint{view.key, prompt});
            bridge::install(context, view.interfaces, view.endpoint);
        }
    }

    void OnContextReleased(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                           CefRefPtr<CefV8Context> context) override {
        auto it = views_.find(browser->GetIdentifier());
        if (it == views_.end()) return;
        it->second.documents->release(frame, context);
        if (it->second.bridgeContext && it->second.bridgeContext->IsSame(context)) {
            it->second.bridgeContext = nullptr;
            it->second.endpoint->prompt = nullptr;
            it->second.endpoint.reset();
        }
    }

    bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                  CefProcessId source, CefRefPtr<CefProcessMessage> message) override {
        if (source != PID_BROWSER) return false;
        auto args = message->GetArgumentList();
        if (message->GetName() == "artlet.message") {
            auto it = views_.find(browser->GetIdentifier());
            if (it != views_.end()) it->second.documents->deliver(frame, args);
            return true;
        }
        if (!frame->IsMain()) return false;
        if (message->GetName() == "artlet.loaded") {
            frame->SendProcessMessage(PID_BROWSER, message->Copy());
            return true;
        }
        if (message->GetName() == "artlet.images") {
            frame->VisitDOM(new ImageQuery(frame, args->GetInt(0)));
            return true;
        }
        if (message->GetName() != "artlet.eval") return false;
        int id = args->GetInt(0);
        auto context = frame->GetV8Context();
        CefString result("null");
        if (context && context->IsValid() && context->Enter()) {
            CefRefPtr<CefV8Value> value;
            CefRefPtr<CefV8Exception> error;
            if (context->Eval(args->GetString(1), "", 1, value, error) && id && value) {
                auto json = context->GetGlobal()->GetValue("JSON");
                if (json && json->IsObject()) {
                    auto fn = json->GetValue("stringify");
                    if (fn && fn->IsFunction()) {
                        auto encoded = fn->ExecuteFunction(json, {value});
                        if (encoded && encoded->IsString()) result = encoded->GetStringValue();
                    }
                }
            }
            context->Exit();
        }
        if (id) {
            auto reply = CefProcessMessage::Create("artlet.result");
            reply->GetArgumentList()->SetInt(0, id);
            reply->GetArgumentList()->SetString(1, result);
            frame->SendProcessMessage(PID_BROWSER, reply);
        }
        return true;
    }

private:
    struct Bindings {
        int instances = 0;
        CefString interfaces, key;
        std::shared_ptr<messaging::Documents> documents = std::make_shared<messaging::Documents>();
        CefRefPtr<CefV8Context> bridgeContext;
        std::shared_ptr<bridge::Endpoint> endpoint;
    };
    std::map<int, Bindings> views_;
    IMPLEMENT_REFCOUNTING(Renderer);
};
