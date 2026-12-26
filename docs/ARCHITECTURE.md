# Artlet Architecture

## 1. Execution Model: One Command, One Process

Artlet runs each Android application instance directly as a single host user-space process, with no VM, no LXC container, no `/dev/binder` kernel module, and no background `system_server` daemon:

```text
Terminal / CI / AI Agent
   │
   ├── Launch:  artlet --apk app.apk --data-dir ./run1/ [--headless]
   │
   └── Control: artlet ctl --data-dir ./run1/ <tree|tap|wait-idle|snapshot|stop>
                  │
                  │ Unix Domain Socket (JSON-RPC 2.0)
                  │ + shared-memory frame transfer (SCM_RIGHTS)
                  ▼
┌──────────────────────────────────────────────────────────┐
│               artlet process (single app)                │
│                                                          │
│  ┌────────────────────────────────────────────────────┐  │
│  │ User APK (DEX / Resources / Native Libraries)      │  │
│  └─────────────────────────┬──────────────────────────┘  │
│                            ▼                             │
│  ┌────────────────────────────────────────────────────┐  │
│  │ Android 17 Framework + Audited Host Patches        │  │
│  │ (ActivityThread / ViewRootImpl / Looper / Shims)   │  │
│  └──────────────┬─────────────────────────┬───────────┘  │
│                 ▼                         ▼              │
│  ┌─────────────────────────┐ ┌────────────────────────┐  │
│  │ In-Process Services     │ │ Staged Host JNI        │  │
│  │ · DeviceState           │ │ · libandroid_runtime   │  │
│  │ · Logical UID (>=10000) │ │   _artlet              │  │
│  │ · 4-Tier Service Policy │ │ · libandroidfw / hwui  │  │
│  └──────────────┬──────────┘ └────────────┬───────────┘  │
│                 └────────────┬────────────┘              │
│                              ▼                           │
│  ┌────────────────────────────────────────────────────┐  │
│  │         Host ART + libcore (Runtime Pack)          │  │
│  └────────────────────────────────────────────────────┘  │
│                                                          │
│  ┌──────────────────────┐ ┌───────────────────────────┐  │
│  │ NativeBridge / Guest │ │ Graphics & Input (Skia    │  │
│  │ Bionic ABI / ARM64   │ │ CPU / EGL / ANGLE / SDL3) │  │
│  └──────────────────────┘ └───────────────────────────┘  │
│                                                          │
│  Platform Abstraction Layer (PAL: memory / shm / clock)  │
└──────────────────────────────────────────────────────────┘
```

### Why No Resident Daemon?

- **Zero-friction concurrency**: Running parallel tests or AI agent workers is just spawning multiple `artlet --data-dir ./runN/` processes. Read-only files (`libart`, `boot.art`, `framework.jar`) are automatically shared in physical memory by the host OS via `mmap`, while crashes remain completely isolated.
- **Direct debugging**: Attach `gdb` or `lldb` directly to a single `artlet` process.
- **Clean lifecycle**: `Ctrl+C` or `artlet ctl stop` terminates everything cleanly with no orphaned background services.

---

## 2. Host ART Backend & Teardown Lifecycle

| File in `src/runtime/` | Responsibility |
| --- | --- |
| `art_backend.cpp` | APK startup/shutdown orchestration, VM thread lifecycle, Activity state, and uncaught error reporting |
| `art_vm.cpp` | Runtime Pack loading, shared library wiring, and Host ART VM creation |
| `art_jni.cpp`, `art_jni.hpp` | NativeBridge wiring, VSYNC, host JNI registration, active-call reference guards, and VM teardown |
| `art_input.cpp` | Input sequence numbers, gestures, semantic node lookup, and JNI input dispatch |
| `art_ui.cpp` | Frame commits, atomic UI tree + pixel snapshots, controllable clock, and `wait-idle` barriers |

When stopping an APK, the CLI first closes the control socket, then posts Activity destruction callbacks onto the main `Looper`. Standard Java thread pools are allowed to drain queued tasks and pending disk writes; application-owned `HandlerThread` instances must terminate on their own.

