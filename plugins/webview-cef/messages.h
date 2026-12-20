#pragma once

#include <map>
#include <memory>
#include <string>

#include "include/cef_frame.h"
#include "include/cef_v8.h"
#include "wire.h"

namespace messaging {
inline void notify(CefRefPtr<CefFrame> frame, const std::string& token, const CefString& data,
                   CefRefPtr<CefV8Value> body = nullptr) {
    if (!frame || !frame->IsValid()) return;
    auto event = CefProcessMessage::Create("artlet.message");
    auto args = event->GetArgumentList();
    args->SetString(0, token);
    args->SetString(1, data);
    if (body) {
        auto size = body->GetArrayBufferByteLength();
        if (size) args->SetBinary(2, CefBinaryValue::Create(body->GetArrayBufferData(), size));
        else args->SetNull(2);
    }
    frame->SendProcessMessage(PID_BROWSER, event);
}

// Private functions captured by the installer. Page code never receives a
// native evaluator, the route, or a way to select another execution context.
class Endpoint final : public CefV8Handler {
public:
    Endpoint(CefRefPtr<CefFrame> frame, std::string token) : frame_(frame), token_(std::move(token)) {}

    bool Execute(const CefString& name, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
                 CefRefPtr<CefV8Value>& result, CefString& exception) override {
        if (args.empty() || !args[0]->IsString()) return false;
        if (name == "evaluate") {
            auto context = CefV8Context::GetCurrentContext();
            CefRefPtr<CefV8Exception> error;
            if (!context->Eval(args[0]->GetStringValue(), "", 1, result, error)) {
                exception = error ? error->GetMessage() : CefString("Script execution failed");
            }
            return true;
        }
        auto header = args[0]->GetStringValue().ToString();
        auto body = args.size() == 2 ? args[1] : nullptr;
        if (body && !body->IsArrayBuffer()) return false;
        auto size = body ? body->GetArrayBufferByteLength() : 0;
        if (size + header.size() + token_.size() + frame_->GetIdentifier().length() + 5 > wire::kMaxPacket) {
            exception = "WebMessage exceeds IPC capacity";
        } else {
            notify(frame_, token_, ":" + header, body);
        }
        return true;
    }

private:
    CefRefPtr<CefFrame> frame_;
    const std::string token_;
    IMPLEMENT_REFCOUNTING(Endpoint);
};

// Both directions carry a short JSON envelope plus raw UTF-8 or ArrayBuffer
// bytes. Chromium handles structured transfer, asynchronous delivery and
// MessageEvent creation. CEF lacks WebContents::PostMessageToMainFrame,
// so only host window events need a correction for the absent sender.
constexpr char kInstall[] = R"js(
(function(send, evaluate, config, origin, main, pageDispatch) {
    'use strict';
    const parse = JSON.parse, stringify = JSON.stringify, clone = structuredClone.bind(window);
    const Channel = MessageChannel, Port = MessagePort, Buffer = ArrayBuffer;
    const encode = new TextEncoder(), decode = new TextDecoder('utf-8', {ignoreBOM:true});
    const utf8 = encode.encode.bind(encode), text = decode.decode.bind(decode);
    const call = Function.prototype.call, add = call.bind(EventTarget.prototype.addEventListener);
    const start = call.bind(Port.prototype.start), close = call.bind(Port.prototype.close);
    const post = call.bind(Port.prototype.postMessage);
    const ports = Object.create(null), listeners = Object.create(null);
    let next = 0;

    // CEF dispatches a real window message from the page to itself. Only the
    // page world issues tickets. It is installed first and consumes the ticket
    // before application listeners, even if they stop propagation. Isolated
    // worlds may recognize it only during that same native dispatch.
    function installWindow() {
        const toWindow = window.postMessage.bind(window);
        const pending = Object.create(null);
        const define = Object.defineProperties, own = Object.hasOwn;
        const getter = (type, name) => call.bind(Object.getOwnPropertyDescriptor(type.prototype, name).get);
        const source = getter(MessageEvent, 'source'), payload = getter(MessageEvent, 'data');
        const phase = getter(Event, 'eventPhase'), Weak = WeakRef, deref = call.bind(Weak.prototype.deref);
        const random = crypto.getRandomValues.bind(crypto), Words = Uint32Array;
        const join = call.bind(Words.prototype.join);
        let active, current;
        function dispatching(ticket) {
            if (ticket !== active) return false;
            const event = deref(current);
            return !!event && phase(event) !== 0;
        }
        add(window, 'message', event => {
            if (!event.isTrusted || source(event) !== window) return;
            const envelope = payload(event);
            if (!envelope || typeof envelope !== 'object' || !own(envelope, 'ticket')) return;
            const ticket = envelope.ticket;
            if (typeof ticket !== 'string') return;
            if (pageDispatch) {
                if (!pageDispatch(ticket)) return;
            } else {
                if (!pending[ticket]) return;
                delete pending[ticket];
                active = ticket;
                current = new Weak(event);
            }
            define(event, {
                source: {__proto__:null, value:null, configurable:true},
                origin: {__proto__:null, value:'', configurable:true},
                data: {__proto__:null, value:envelope.value, configurable:true}
            });
        }, true);

        function deliver(data, moved) {
            const ticket = join(random(new Words(4)), '-');
            pending[ticket] = true;
            try {
                toWindow({__proto__:null, ticket, value:data},
                        origin === 'null' || origin === 'file://' ? '*' : origin, moved);
            } catch (error) {
                delete pending[ticket];
                throw error;
            }
        }
        return {deliver, dispatching};
    }
    const messages = main ? installWindow() : null;

    function attach(id, port) {
        ports[id] = port;
        add(port, 'message', e => transmit('port', id, e.data, e.ports));
        add(port, 'close', () => {
            if (ports[id]) {
                delete ports[id];
                send(stringify({__proto__:null, kind:'close', id}));
            }
        });
        start(port);
    }

    function transmit(kind, id, data, list) {
        const binary = data instanceof Buffer;
        if (!binary && typeof data !== 'string') throw new TypeError('Expected a string or ArrayBuffer');
        const body = binary ? data : utf8(data).buffer;
        const ids = [];
        if (list && list.length) {
            const transfer = [];
            for (let i = 0; i < list.length; ++i) {
                if (!(list[i] instanceof Port)) throw new TypeError('Expected MessagePort');
                transfer[i] = list[i];
            }
            const moved = clone(transfer, {transfer});
            for (let i = 0; i < moved.length; ++i) {
                ids[i] = --next;
                attach(next, moved[i]);
            }
        }
        send(stringify({__proto__:null, kind, id, binary, ports:ids}), body);
    }

    function matches(rule) {
        if (rule === '*' || rule === origin) return true;
        if (rule.endsWith('://')) return origin.startsWith(rule);
        const star = rule.indexOf('*.');
        return star >= 0 && origin.startsWith(rule.slice(0, star))
            && origin.endsWith(rule.slice(star + 1)) && origin.length >= rule.length;
    }

    const scripts = [], end = [];
    for (const [id, name, script, rules, event] of parse(config)) {
        if (!rules.some(matches)) continue;
        if (name === null) {
            (event === 1 ? end : scripts).push(script);
            continue;
        }
        const channel = new Channel(), endpoint = channel.port1;
        Object.defineProperty(endpoint, 'postMessage', {
            value: (data, list) => transmit('listener', id, data, list)
        });
        if (Reflect.defineProperty(window, name, {value:endpoint, configurable:true})) {
            listeners[id] = channel.port2;
            start(endpoint);
        }
    }
    if (end.length) add(document, 'DOMContentLoaded', function loaded(event) {
        if (!event.isTrusted) return;
        for (let i = 0; i < end.length; ++i) {
            try { evaluate(end[i]); } catch (_) {}
        }
    });

    function receive(json, body) {
        const packet = parse(json), id = packet.id;
        if (packet.kind === 'close') {
            if (ports[id]) close(ports[id]);
            delete ports[id];
            return;
        }
        const data = packet.binary ? body : text(body);
        if (packet.kind === 'execute') {
            let value, error = -1;
            try { value = stringify(evaluate(data)) ?? 'null'; }
            catch (e) { error = 0; value = String(e); }
            if (id) send(stringify({__proto__:null, kind:'result', id, error, value}));
            return;
        }
        const moved = [];
        for (let i = 0; i < packet.ports.length; ++i) {
            const channel = new Channel();
            attach(packet.ports[i], channel.port1);
            moved[i] = channel.port2;
        }
        if (packet.kind === 'window') {
            if (messages && !pageDispatch) messages.deliver(data, moved);
        } else {
            const target = packet.kind === 'port' ? ports[id] : listeners[id];
            if (target) post(target, data, moved);
        }
    }
    return {receive, scripts, dispatching:messages?.dispatching};
})
)js";

