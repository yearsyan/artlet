# Artlet Java Host Framework (`artlet-framework.jar`)

Lightweight Java runtime glue compiled into `artlet-framework.jar` (via `java/build.sh` and CMake) and appended to the Host ART `-Xbootclasspath` for APK execution:

- `src/dev/artlet/bootstrap/`:
  - `ArtletBootstrap`: Creates the APK `PathClassLoader` (with parallel multi-DEX cache extraction via `ApkCodeCache`), instantiates `Application`, `ContentProvider`, and `Activity` lifecycles on the main `Looper`, and coordinates shutdown via `HostShutdown`.
  - `ApkManifestParser`: Parses binary `AndroidManifest.xml` entries via Android's native `AssetManager` / `XmlBlock`.
  - `NativeBridge`: JNI bridge synchronizing frame commits, input events, idle barriers, and UI tree snapshots with C++.
- `src/dev/artlet/app/`:
  - `HostActivityManager`, `ActivityRecord`, `ArtletProcess`, and `HostServiceBindings`: Single-process multi-Activity back stack, `recreate()`, `AppComponentFactory` hooks, and same-process `bindService` lifecycle management.
- `src/dev/artlet/window/`:
  - `HostContext`, `HostWindowManager`, `HostWindowScene`, `HostViewRoot`: Window hierarchy, `WindowInsets`, system bar overlays, Freeform resize transitions, `HostInputQueue` / `HostVsyncScheduler`, and dual `HostSoftwareRenderer` (Skia CPU) / `HostHardwareRenderer` (HWUI GPU) surfaces.
- `src/dev/artlet/services/`:
  - `DeviceState` & `VirtualDeviceConfig`: Display metrics, logical Android UID (`>= 10000`), storage roots, and hot-reloadable virtual device profiles.
  - `HostServiceRegistry` & system service adapters: Zero-`/dev/binder` in-process `ServiceManager`, `HostPackageManager` / `HostPackageCatalog`, `HostContentResolver`, `DownloadManager` / `MediaStore` / SAF `DocumentsProvider`, audio/network/location/Wi-Fi/telephony shims, and `CompatibilityReport` / `TelemetryLog`.
- `src/dev/artlet/security/`:
  - `HostKeyStore`, `KeyVault`, `AppSecrets`, and `Policy`: AES-GCM backed software `AndroidKeyStore` and guest policy checks.
- `src/dev/artlet/webview/`:
  - `SystemWebView` loads a standalone Android provider through `WebViewFactory`. `HostWebViewProvider`, `NullEngine`, `HostCookieManager`, and `WebMessageRouter` implement the fallback. `WebEngineLoader` loads custom engines by explicit ID.
- `src/dev/artlet/inspection/`:
  - `ViewTreeInspector`: On-demand View and Compose accessibility/semantics serialization into Artlet's `UiNode` JSON schema (`nodeId`, `testTag`, `role`, `text`, `bounds`, `enabled`, `actions`), captured atomically with framebuffer snapshots.
- `compile-stubs/`:
  - Minimal hidden-API declarations matching the Android 17 (API 37) bootclasspath, used at compile time only and excluded from `artlet-framework.jar`.

## Verification

Run `tests/verify_app_component_factory.py` and `tests/verify_target_sdk.py` with `--bin` and `--runtime-pack` to exercise self-contained APK bootstrap, service bindings, and target SDK compatibility rules. For unmodified open-source application testing, run `tests/verify_third_party_apks.py`.
