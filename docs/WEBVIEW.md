# Android System WebView

Artlet can load an unmodified standalone Android WebView APK in the app process. The provider supplies its own Chromium implementation of Android WebView, including navigation and JavaScript. The provider APK is separate from the application APK.

## Setup

### Prebuilt provider (recommended)

`scripts/install.sh` installs a matching prebuilt `webview-system` package (`webview.apk` from AOSP `external/chromium-webview/140.0.7339.4` plus precompiled `libwebviewchromium_plat_support.so` and upstream notices) alongside the CLI and Runtime Pack into `~/.local/share/artlet/plugins/webview-system/`:

```bash
# Installs CLI, Runtime Pack, and webview-system together
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash

# Install or update only webview-system, or skip it during installation
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash -s -- --webview-only
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash -s -- --no-webview
```

Because `webview-system` is versioned and SHA-256 checked independently in `release-manifest.json`, subsequent CLI patch updates skip re-downloading it when unchanged. The prebuilt Linux package ships the `x86_64` APK (plus both `x86_64` and `arm64-v8a` drawing libraries); for running `arm64-v8a`-only APKs under Dynarmic on Linux, replace `webview.apk` with the `arm64` standalone APK below.

### Manual setup / custom provider

Use a [Runtime Pack](../runtime/README.md) built with the [single-process WebView change](../runtime/patches/frameworks-base/0013-host-webview-single-process.patch). On [macOS](../runtime/build/darwin/README.md), export fresh Java framework inputs from that build. An older pack that always requests a renderer service still runs applications, with the no-op provider.

Choose a **trusted** standalone provider matching the process ABI. Use a plugin directory outside the app data directory. Keep both the APK and the Android NDK build outputs outside the repository. From the Artlet checkout, with `ANDROID_NDK_HOME`, `PLUGINS` and `WEBVIEW_APK` set, run

```bash
bash plugins/webview-system/build.sh "$PLUGINS"
cp "$WEBVIEW_APK" "$PLUGINS/webview-system/webview.apk"
artlet --runtime-pack "$PACK" --apk "$APP_APK" --data-dir "$DATA" \
  --webview system --webview-plugins "$PLUGINS"
```

The build uses the NDK toolchain to produce `libwebviewchromium_plat_support.so` for both supported 64-bit ABIs. The APK must include `lib/<abi>/libwebviewchromium.so` and declare the WebView library in its manifest. Use the appropriate APK on each host.

The launcher publishes the APK as `/system/app/WebView/WebView.apk` and the support library under `/system/app/WebView/lib/<abi>/`. These read-only mounts require regular files with a single link. Copy the files into place without symlinks. The guest package manager, asset manager and process maps use the Android paths. The provider class loader reads the dex entries through the virtual APK.

| Host | Guest ABI tested | Standalone APK in the Android 17 source tree |
| --- | --- | --- |
| Linux x86-64 | `x86_64` | `external/chromium-webview/140.0.7339.4/x86_64/webview.apk` |
| Linux x86-64 with Dynarmic | `arm64-v8a` | `external/chromium-webview/140.0.7339.4/arm64/webview.apk` |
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

The host registers the selected package with PackageManager. On first use, a separate class loader loads the provider's DEX and native libraries. Its resources are attached as a shared library.

For GPU drawing, rebuild the NDK library above and use a pack with the [HWUI functor bridge](../runtime/patches/frameworks-base/0014-host-webview-functor.patch). The engine checks both capabilities before enabling hardware drawing. CPU windows, software layers and older single-process packs or drawing libraries use Chromium's bitmap path. Set `ARTLET_WEBVIEW_DRAW=software` to force that path independently of the window renderer.

In GPU windows HWUI retains the functor in the display list. RenderThread synchronizes Chromium state while the UI thread waits for the display list to be prepared. It then draws through the guest ABI into a clip-sized sRGB GLES target. Skia composites the texture on the GPU. ANGLE Metal shares level-zero RGBA8 textures through native Metal storage. The bridge supports GLES drawing without surface overlays. WebGL, Vulkan functors and accelerated video are separate capabilities.

Chromium applies its own [GPU rules](https://github.com/chromium/chromium/blob/140.0.7339.4/gpu/config/software_rendering_list.json#L369-L388) for WebGL. With the Android GPU service in the app process, Chromium 140 checks the GLES reset notification strategy for WebGL 1. Artlet uses the host's `EGL_EXT_create_context_robustness` extension when available. On EGL 1.5 drivers without the extension, Artlet first verifies that a temporary GLES context accepts the core attributes and reports the requested reset strategy. Shared contexts must agree on reset notification behavior. WebGL availability depends on the provider and driver.

Set `ARTLET_TRACE_WEBVIEW=1` to log the selected path, first completed `drawGL` callback and draw and sync counts at destruction. Creation alone does not confirm GPU drawing. When the driver exposes a robustness extension, `GL_RESET_NOTIFICATION_STRATEGY=8252` records the driver reporting `GL_LOSE_CONTEXT_ON_RESET` for a context requesting reset notifications.

To compare frame timings, start with `ARTLET_VSYNC_DIAG=1`, wait for navigation to finish, run `artlet ctl frame-stats --reset`, scroll the page and run `artlet ctl frame-stats --samples`. Use the same data directory for the app and its control commands. See [frame statistics](CLI.md#41-subcommands) for sampling details.

## Custom Java engine API v1

```text
plugins/
└── webview-example/
    ├── manifest.json   # {"apiVersion": 1, "factoryClass": "com.example.MyWebFactory"}
    └── engine.jar      # D8 classes.dex implementing dev.artlet.webview.WebEngine.Factory
```

Compile custom plugins against [WebEngine.java](../java/src/dev/artlet/webview/WebEngine.java) (provided at runtime by the host framework class loader). Plugins are loaded on first navigation, script evaluation, or `WebStorage` access via a dedicated `PathClassLoader` and must dispatch UI callbacks on the view thread without logging raw URLs, credentials, or bodies.
