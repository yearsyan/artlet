# Optional WebView Engine (CEF Plugin)

`artlet-framework.jar` always provides the standard Android `WebView` API surface without requiring a browser SDK at build time. When real web rendering is needed, build and install the standalone [CEF plugin](../plugins/webview-cef) (supported on **Linux x86_64** and **macOS ARM64**), providing navigation and resource interception, form input, `@JavascriptInterface` JS bridges, encrypted persistent cookies, per-app site storage, and `WebMessagePort` / AndroidX WebKit messaging. Rebuild the framework JAR and plugin together when updating WebView internals.

---

## 1. Launch Modes

```bash
artlet --runtime-pack "$PACK" --data-dir "$DATA" --apk "$APK" --webview auto
artlet --runtime-pack "$PACK" --data-dir "$DATA" --apk "$APK" --webview none
artlet --runtime-pack "$PACK" --data-dir "$DATA" --apk "$APK" --webview cef --webview-plugins "$PLUGINS"
```

| Mode | Behavior |
| --- | --- |
| `auto` (default) | Scans the plugin directory in sorted order and loads the first compatible factory. |
| `none` | Skips plugin discovery and always uses `NullEngine`. |
| `<id>` (e.g., `cef`) | Looks up `webview-<id>` only; logs a diagnostic and falls back to `NullEngine` if unavailable. |

By default, Artlet searches `<exe_dir>/plugins/` first and then `<exe_dir>/../plugins/` relative to the `artlet` binary, overridable via `--webview-plugins` or `ARTLET_WEBVIEW_PLUGINS`. Plugins run inside the host ART process—only point `--webview-plugins` to trusted host binaries kept separate from `--data-dir` and download folders.

On Linux, `webview-cef` generates a temporary private Fontconfig file merging host fonts with the Runtime Pack's `fonts/` directory for Chromium and its subprocesses, cleaning it up on exit.

---

## 2. Installing or Building `webview-cef`

To install the prebuilt `webview-cef` plugin into `~/.local/share/artlet/plugins/webview-cef` (discovered automatically by `--webview auto` and `--webview cef`):

```bash
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash -s -- --webview-only
```

To build from source instead, download the matching [CEF Minimal Distribution](https://cef-builds.spotifycdn.com/index.html) (`linux64` or `macosarm64`, tested against `156.0.35+gee5e2fa+chromium-156.0.8078.149`) and point `CEF_ROOT` to the extracted directory containing `include/`, `libcef_dll/`, and `Release/`. Building requires a C++20 compiler, CMake 3.21+, Ninja, JDK 17+, and the Android SDK (`platforms` + `build-tools`).

```bash
export JAVA_HOME=/path/to/jdk
export ANDROID_SDK_ROOT=/path/to/android-sdk
export CEF_ROOT=/path/to/cef_binary_HOST_minimal
export PLUGINS="$HOME/artlet-dist/plugins"

bash plugins/webview-cef/build.sh "$PLUGINS" "$HOME/artlet-cef-build"
artlet --runtime-pack "$PACK" --data-dir "$DATA" --apk "$APK" \
  --webview cef --webview-plugins "$PLUGINS"
```

The build script stages `manifest.json`, the DEX adapter, the JNI IPC library, `ArtletWeb` helper binaries, Chromium resources, and CEF's `LICENSE.txt` / `CREDITS.html` into `$PLUGINS/webview-cef/`. On first WebView load, Artlet logs `[Artlet][WebView] Loaded webview-cef`. (Note: `--headless` disables Artlet's SDL3 window; Linux CEF runs still expect an X11/Wayland or `xvfb-run` display session.)

---

## 3. Capabilities & Behavior

### Process Model, Rendering & Navigation

