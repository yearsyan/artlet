#pragma once

// The host resolves the container path. New containers keep profiles under
// host/webview; older launchers pass .artlet-webview directly under the container.
int lockProfile(const std::filesystem::path& root) {
    if (!root.is_absolute() || root.filename().empty() || root != root.lexically_normal()) return -1;
    const auto parent = root.parent_path();
    const auto host = parent.parent_path();
    const bool legacy = parent.filename() == ".artlet-webview";
    auto ownedDir = [](const std::filesystem::path& path, mode_t forbidden) {
        struct stat st{};
        return !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) &&
                st.st_uid == geteuid() && !(st.st_mode & forbidden);
    };
    // Older containers created host and webview with mode 0755. Neither
    // ancestor may be writable by others. The profile itself stays private.
    if (!legacy && (parent.filename() != "webview" || host.filename() != "host" ||
                    !ownedDir(host, 0022)))
        return -1;
    for (const auto& path : {parent, root}) {
        if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return -1;
        if (!ownedDir(path, legacy || path == root ? 0077 : 0022)) return -1;
    }
    int fd = open(root.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        return -1;
    }
    return fd;
}

// One Chromium instance for this app's lifetime. Neither removing the last
// view nor reparenting it should tear down storage or race a second owner.
class Profile final : public CefApp, public CefBrowserProcessHandler {
public:
    Profile(int control, int directory, bool gesture, bool mock_keychain)
        : control_(control), gesture_(gesture), mock_keychain_(mock_keychain), catalog_(directory) {}
    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }

    void OnBeforeCommandLineProcessing(const CefString&, CefRefPtr<CefCommandLine> line) override {
        // This Chromium switch is process-wide, fixed by the first consumer.
        line->AppendSwitchWithValue("autoplay-policy", gesture_ ?
                "user-gesture-required" : "no-user-gesture-required");
        line->AppendSwitch("disable-gpu");
        line->AppendSwitch("disable-background-networking");
        line->AppendSwitch("disable-extensions");
        line->AppendSwitch("no-first-run");
        line->AppendSwitch("no-default-browser-check");
        line->AppendSwitch("disable-sync");
        line->AppendSwitch("disable-component-update");
        // CEF 156 removed per-browser file_access_from_file_urls from
        // CefBrowserSettings. Enable the process flag so views that opt into
        // WebSettings.setAllowFileAccessFromFileURLs(true) can load CORS-mode
        // virtual file:// scripts, while Browser enforces per-view isolation
        // (blocking file:// subframes and CORS/XHR/Worker file:// reads when
        // kAllowFileFromFile is false) and disables host filesystem reads on
        // every file: request via disable_default_handling=true.
        line->AppendSwitch("allow-file-access-from-files");
#if defined(OS_MAC)
        // Only enable Chromium's mock keychain when explicitly opted in for
        // headless or automated test runs so interactive macOS sessions keep
        // OS Keychain encryption intact.
        if (mock_keychain_) line->AppendSwitch("use-mock-keychain");
#endif
    }

    void OnContextInitialized() override {
        catalog_.restore();
        // Android CookieManager remains authoritative. Do not resurrect
        // Chromium's copy of a persistent cookie after logout or a crash.
        auto ready = [self = CefRefPtr<Profile>(this)] { self->listen(); };
        if (!CefCookieManager::GetGlobalManager(nullptr)->DeleteCookies("", "", new cookies::Written(ready)))
            CefQuitMessageLoop();
    }

    void stop() {
        shutdown(control_, SHUT_RDWR);
        if (reader_.joinable()) reader_.join();
    }

private:
    void listen() {
        reader_ = std::thread([this] {
            for (;;) {
                int fd = wire::endpoint(control_);
                if (fd < 0) break;
                std::string config;
                if (send(control_, "V", 1, MSG_NOSIGNAL) != 1 || !wire::read(fd, config)
                        || config.size() < 9 || config[0] != 'I'
                        || !CefPostTask(TID_UI, base::BindOnce(&Profile::openView,
                                CefRefPtr<Profile>(this), fd, std::move(config)))) {
                    close(fd);
                }
            }
            CefPostTask(TID_UI, base::BindOnce(&Profile::shutdownViews, CefRefPtr<Profile>(this)));
        });
    }

    void openView(int fd, std::string config) {
        CefRefPtr<Browser> view = new Browser(fd, config, catalog_, [this](Browser* closed) {
            views_.erase(closed);
            if (stopping_ && views_.empty()) finish();
        });
        views_[view.get()] = view;
        if (!view->start()) views_.erase(view.get());
    }

    void shutdownViews() {
        stopping_ = true;
        if (views_.empty()) {
            finish();
            return;
        }
        auto views = views_;
        for (auto& [key, view] : views) view->shutdown();
    }

    class Flushed final : public CefCompletionCallback {
    public:
        void OnComplete() override { CefQuitMessageLoop(); }
    private:
        IMPLEMENT_REFCOUNTING(Flushed);
    };

    void finish() {
        catalog_.save();
        auto manager = CefCookieManager::GetGlobalManager(nullptr);
        auto flush = [manager] {
            if (!manager->FlushStore(new Flushed)) CefQuitMessageLoop();
        };
        if (!manager->DeleteCookies("", "", new cookies::Written(flush))) flush();
    }

    const int control_;
    const bool gesture_;
    const bool mock_keychain_;
    sites::Catalog catalog_;
    std::thread reader_;
    std::map<Browser*, CefRefPtr<Browser>> views_;
    bool stopping_ = false;
    IMPLEMENT_REFCOUNTING(Profile);
};
