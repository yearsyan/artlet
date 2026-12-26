# Artlet

English | [简体中文](README_zh.md)

Artlet is an open-source user-space Android runtime, similar to Google's experimental `droidsim` (`android apksim`), that runs Android APKs directly as regular host processes on Linux (`x86_64`, including WSL 2) and macOS (`arm64` Apple Silicon).

## How It Works

Instead of booting a virtual machine, container, `/dev/binder` kernel driver, or `system_server`, each `artlet` invocation creates a single host OS process and loads a host-compiled build of AOSP Android 17 (API 37) ART and Framework. Core Android system services and an isolated per-app virtual mount table (`/data`, `/sdcard`, `/proc`) run in-process.

Graphics render through Skia on the CPU or on the host GPU (EGL/GLES on Linux, ANGLE Metal with `IOSurface` sharing on macOS). Packaged `.so` libraries are loaded by a custom ELF loader and linked against an in-process Bionic/NDK compatibility layer, supporting direct `x86_64` execution and optional Dynarmic `arm64-v8a` translation on Linux, as well as native `arm64-v8a` execution via a static instruction rewriter on Apple Silicon. An optional standalone Android System WebView APK renders pages in the app process. Without a provider, WebView uses a no-op implementation. Each instance exposes a local JSON-RPC socket (`<data-dir>/artlet.sock`) and an on-demand ADB / `scrcpy` endpoint.

## Comparison with `droidsim`

Both tools run Android 17 Host ART with in-process system services in a single host process (and neither supports GMS or physical camera/sensor passthrough), with the following differences:

| | Artlet | Google `droidsim` (`apksim`) |
| --- | --- | --- |
| **License** | Open source (MIT + AOSP patch recipes) | Closed-source binary (experimental in Android CLI) |
| **Native Libraries (`.so`)** | Linux `x86_64` + Dynarmic `arm64-v8a` translation; macOS `arm64-v8a` binary rewriter | Host-ABI ELF loading (`x86_64` on Linux, `arm64-v8a` on macOS) |
| **Graphics & Media** | Skia CPU, host GPU (EGL/GLES, ANGLE Metal), guest Vulkan up to 1.1 with FIFO presentation, optional hardware AVC/HEVC | Desktop window + ANGLE GPU rendering |
| **WebView** | Optional standalone Android WebView APK, single process, HWUI GPU drawing or software fallback | Bundles Android `webview.apk` and loads `libwebviewchromium.so` over ANGLE |
| **Control & Testing** | Local JSON-RPC + shared-memory UI tree/frame snapshots, basic ADB / `scrcpy` (no `am instrument`) | Built-in `adbd` supporting `adb install` and `am instrument` |
| **App Compatibility** | Partial system services, no multi-process or DRM support, packed commercial APKs often fail | Higher; official Google AOSP fakes & real WebView, though Linux requires `x86_64` `.so` |