- **Out-of-process browser**: Each APK process spawns at most one `ArtletWeb` browser host process on demand (which manages Chromium renderer/network/utility subprocesses with Chromium's default sandbox and TLS verification). Views communicate over inherited Unix `socketpair` endpoints with no listening TCP ports.
- **Offscreen software compositing**: Chromium renders offscreen BGRA frames drawn onto the Android `WebView` `Canvas` at device density. Single-pointer touch gestures, mouse wheel scrolling, page keys, back/forward history, and auto-resize popups are forwarded accurately. User-gesture new-window links open in the current view.
- **Assets & URL schemes**: Supports `http(s)://` (`GET`, custom main-frame request headers, `postUrl` up to 8 MiB), `loadData`, `loadDataWithBaseURL` (preserving both `http(s)://` and `file:///` base URLs in memory), `javascript:` URLs, `file:///android_asset/` (served strictly from the running APK's `assets/`, up to 16 MiB per entry, excluded from `shouldInterceptRequest` just like Android and never falling back to the host filesystem), and `WebViewClient.shouldInterceptRequest` for `http(s)://`, non-asset `file:///`, and custom-scheme subresources (all `file:` requests keep Chromium default file handling disabled so host files are never read when unintercepted; per-view `WebSettings.getAllowFileAccessFromFileURLs()` gates `file://` subframes and CORS/XHR/Worker `file://` subrequests). Custom URL scheme navigations remain delegated exclusively to `WebViewClient.shouldOverrideUrlLoading` (2-second synchronous decision timeout) and never launch host programs. On macOS, set `ARTLET_WEBVIEW_MOCK_KEYCHAIN=1` (or `ARTLET_HEADLESS=1`) in automated or headless dev runs to avoid blocking on a Keychain prompt for locally ad-hoc-signed builds.
- **Error reporting**: HTTP 4xx/5xx responses trigger `onReceivedHttpError` (status, reason, headers; sensitive auth/cookie headers stripped), and network failures trigger `onReceivedError`. Set `ARTLET_WEBVIEW_DIAGNOSTICS=1` to trace callback categories and status codes without logging URLs or payloads.
- **Detached view reclamation**: Destroying a `WebView` closes its page while preserving app-level storage; views detached from a window for more than 1.5 seconds release their browser session and reload if re-attached.

### Supported API Surface

| Area | Supported Behavior | Current Limits |
| --- | --- | --- |
| Request interception | `shouldInterceptRequest` and response stream reads run on a 4-worker pool (64 queued requests, 10 s timeout, up to 8 MiB response streams with bounded queue backpressure) for `http(s)://`, non-asset `file://`, and custom-scheme subresources; `onLoadResource` runs on the WebView thread. | Intercepts initial URL before redirects; custom-scheme main-frame navigations use `shouldOverrideUrlLoading`; unintercepted `file://` URLs outside `file:///android_asset/` fail without reading host files. |
| History & visual state | Immutable `copyBackForwardList` snapshots, `goBackOrForward`, `clearHistory`, `postVisualStateCallback`. | No `saveState`/`restoreState` or favicon bitmaps. |
| Find, zoom & hit-testing | `findAllAsync`/`findNext`/`clearMatches`, zoom (25%–500%), `documentHasImages`, `getHitTestResult`, `requestFocusNodeHref`, `requestImageRef`. | Deprecated synchronous `findAll` returns `0` (results arrive asynchronously). |
| `WebChromeClient` & settings | Console messages, async JS `alert`/`confirm`/`prompt`, `DownloadListener`, render-process exit callbacks, UA/JS/DOM Storage/encoding/font/cache/image-block settings. | Unhandled JS dialogs cancel automatically; no host file-save dialog. |
| `WebMessagePort` & AndroidX WebKit | `createWebMessageChannel`, `postWebMessage` (with exact origin matching and `event.source === null`), `WebMessagePortCompat` (`String` + `ArrayBuffer`, up to 64 MiB per IPC packet), `addWebMessageListener`, `addDocumentStartJavaScript`, and AndroidX 1.16 isolated `ExecutionWorld` (`addJavaScriptOnEvent`, `JavaScriptReplyProxy.executeJavaScript`). | `MessageEvent` host-delivery properties are applied per instance at capture time. |
| `@JavascriptInterface` & forms | Main-frame `@JavascriptInterface` methods (`String`, primitives, boxed primitives, `void`, 3 s call timeout); `evaluateJavascript` (up to 1 MiB JSON result, 5 s timeout); `InputConnection` text commit & composition forwarding. | No Java arrays/arbitrary objects or subframe `@JavascriptInterface`; no system IME candidate-window positioning or Autofill. |

### Profiles, Cookies & Encryption

- **Standard vs. incognito views**: Standard views share one CEF request context (`localStorage`, IndexedDB, Cache Storage, Service Workers, HTTP cache) persisted under `$DATA/host/webview/<uid>-<package>/` (`0700` permissions, symlinks rejected). Private views use isolated in-memory contexts. `WebStorage` quota/origin queries and deletion run via an on-demand hidden page.
- **Encrypted cookies**: `CookieManager` synchronizes cookies across views (750 ms active refresh + navigation/script barriers) and persists non-session cookies encrypted alongside software `AndroidKeyStore` entries under `$DATA/.artlet-secure/<uid>-<package>/` (keyed by `$DATA/host/secure/storage.key` or `ARTLET_STATE_HOME`).
- **`NullEngine` fallback**: When no plugin is loaded, WebView construction, settings, and `CookieManager` persistence remain functional; navigation attempts fail cleanly via `WebViewClient.onReceivedError` without network I/O, and `evaluateJavascript` callbacks receive `null`.
- **Remaining gaps**: `ServiceWorkerController` client interception, GPU texture sharing, multi-touch pinch zoom, `<input type="file">` chooser plumbing, printing, geolocation/camera/mic permission prompts, and Android accessibility node trees for DOM content.

---

## 4. Plugin API v1

```text
plugins/
└── webview-example/
    ├── manifest.json   # {"apiVersion": 1, "factoryClass": "com.example.MyWebFactory"}
    └── engine.jar      # D8 classes.dex implementing dev.artlet.webview.WebEngine.Factory
```

Compile custom plugins against [WebEngine.java](../java/src/dev/artlet/webview/WebEngine.java) (provided at runtime by the host framework class loader). Plugins are loaded on first navigation, script evaluation, or `WebStorage` access via a dedicated `PathClassLoader` and must dispatch UI callbacks on the view thread without logging raw URLs, credentials, or bodies.