During host-to-Java calls, `BootstrapCall` holds a shared lock until the calling thread detaches from the VM. On shutdown, the VM thread acquires the exclusive lock, releases global class references, and invokes `DestroyJavaVM` while keeping NativeBridge available to report late background exceptions. Shared libraries are closed only after the VM thread exits.

The standalone CLI allows up to three seconds for application and graphics teardown, including up to one second for `DestroyJavaVM` within that deadline. It can exit with the app status if only VM shutdown remains. A lifecycle timeout or the four-second outer watchdog exits with code `124`. On macOS, the CLI enables immediate process termination with the guest status for Bionic `_exit` and `_Exit`. The embedded backend leaves these imports disabled.

The CLI also runs a process memory watchdog (`--max-memory <size|off>` / `ARTLET_MAX_MEMORY`, defaulting to `clamp(host_ram / 2, 1 GiB, 4 GiB)`) that dispatches Android `onTrimMemory`/`onLowMemory` at 80% of the limit and terminates the process with exit code `137` if physical memory footprint (`phys_footprint` on macOS, `VmRSS + VmSwap` on Linux) sustains above the hard limit. After a notification, the watchdog waits at least five seconds and requires either another 5% of the limit in growth or a drop below 75% before a new crossing. ART schedules garbage collection independently of these notifications. When embedding `ArtRuntimeBackend` directly as a library, `stop()` blocks until the VM thread finishes.

---

## 3. In-Process Android Services & Package Catalog

- **Logical Android identity**: Many Linux desktop accounts run as UID `1000`, which Android reserves for the privileged `SYSTEM_UID`. Artlet never leaks host `getuid()` to Android code; all services and Binder identity checks use a logical app UID from `DeviceState` (starting at `10000`).
- **Four-tier service policy**: System service calls are classified rather than silently returning fake zeros:
  1. `Implemented` — real functional behavior mapped to the host or in-process framework.
  2. `Deterministic Fake` — controlled virtual state driven by `--device-config`.
  3. `Optional Unsupported` — contract-compliant absence (e.g., empty camera/sensor lists or documented Android exceptions).
  4. `Unexpected` — recorded in structured compatibility telemetry (`artlet-compat.json`) for gap analysis and strict CI gates.
- **Package catalog & components**:
  - `HostPackageCatalog` parses the primary `--apk` and any single-level sibling APKs in `--packages-dir` via AOSP `getPackageArchiveInfo`, returning defensive `Parcel` copies per query and isolating resource caches per package. Only the primary APK's class loader and `ContentProvider` instances (ordered by descending `initOrder`) are instantiated.
  - `HostServiceBindings` supports explicit, enabled, same-package, same-process bound services (`bindService`), sharing service instances by `ComponentName` and `IBinder` channels by `Intent.FilterComparison`. Started services, remote services, and isolated processes are out of scope.
  - `HostUserServices` exposes unlocked user `0` and per-app persisted locale preferences.
- **Network fault injection**: `artlet ctl network` updates both `ConnectivityManager` and `Libcore.os` simulation state synchronously, delivering ordered `Messenger` callbacks, invalidating stale `Network` handles across disconnects, and supporting artificial latency (`0`–`30000` ms) on managed connection/DNS paths.

---

## 4. Guest Native Execution & Process Maps

Artlet executes unmodified Android `.so` libraries in-process through an Android NativeBridge v9 adapter (`libartlet_nb`) backed by three execution paths sharing one Bionic/NDK ABI layer (`src/guest/abi/` and `src/guest/ndk/`):

- **Linux x86_64 native (`GuestLoader`)**: Loads x86_64 Android ELFs directly and rebinds imports to Artlet's Bionic/NDK shims.
- **Linux ARM64 translation (Dynarmic)**: Optional (`-DARTLET_ENABLE_ARM64_TRANSLATION=ON`) ARM64-to-x86_64 JIT built on patched Dynarmic 6.7.0 with direct host memory access.
- **macOS ARM64 rewriter (Capstone)**: Built-in ARM64 basic-block binary rewriter for Apple Silicon, handling Darwin ABI transitions, TLS/syscall redirection, and PAC pointer authentication (`x16`, zero, and `SP` modifiers, including `RETAA`/`RETAB`).
  The rewriter reserves one demand-paged 512 MiB JIT mapping. Each 128 MiB segment holds up to 120 MiB of translated code and 8 MiB of local stubs. Resume and return stubs stay within branch range of their owner. Direct branches link to nearby blocks with a single instruction. For distant blocks the rewriter updates the aligned gateway address and enters through the register restore prefix. Invalidation clears both forms of link before recycling translated code.
  Returns and indirect branches share a block index with the C++ resolver. The assembly gateways compare the full guest address before entering a published block. Misses, host imports and branches through the virtual x18 register use the full resolver.