APKs using Vulkan need a Vulkan loader and driver on Linux, or MoltenVK on Apple Silicon (`brew install molten-vk`). Artlet loads these libraries on demand. On supported drivers and runtime packs, HWUI samples [GLES](docs/COMPATIBILITY.md#guest-gles) and Vulkan SurfaceView frames through shared GPU images. On Linux, SDL can present through [DMA-BUF or a display-local EGLImage](docs/COMPATIBILITY.md#shared-graphics-buffers). Other configurations can use pixel readback. See [Vulkan support and limits](docs/COMPATIBILITY.md#guest-vulkan).

Run `artlet doctor` to check the guest Vulkan version, device type and Android hardware level. Artlet uses the installed Vulkan driver and ships no software Vulkan implementation. During an APK run, `artlet ctl status` reports the guest rendering and window presentation paths separately.

To investigate frame stalls, enable `--vsync-diag` and inspect `artlet ctl frame-stats --samples`. The [CLI reference](docs/CLI.md) describes Vulkan and macOS I/O tracing.

## Quick Start

Install the latest prebuilt CLI, matching Runtime Pack, and Android System WebView provider from GitHub Releases (CLI and Runtime Pack versions sharing the same `major.minor` `x.y.*` series are mutually compatible):

```bash
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash
# Optional: skip the prebuilt WebView provider (pass --webview-only to install or update it later)
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash -s -- --no-webview

# Launch an APK in a desktop window (add --headless for CI or headless hosts)
artlet --apk app.apk --data-dir ./run1

# Optional: feed live H.264 video from OBS or FFmpeg into the virtual back camera
artlet --apk app.apk --camera-rtmp back
# OBS Custom RTMP -> Server: rtmp://127.0.0.1:1935/live, Stream Key: back
artlet ctl camera status

# Inspect and control the running instance from another terminal
artlet ctl --data-dir ./run1 status
artlet ctl --data-dir ./run1 tree --compact
artlet ctl --data-dir ./run1 snapshot out.png --annotate --max-dim 1024
artlet ctl --data-dir ./run1 tap --text "Sign in" --wait-idle
artlet ctl --data-dir ./run1 text --hint "Search" --clear --ime-action search "artlet"
artlet ctl --data-dir ./run1 wait-for --text-contains "Results" --timeout-ms 5000
artlet ctl --data-dir ./run1 scroll --tag compose_list --down
artlet ctl --data-dir ./run1 key back
artlet ctl --data-dir ./run1 stop
```

The installer reads the release's static `release-manifest.json` (no GitHub API rate limit) and places `runtime/` and `plugins/webview-system/` next to `artlet` under `~/.local/share/artlet`, which `artlet` discovers automatically. Re-running the installer incrementally updates only components whose version or SHA-256 changed, so CLI patch upgrades do not re-download the Runtime Pack or WebView archive. To use a custom Runtime Pack or WebView plugin directory instead, pass `--runtime-pack <dir>` / `--webview-plugins <dir>` or set `ARTLET_RUNTIME_PACK` / `ARTLET_WEBVIEW_PLUGINS`. See [docs/WEBVIEW.md](docs/WEBVIEW.md) for manual WebView setup, Dynarmic `arm64-v8a` usage on Linux, and WebGL requirements.

## Building from Source

Building requires a C++20 compiler, CMake 3.22+, Ninja, JDK 17+ (`JAVA_HOME` for JNI headers), and the Android SDK (`ANDROID_SDK_ROOT` for `artlet-framework.jar`; pass `-DARTLET_BUILD_FRAMEWORK=OFF` to build C++ unit tests only).

Runtime Packs are built separately from AOSP 17 sources: see [runtime/README.md](runtime/README.md) for Linux and [runtime/build/darwin/README.md](runtime/build/darwin/README.md) for macOS.

### Linux / WSL 2

On WSL 2, place your build directory and `--data-dir` on a native Linux ext4 filesystem rather than `/mnt/c`.

```bash
# Build and run unit tests (outputs to ./build/dev)
cmake --preset dev && cmake --build --preset dev && ctest --preset dev

# Build with the SDL3 desktop window enabled
cmake --preset sdl && cmake --build --preset sdl
```

### macOS ARM64 (Apple Silicon)

```bash
brew install cmake ninja sdl3 capstone
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DARTLET_ENABLE_SDL=ON \
  -DCMAKE_PREFIX_PATH="$(brew --prefix sdl3);$(brew --prefix capstone)"
cmake --build build/release --parallel
ctest --test-dir build/release --output-on-failure

# Optional: stage a relocatable directory with bundled libSDL3 and ad-hoc signatures
bash scripts/stage-macos-sdl.sh build/release out/portable-bin
```

## Repository Layout

```text
artlet/
├── CMakeLists.txt
├── docs/
│   ├── ARCHITECTURE.md      # Process model, Host ART lifecycle & VFS boundaries
│   ├── CLI.md               # CLI options, artlet ctl subcommands & environment variables
│   ├── COMPATIBILITY.md     # NDK .so, Framework JNI & System Service coverage
│   ├── MEDIA.md             # Hardware AVC/HEVC video & compressed audio decoding
│   └── WEBVIEW.md           # Android WebView platform support
├── include/artlet/
│   └── runtime_api.h        # C ABI between engine and Runtime Pack
├── src/
│   ├── platform/            # Host abstraction layer (memory, shm, clocks, VFS)
│   ├── graphics/            # Framebuffer, SDL3 window, EGL/GLES & Metal presenters
│   ├── agent/               # JSON-RPC control socket & shared-memory snapshots
│   ├── adb/                 # Local ADB device endpoint & scrcpy bridge
│   ├── shell/               # Virtual Android shell & synthetic filesystem
│   ├── guest/               # ELF loader, Bionic/NDK ABI, Dynarmic & ARM64 rewriter
│   ├── audio/               # SDL3 audio playback & capture
│   ├── media/               # Hardware video codecs & audio decoders
│   ├── runtime/             # Runtime Pack loader, Host ART backend & host JNI
│   └── cli/                 # artlet executable & ctl subcommands
├── java/                    # Host framework glue (artlet-framework.jar)
├── plugins/webview-system/  # Android WebView platform support
├── runtime/                 # Runtime Pack build scripts, AOSP manifests & patches
├── scripts/                 # Release installer, ABI/JNI auditors, compat report & staging
└── tests/                   # C++ unit tests, NDK probes & verification scripts
```

## Documentation

- [Architecture & Security Boundary](docs/ARCHITECTURE.md)
- [CLI & Environment Variable Reference](docs/CLI.md)
- [Compatibility Matrix](docs/COMPATIBILITY.md)
- [Hardware Video & Audio Codecs](docs/MEDIA.md)
- [Optional Android System WebView](docs/WEBVIEW.md)
- [Linux Runtime Pack Guide](runtime/README.md) · [Darwin arm64 Runtime Pack Guide](runtime/build/darwin/README.md)

## License

Original Artlet code and documentation are licensed under the [MIT License](LICENSE). Files or directories carrying different terms, third-party sources, and patches to upstream projects retain their respective licenses; see [NOTICE](NOTICE).
