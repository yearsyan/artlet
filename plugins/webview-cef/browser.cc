#include "wire.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <random>
#include <string_view>
#include <thread>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "include/base/cef_callback.h"
#include "include/base/cef_bind.h"
#include "renderer.h"
#include "worlds.h"
#include "input.h"
#include "assets.h"
#include "navigation.h"
#include "resources.h"
#include "sites.h"
#include "cookies.h"
#include "include/cef_client.h"
#include "include/cef_devtools_message_observer.h"
#include "include/cef_find_handler.h"
#include "include/cef_frame_handler.h"
#include "include/wrapper/cef_closure_task.h"

namespace {
// Do not stall Chromium's UI thread if ART is busy drawing or shutting down.
// There can be at most one unsent frame. Preserve the order of page events.
class Output {
public:
    explicit Output(int fd) : fd_(fd), worker_(&Output::run, this) {}
    ~Output() {
        stop();
        worker_.join();
        ::close(fd_);
    }

    void post(std::string message) {
        std::lock_guard lock(mutex_);
        if (stopped_) return;
        if (message[0] == 'F') {
            frame_ = std::move(message);
        } else if (events_.size() < 256 && (message[0] == 'Y'
                ? message_bytes_ + message.size() <= wire::kMaxPacket
                : queued_ + message.size() <= 8 * 1024 * 1024)) {
            (message[0] == 'Y' ? message_bytes_ : queued_) += message.size();
            events_.push_back(std::move(message));
        } else {
            shutdown(fd_, SHUT_RDWR);
            stopped_ = true;
        }
        ready_.notify_one();
    }

    void stop() {
        std::lock_guard lock(mutex_);
        stopped_ = true;
        shutdown(fd_, SHUT_RDWR);
        ready_.notify_one();
    }

private:
    void run() {
        for (;;) {
            std::string message;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [&] { return stopped_ || !events_.empty() || !frame_.empty(); });
                if (stopped_) return;
                if (!events_.empty()) {
                    message.swap(events_.front());
                    events_.pop_front();
                    (message[0] == 'Y' ? message_bytes_ : queued_) -= message.size();
                } else {
                    message.swap(frame_);
                }
            }
            if (!wire::write(fd_, message)) {
                stop();
                return;
            }
        }
    }

    const int fd_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::string> events_;
    size_t queued_ = 0, message_bytes_ = 0;
    std::string frame_;
    bool stopped_ = false;
    std::thread worker_;
};

bool web_url(const std::string& url) {
    return url.starts_with("https://") || url.starts_with("http://");
}

bool file_url(const std::string& url) {
    return url.starts_with("file:///");
}

bool interceptable_url(const std::string& url) {
    auto colon = url.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    std::string_view scheme(url.data(), colon);
    if (scheme == "http" || scheme == "https" || scheme == "file") return true;
    if (scheme == "data" || scheme == "blob" || scheme == "about" || scheme == "javascript"
            || scheme == "chrome" || scheme == "chrome-extension" || scheme == "devtools"
            || scheme == "view-source" || scheme == "filesystem" || scheme == "ws" || scheme == "wss") {
        return false;
    }
    if (!std::isalpha(static_cast<unsigned char>(scheme[0]))) return false;
    for (char c : scheme) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc) && c != '+' && c != '-' && c != '.') return false;
    }
    return true;
}

// CEF 156 may dereference the optional completion callback on cache eviction.
class CacheCleared final : public CefCompletionCallback {
public:
    void OnComplete() override {}
private:
    IMPLEMENT_REFCOUNTING(CacheCleared);
};