Both ARM64 backends queue guest signals in per-thread inboxes. A signal can
wake a translated sleep or pthread condition wait. The Darwin rewriter also
registers private futex and semaphore waits. The recipient releases the wait
gate before running a guest handler. An untimed futex wait rechecks the
guest word after a handler with `SA_RESTART`. A caught signal interrupts a
timed futex wait with `EINTR`. Relative sleeps report the time left at
interruption, excluding any time spent in the handler. Host `poll` calls still
check for guest signals in slices of up to 20 ms.

For a named JNI method, each backend first checks the library loaded by ART.
If the `Java_*` export is absent, the loader searches that library's
`DT_NEEDED` dependencies in breadth-first order. The search stays within
the handle's load group. Lifecycle callbacks such as `JNI_OnLoad` are resolved
only on the library itself.

### `/proc/self/maps` & ELF Alignment

`src/platform/virtual_files.cpp` and `src/platform/proc_nodes.cpp` provide a unified read-only `/proc` view (`self`, `thread-self`, `task/<tid>`, and `/proc/self/maps`) across Java, NIO, `android.os.Process`, the virtual shell, and all guest native loaders:

- The ELF loader publishes `PT_LOAD`, `RELRO`, and `BSS` ranges with guest memory permissions before running constructors, allowing raw ARM64 code pages to stay non-executable on translated hosts.
- Legacy Android ELFs compiled with 64 KB `PT_LOAD` alignment and 4 KB `RELRO` boundaries are shifted by 4 KB inside an aligned anonymous reservation when needed on 16 KB page hosts (such as Apple Silicon) so `RELRO` does not share a page with writable data.
- Dynamic guest `mmap`, `mprotect`, and `munmap` calls update the logical map table alongside ART-mapped APKs and boot jars.
- Each read enumerates current file mappings in the platform layer. macOS first requests file-backed regions from XNU and falls back to a full region walk if that query is unavailable. Only paths with an Android translation appear in the guest view.

---

### Linux window presentation

HWUI keeps its Skia render target for incremental drawing and exports a
separate immutable image to SDL. When the host supports DMA-BUF export and
import, the engine uses the file descriptor path. Otherwise the SDL GLES
renderer can lend its EGL display to the HWUI probe and guest EGL layer.
The probe runs on a worker so Android VM startup can continue. SDL retains
the display through application teardown.

The optional window callback transfers the EGLImage and acquire fence to a
shared frame. SDL waits on the GPU before sampling, including during resize
transitions. An explicit pixel request downloads the image once for that
frame. If the display probe or frame export fails, HWUI can publish RGBA
through the existing callback.

### Child surface scheduling

A child surface update records a monotonic timestamp before notifying the
main Looper. The Looper coalesces invalidations and requests a traversal
through Choreographer. When a request arrives just after an unarmed VSync
boundary, the scheduler can still deliver that pulse once. The update and
request must fall within half a period of the boundary, the preceding
pulse must have been delivered in real time, and at least half
of a period must have elapsed since that wake. The original display
timestamps and deadlines stay on the same refresh grid.

On macOS, a Vulkan buffer can wake the main Looper through a file
descriptor without entering Java on the presentation thread. A render
Looper may already have received the current pulse when the buffer
arrives. A traversal requested by this wake can join that pulse within
the first quarter of the period if its receiver last ran on the preceding
real-time pulse. The receiver still goes through Choreographer. Telemetry
counts one display pulse and includes both receivers.

Ordinary requests target the next future pulse. Idle gaps, synchronous
pumps, pause and refresh rate changes do not trigger catch-up delivery.

### Guest GLES presentation

