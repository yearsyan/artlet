# AGENTS.md

Guidelines and non-negotiable engineering rules for AI coding agents working in this repository.

## 1. Workflow & Scope Rules

- **Branch naming**: Always create new working branches from the latest `main` using the `feature/<short-kebab-name>` prefix (e.g., `feature/nsd-media-session-egl-compat`).
- **Never create test cases without explicit user approval**: Do **not** add new test files, test fixtures, sample APKs, C/C++ probes, or unit/integration test cases unless the user explicitly asks for them or approves them first. Validate changes by building and running existing `ctest` or verification scripts; if a new test seems helpful, ask the user before writing it.
- **No milestone tags, diaries, or gatekeeper bloat**: Never introduce internal milestone labels (`M1.x`, `Stage A`, etc.), iterative changelog prose inside technical docs, or wrapper scripts/configs for git hooks and linters (`pre-commit`, `pyproject.toml`, custom `clang-format`/`clang-tidy` wrappers).
- **Documentation language & tone**: Keep all repository documentation in clear, understated technical English (`README.md`, `docs/*.md`, subdirectory `README.md` files), except for `README_zh.md` which is the standalone Simplified Chinese README. Keep `README.md` and `README_zh.md` in sync when user-facing CLI behavior or installation steps change. Avoid marketing slogans and AI-style hype.

## 2. CLI & Runtime Pack Versioning (`x.y.z`)

- **Compatibility contract**: Artlet uses `MAJOR.MINOR.PATCH` (`x.y.z`) versions (`project(artlet VERSION x.y.z)` in `CMakeLists.txt` and `"artletVersion"` in Runtime Pack `manifest.json`). **Whenever `MAJOR.MINOR` (`x.y`) matches, the CLI and Runtime Pack MUST remain mutually compatible across all `PATCH` (`z`) releases.**
- **When to bump `MINOR` (`y`)**: Any incompatible change across the CLI <-> Runtime Pack boundary requires bumping at least `MINOR` (`y`) (and bumping `ARTLET_RUNTIME_API_VERSION` in `include/artlet/runtime_api.h` if the C ABI struct/enum layout changes). This includes:
  - Changing `include/artlet/runtime_api.h` or `libhwui_artlet` / `libandroid_runtime_artlet` / `libandroid_artlet` exported C/JNI signatures;
  - Requiring new mandatory fields, capabilities, bootclasspath JARs, or native classes in `manifest.json`;
  - Changing `artlet-framework.jar` assumptions about patched Host ART / Framework internals.
- **Patch releases (`z`)**: Bug fixes in C++ engine code, `artlet-framework.jar`, guest Bionic/NDK shims, or non-breaking Runtime Pack fixes must preserve full forward and backward compatibility within the same `x.y.*` series so users and `scripts/install.sh` do not need to re-download the Runtime Pack on every CLI patch release.

## 3. Architecture & Systems Guardrails

- **Engine / Runtime Pack boundary**: Keep AOSP checkouts, Soong build trees, generated Runtime Packs, CEF SDK distributions, and third-party APKs strictly outside the Git repository. The core C++/Java engine must build standalone with CMake in seconds.
- **Portable Host Layer (`src/platform/`)**:
  - Route OS-specific primitives (shared memory, clocks, executable paths, thread priorities) through `src/platform/` (`pal::*`). Do not scatter raw Linux-only syscalls into shared runtime or graphics code.
  - Never hardcode `4096` as the page size. Apple Silicon macOS runs with 16 KB pages—always query `pal::page_size()` and preserve 16 KB ELF segment/RELRO alignment handling.
- **Android Identity & VFS Confinement**:
  - Never leak host `getuid()` into Android services or Binder calling identity (`1000` is a common Linux desktop UID, whereas Android reserves `1000` for privileged `SYSTEM_UID`). Always use the logical app UID from `DeviceState` (`>= 10000`).
  - Route guest file and path resolution through `src/platform/app_paths.cpp` (`O_NOFOLLOW` directory descriptor traversal). Never expose arbitrary host paths (`$HOME`, `/Users`, `/mnt`) inside guest mounts or `/proc`.
- **JNI & Cross-Backend Native Parity**:
  - Respect `@FastNative` and `@CriticalNative` calling conventions when registering or patching Android Framework JNI methods.
  - When adding or updating guest Bionic/NDK symbols (`src/guest/abi/`, `src/guest/ndk/`), register them across both Linux (`GuestLoader` + Dynarmic `src/guest/translate/`) and macOS (`src/guest/rewriter/`). Run `python3 scripts/audit_ndk_abi.py` to ensure zero symbol drift between Linux ARM64 and macOS ARM64.
- **AOSP & Darwin Patch Hygiene**:
  - Keep `.patch` files under `runtime/patches/` and `runtime/build/darwin/patches/` minimal and LF-terminated.
  - Note stacked patch dependencies (`runtime/build/darwin/patches/hwui-darwin.patch` applies on top of `runtime/patches/frameworks-base/0005-artlet-host-hwui-gl.patch`).
  - Ensure any newly added patch or third-party notice is copied into `<pack>/notices/` by both `runtime/build/assemble-pack.sh` and `runtime/build/darwin/assemble.py` for license-compliant Runtime Pack redistribution.