class Browser final : public CefClient, public CefFrameHandler,
                      public CefDevToolsMessageObserver, public CefFindHandler,
                      public CefLifeSpanHandler, public CefRenderHandler, public CefLoadHandler,
                      public CefDisplayHandler, public CefRequestHandler, public CefDialogHandler,
                      public CefJSDialogHandler, public CefDownloadHandler,
                      public CefResourceRequestHandler, public CefCookieAccessFilter {
public:
    enum Settings { kScript = 1, kDomStorage = 2, kBlockImages = 4, kPrivate = 16, kManagement = 32 };

    Browser(int fd, const std::string& config, sites::Catalog& catalog, std::function<void(Browser*)> closed)
        : fd_(fd), out_(fd), catalog_(catalog), storage_(catalog), local_(catalog), closed_(std::move(closed)),
          flags_(wire::number(config, 1)),
          scale_(std::clamp(wire::number(config, 5) / 1000.f, 1.f, 4.f)) {
        size_t sep = config.find('\0', 9);
        user_agent_ = config.substr(9, sep - 9);
        if (sep != std::string::npos) {
            auto end = config.find('\0', sep + 1);
            if (flags_ & kScript) interfaces_ = config.substr(sep + 1, end - sep - 1);
            if (end != std::string::npos) {
                auto prefs = config.find('\0', end + 1);
                apk_ = config.substr(end + 1, prefs - end - 1);
                if (prefs != std::string::npos) preferences_ = config.substr(prefs + 1);
            }
        }
    }

    CefRefPtr<CefFrameHandler> GetFrameHandler() override { return this; }
    void OnFrameDetached(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame) override {
        if (flags_ & kScript) out_.post("Y" + frame->GetIdentifier().ToString() + '\0' + '\0' + "D");
    }

    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
    CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
    CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
    CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
    CefRefPtr<CefFindHandler> GetFindHandler() override { return this; }

    bool start() {
        CefWindowInfo info;
        info.SetAsWindowless(kNullWindowHandle);
        info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
        CefBrowserSettings settings;
        settings.javascript = (flags_ & kScript) ? STATE_ENABLED : STATE_DISABLED;
        settings.local_storage = (flags_ & kDomStorage) ? STATE_ENABLED : STATE_DISABLED;
        settings.image_loading = (flags_ & kBlockImages) ? STATE_DISABLED : STATE_ENABLED;
        auto prefs = CefParseJSON(preferences_, JSON_PARSER_RFC);
        if (prefs && prefs->GetType() == VTYPE_DICTIONARY) {
            auto values = prefs->GetDictionary();
            CefString(&settings.standard_font_family) = values->GetString("standard");
            CefString(&settings.fixed_font_family) = values->GetString("fixed");
            CefString(&settings.serif_font_family) = values->GetString("serif");
            CefString(&settings.sans_serif_font_family) = values->GetString("sansSerif");
            CefString(&settings.cursive_font_family) = values->GetString("cursive");
            CefString(&settings.fantasy_font_family) = values->GetString("fantasy");
            CefString(&settings.default_encoding) = values->GetString("encoding");
            settings.default_font_size = values->GetInt("defaultSize");
            settings.default_fixed_font_size = values->GetInt("fixedSize");
            settings.minimum_font_size = values->GetInt("minSize");
            settings.minimum_logical_font_size = values->GetInt("minLogical");
        }
        settings.windowless_frame_rate = 30;
        auto extra = CefDictionaryValue::Create();
        if (flags_ & kScript) extra->SetString("installKey", worlds_.enable());
        if (interfaces_ != "[]") {
            std::random_device random;
            for (int i = 0; i < 6; ++i) key_ += std::to_string(random()) + "-";
            extra->SetString("key", key_);
            extra->SetString("interfaces", interfaces_);
        }
        auto context = (flags_ & kPrivate)
                ? CefRequestContext::CreateContext(CefRequestContextSettings(), nullptr)
                : CefRequestContext::GetGlobalContext();
        return context && CefBrowserHost::CreateBrowserSync(info, this, "about:blank", settings, extra, context);
    }

    void configureTarget() {
        // Configure the initial empty document after its renderer is ready.
        // Sending emulation commands in OnAfterCreated can lose the reply.
        auto host = browser_->GetHost();
        agent_id_ = 0;
        worlds_.start(host, command_id_);
        if (measureStorage()) host->ExecuteDevToolsMethod(++command_id_, "DOMStorage.enable", nullptr);
        // Keep page settings local to this target. Profile preferences affect
        // every open tab, including pages owned by unrelated SDKs in the APK.
        auto prefs = CefParseJSON(preferences_, JSON_PARSER_RFC);
        if (prefs && prefs->GetType() == VTYPE_DICTIONARY) {
            auto sizes = CefDictionaryValue::Create();
            sizes->SetInt("standard", prefs->GetDictionary()->GetInt("defaultSize"));
            sizes->SetInt("fixed", prefs->GetDictionary()->GetInt("fixedSize"));
            auto params = CefDictionaryValue::Create();
            params->SetDictionary("fontSizes", sizes);
            host->ExecuteDevToolsMethod(++command_id_, "Page.setFontSizes", params);
        }
        if (!user_agent_.empty()) {
            auto params = CefDictionaryValue::Create();
            params->SetString("userAgent", user_agent_);
            agent_id_ = ++command_id_;
            if (!host->ExecuteDevToolsMethod(agent_id_, "Emulation.setUserAgentOverride", params))
                agent_id_ = 0;
        }
        drainCommands();
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        browser_ = browser;
        auto host = browser->GetHost();
        registration_ = host->AddDevToolsMessageObserver(this);
        if (flags_ & kManagement) host->WasHidden(true);
        reader_ = std::thread([this] {
            std::string packet;
            while (wire::read(fd_, packet)) {
                if (packet[0] == 'r' && packet.size() >= 5) {
                    int id = wire::number(packet, 1);
                    CefPostTask(TID_IO, base::BindOnce(&Browser::finishResource, CefRefPtr<Browser>(this),
                                                       id, std::move(packet)));
                    continue;
                }
                if (packet[0] == 'q' && packet.size() == 9) {
                    decisions_.reply(wire::number(packet, 1), wire::number(packet, 5) != 0);
                    continue;
                }
                if (!CefPostTask(TID_UI, base::BindOnce(&Browser::command, CefRefPtr<Browser>(this),
                                                        std::move(packet)))) break;
            }
            decisions_.stop();
            CefPostTask(TID_UI, base::BindOnce(&Browser::close, CefRefPtr<Browser>(this)));
        });
    }

    bool OnProcessMessageReceived(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                                  CefProcessId source, CefRefPtr<CefProcessMessage> message) override {
        if (source != PID_RENDERER) return false;
        if (message->GetName() == "artlet.message") {
            if (!(flags_ & kScript) || !frame->IsValid()) return true;
            auto args = message->GetArgumentList();
            auto data = args->GetString(1).ToString();
            if (data.empty()) return true;
            if (data.front() == '+') data.front() = frame->IsMain() ? 'M' : 'F';
            else if (data.front() != ':' && data != "-") return true;
            auto packet = "Y" + frame->GetIdentifier().ToString() + '\0'
                    + args->GetString(0).ToString() + '\0' + data;
            if (args->GetSize() >= 3) {
                packet.push_back('\0');
                auto body = args->GetType(2) == VTYPE_BINARY ? args->GetBinary(2) : nullptr;
                if (body) packet.append(static_cast<const char*>(body->GetRawData()), body->GetSize());
            }
            out_.post(std::move(packet));
            return true;
        }
        if (message->GetName() == "artlet.loaded") {
            if (frame->IsMain()) finishPage(message->GetArgumentList()->GetInt(0));
            return true;
        }
        if (message->GetName() == "artlet.focus") {
            out_.post("f" + message->GetArgumentList()->GetString(0).ToString());
            return true;
        }
        if (!frame->IsMain()) return false;
        if (message->GetName() == "artlet.images") {
            std::string result("n");
            wire::append(result, message->GetArgumentList()->GetInt(0));
            result += static_cast<char>(message->GetArgumentList()->GetBool(1));
            out_.post(std::move(result));
            return true;
        }
        if (message->GetName() != "artlet.result") return false;
        auto args = message->GetArgumentList();
        std::string reply("J");
        wire::append(reply, args->GetInt(0));
        auto json = args->GetString(1).ToString();
        reply += json.size() <= 1024 * 1024 ? json : "null";
        snapshot(std::move(reply));
        return true;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override {
        registration_ = nullptr;
        browser_ = nullptr;
        out_.stop();
        if (reader_.joinable()) reader_.join();
        closed_(this);
    }

    void shutdown() { close(); }

    void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
        rect = CefRect(0, 0, width_, height_);
    }

    bool GetScreenInfo(CefRefPtr<CefBrowser>, CefScreenInfo& info) override {
        info.device_scale_factor = scale_;
        info.rect = info.available_rect = CefRect(0, 0, width_, height_);
        return true;
    }

    bool OnAutoResize(CefRefPtr<CefBrowser>, const CefSize& size) override {
        std::string message("M");
        wire::append(message, size.height);
        out_.post(std::move(message));
        return true;
    }

    void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&,
                 const void* buffer, int w, int h) override {
        if (type != PET_VIEW || w <= 0 || h <= 0) return;
        // Coalesce relayouts from images, scripts and resizing.
        if (!layout_pending_) {
            layout_pending_ = true;
            CefPostDelayedTask(TID_UI, base::BindOnce(&Browser::delayedLayout,
                               CefRefPtr<Browser>(this)), 200);
        }
        size_t bytes = static_cast<size_t>(w) * h * 4;
        if (bytes > wire::kMaxPacket - 13) return;
        std::string frame("F");
        frame.reserve(13 + bytes);
        wire::append(frame, w);
        wire::append(frame, h);
        wire::append(frame, paint_revision_);
        frame.append(static_cast<const char*>(buffer), bytes);
        out_.post(std::move(frame));
    }

    void OnFindResult(CefRefPtr<CefBrowser>, int, int count, const CefRect&, int ordinal,
                      bool done) override {
        std::string result("s");
        wire::append(result, count);
        wire::append(result, ordinal);
        result += static_cast<char>(done);
        out_.post(std::move(result));
    }

    // Use Chromium's entry IDs for arbitrary offsets, including same-document
    // history. These fixed in-process commands require no debugging port.
    void refreshHistory() {
        if (!browser_) return;
        // Chromium can deliver the result before ExecuteDevToolsMethod returns.
        history_id_ = ++command_id_;
        browser_->GetHost()->ExecuteDevToolsMethod(history_id_, "Page.getNavigationHistory", nullptr);
    }

    void delayedLayout() {
        layout_pending_ = false;
        refreshLayout();
    }

    void refreshLayout() {
        if (!browser_) return;
        layout_id_ = ++command_id_;
        browser_->GetHost()->ExecuteDevToolsMethod(layout_id_, "Page.getLayoutMetrics", nullptr);
    }

    void OnScrollOffsetChanged(CefRefPtr<CefBrowser>, double, double) override {
        refreshLayout();
    }

    bool measureStorage() const { return (flags_ & kDomStorage) && !(flags_ & (kPrivate | kManagement)); }

    void updateUsage() {
        pending_usage_ = false;
        if (browser_) local_.request(browser_, command_id_, browser_->GetMainFrame()->GetURL().ToString());
    }

    void frameTargetChanged(std::string message) {
        if (!browser_ || closing_) return;
        worlds_.receive(browser_->GetHost(), command_id_, message.data(), message.size());
        drainCommands();
    }

    bool OnDevToolsMessage(CefRefPtr<CefBrowser> browser, const void* data, size_t size) override {
        if (!browser_ || closing_) return false;
        std::string_view raw(static_cast<const char*>(data), size);
        // Resuming a child reentrantly from its attach notification can
        // leave it paused. Queue both events so short-lived frames cannot
        // detach before their queued attach has been processed.
        if (raw.starts_with(R"({"method":"Target.attachedToTarget")") ||
                raw.starts_with(R"({"method":"Target.detachedFromTarget")")) {
            CefPostTask(TID_UI, base::BindOnce(&Browser::frameTargetChanged,
                        CefRefPtr<Browser>(this), std::string(raw)));
            return true;
        }
        if (!worlds_.receive(browser->GetHost(), command_id_, data, size)) return false;
        if (!worlds_.busy() && !deferred_.empty())
            CefPostTask(TID_UI, base::BindOnce(&Browser::drainCommands, CefRefPtr<Browser>(this)));
        return true;
    }

    void OnDevToolsEvent(CefRefPtr<CefBrowser>, const CefString& name, const void*, size_t) override {
        if (!closing_ && !pending_usage_ && measureStorage() && name.ToString().starts_with("DOMStorage.domStorage")) {
            pending_usage_ = true;
            CefPostDelayedTask(TID_UI, base::BindOnce(&Browser::updateUsage, CefRefPtr<Browser>(this)), 100);
        }
    }

    void OnDevToolsMethodResult(CefRefPtr<CefBrowser>, int id, bool ok,
                                const void* buffer, size_t length) override {
        if (agent_id_ > 0 && id == agent_id_) {
            agent_id_ = 0;
            drainCommands();
            return;
        }
        if (local_.received(id, ok, buffer, length)) {
            if (closing_ && !local_.pending()) {
                CefPostTask(TID_UI, base::BindOnce(&Browser::finishClose, CefRefPtr<Browser>(this)));
            }
            return;
        }
        if (storage_.received(id, ok, buffer, length)) {
            CefPostTask(TID_UI, base::BindOnce(&Browser::pumpStorage, CefRefPtr<Browser>(this)));
            return;
        }
        if (ok && id == layout_id_ && length < 65536) {
            std::string message(static_cast<const char*>(buffer), length);
            if (message != last_layout_) {
                last_layout_ = message;
                out_.post("l" + message);
            }
        }
        if (ok && id == history_id_ && length < 4 * 1024 * 1024)
            out_.post("h" + std::string(static_cast<const char*>(buffer), length));
    }

    void OnLoadingStateChange(CefRefPtr<CefBrowser>, bool loading, bool back, bool forward) override {
        if (agent_id_ < 0) return;
        if (!loading) refreshHistory();
        out_.post({'H', static_cast<char>(back), static_cast<char>(forward)});
    }

    void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, TransitionType transition) override {
        if (!(flags_ & (kPrivate | kManagement))) catalog_.observe(frame->GetURL().ToString());
        if (!frame->IsMain() || frame->GetURL() == "about:blank") return;
        pending_page_.clear();
        failed_ = false;
        // CEF groups page zoom by host. Android keeps it on the view.
        if (browser_ && browser_->GetHost()->GetZoomLevel() != zoom_level_)
            browser_->GetHost()->SetZoomLevel(zoom_level_);
        out_.post("S" + frame->GetURL().ToString());
        out_.post({'u', static_cast<char>((transition & TT_SOURCE_MASK) == TT_RELOAD)});
    }

    void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int) override {
        if (frame->IsMain() && agent_id_ < 0) {
            configureTarget();
            return;
        }
        if (measureStorage() && browser_)
            local_.request(browser_, command_id_, frame->GetURL().ToString());
        if (frame->IsMain() && !failed_ && frame->GetURL() != "about:blank") {
            refreshHistory();
            refreshLayout();
            pending_page_ = "E" + frame->GetURL().ToString();
            if (!(flags_ & kScript)) {
                finishPage(page_id_);
                return;
            }
            // CEF can signal OnLoadEnd before the renderer's context-created
            // IPC arrives. Order onPageFinished after the document route, so
            // a client may post a port immediately inside the callback.
            auto barrier = CefProcessMessage::Create("artlet.loaded");
            barrier->GetArgumentList()->SetInt(0, ++page_id_);
            frame->SendProcessMessage(PID_RENDERER, barrier);
            CefPostDelayedTask(TID_UI, base::BindOnce(&Browser::finishPage, CefRefPtr<Browser>(this),
                               page_id_), 1000);
        }
    }

    void finishPage(int id) {
        if (!browser_ || id != page_id_ || pending_page_.empty()) return;
        std::string event;
        event.swap(pending_page_);
        snapshot(std::move(event));
    }

    void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode code,
                     const CefString&, const CefString& failed_url) override {
        if (!frame->IsMain() || code == ERR_ABORTED) return;
        failed_ = true;
        auto info = main_request_ && main_request_->GetString("url") == failed_url
                ? main_request_ : navigation::details(failed_url, true);
        info->SetInt("error", code);
        out_.post("X" + navigation::encode(info));
    }

    void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus status, int,
                                   const CefString&) override {
        out_.post({'!', static_cast<char>(status == TS_PROCESS_CRASHED)});
        close();
    }

    void OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                         const CefString& url) override {
        if (frame->IsMain() && url != "about:blank") out_.post("U" + url.ToString());
    }

    void OnTitleChange(CefRefPtr<CefBrowser>, const CefString& title) override {
        if (agent_id_ < 0) return;
        out_.post("T" + title.ToString());
        refreshHistory();
    }

    void OnLoadingProgressChange(CefRefPtr<CefBrowser>, double progress) override {
        if (agent_id_ < 0) return;
        out_.post({'P', static_cast<char>(std::round(progress * 100))});
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t level, const CefString& text,
                          const CefString& source, int line) override {
        if ((resource_options_.load() & resources::kChromeClient) && text.length() + source.length() <= 65536) {
            auto event = CefDictionaryValue::Create();
            event->SetString("event", "console");
            event->SetString("message", text);
            event->SetString("url", source);
            event->SetInt("level", level);
            event->SetInt("line", line);
            out_.post("d" + navigation::encode(event));
        }
        return true;
    }

    bool overrideNavigation(navigation::Fields info) {
        return decisions_.cancel(info, [this](std::string packet) { out_.post(std::move(packet)); });
    }

    bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                        bool gesture, bool redirect) override {
        auto url = request->GetURL().ToString();
        bool main = frame->IsMain();
        bool direct = main && !redirect && !gesture && !explicit_url_.empty()
                && explicit_url_ == navigation::canonical(url);
        if (main) explicit_url_.clear();
        int options = resource_options_.load();
        bool intercept = (options & resources::kIntercept) != 0;
        bool allow_file_from_file = (options & resources::kAllowFileFromFile) != 0;
        bool allowed = web_url(url) || url.starts_with("data:") || url == "about:blank"
                || (url.starts_with(assets::prefix) && (main || allow_file_from_file))
                || (file_url(url) && (document_.matches(request) || (intercept && (main || allow_file_from_file))));
        auto info = navigation::details(url, main, gesture, redirect, request);
        info->SetBool("internal", allowed);
        int transition = request->GetTransitionType();
        bool history = (transition & TT_FORWARD_BACK_FLAG) || (transition & TT_SOURCE_MASK) == TT_RELOAD;
        if (!direct && !history && request->GetMethod() != "POST" && url != "about:blank"
                && (main || !allowed || gesture || redirect)) {
            if (overrideNavigation(info)) return true;
        }
        if (!allowed) return true;
        if (main) {
            if (!direct && url != "about:blank")
                out_.post(redirect ? "o" : "o" + url);
            main_request_ = info;
        }
        return false;
    }

    // Unknown schemes may reach the protocol hook instead of OnBeforeBrowse.
    // Always keep OS handlers disabled, including when Android declines.
    void OnProtocolExecution(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                             CefRefPtr<CefRequest> request, bool& allow_os_execution) override {
        allow_os_execution = false;
        if (request->GetResourceType() != RT_MAIN_FRAME && request->GetResourceType() != RT_SUB_FRAME)
            return;
        auto info = navigation::details(request->GetURL(), frame && frame->IsMain(), false, false, request);
        out_.post("Q" + navigation::encode(info));
    }

    ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                     CefRefPtr<CefRequest> request, CefRefPtr<CefCallback> callback) override {
        const uint64_t key = request->GetIdentifier();
        if (blocked_file_requests_.erase(key)) return RV_CANCEL;
        const auto url = request->GetURL().ToString();
        if (!interceptable_url(url) || document_.matches(request)) return RV_CONTINUE;
        int options = resource_options_.load();
        // Match Android WebView: packaged APK assets bypass shouldInterceptRequest
        // while still emitting onLoadResource notifications when requested.
        if (url.starts_with(assets::prefix)) {
            if ((options & resources::kNotifyLoad) && !interceptions_.isRedirect(key)) {
                auto info = navigation::details(request->GetURL(),
                        request->GetResourceType() == RT_MAIN_FRAME, false, false, request);
                out_.post("R" + navigation::encode(info));
            }
            return RV_CONTINUE;
        }
        const bool is_web = web_url(url);
        if (is_web) main_load_.apply(request);
        if (is_web) {
            if ((options & resources::kBlockImages) && request->GetResourceType() == RT_IMAGE) return RV_CANCEL;
            if (options & resources::kNoCache) {
                request->SetFlags((request->GetFlags() & ~UR_FLAG_ONLY_FROM_CACHE)
                                  | UR_FLAG_SKIP_CACHE | UR_FLAG_DISABLE_CACHE);
            } else if (options & resources::kCacheOnly) {
                request->SetFlags((request->GetFlags() & ~(UR_FLAG_SKIP_CACHE | UR_FLAG_DISABLE_CACHE))
                                  | UR_FLAG_ONLY_FROM_CACHE);
            }
        }
        if (!(options & (resources::kIntercept | resources::kNotifyLoad))
                || interceptions_.isRedirect(key)) return RV_CONTINUE;
        auto info = navigation::details(request->GetURL(), request->GetResourceType() == RT_MAIN_FRAME,
                                        false, false, request);
        int id = 0;
        if (options & resources::kIntercept) {
            id = interceptions_.begin(key, callback);
            if (!id) return RV_CANCEL;
            info->SetInt("id", id);
            CefPostDelayedTask(TID_IO, base::BindOnce(&Browser::finishResource,
                    CefRefPtr<Browser>(this), id, std::string()), 10000);
        }
        out_.post("R" + navigation::encode(info));
        return id ? RV_CONTINUE_ASYNC : RV_CONTINUE;
    }

    void finishResource(int id, std::string packet) { interceptions_.finish(id, packet); }

    void OnResourceRedirect(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                            CefRefPtr<CefResponse>, CefString&) override {
        interceptions_.redirected(request->GetIdentifier());
    }

    void OnResourceLoadComplete(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response,
                                URLRequestStatus status, int64_t) override {
        const uint64_t key = request->GetIdentifier();
        blocked_file_requests_.erase(key);
        main_load_.completed(key);
        interceptions_.completed(key);
        // Main-frame network errors come from OnLoadError. HTTP failures,
        // including those on subresources, are valid HTTP responses.
        if (status == UR_CANCELED || !response || response->GetError() == ERR_ABORTED) return;
        bool main = request->GetResourceType() == RT_MAIN_FRAME;
        int code = response->GetStatus();
        bool http = code >= 400 && code <= 599 && web_url(request->GetURL().ToString());
        if (!http && (main || (status == UR_SUCCESS && response->GetError() == ERR_NONE))) return;
        auto info = navigation::details(request->GetURL(), main, false,
                (request->GetTransitionType() & TT_IS_REDIRECT_MASK) != 0, request);
        if (http) {
            info->SetInt("status", code);
            info->SetString("reason", response->GetStatusText());
            info->SetString("mime", response->GetMimeType());
            info->SetString("charset", response->GetCharset());
            CefResponse::HeaderMap list;
            response->GetHeaderMap(list);
            info->SetDictionary("responseHeaders", navigation::headers(list));
        } else {
            info->SetInt("error", response->GetError());
        }
        out_.post("X" + navigation::encode(info));
    }

    CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
            CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
            bool is_navigation, bool, const CefString& request_initiator,
            bool& disable_default_handling) override {
        // This callback runs on the IO thread, including for subresources.
        const auto url = request->GetURL().ToString();
        if (url.starts_with("file:") || (!online_ && web_url(url))) {
            disable_default_handling = true;
        }
        if (url.starts_with("file:") && !is_navigation) {
            const auto init = request_initiator.ToString();
            const bool allow_file_from_file = (resource_options_.load() & resources::kAllowFileFromFile) != 0;
            if (!init.empty() && init != "null" && !init.starts_with("file:")) {
                blocked_file_requests_.insert(request->GetIdentifier());
            } else if (!allow_file_from_file) {
                const auto type = request->GetResourceType();
                const bool cors_or_data = type == RT_XHR || type == RT_WORKER
                        || type == RT_SHARED_WORKER || type == RT_SERVICE_WORKER
                        || type == RT_PREFETCH || type == RT_PING || type == RT_CSP_REPORT
                        || !request->GetHeaderByName("Origin").empty()
                        || request->GetHeaderByName("Sec-Fetch-Mode") == "cors";
                if (cors_or_data) blocked_file_requests_.insert(request->GetIdentifier());
            }
        }
        return this;
    }

    CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                     CefRefPtr<CefRequest> request) override {
        if (auto document = document_.take(request)) return document;
        if (!apk_.empty() && request->GetURL().ToString().starts_with(assets::prefix))
            return new assets::Resource(apk_);
        if (auto response = interceptions_.take(request->GetIdentifier())) return response;
        return nullptr;
    }

    CefRefPtr<CefCookieAccessFilter> GetCookieAccessFilter(CefRefPtr<CefBrowser>,
            CefRefPtr<CefFrame>, CefRefPtr<CefRequest>) override { return this; }

    bool CanSendCookie(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                       const CefCookie&) override { return allowCookies(request); }
    bool CanSaveCookie(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                       CefRefPtr<CefResponse>, const CefCookie&) override { return allowCookies(request); }

    // Never pop up native browser windows or grant access to host files.
    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString& target,
                       const CefString&, WindowOpenDisposition, bool gesture, const CefPopupFeatures&,
                       CefWindowInfo&, CefRefPtr<CefClient>&, CefBrowserSettings&,
                       CefRefPtr<CefDictionaryValue>&, bool*) override {
        // Android WebViews without multi-window support open target=_blank here.
        if (gesture && !overrideNavigation(navigation::details(target, true, true))
                && web_url(target.ToString())) {
            CefPostTask(TID_UI, base::BindOnce(&Browser::command, CefRefPtr<Browser>(this),
                                               "L" + target.ToString()));
        }
        return true;
    }

    bool CanDownload(CefRefPtr<CefBrowser>, const CefString& url, const CefString&) override {
        return (resource_options_.load() & resources::kDownload) && web_url(url.ToString());
    }

    bool OnBeforeDownload(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                          const CefString&, CefRefPtr<CefBeforeDownloadCallback>) override {
        if (resource_options_.load() & resources::kDownload) {
            auto event = CefDictionaryValue::Create();
            event->SetString("event", "download");
            event->SetString("url", item->GetURL());
            event->SetString("disposition", item->GetContentDisposition());
            event->SetString("mime", item->GetMimeType());
            event->SetString("size", std::to_string(item->GetTotalBytes()));
            out_.post("d" + navigation::encode(event));
        }
        // The app gets the notification. The Alloy host never writes a download.
        return false;
    }

    bool OnFileDialog(CefRefPtr<CefBrowser>, FileDialogMode, const CefString&, const CefString&,
                      const std::vector<CefString>&, const std::vector<CefString>&,
                      const std::vector<CefString>&, CefRefPtr<CefFileDialogCallback> cb) override {
        cb->Cancel();
        return true;
    }

    bool OnJSDialog(CefRefPtr<CefBrowser>, const CefString& origin, JSDialogType type,
                    const CefString& message, const CefString& input,
                    CefRefPtr<CefJSDialogCallback> callback, bool& suppress) override {
        if (key_.empty() || message != key_) {
            if (dialog(type, origin, message, input, callback)) return true;
            suppress = true;
            return false;
        }
        if (type != JSDIALOGTYPE_PROMPT || input.length() > bridge::kLimit || pending_) {
            suppress = true;
            return false;
        }
        pending_ = callback;
        std::string request("B");
        wire::append(request, ++call_id_);
        request += input.ToString();
        out_.post(std::move(request));
        CefPostDelayedTask(TID_UI, base::BindOnce(&Browser::reply, CefRefPtr<Browser>(this),
                                                  call_id_, std::string()), 3000);
        return true;
    }

    bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser> browser, const CefString& message,
                              bool, CefRefPtr<CefJSDialogCallback> callback) override {
        if (!dialog(3, browser->GetMainFrame()->GetURL(), message, "", callback))
            callback->Continue(true, "");
        return true;
    }

    void OnResetDialogState(CefRefPtr<CefBrowser>) override {
        pending_ = nullptr;
        js_dialog_ = nullptr;
    }

