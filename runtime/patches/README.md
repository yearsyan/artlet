# Audited AOSP Patches

Shared AOSP 17 (`android-17.0.0_r2`) patches live here, organized by upstream project directory. Darwin-specific patches live under [runtime/build/darwin/patches](../build/darwin/patches).

From the repository root, run `bash runtime/build/apply-patches.sh <aosp-work-dir>` (invoked automatically by `runtime/build/build-host-runtime.sh`) to apply and verify the patch set against a clean AOSP checkout. When updating an already-patched AOSP tree after patch changes, reset the affected AOSP subprojects first (`git checkout -- . && git clean -fd`) before re-running `apply-patches.sh`.

## Patch Inventory

- `art/`
  - `0001-host-boot-image-basenames.patch`: Allow Linux and Darwin Host ART to match ordered bootclasspath JAR basenames in relocatable boot images while preserving full runtime paths and DEX checksum verification.
  - `0002-host-native-bridge-handles.patch`: Route opaque NativeBridge module tokens through an ownership registry across JNI and generic symbol lookups, keeping NativeBridge active through VM teardown without host proxy libraries.
  - `0003-host-parallel-dex.patch`: Allow the primary APK class loader to prepare read-only raw DEX files in parallel (up to 4 workers; disable via `ARTLET_PARALLEL_DEX=0`).
- `build-soong/`
  - `0001-compliance-nil-proxy.patch`: Guard nil `ModuleProxy` references in `compliance_metadata.go` when building partial AOSP checkouts (`ALLOW_MISSING_DEPENDENCIES=true`).
- `external-skia/`
  - `0001-artlet-host-ganesh-gl.patch`: Define `libskia_artlet_gl` (`external/skia/Artlet.bp`) compiling Skia CPU + Ganesh OpenGL ES without hard `libEGL`/`libGLESv2` `DT_NEEDED` dependencies, leaving upstream `libskia` untouched.
- `frameworks-base/`
  - `0001-host-art-critical-native.patch`: Enable `@CriticalNative` calling conventions when `ARTLET_HOST_ART` is defined (`core_jni_helpers.h`, `graphics_jni_helpers.h`, `PathIterator.cpp`).
  - `0002-systemfonts-host-dir.patch`: Allow `SystemFonts` to resolve `font_fallback.xml` and bundled fonts from `-Dartlet.fonts_dir` on host builds.
  - `0003-artlet-host-jni-targets.patch`: Define `libhwui_artlet` and `libandroid_runtime_artlet` Soong host shared targets (`-DARTLET_HOST_ART`) dynamically linking Host ART `libnativehelper.so` and shared `libbase.so`.
  - `0004-assetmanager-host-framework-res.patch`: Load `framework-res.apk` from `-Dartlet.framework_res` and skip device-only `OverlayConfig` idmap creation on host builds.
  - `0005-artlet-host-hwui-gl.patch`: Add the `libs/hwui/platform/artlet/` host GPU backend (`HostEglManager`, `HostSkiaOpenGLPipeline`, `RenderThread`, `HostGraphicsBridge`, `ANativeWindow` surface queue, and `TextureLayer` interop) guarded by `ARTLET_HOST_ART`.
  - `0006-host-surface-canvas-rgba.patch`: Force `RGBA_8888` pixel layout on `Surface.lockCanvas` buffers under `ARTLET_HOST_ART` so software canvas writes match compositor and GLES byte order.
  - `0007-host-ndk-resources.patch`: Build `libandroid_artlet` linking the VM's `androidfw`, `Looper`, and native display sources against `libandroid_runtime_artlet`.
  - `0008-host-ndk-looper.patch`: Skip kernel Binder driver flush calls when polling a local host `Looper`.
  - `0009-host-ndk-input.patch`: Register framework `InputQueue` JNI methods and compile AOSP's NDK input API into the shared host runtime library.
  - `0010-host-hwui-dmabuf.patch`: Export Linux HWUI frames as independent single-plane DMA-BUFs with acquire fences when supported. Retain the RGBA callback for older clients and drivers without sharing support.
  - `0011-host-hwui-buffer-drawable.patch`: Record hardware buffer layers in a Skia display list and sample their EGL images on RenderThread. Darwin builds the same drawable through CMake.
  - `0012-host-hwui-egl-sharing.patch` lets Linux HWUI use an SDL display for EGLImage presentation. Its optional buffer acquire callback orders GPU work on RenderThread on both platforms.
  - `0013-host-webview-single-process.patch` lets the Android provider run in the app process when the engine selects system WebView. The Java framework JAR is shared by both hosts.
  - `0014-host-webview-functor.patch` lets RenderThread invoke the Android WebView GLES callbacks and composite a GPU texture on Linux and Darwin. It builds on the host HWUI backend from `0005`.
- `frameworks-native/`
  - `0001-host-choreographer.patch`: Connect `libgui` `Choreographer` to the host display clock and `Looper` message dispatch while leaving device `SurfaceFlinger` builds unchanged.

## Guidelines

1. Keep every patch minimal, documented, and strictly scoped to host-runtime adaptation.
2. Never alter user APK semantics or strip `@FastNative` / `@CriticalNative` annotations without matching JNI ABI updates.
3. All applied patch IDs and SHA-256 digests are verified at build time and recorded in the Runtime Pack's `manifest.json`.
