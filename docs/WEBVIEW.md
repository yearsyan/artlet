# Android System WebView

Artlet can load an unmodified standalone Android WebView APK in the app process. The provider supplies its own Chromium implementation of Android WebView, including navigation and JavaScript. The provider APK is separate from the application APK. The installer does not download a browser.

## Setup

Use a [Runtime Pack](../runtime/README.md) built with the [single-process WebView change](../runtime/patches/frameworks-base/0013-host-webview-single-process.patch). On [macOS](../runtime/build/darwin/README.md), export fresh Java framework inputs from that build. An older pack that always requests a renderer service still runs applications, with the no-op provider.

Choose a **trusted** standalone provider matching the process ABI. Use a plugin directory outside the app data directory. Keep both the APK and the Android NDK build outputs outside the repository. From the Artlet checkout, with `ANDROID_NDK_HOME`, `PLUGINS` and `WEBVIEW_APK` set, run

```bash
bash plugins/webview-system/build.sh "$PLUGINS"
cp "$WEBVIEW_APK" "$PLUGINS/webview-system/webview.apk"
artlet --runtime-pack "$PACK" --apk "$APP_APK" --data-dir "$DATA" \
  --webview system --webview-plugins "$PLUGINS"
```

The build uses the NDK toolchain to produce `libwebviewchromium_plat_support.so` for both supported 64-bit ABIs. The APK must include `lib/<abi>/libwebviewchromium.so` and declare the WebView library in its manifest. Use the appropriate APK on each host.

| Host | Guest ABI tested | Standalone APK in the Android 17 source tree |
| --- | --- | --- |
| Linux x86-64 | `x86_64` | `external/chromium-webview/140.0.7339.4/x86_64/webview.apk` |
| macOS Apple Silicon | `arm64-v8a` | `external/chromium-webview/140.0.7339.4/arm64/webview.apk` |

These builds are for local compatibility testing. The renderer shares the application process and its access to app data. Use trusted content only. The package name and library metadata checks do not authenticate a provider. Split packages, Trichrome and isolated renderers are unsupported. The 149.0.7827.5 standalone build also needs `libbinder_ndk.so`.

## Selection and drawing

| `--webview` | Behavior |
| --- | --- |
| `auto` (default) | Selects `webview-system/webview.apk` if installed. Otherwise uses the no-op API implementation. |
| `system` | Requests the Android provider and reports missing prerequisites on stderr. |
| `none` | Skips browser loading and keeps the no-op APIs. |
| Other ID | Loads a custom Java engine from `webview-<id>` on demand. |

`ARTLET_WEBVIEW` and `ARTLET_WEBVIEW_PLUGINS` supply the corresponding CLI defaults. See [CLI path resolution](CLI.md). Missing files, a missing ABI or an older framework trigger the no-op provider. Once Chromium initialization starts, an incompatible provider can fail the app. Artlet does not switch engines mid-initialization.

The host registers the selected package with PackageManager. On first use, a separate class loader loads the provider's DEX and native libraries. Its resources are attached as a shared library. The platform drawing library requests Chromium's software bitmap path. In hardware-accelerated windows the WebView uses a software layer and HWUI composites it with the rest of the window. This does not implement a Chromium GPU draw functor, WebGL or accelerated video.

A local HTML page rendered in both CPU and GPU windows on both hosts. JavaScript evaluation, a DOM update from a tap and the resulting pixels were checked. This does not establish support for remote sign-in, complex sites or media playback.

## Custom Java engine API v1

```text
plugins/
└── webview-example/
    ├── manifest.json   # {"apiVersion": 1, "factoryClass": "com.example.MyWebFactory"}
    └── engine.jar      # D8 classes.dex implementing dev.artlet.webview.WebEngine.Factory
```

Compile custom plugins against [WebEngine.java](../java/src/dev/artlet/webview/WebEngine.java) (provided at runtime by the host framework class loader). Plugins are loaded on first navigation, script evaluation, or `WebStorage` access via a dedicated `PathClassLoader` and must dispatch UI callbacks on the view thread without logging raw URLs, credentials, or bodies.