private:
    bool dialog(int type, const CefString& origin, const CefString& message,
                const CefString& input, CefRefPtr<CefJSDialogCallback> callback) {
        if (!(resource_options_.load() & resources::kChromeClient) || js_dialog_ ||
                message.length() + input.length() > bridge::kLimit) return false;
        auto event = CefDictionaryValue::Create();
        event->SetString("event", "dialog");
        event->SetInt("id", ++dialog_id_);
        event->SetInt("type", type);
        event->SetString("url", origin);
        event->SetString("message", message);
        event->SetString("default", input);
        js_dialog_ = callback;
        out_.post("d" + navigation::encode(event));
        CefPostDelayedTask(TID_UI, base::BindOnce(&Browser::dialogReply, CefRefPtr<Browser>(this),
                                                  dialog_id_, false, std::string()), 60000);
        return true;
    }

    void dialogReply(int id, bool ok, const std::string& value) {
        if (!js_dialog_ || id != dialog_id_) return;
        auto callback = std::move(js_dialog_);
        callback->Continue(ok, value);
    }

    void reply(int id, const std::string& value) {
        if (!pending_ || id != call_id_) return;
        CefRefPtr<CefJSDialogCallback> callback = pending_;
        pending_ = nullptr;
        callback->Continue(!value.empty() && value.size() <= bridge::kLimit, value);
    }

    bool allowCookies(CefRefPtr<CefRequest> request) const {
        int flags = cookie_policy_.load();
        if (!(flags & 1)) return false;
        if ((flags & 2) || request->GetResourceType() == RT_MAIN_FRAME) return true;
        CefURLParts first, target;
        return CefParseURL(request->GetFirstPartyForCookies(), first)
                && CefParseURL(request->GetURL(), target)
                && CefString(&first.host) == CefString(&target.host);
    }

    void applyCookies(const std::string& packet) {
        if (packet.size() < 13) return;
        bool initial = !cookie_revision_;
        cookie_revision_ = wire::number(packet, 1);
        int policy = wire::number(packet, 5);
        if (((cookie_policy_.exchange(policy) ^ policy) & 1) || initial) {
            browser_->GetHost()->GetRequestContext()->SetContentSetting("", "",
                    CEF_CONTENT_SETTING_TYPE_COOKIES, (policy & 1)
                    ? CEF_CONTENT_SETTING_VALUE_DEFAULT : CEF_CONTENT_SETTING_VALUE_BLOCK);
        }
        auto parsed = CefParseJSON(packet.substr(13), JSON_PARSER_RFC);
        if (!parsed || parsed->GetType() != VTYPE_LIST) return;
        auto changes = parsed->GetList();
        auto manager = browser_->GetHost()->GetRequestContext()->GetCookieManager(nullptr);
        auto done = [self = CefRefPtr<Browser>(this)] { self->cookieWritten(); };
        if (wire::number(packet, 9) != 0
                && manager->DeleteCookies("", "", new cookies::Written(done))) ++writes_;
        for (size_t i = 0; i < changes->GetSize(); ++i) {
            if (cookies::write(manager, changes->GetList(i), done)) ++writes_;
        }
    }

    void cookieWritten() {
        --writes_;
        drainCommands();
    }

    void drainCommands() {
        while (browser_ && !writes_ && !agent_id_ && !worlds_.busy() && !deferred_.empty()) {
            auto packet = std::move(deferred_.front());
            deferred_.pop_front();
            execute(std::move(packet));
        }
    }

    void snapshot(std::string event) {
        if (!cookie_revision_ || !(cookie_policy_ & 1) || writes_) {
            if (!event.empty()) out_.post(std::move(event));
            return;
        }
        auto callback = base::BindOnce(&Browser::snapshotDone, CefRefPtr<Browser>(this),
                                       cookie_revision_, std::move(event));
        CefRefPtr<cookies::Snapshot> visitor = new cookies::Snapshot(std::move(callback));
        if (!browser_->GetHost()->GetRequestContext()->GetCookieManager(nullptr)->VisitAllCookies(visitor)) visitor->cancel();
    }

    void snapshotDone(int revision, std::string event, std::string json) {
        if (!browser_) return;
        if (!json.empty() && revision == cookie_revision_ && json != last_cookies_) {
            std::string packet("K");
            wire::append(packet, revision);
            packet += json;
            last_cookies_ = std::move(json);
            out_.post(std::move(packet));
        }
        if (!event.empty()) out_.post(std::move(event));
    }

    void pumpStorage() {
        if (!browser_) return;
        storage_.pump(browser_->GetHost(), command_id_, [this](std::string reply) {
            out_.post(std::move(reply));
        });
        if (closing_ && storage_.empty()) finishClose();
    }

    void close() {
        if (closing_) return;
        closing_ = true;
        if (browser_ && measureStorage() && !agent_id_) {
            // A WebView may be destroyed by the very first title callback,
            // before its DOM events have reached the browser process.
            updateUsage();
            if (local_.pending()) {
                CefPostDelayedTask(TID_UI, base::BindOnce(&Browser::finishClose, CefRefPtr<Browser>(this)), 500);
                return;
            }
        }
        if (storage_.empty()) finishClose();
    }

    void finishClose() {
        if (browser_ && !close_requested_) {
            close_requested_ = true;
            browser_->GetHost()->CloseBrowser(true);
        }
    }

    void command(std::string data) {
        if (!browser_) return;
        char op = data[0];
        // The renderer must have acknowledged its own User-Agent before the
        // first navigation. Cookie writes are also ordered before page access.
        // A new task can arrive between a DevTools reply and drainCommands.
        // Never let it overtake changes already waiting in the queue.
        if ((agent_id_ || writes_ || worlds_.busy() || !deferred_.empty()) && op != 'b' && op != 'j') {
            if (data.starts_with("Y!") && !deferred_.empty() && deferred_.back().starts_with("Y!"))
                deferred_.back() = std::move(data);
            else if (deferred_.size() < 128) deferred_.push_back(std::move(data));
            else close();
            return;
        }
        execute(std::move(data));
    }

    void execute(std::string data) {
        auto host = browser_->GetHost();
        char op = data[0];
        switch (op) {
            case 'w':
                if (flags_ & kManagement) {
                    storage_.add(data);
                    pumpStorage();
                }
                break;
            case 'K':
                last_cookies_.clear();
                applyCookies(data);
                break;
            case 'p': snapshot({}); break;
            case 'P': {
                resources::Packet packet;
                if (!packet.parse(data, 1)) break;
                auto url = packet.fields->GetString("url").ToString();
                explicit_url_ = navigation::canonical(url);
                if (explicit_url_.empty() || !web_url(url)) break;
                document_.set();
                main_load_.set(explicit_url_, std::move(packet));
                browser_->GetMainFrame()->LoadURL(url);
                break;
            }
            case 'D':
            case 'L': {
                main_load_.set();
                auto sep = op == 'D' ? data.find('\0', 1) : std::string::npos;
                auto url = data.substr(1, sep - 1);
                bool intercept_file = file_url(url)
                        && (op == 'D' || (resource_options_.load() & resources::kIntercept));
                if (!web_url(url) && !url.starts_with("data:") && url != "about:blank"
                        && !url.starts_with(assets::prefix) && !intercept_file) break;
                explicit_url_ = navigation::canonical(url);
                document_.set();
                if (op == 'D') {
                    if ((!web_url(url) && !file_url(url)) || explicit_url_.empty()
                            || sep == std::string::npos) break;
                    auto body = data.find('\0', sep + 1);
                    if (body == std::string::npos) break;
                    document_.set(explicit_url_, new navigation::Document(
                            data.substr(sep + 1, body - sep - 1), data.substr(body + 1)));
                }
                browser_->GetMainFrame()->LoadURL(url);
                break;
            }
            case 'j':
                if (data.size() >= 9) dialogReply(wire::number(data, 1), wire::number(data, 5) != 0,
                                                  data.substr(9));
                break;
            case 'b':
                if (data.size() >= 5) reply(wire::number(data, 1), data.substr(5));
                break;
            case 'n': {
                auto message = CefProcessMessage::Create("artlet.images");
                message->GetArgumentList()->SetInt(0, wire::number(data, 1));
                browser_->GetMainFrame()->SendProcessMessage(PID_RENDERER, message);
                break;
            }
            case 'Y': {
                if (!(flags_ & kScript) || data.size() < 2) break;
                if (data[1] == '!') {
                    worlds_.replace(host, command_id_, data.substr(2));
                    break;
                }
                auto first = data.find('\0', 1);
                if (first == std::string::npos) break;
                auto second = data.find('\0', first + 1);
                if (second == std::string::npos) break;
                auto frame = browser_->GetFrameByIdentifier(data.substr(1, first - 1));
                if (!frame || !frame->IsValid()) break;
                auto message = CefProcessMessage::Create("artlet.message");
                message->GetArgumentList()->SetString(0, data.substr(first + 1, second - first - 1));
                auto end = data.find('\0', second + 1);
                if (end == std::string::npos) break;
                auto args = message->GetArgumentList();
                args->SetString(1, data.substr(second + 1, end - second - 1));
                if (data.size() > end + 1)
                    args->SetBinary(2, CefBinaryValue::Create(data.data() + end + 1, data.size() - end - 1));
                else args->SetNull(2);
                frame->SendProcessMessage(PID_RENDERER, message);
                break;
            }
            case 'J': {
                if (data.size() < 5 || !(flags_ & kScript)) break;
                auto message = CefProcessMessage::Create("artlet.eval");
                message->GetArgumentList()->SetInt(0, wire::number(data, 1));
                message->GetArgumentList()->SetString(1, data.substr(5));
                browser_->GetMainFrame()->SendProcessMessage(PID_RENDERER, message);
                break;
            }
            case 'M': {
                int w = std::clamp(int(std::ceil(wire::number(data, 1) / scale_)), 1, 8192);
                int h = std::clamp(int(std::ceil(wire::number(data, 5) / scale_)), 0, 8192);
                host->SetAutoResizeEnabled(h > 0, {w, 1}, {w, std::max(h, 1)});
                break;
            }
            case 'R':
                width_ = std::clamp(int(std::ceil(wire::number(data, 1) / scale_)), 1, 8192);
                height_ = std::clamp(int(std::ceil(wire::number(data, 5) / scale_)), 1, 8192);
                host->NotifyScreenInfoChanged();
                host->WasResized();
                break;
            case 'i': host->ImeCommitText(data.substr(1), CefRange::InvalidRange(), 0); break;
            case 'm': input::compose(host, data.substr(1)); break;
            case 'e': host->ImeFinishComposingText(false); break;
            case 'k': input::key(host, data); break;
            case 'a': browser_->GetFocusedFrame()->SelectAll(); break;
            case 'T': {
                CefTouchEvent event;
                event.id = 0;
                event.pointer_type = CEF_POINTER_TYPE_TOUCH;
                event.x = wire::number(data, 5) / scale_;
                event.y = wire::number(data, 9) / scale_;
                switch (wire::number(data, 1)) {
                    case 0: event.type = CEF_TET_PRESSED; host->SetFocus(true); break;
                    case 1: event.type = CEF_TET_RELEASED; break;
                    case 2: event.type = CEF_TET_MOVED; break;
                    case 3: event.type = CEF_TET_CANCELLED; break;
                    default: return;
                }
                host->SendTouchEvent(event);
                break;
            }
            case 'C':
            case 'W': {
                CefMouseEvent event;
                event.x = int(wire::number(data, 1) / scale_);
                event.y = int(wire::number(data, 5) / scale_);
                host->SetFocus(true);
                if (op == 'C') {
                    host->SendMouseMoveEvent(event, false);
                    host->SendMouseClickEvent(event, MBT_LEFT, false, 1);
                    host->SendMouseClickEvent(event, MBT_LEFT, true, 1);
                } else {
                    host->SendMouseWheelEvent(event, int(wire::number(data, 9) / scale_),
                                              int(wire::number(data, 13) / scale_));
                }
                break;
            }
            case 's':
                if (data.size() <= 5) host->StopFinding(true);
                else {
                    host->SetFocus(true);
                    host->Find(data.substr(5), wire::number(data, 1) >= 0, false, wire::number(data, 1) != 0);
                }
                break;
            case 'z': {
                double factor = std::clamp(wire::number(data, 1) / 10000., .25, 5.);
                zoom_level_ = std::log(factor) / std::log(1.2);
                host->SetZoomLevel(zoom_level_);
                break;
            }
            case 'v':
                paint_revision_ = wire::number(data, 1);
                host->Invalidate(PET_VIEW);
                break;
            case 'g': {
                auto params = CefDictionaryValue::Create();
                params->SetInt("entryId", wire::number(data, 1));
                host->ExecuteDevToolsMethod(++command_id_, "Page.navigateToHistoryEntry", params);
                break;
            }
            case 'h':
                host->ExecuteDevToolsMethod(++command_id_, "Page.resetNavigationHistory", nullptr);
                refreshHistory();
                break;
            case 'c':
                host->GetRequestContext()->ClearHttpCache(new CacheCleared);
                break;
            case 'B': if (browser_->CanGoBack()) browser_->GoBack(); break;
            case 'N': if (browser_->CanGoForward()) browser_->GoForward(); break;
            case 'A': browser_->Reload(); break;
            case 'Z': browser_->StopLoad(); break;
            case 'V':
                online_ = wire::number(data, 5) != 0;
                resource_options_ = wire::number(data, 9);
                host->WasHidden(wire::number(data, 1) != 0);
                break;
        }
    }

    const int fd_;
    Output out_;
    sites::Catalog& catalog_;
    sites::Requests storage_;
    sites::LocalUsage local_;
    bool pending_usage_ = false;
    bool closing_ = false, close_requested_ = false;
    const std::function<void(Browser*)> closed_;
    const int flags_;
    const float scale_;
    int width_ = 360;
    int height_ = 640;
    std::string interfaces_ = "[]";
    CefRefPtr<CefRegistration> registration_;
    int history_id_ = 0, layout_id_ = 0, agent_id_ = -1, command_id_ = 0;
    bool layout_pending_ = false;
    std::string last_layout_;
    messaging::Worlds worlds_;
    int page_id_ = 0;
    std::string pending_page_;
    int paint_revision_ = 0;
    double zoom_level_ = 0;
    std::string apk_, preferences_, user_agent_;
    navigation::PendingDocument document_;
    resources::MainRequest main_load_;
    resources::Interceptions interceptions_;
    std::set<uint64_t> blocked_file_requests_;
    std::atomic<int> resource_options_{0};
    navigation::Decisions decisions_;
    navigation::Fields main_request_;
    std::string explicit_url_;
    std::string key_;
    CefRefPtr<CefJSDialogCallback> pending_;
    int call_id_ = 0, dialog_id_ = 0;
    CefRefPtr<CefJSDialogCallback> js_dialog_;
    std::atomic<int> cookie_policy_{1};
    int cookie_revision_ = 0;
    int writes_ = 0;
    std::string last_cookies_;
    std::deque<std::string> deferred_;
    std::atomic<bool> online_{true};
    bool failed_ = false;
    CefRefPtr<CefBrowser> browser_;
    std::thread reader_;
    IMPLEMENT_REFCOUNTING(Browser);
};
#include "profile.h"
}  // namespace