// One instance is shared by the contexts of a WebView in this renderer.
// Chromium creates a distinct V8 context for each named world, even within
// the same frame. Only the browser's document-start registration knows the
// capability accepted by the one-shot installer.
class Documents : public std::enable_shared_from_this<Documents> {
public:
    CefString key;

    void prepare(CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context, bool page) {
        if (key.empty()) return;
        auto global = context->GetGlobal();
        auto origin = global->GetValue("origin");
        if (!origin || !origin->IsString()) return;
        auto init = new Install(weak_from_this(), frame, page, origin->GetStringValue());
        global->SetValue("__artletInstall", CefV8Value::CreateFunction("install", init),
                         V8_PROPERTY_ATTRIBUTE_DONTENUM);
    }

    void release(CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context) {
        for (auto it = active_.begin(); it != active_.end(); ++it) {
            if (it->second.context->IsSame(context)) {
                notify(frame, it->first, "-");
                active_.erase(it);
                return;
            }
        }
    }

    void deliver(CefRefPtr<CefFrame> frame, CefRefPtr<CefListValue> args) {
        auto it = active_.find(args->GetString(0).ToString());
        if (it == active_.end() || it->second.frame != frame->GetIdentifier()) return;
        auto doc = it->second;
        if (!doc.context->IsValid() || !doc.context->Enter()) return;
        auto bytes = args->GetType(2) == VTYPE_BINARY ? args->GetBinary(2) : nullptr;
        auto body = CefV8Value::CreateArrayBufferWithCopy(
                bytes ? const_cast<void*>(bytes->GetRawData()) : nullptr, bytes ? bytes->GetSize() : 0);
        doc.receive->ExecuteFunction(nullptr, {CefV8Value::CreateString(args->GetString(1)), body});
        doc.context->Exit();
    }

private:
    class Install final : public CefV8Handler {
    public:
        Install(std::weak_ptr<Documents> owner, CefRefPtr<CefFrame> frame, bool page, const CefString& origin)
            : owner_(owner), frame_(frame), page_(page), origin_(origin) {}

        bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args,
                     CefRefPtr<CefV8Value>&, CefString&) override {
            auto owner = owner_.lock();
            if (!owner || args.size() != 3 || !args[0]->IsString() || args[0]->GetStringValue() != owner->key
                    || !args[1]->IsInt() || (args[1]->GetIntValue() == 0) != page_ || !args[2]->IsString()) return false;
            owner_.reset();
            auto context = CefV8Context::GetCurrentContext();
            context->GetGlobal()->DeleteValue("__artletInstall");
            owner->create(frame_, context, origin_, args[1]->GetIntValue(), args[2]);
            return true;
        }

    private:
        std::weak_ptr<Documents> owner_;
        CefRefPtr<CefFrame> frame_;
        bool page_;
        CefString origin_;
        IMPLEMENT_REFCOUNTING(Install);
    };

    void create(CefRefPtr<CefFrame> frame, CefRefPtr<CefV8Context> context, const CefString& origin,
                int world, CefRefPtr<CefV8Value> config) {
        CefRefPtr<CefV8Value> install;
        CefRefPtr<CefV8Exception> error;
        if (!context->Eval(kInstall, "", 1, install, error) || !install || !install->IsFunction()) return;
        auto token = std::to_string(world) + "." + std::to_string(++sequence_);
        CefRefPtr<Endpoint> endpoint = new Endpoint(frame, token);
        auto pageDispatch = CefV8Value::CreateNull();
        if (world != 0 && frame->IsMain()) {
            // Worlds::publish installs world 0 first. Share only its private
            // (ticket -> bool) predicate, and only with this document's worlds.
            auto page = frame->GetV8Context();
            for (const auto& [route, doc] : active_) {
                if (doc.dispatching && page && doc.context->IsValid() && page->IsSame(doc.context)) {
                    pageDispatch = doc.dispatching;
                    break;
                }
            }
        }
        auto result = install->ExecuteFunction(nullptr, {CefV8Value::CreateFunction("send", endpoint),
                CefV8Value::CreateFunction("evaluate", endpoint), config, CefV8Value::CreateString(origin),
                CefV8Value::CreateBool(frame->IsMain()), pageDispatch});
        if (!result || !result->IsObject()) return;
        auto receiver = result->GetValue("receive"), scripts = result->GetValue("scripts");
        if (!receiver || !receiver->IsFunction() || !scripts || !scripts->IsArray()) return;
        auto dispatching = world == 0 && frame->IsMain() ? result->GetValue("dispatching") : nullptr;
        active_[token] = {frame->GetIdentifier(), context, receiver, dispatching};
        notify(frame, token, "+" + origin.ToString());
        for (int i = 0; i < scripts->GetArrayLength() && context->IsValid(); ++i) {
            auto script = scripts->GetValue(i);
            CefRefPtr<CefV8Value> unused;
            if (script && script->IsString()) context->Eval(script->GetStringValue(), "", 1, unused, error);
        }
    }

    struct Document {
        CefString frame;
        CefRefPtr<CefV8Context> context;
        CefRefPtr<CefV8Value> receive;
        CefRefPtr<CefV8Value> dispatching;
    };
    uint64_t sequence_ = 0;
    std::map<std::string, Document> active_;
};
}  // namespace messaging
