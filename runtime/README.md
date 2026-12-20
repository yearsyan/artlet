# Artlet Runtime Packs

This directory contains the manifests, audited AOSP patches, and build scripts for producing Artlet Runtime Packs (`android-17.0.0_r2`, API 37). Run all commands below from the [repository root](../README.md).

The C++ engine builds independently with CMake. Prebuilt Runtime Packs can be installed directly from GitHub Releases via `scripts/install.sh` (any CLI and Runtime Pack sharing the same `major.minor` `x.y.*` version are compatible); only run the steps below when modifying Host ART or Framework patches. Keep AOSP checkouts, Soong build outputs, and generated packs outside this repository.

> **Licensing note**: Generated Runtime Packs bundle upstream AOSP notices, `runtime/patches/LICENSES/`, and applied `.patch` files under `notices/` alongside [NOTICE](../NOTICE) for compliant redistribution.

For Apple Silicon hosts, see [runtime/build/darwin/README.md](build/darwin/README.md) to export inputs from Linux and build the native `darwin-arm64` Runtime Pack.

---

## Building on Linux / WSL 2 (ext4)

Always place `AOSP_WORK_DIR` on a native Linux filesystem (such as ext4 under `$HOME/work/...`), never on a mounted Windows drive.

```bash
# 1. Shallow-sync the locked Android 17 tag (override AOSP_MIRROR for a regional mirror)
export AOSP_MIRROR="https://android.googlesource.com/platform/manifest"
export AOSP_WORK_DIR="$HOME/work/artlet-aosp17"
bash runtime/build/sync-aosp.sh

# 2. Apply patches and build only the minimal Host ART + Host JNI + Framework targets
export BUILD_JOBS=12
bash runtime/build/build-host-runtime.sh

# 3. Assemble and validate a self-contained Runtime Pack + manifest.json
export PACK_OUT_DIR="$HOME/work/runtime-packs/api37-linux-x86_64"
bash runtime/build/assemble-pack.sh

# 4. Point Artlet at the generated pack
export ARTLET_RUNTIME_PACK="$PACK_OUT_DIR"
```

---

## Pack Architecture & Features

- **Baseline (`android-17.0.0_r2`, API 37)**: Uses AOSP `HostRuntime.cpp` with dedicated host targets (`libandroid_runtime_artlet`, `libhwui_artlet`, `libandroid_artlet`), framework resources, fonts, ICU data, tzdata, and `framework-sdkextensions`.
- **Opaque NativeBridge handles**: Linux x86_64, Dynarmic, and the macOS ARM64 rewriter share [one handle registry](../src/guest/native_bridge_handles.hpp) paired with [0002-host-native-bridge-handles.patch](patches/art/0002-host-native-bridge-handles.patch). Only host handles reach host `dlsym`; guest `dlopen` tokens remain isolated through VM teardown.
- **Relocatable boot image**: `assemble-pack.sh` generates a relocatable, verify-only ART boot image (`boot/x86_64`, ~52 MiB) by default using AOSP's host `dex2oat64` and [0001-host-boot-image-basenames.patch](patches/art/0001-host-boot-image-basenames.patch). Pass `--no-boot-image` for a plain pack without pre-verified boot `.art`/`.oat`/`.vdex` files, or set `ARTLET_TRACE_ART_STARTUP=1` to confirm `InitFromBootImage` at runtime.
- **Target SDK compatibility rules**: Merges AOSP bootclasspath compat declarations into `etc/compatconfig/bootclasspath.xml` so Android's `@ChangeId` gates match each APK's declared `targetSdkVersion` (verified by `tests/verify_target_sdk.py`).
- **Atomic assembly & validation**: Assembly verifies Git revisions, applied patch checksums, ELF `DT_NEEDED` dependencies, bootclasspath order, fonts, ICU, and time zone data in a staging directory before atomically swapping the output via `renameat2(RENAME_EXCHANGE)`. Run `python3 runtime/tests/test_assemble_pack.py` (with `AOSP_WORK_DIR` set) to test assembly, relocation, and rollback handling.

## Directory Layout

```text
runtime/
├── manifests/      # Locked AOSP tags, repo group filters, and Darwin input hashes
├── patches/        # Audited AOSP ART, Skia, Soong, and Framework patches + licenses
├── build/          # Sync, patch, host-build, boot-image, and pack assembly scripts
│   └── darwin/     # macOS ARM64 exporter, native CMake build, and Darwin patches
├── probes/         # Minimal Java probes used during pack validation
└── tests/          # Linux assembly and Darwin pack manifest unit tests
```