int RunBrowser(int argc, char** argv) {
    CefMainArgs args(argc, argv);
    int fd = fcntl(wire::kChildFd, F_DUPFD_CLOEXEC, 64);
    if (fd < 0) return 1;
    close(wire::kChildFd);
    std::string path;
    if (!wire::read(fd, path) || path.size() < 2) return 1;
    const unsigned char startup_flags = static_cast<unsigned char>(path.front());
    bool gesture = (startup_flags & 1u) != 0;
    bool mock_keychain = (startup_flags & 2u) != 0;
    path.erase(0, 1);
    int lock = lockProfile(path);
    if (lock < 0) {
        std::fputs("[Artlet][CEF] Profile unavailable or already active\n", stderr);
        return 1;
    }
    CefSettings settings;
    settings.windowless_rendering_enabled = true;
    settings.log_severity = LOGSEVERITY_DISABLE;
    CefString(&settings.root_cache_path) = path;
    CefString(&settings.cache_path) = path;
    CefRefPtr<Profile> app = new Profile(fd, lock, gesture, mock_keychain);
    bool initialized = CefInitialize(args, settings, app, nullptr);
    if (initialized) CefRunMessageLoop();
    app->stop();
    if (initialized) CefShutdown();
    app = nullptr;
    close(fd);
    close(lock);
    return initialized ? 0 : 1;
}

#if defined(OS_LINUX)
int main(int argc, char** argv) {
    // Chromium rekeys the Linux zygote's stack guard after fork. Keep the
    // browser's profile buffer and its lifetime out of the subprocess entry.
    int code = CefExecuteProcess(CefMainArgs(argc, argv), new Renderer(), nullptr);
    return code >= 0 ? code : RunBrowser(argc, argv);
}
#endif
