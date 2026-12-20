# Darwin arm64 Runtime Pack

This directory contains the build recipe and patches for the native **macOS ARM64 (Apple Silicon)** Runtime Pack (`android-17.0.0_r2`, API 37). Prebuilt packs can be installed via `scripts/install.sh`; follow the steps below only when rebuilding from AOSP sources. Note that [patches/openjdk-darwin.patch](patches/openjdk-darwin.patch) and [patches/skia-darwin.patch](patches/skia-darwin.patch) carry upstream licenses bundled automatically under `notices/` (see [NOTICE](../../../NOTICE) and `runtime/patches/LICENSES/`).

The Darwin pack runs unmodified DEX/APK applications and interactive offscreen or SDL3-windowed Activities on Apple Silicon using Host ART with an ARM64 tiered JIT, SemiSpace GC, platform boot JARs, `framework-res.apk`, and native Framework/HWUI JNI over ANGLE Metal (`IOSurface` zero-copy sharing). Run trusted APKs only; each process inherits the host user's OS permissions.

---

## 1. Export Inputs from Linux

First complete the [Linux Runtime Pack build](../../README.md) to produce the matching Soong generated sources and verified bootclasspath JARs. Then export a portable Darwin source bundle from the [repository root](../../../README.md) (Python 3.9+):

```bash
python3 runtime/build/darwin/export.py "$HOME/work/artlet-aosp17" \
  "$HOME/work/runtime-packs/api37-linux-x86_64" darwin17.tar.gz
```

- Reads pinned revisions from [android-17.0.0_r2-darwin-arm64.json](../../manifests/android-17.0.0_r2-darwin-arm64.json) via read-only Git exports without altering your Linux AOSP working tree.
- Collects Soong-generated operator/aconfig sources, validates boot JARs, `framework-res.apk`, ICU, time zone, and font files, and generates a relocatable `arm64` verify-only boot image (`boot/arm64`, ~52 MiB) using Linux `dex2oat64` (pass `--no-boot-image` to omit).
- Writes `darwin17.tar.gz` and `darwin17.tar.gz.sha256`. Copy both files to your Mac along with a checkout of this repository at the same commit.

---

## 2. Build Natively on Apple Silicon

Requires Xcode Command Line Tools, Python 3.9+, CMake 3.24+, and Ninja in a native `arm64` shell.

The build fetches standalone arm64 [Kivy ANGLE `chromium-7151_rev1`](https://github.com/kivy/angle-builder/releases/tag/chromium-7151_rev1) (or reads a local `angle-macos-arm64.tar.gz` specified via `ARTLET_ANGLE_ARCHIVE`), verifying SHA-256 `fea89ee72ebb3426ef8fd5ec90db463f9b06beb74ea858a1091bcef5a2e99b73`, rewriting install names to `@rpath`, and ad-hoc signing `libEGL.dylib` and `libGLESv2.dylib`.

```bash
bash runtime/build/darwin/build.sh darwin17.tar.gz \
  "$HOME/build/artlet-darwin17" \
  "$HOME/work/runtime-packs/api37-darwin-arm64"
```

- The second argument (`WORK_DIR`) caches unpacked sources and compiled objects; use a fresh `WORK_DIR` whenever `darwin17.tar.gz` or patches change.
- The third argument (`PACK_DIR`) must not already exist so failed builds never overwrite an active pack. Override `JOBS` to adjust compiler parallelism (default `4`).
- Applies the Darwin patch set and shared Host ART / HWUI / Skia Ganesh patches, preprocesses ARM64 assembly, builds Mach-O libraries, runs internal CTest checks (heap references, cards, roots, Apple ABI, waits, DEX, ICU), and assembles the final pack with relative load paths.

---

## 3. Runtime Design Notes

- **ARM64 Tiered JIT**: Includes the pinned ART compiler, disassembler, and VIXL (`-Xusejit:true -Xjitwarmupthreshold:512`, SemiSpace GC with 32-bit heap-relative references and `darwin_heap` helpers). Uses baseline, optimized (inlining, inline caches, bounds-check elimination, NEON), and OSR compilation inside an anonymous `MAP_JIT` region with per-thread write protection and instruction-cache invalidation, keeping stack maps in a separate non-executable mapping.
- **NativeBridge & JNI**: Packs spilled JNI arguments to natural Darwin arm64 widths and routes Android `arm64-v8a` libraries exclusively through `libartlet_nb.dylib` (opaque module handles + basic-block ARM64 rewriter) while host JNI libraries resolve via `dyld`.
- **Framework JNI & Binder**: Links AOSP `androidfw`, `libutils`, `libbinder`, SQLite, and the input stack into `libandroid_runtime_artlet.dylib`. `Looper` waits on `kqueue` with pipe wakeups; `Parcel` tracks local `IBinder` and duplicated `FD_CLOEXEC` descriptors in-process without a kernel Binder driver. Conscrypt builds against pinned BoringSSL sources and validates the AOSP CA bundle.
- **Software & Metal-backed HWUI**: Compiles pinned AOSP Skia (CPU + Ganesh GLES), Minikin, HarfBuzz, FreeType, and HWUI RenderThread into `libandroid_runtime_artlet.dylib` (graphics bridge v2). Under `--renderer gpu` (or `--renderer auto`), HWUI renders via bundled ANGLE Metal and shares frames zero-copy through `IOSurface`-backed Metal textures (`EGL_ANGLE_metal_texture_client_buffer`, `graphics.windowSharing=iosurface-metal-v1`), falling back cleanly to RGBA readback when `ARTLET_DISABLE_IOSURFACE=1` is set.

---

## 4. Verification

- `python3 runtime/tests/test_darwin_pack.py` — validates pack layout, boot image metadata, and manifest integrity on any host.
- `ctest --test-dir "$HOME/build/artlet-darwin17/obj" --output-on-failure` — runs native Darwin ART & ABI unit checks.
- `tests/verify_app_component_factory.py`, `tests/verify_third_party_apks.py --only libchecker`, and `tests/verify_darwin_sdl.py` — end-to-end framework, real application, and Cocoa/SDL3 window verification.