For a GPU-backed scene, `eglSwapBuffers` can publish a SurfaceView through the
same internal `AHardwareBuffer` layer used by Vulkan. The application owns the
pbuffer and may overwrite it on its next draw. A private GLES 3 context reads
its default framebuffer and blits it into an independent RGBA8 texture, flipping
rows to match the compositor. Using a separate context leaves guest framebuffer
bindings, pixel pack state and GL errors alone. An EGL fence orders guest draws
before the blit when server-side waits are available. Otherwise the guest
context finishes first.

A second fence orders later guest draws after the blit. The buffer carries
the fence to HWUI. With the optional draw callback, RenderThread queues a
server wait just before importing the image. A CPU reader or an older drawable
waits for completion on the host. Superseded buffers can release their fences
without a client wait. On drivers without EGL sync the copy finishes before
publication.

Linux exports the texture as an EGLImage on the HWUI display. On macOS, ANGLE
Metal renders the copy into an imported Metal texture. For a separate ANGLE
Vulkan display, Artlet exports the image with `eglExportVkImageANGLE` and
imports its Metal texture on the HWUI display. The buffer retains both images
so GPU sampling and CPU access each use a handle local to their display.

An EGL fence belongs to its display. For the Vulkan-to-Metal handoff Artlet
can signal a Metal shared event behind the Vulkan work and import the event
on the Metal display. This requires access to the ANGLE queue and a MoltenVK
configuration that submits Metal commands before returning to the caller.
Otherwise the consumer waits on the original producer fence.

A window using a software Canvas can have accelerated SurfaceViews. When such
a scene contains a shared buffer, a separate hardware presenter composites the
child layers with the window bitmap. The parent keeps its original renderer
and view acceleration flags. A child-only update can reuse the parent bitmap
when there is no pending window work or additional window in the scene.

### Guest Vulkan presentation

The NDK bridge resolves ELF imports, `dlsym` and Vulkan procedure queries against
the same command list. ARM64 callers receive guest-callable entries for the
translator or rewriter. The bridge forwards core commands to the host driver and
owns Android surface and swapchain handles. CMake uses installed Vulkan headers
or fetches a pinned header archive at configure time.

The instance records the requested API version and enabled instance extensions.
The device inherits these and caps the version at the physical device's API.
The extension table distinguishes Android window-system commands, KHR aliases
implemented with host 1.1 functions and extensions required from the driver.
Feature and property queries build a temporary chain of supported structures
and copy results back without relinking guest memory. Device creation rejects
unsupported feature requests. Only the compositor enables its private image
export extensions. If that fails, device creation retries with all the
guest-requested driver extensions intact.

Artlet keeps separate per-app pipeline cache files for calls with no cache and
for the first ordinary empty cache on a device. An empty cache is seeded only
on first pipeline creation. Supplying initial data bypasses this mechanism.
Querying or merging a tracked cache ends host management of that handle.
On reload, Artlet checks the driver version, device identifiers, cache UUID
and checksum. A missing or incompatible file leaves compilation to the driver.

`Window.takeSurface` uses a separate SurfaceView producer with the window's
normal lifecycle. The surface registry allows one active EGL or Vulkan producer
per window. A replacement swapchain can take over from its retired predecessor.
Swapchain images use ordinary device allocations with the presentation layout
mapped to `GENERAL` on the host. The FIFO presenter tries to import a dedicated
destination image before submitting the application wait semaphores. Linux uses
a single-plane linear DMA-BUF with its driver-reported offset and pitch. On
Apple Silicon, MoltenVK exports a [Metal texture](https://docs.vulkan.org/refpages/latest/refpages/source/VkExportMetalTextureInfoEXT.html)
to ANGLE. Both paths wrap the resulting EGLImage in an internal `AHardwareBuffer`.

One GPU copy or channel-swizzling blit separates the layer snapshot from the
reusable swapchain image. Each slot has a fence and a command pool for its
present queue family. The guest submits the copy under the queue lock, then
continues with normal FIFO pacing. A worker per active GPU swapchain waits
for copies in submission order, publishes each completed snapshot and returns
its slot to acquire. The swapchain image count bounds the number of pending
copies. A delayed surface or driver error is reported on the next acquire or
present. Retirement drains the FIFO before a new producer can take over.
The HWUI display list retains the buffer and binds a texture on RenderThread
at the existing child layer position. The layer keeps its crop, rounded
corners, alpha and stacking order. The EGLImage owns the backing storage
across swapchain teardown.

If export is unavailable, the same submission copies into a mapped staging
buffer. The producer completes that copy inline and drains earlier snapshots
before publishing. The drawable can sample a CPU-backed snapshot without a Java pixel
array or Bitmap conversion. A software renderer or older runtime pack uses
the existing RGBA surface callback. Output from HWUI to SDL is negotiated
separately from the guest-to-HWUI transfer.

---

## 5. Virtual Filesystem & Security Boundary

Before loading application code, Linux and macOS install an identical per-process virtual mount table rooted at `--data-dir`. Every run should use a dedicated `--data-dir` (never point `--data-dir` at `$HOME` or a shared source checkout).

| Guest Path | Backing Source & Permissions |
| --- | --- |
| `/data/data/<pkg>`, `/data/user/0/<pkg>` | Read-write app data directory (with `device_protected/` under the same root) |
| `/sdcard`, `/mnt/sdcard`, `/storage/self/primary`, `/storage/emulated/0` | Read-write `<data-dir>/storage/emulated/0`, shared with `MediaStore` |
| `/data/app/<pkg>/base.apk`, framework jars, fonts, tzdata, CA certs | Read-only primary APK, Runtime Pack, direct child APKs of `--packages-dir`, and `--device-config` |
| `/proc`, `/sys`, `/system/build.prop`, `/system/bin` | Read-only synthetic nodes reflecting the current process, virtual device properties, and virtual shell binaries |
| `/dev` | Forwards only `null`, `zero`, `random`, `urandom`, and guest-allocated PTYs (`/dev/ptmx`, `/dev/pts/N`, `/dev/tty`) |

- **Path confinement**: `src/platform/app_paths.cpp` enforces directory boundaries using step-by-step directory descriptors with `O_NOFOLLOW`. Symlinks created inside private app storage are stored virtually and resolved strictly within the app tree (up to 40 hops). Java (`UnixFileSystem`, NIO, `ApkAssets`, `FileObserver`, SQLite `ATTACH`/`VACUUM INTO`) and native file openings pass through the same policy checks.
- **Explicit host file access**: Desktop SAF file dialogs (or `artlet ctl picker` / pre-seeded `system/picker-queue.txt` in headless mode) import opened files into the data directory and scope save/directory grants to the active session.
- **User-space SELinux**: `android.os.SELinux` and virtual ADB `getenforce` report guest `Enforcing` semantics (`id -Z`, `/proc/self/attr/current`, read-only node protection) in user space without modifying the host kernel.

> **Trust Boundary**: Run **trusted APKs only**. Java, Host ART, host JNI, and guest native libraries execute inside a single user-space process inheriting the host user's OS privileges. Path mediation covers intercepted entry points, not arbitrary raw host syscalls in native x86_64 binaries or kernel-level sandboxing.

---

## 6. Core Engineering Guardrails

1. **Engine / Runtime Pack separation**: `runtime/` builds and packages a locked AOSP 17 (`android-17.0.0_r2`, API 37) Host ART + Framework archive (`manifest.json`). The C++ engine builds standalone with CMake in seconds and loads any compatible Runtime Pack via `include/artlet/runtime_api.h` and the JNI Invocation API.
2. **JNI ABI verification**: Android Framework classes rely heavily on `@FastNative` and `@CriticalNative` calling conventions. Host JNI registrations must match DEX annotations and pack manifests.
3. **Portable host layer (`src/platform/`)**: Host OS primitives go through the PAL—no scattered Linux-only syscalls in core logic, and no hardcoded `4096` page sizes (always query `pal::page_size()`).
4. **Dual rendering paths**: Both deterministic Skia CPU rasterization (`--renderer cpu`) and accelerated host GPU rendering (`--renderer gpu` via Linux EGL/GLES or macOS ANGLE Metal + `IOSurface`) implement the same `FrameBuffer` / `ANativeWindow` / `AHardwareBuffer` contracts.
