# Artlet Compatibility Matrix

This document summarizes Artlet's current compatibility across **native libraries (`.so` / NDK ABI)**, **Android Framework JNI**, and **Android system services**, against the Android 17 (`android-17.0.0_r2`, API 37) runtime baseline and Android NDK r28 (API 35) sysroot.

---

## 1. Native Libraries (`.so` / NDK ABI)

The matrix covers **26** public `.so` libraries in the Android NDK r28 (API 35) ARM64 sysroot. The static audit (`scripts/audit_ndk_abi.py`) finds the same **2,997** registered symbols on **Linux ARM64 (Dynarmic)** and **macOS ARM64 (Rewriter)**. The GLES libraries dispatch dynamically through `HostGlesDispatch`. Linux x86_64 (`GuestLoader`) shares the same Bionic and NDK adaptation layer.

Of the 26 public NDK libraries, **11 are complete or symbol-complete**, **5 are functional**, **3 are partial**, **1 is app-bundled**, **1 is unimplemented**, and **5 are out of scope / deprecated**.

| Library | ARM64 Symbol Coverage | Status | Notes |
| --- | ---: | --- | --- |
| `libm.so` | 286 / 286 (100.0%) | Complete | Full single, double, extended-precision, and complex math routines |
| `liblog.so` | 18 / 18 (100.0%) | Complete | Full Android logging API |
| `libdl.so` | 12 / 12 (100.0%) | Complete | FD offsets, reserved address ranges, shared RELRO, linker namespaces, `dlvsym`, cross-DSO CFI, and physical `dlclose` |
| `libz.so` | 85 / 85 (100.0%) | Complete | All public exports including `inflateBack` callbacks, `gz*` I/O, and VFS path mapping |
| `libstdc++.so` | 13 / 13 (100.0%) | Complete | Legacy Android system C++ runtime stub (`operator new/delete`, `std::nothrow`, thread-safe `__cxa_guard_*`) |
| `libnativehelper.so` | 6 / 6 (100.0%) | Complete | `AFileDescriptor_*` and `JNI_{GetDefaultJavaVMInitArgs,CreateJavaVM,GetCreatedJavaVMs}` |
| `libsync.so` | 3 / 3 (100.0%) | Complete | `sync_merge`, `sync_file_info`, `sync_file_info_free` (native `SYNC_IOC_*` on Linux; signaled-fence fallback on macOS) |
| `libicu.so` | 306 / 306 (100.0%) | Complete | Android 12+ stable NDK ICU C ABI backed by Runtime Pack `libicu` (including callback bridges) |
| `libaaudio.so` | 70 / 70 (100.0%) | Complete | SDL3 shared PCM playback/capture, data & error callbacks (no exclusive MMAP or spatial audio) |
| `libOpenSLES.so` | 56 / 56 (100.0%) | Symbol-complete | PCM playback/capture, `AndroidConfiguration`, Java routing, URI/AndroidFD playback, compressed decoding, and ADTS queues |
| `libandroid.so` | 352 / 352 (100.0%) | Symbol-complete | `AAsset*`/`AConfiguration*`, `ALooper`, `AChoreographer`, input events & `AInputReceiver`, `AHardwareBuffer`, `ASurfaceTexture`, `ANativeWindow`, `ASurfaceControl`/`ASurfaceTransaction` (41 APIs), `ANativeActivity`, `ASensor*`, `ASharedMemory`, `ATrace`, `AThermal`, `APerformanceHint`, `AFont*`, `APermissionManager`, network/DNS handles, and OBB mounting |
| `libc.so` | 1,379 / 1,434 (96.2%) | Functional | POSIX & Bionic ABI, pthreads/C11 threads, fortified `*_chk` wrappers, sockets & DNS resolver (`res_*`), `splice`/`tee`/`vmsplice`, named semaphores, timers, directory traversal, `stdio`/wide-char/`funopen` cookie streams, guest frame-pointer `backtrace`, Android `tzdata` (`tzalloc`/`localtime_rz`), virtual process groups/sessions, PTYs (`/dev/ptmx`), and `RLIMIT_NOFILE`/`RLIMIT_FSIZE`. Excludes multi-process `fork`/`exec` job control, System V IPC, per-network DNS cache, and DWARF C++ exception unwinding across host boundaries |
| `libnativewindow.so` | 27 / 31 (87.1%) | Functional | `ANativeWindow` (transforms, dataspace, frame rate, `tryAllocateBuffers`) and `AHardwareBuffer`; omits 4 cross-process `Parcel` helpers |
| `libEGL.so` | 49 / 73 (67.1%) | Functional | EGL 1.4/1.5 contexts, surfaces, `EGLImageKHR`, and sync fences |
| `libGLESv2.so` | Dynamic (204 symbols) | Functional | Forwarded by name via `HostGlesDispatch` to host EGL/GLES or ANGLE Metal |
| `libGLESv3.so` | Dynamic (418 symbols) | Functional | Forwarded by name via `HostGlesDispatch` to host EGL/GLES or ANGLE Metal |
| `libmediandk.so` | 106 / 304 (34.9%) | Partial | Typed `AMediaFormat` accessors and synchronous AVC/HEVC codecs with surface output. `AMediaExtractor` exposes an empty extractor and rejects data sources. DRM schemes, container demuxing, muxing and asynchronous codec callbacks are unavailable. |
| `libjnigraphics.so` | 6 / 39 (15.4%) | Partial | Full `AndroidBitmap_*` family (6/6, including `getHardwareBuffer` and PNG `compress`); omits `AImageDecoder_*` (33) |
| `libc++.so` | App-bundled | App-bundled | Linker script (`INPUT(-lc++_shared)`) in the NDK; apps ship `libc++_shared.so` or link statically over Artlet's Bionic/locale/`dl_iterate_phdr` base |
| `libvulkan.so` | 180 / 233 (77.3%) | Partial | Vulkan 1.0 and 1.1 core entry points, selected KHR aliases, Android surfaces and FIFO swapchains. See [Guest Vulkan](#guest-vulkan). |
| `libcamera2ndk.so` | 0 / 72 (0.0%) | Unimplemented | NDK Camera2 API |
| `libGLESv1_CM.so` | 0 / 278 (0.0%) | Out of scope | Legacy fixed-function OpenGL ES 1.x |
| `libOpenMAXAL.so` | 0 / 44 (0.0%) | Out of scope | Superseded by `libmediandk.so` |
| `libbinder_ndk.so` | 0 / 148 (0.0%) | Out of scope | Multi-process NDK Binder IPC (Artlet is a single-process container) |
| `libneuralnetworks.so` | 0 / 69 (0.0%) | Out of scope | NNAPI hardware delegation (deprecated in Android 15; ML frameworks fall back to CPU) |
| `libamidi.so` | 0 / 14 (0.0%) | Out of scope | Hardware MIDI device API |

### Shared graphics buffers

Linux HWUI can export a single-plane DMA-BUF to the SDL GLES renderer. An
independent GPU copy preserves the Skia surface for partial redraws. Native
fences order the copy before sampling when available. Otherwise the producer
finishes the copy before publishing it. Check `sharedDmaBufFrames` and
`dmabufPresents` in `ctl status` to confirm this path.

When DMA-BUF export is unavailable, including on WSLg with Mesa D3D12, a
compatible pack and the SDL GLES renderer can share EGLImages on the same
EGL display. Check `eglPlatform` for `window_egl`, and compare increases in
`sharedEglImageFrames` and `eglImagePresents`. Normal presentation does not
download the image. Snapshots, pixel fingerprints for VSync diagnostics and
a software presentation fallback can increase `eglImageReadbacks`. Older packs
and incompatible displays can still present through the RGBA callback.

Single-layer RGBA8 `AHardwareBuffer` allocations support GPU sampling and
framebuffer usage. GLES textures and renderbuffers created from the same
allocation share an EGLImage within the process, including across independent
contexts. Use an EGL fence between GPU producers and consumers. Hosts with
`EGL_ANDROID_native_fence_sync` can also pass an exported acquire fence to
`AHardwareBuffer_lock`. CPU writes complete synchronously at unlock.
Cross-process handles transfer CPU mappings only. Explicit
`SurfaceControl.Transaction.setBuffer` submissions still take a CPU snapshot.

### Graphics diagnostics

`artlet doctor` checks the host Vulkan driver. In a running process,
`artlet ctl status` reports separate stages under `graphics`.

| Field | Meaning |
| --- | --- |
| `guestVulkan.probed` | A feature query or Vulkan operation has initialized the probe. Reading status alone leaves this false. |
| `guestVulkan.probeDevice`, `probeType`, `probeReason` | Device used for capability reporting and the reason for any missing hardware declaration. |
| `guestVulkan.device`, `type` | Device used for the most recent successful swapchain creation. An empty name means the APK has yet to create a swapchain. |
| `guestGles.renderer`, `version` | GL strings from a guest EGL context. The workaround flags describe the driver policy for that context. |
| `guestGles.transfer`, `guestVulkan.transfer` | Most recent publication for each API. Values are `gpu_shared`, `staging_ahb` (CPU-backed buffer), `readback_rgba` or `inactive`. |
| `guestGles.fallbackReason`, `guestVulkan.fallbackReason` | Reason for staging or readback, such as `sharing_disabled`, `pack_missing_buffer_draw`, `surface_not_eligible` or `mesa_d3d12_shadow`. |
| `presentPath`, `presentFallbackReason` | Last successful window delivery through `metal`, `dma_buf`, `egl_image`, `sdl_upload` or `sdl_resize`. An SDL upload distinguishes an incoming RGBA frame from a failed direct presentation. |

These fields summarize the process. Counters include all surfaces, including
earlier transfers that used a different path. For example, software Vulkan can
publish a CPU-backed buffer while the final window uses an EGLImage.

### Guest GLES

On the GPU renderer, eligible EGL window surfaces publish a GPU copy to HWUI
through a shared buffer. This requires a runtime pack with the buffer drawable,
a compatible GLES 3 copy context and EGLImage support. A software Canvas in the
parent window can still use GPU layer composition. A CPU renderer, an older pack,
a SurfaceTexture consumer or a failed image copy uses the pixel path. Set
`ARTLET_GLES_SHARING=0` to force that path independently of Vulkan.

On Mesa D3D12, explicit LOD shadow comparisons can lose linear filtering.
Artlet uses implicit sampling for literal level-zero `textureLod` calls on
directly declared `sampler2DShadow` uniforms. This preserves filtering for
single-level shadow maps. Implicit sampling can select a different mip
level on multi-level maps. Set `ARTLET_D3D12_SHADOW_FILTER=0` to retain
the original lookups.

On Mesa D3D12 23.2.x, the same shader pattern also selects pixel readback
for window swaps in that EGL context. This is a compatibility heuristic.
During testing on 23.2.1, parts of multi-pass 3D scenes disappeared
intermittently with shared presentation, even with the filter change
disabled. The failure was visible in the guest framebuffer before
composition. Pixel swaps avoided the failure in the tested scenes at
the cost of a full frame readback. Set `ARTLET_GLES_SHARING=1` to try
shared presentation explicitly. Other contexts can still share images.

On macOS the ANGLE Vulkan backend also needs image export and a direct MoltenVK
driver exposing the legacy `vkGetMTLTextureMVK` entry point for cross-display
sharing. A compatible driver queue and ANGLE Metal shared event support allow
GPU waits across displays. The ANGLE Metal backend can use EGL fences directly.

In `artlet ctl status`, compare changes in `graphics.eglSwaps`, `glesSharedFrames`
and `glesReadbacks` on the producer side. On the compositor side, check
`gpuBufferDraws`, `bufferDrawFailures` and `bufferReadbacks`. A window can redraw
the same buffer or skip intermediate submissions. Final display delivery is
independent. The counter `rgbaGpuFrames` counts full-window RGBA publications.

`glesAsyncFrames` counts copies published with an acquire fence. The optional
RenderThread callback queues a GPU wait (`gpuAcquireWaits`) or waits for a
producer fence on the host (`bufferClientWaits`). An older drawable can use
the client wait before recording. A driver without fencing can complete the
copy synchronously on the producer.

### Guest Vulkan

Artlet provides a virtual `libvulkan.so` for APKs. The loader supports Vulkan
1.0 and exposes the 1.1 core commands when the host exports the required entry
points. Each physical device reports at most the version it supports. The NDK
count measures symbol coverage. It does not establish Vulkan conformance.

The bridge implements `VK_KHR_surface`, `VK_KHR_android_surface`,
`VK_KHR_get_surface_capabilities2` and `VK_KHR_swapchain`. Where 1.1 is available,
1.0 clients can enable selected KHR extensions promoted to 1.1, including
`VK_KHR_get_physical_device_properties2`, `VK_KHR_get_memory_requirements2` and
`VK_KHR_bind_memory2`. Device groups contain one GPU and support local present
only. Swapchain image aliasing is unavailable.

The selected driver determines support for memory budgets, image format lists,
mirror clamp, driver properties, ASTC HDR and ASTC decode modes, scalar block
layout, viewport index and layer outputs, 64-bit shader atomics and
`VK_KHR_shader_float16_int8`. Query arithmetic features independently of 16-bit
storage. Use the guest extension enumerators for the available names and
enable the extensions at device creation.

The first Vulkan query checks the host driver. If the loader, instance or
graphics queue is unavailable, guest instance creation returns
`VK_ERROR_INCOMPATIBLE_DRIVER`. Artlet ships no software Vulkan driver.
An installed CPU driver can run guest Vulkan without advertising hardware
acceleration. Android `PackageManager` exposes `android.hardware.vulkan.level`
and `android.hardware.vulkan.version` only when one GPU satisfies the
[Android hardware level requirements](https://developer.android.com/reference/android/content/pm/PackageManager#FEATURE_VULKAN_HARDWARE_LEVEL).
Level 0 requires ETC2. Level 1 requires the additional feature set on that same
device. The advertised version is capped at 1.1. Compute and dEQP levels are
unadvertised.

- Linux loads `libvulkan.so.1`. The selected ICD can be a GPU driver or a software
  implementation such as Mesa lavapipe. Check the device name in the
  `[Artlet][Vulkan]` swapchain log.
  If character textures appear corrupted on Intel Linux, compare
  `vulkaninfo` with `vk_require_astc=true vulkaninfo` on the same GPU. On
  Lunar Lake with Mesa 26.2.4, this switched `textureCompressionASTC_LDR`
  from false to true and restored the textures. To use the driver's ASTC
  emulation for one launch, prefix the Artlet command with
  `vk_require_astc=true`. Artlet leaves the driver setting unchanged.
- Apple Silicon loads `libMoltenVK.dylib` directly. The Homebrew installation
  (`brew install molten-vk`) is supported. The loader and driver are optional for GLES apps.
  With `VK_EXT_layer_settings`, Artlet requests concurrent Metal compilation and
  LZ4 compression of retained MSL for its own instances. Explicit
  `MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION` and
  `MVK_CONFIG_SHADER_COMPRESSION_ALGORITHM` values take precedence.
  A serialized MoltenVK cache can require Metal library compilation on import.
  Pipeline creation remains synchronous.
- Guest cache imports are synchronous by default. On macOS,
  `ARTLET_VULKAN_ASYNC_CACHE=1` allows one ordinary cache per device larger
  than 32 MiB and up to 512 MiB to import in the background. The header must
  match the GPU and driver UUID. Artlet copies the input before returning
  and uses a live driver cache while loading a second cache. The driver
  merges the latter into the live cache under exclusive access. Export,
  explicit merge and teardown wait for completion. If the background import
  or merge fails, pipeline creation can still use the live cache. Subsequent
  exports and explicit merges involving that cache report an error until
  the guest destroys it. A cold import can increase peak memory and cause
  additional compilation on first use. Check
  `ARTLET_TRACE_VULKAN=1` for import, merge and export timings.
- `ARTLET_VULKAN_ASYNC_CACHE=snapshot` uses the same background import.
  When a guest queries the cache during import, Artlet keeps the original
  serialized data available for repeated queries. An undersized buffer
  receives zero bytes and `VK_INCOMPLETE`, matching MoltenVK. After the
  import completes, the next pipeline creation or merge into that cache
  switches exports to the live driver cache. Until then, the input copy
  stays in memory and exports omit entries compiled during this launch.
  Explicit merges and destruction still wait for the worker. This mode
  can reduce startup delays for apps that export their cache during loading.
  It does not shorten Metal compilation.
- Vulkan surface capabilities use the dimensions set by
  `ANativeWindow_setBuffersGeometry` when both are positive. The compositor
  scales the buffer to the layer bounds. Resetting both dimensions to zero
  restores the consumer default. The swapchain resolution may therefore
  differ from the display size passed to `--size`.
- `--renderer` selects the Android UI renderer. `ARTLET_ANGLE_BACKEND` selects the
  macOS guest GLES backend. Neither setting forces an APK to use Vulkan.
- FIFO swapchains support 2–4 single-layer RGBA8 or BGRA8 images. The GPU
  renderer can composite SurfaceView layers through an internal `AHardwareBuffer`
  on Linux with linear DMA-BUF export and EGL import, or on macOS with Metal
  texture export and ANGLE Metal. A presentation worker waits for the GPU
  copy or blit and releases the image after publishing its snapshot. Guests
  can render into other swapchain images concurrently. BGRA8 sRGB, unsupported
  formats or drivers, CPU rendering and older runtime packs use synchronous
  readback.
- In `artlet ctl status`, check `graphics.vulkanSharedFrames` and
  `graphics.gpuBufferDraws` for GPU publication and HWUI sampling.
  `vulkanReadbacks` counts staged presentations. `rasterBufferDraws` counts
  CPU-backed drawable samples and `bufferDrawFailures` counts failed imports.
  The compositor can skip or replay a frame. These counts can differ.
  Set `ARTLET_VULKAN_SHARING=0` to force the original RGBA path.
- Guest Vulkan hardware buffer import/export extensions, external synchronization,
  validation layers and custom allocation callbacks remain unsupported. The
  bridge uses the driver's default allocator.

### Key Native Subsystem Notes

- **Compositor & `SurfaceControl` transactions**: Java `SurfaceControl.Transaction` and NDK `ASurfaceTransaction` share one in-process window compositor supporting buffers, solid colors, parent/child hierarchy, crop, scale, flip, rotation, Z-order, alpha, and commit/complete callbacks. Composition is currently full-frame 8-bit SDR.
- **Shared memory & OBB archives**: Java `SharedMemory` and NDK `ASharedMemory` share size and protection tracking (`memfd` on Linux, unlinked anonymous temporary files on macOS). OBB mounting (`AStorageManager`) supports unencrypted FAT12/16/32 images and ZIP expansion archives (up to 65,536 entries / 4 GiB unpacked) published read-only under `/mnt/obb/<id>`.
- **OpenSL ES audio**: Supports PCM buffer queues, recording, `SLDataFormat_MIME` playback from VFS paths / `file:` URIs / `AndroidFD` slices, cleartext HTTP downloads (up to 32 MiB when `INTERNET` is declared), and ADTS AAC `AndroidBufferQueue` decoding to PCM. See [MEDIA.md](MEDIA.md) for codec details.

---

## 2. Android Framework JNI

Audited by `scripts/audit_framework_jni.py` against the Android 17 (`android-17.0.0_r2`) Runtime Pack bootclasspath and startup `RegisterNatives` bindings:

| Layer / Package | Coverage | Notes |
| --- | --- | --- |
| Core `libcore` (`libart`, `libopenjdk`, `libjavacore`, `libicu`, `libjavacrypto`) | 105 classes / 1,381 methods (100%) | Provided directly by the Host ART Runtime Pack |
| `android.content` | 96 / 99 (97.0%) | `AssetManager`, `Resources`, `XmlBlock`, and APK asset/resource loading |
| `android.graphics` | 949 / 1,028 on Linux (92.3%) | Skia `Canvas`, `Paint`, `Path`, `Bitmap`, `Typeface`, HWUI `RenderNode`, `AnimatedImageDrawable`, `AnimatedVectorDrawable` |
| `android.util` | 25 / 33 (75.8%) | `Log`, `EventLog`, `StatsLog` stub |
| `android.opengl` | Core set registered | `EGL10`, `EGL14`, `GLES20`, `GLES30` bridged to host GLES / ANGLE |
| `android.view` | Runtime Pack + engine JNI | `Surface`, `SurfaceControl`, `SurfaceTexture`, `Choreographer`, `InputQueue`, motion/key events |
| `android.os` | Runtime Pack + engine JNI | `Parcel`, `Binder`, `MessageQueue`, `SharedMemory`, `Process`, `Debug`, `SystemProperties`, `SELinux` |
| `android.media` | Audio + `ImageReader` + optional HW video | `AudioTrack`, `AudioRecord`, `AudioSystem`, and `SoundPool` (15 lazy-registered JNI methods, up to 32 active streams) over SDL3; in-memory `ImageReader` (`YUV_420_888`, `JPEG`/`BLOB`, `RGBA_8888`, `PRIVATE`) backed by `HardwareBuffer`; synchronous AVC/HEVC `MediaCodec` when `ARTLET_HW_VIDEO=ON` (see [MEDIA.md](MEDIA.md)). `MediaExtractor`, `MediaPlayer`, and `MediaDrm` are stubbed or partial |
| `android.hardware` | Simulated Camera2 | In-process `LIMITED`-level Camera2 (`CameraMetadataNative`, `SurfaceUtils`, `ICameraService`/`ICameraDeviceUser`, CameraX compatible) backed by static image or synthetic test-card sources configured via `--device-config` (empty by default), plus optional loopback RTMP/H.264 live camera ingest (`--camera-rtmp back\|front\|both`) decoded via hardware AVC (`VideoToolbox` / `NVDEC` / `oneVPL`) with automatic static/synthetic fallback. Legacy Camera1, direct physical webcam passthrough, and physical sensors are unimplemented |
| `renderscript`, `drm`, `mtp` | Stubbed / Unimplemented | Minimal `RenderScript` stub (`librs_jni` fallback); no hardware DRM or MTP passthrough |

---

## 3. Android System Services

Artlet reuses AOSP host implementations where possible, maps desktop capabilities cleanly to host resources, and degrades missing hardware according to standard Android no-hardware contracts:

| Category | Services / Components | Status | Behavior & Scope |
| --- | --- | --- | --- |
| App Lifecycle & Packages | `ActivityManager`, `ActivityTaskManager`, `PackageManager`, `PendingIntent`, `IntentSender` | Implemented | Single-process multi-Activity back stack (including translucent overlays), `recreate()`, primary APK + `--packages-dir` catalog, Android 9+ `AppComponentFactory`, same-process bound services & broadcasts |
| Data & Storage | `ContentResolver`, `ContentService`, `Settings`, `SharedPreferences`, `SQLite` / Room, `FileObserver` | Implemented | `Settings` (`System`/`Secure`/`Global`), `ContentObserver`, `inotify` (Linux) / `kqueue` (macOS), isolated VFS mount table |
| Window & Input | `WindowManager`, `DisplayManager`, `InputMethodManager`, `ClipboardManager` | Implemented | SDL3 Freeform window resize & configuration changes, configurable `WindowInsets` & system bars, keyboard/mouse/wheel/IME text commit, host clipboard |
| Files, Media & SAF | `StorageManager`, `StorageStatsManager`, `DownloadManager`, `MediaStore`, SAF picker | Implemented | SQLite-backed `downloads` (async HTTP) and `media` providers; native SDL3 file dialog on desktop or `ctl picker` in headless mode |
| Audio, Network & Crypto | `AudioManager`, `ConnectivityManager`, `DnsResolver`, `AndroidKeyStore`, `CookieManager` | Implemented | Audio focus/routing/volume + SDL3 streams; AOSP trust store + OkHttp/WebSocket + `ctl network` fault injection; AES-GCM encrypted local persistence |
| Web & Hardware Video | `WebView`, `WebStorage`, `MediaCodec` (AVC / HEVC) | Optional | [Single-process Android WebView](WEBVIEW.md) with HWUI GPU drawing or software fallback and optional [hardware video codecs](MEDIA.md) |
| Virtual Device Profile | `WifiManager`, `LocationManager`, `BluetoothManager`, `CameraManager`, `BatteryManager`, `PowerManager`, `KeyguardManager`, `UsbManager`, `Build.*` | Simulated | Driven by `--device-config <json>` (or `<data-dir>/device-env.json`) with live `ctl device reload`; includes `LIMITED`-level Camera2 front/back virtual cameras (`cameras.back` / `cameras.front` with static image, synthetic fallback, or loopback RTMP/H.264 live ingest via `--camera-rtmp`); defaults to safe empty state without host hardware passthrough |
| No-Hardware Fallbacks | `TelephonyManager`, `SubscriptionManager`, `SensorManager`, `NotificationManager`, `Vibrator`, `JobScheduler`, `AlarmManager` | Contract fallback | No SIM, empty sensor list, lightweight local or no-op notifications/vibration/jobs |
| Shortcuts & Routing | `ShortcutManager`, `MediaRouter` | Partial | In-process dynamic shortcut CRUD and default local audio/video routing (no launcher pinning or wireless cast) |
| Unsupported | Cross-app multi-process IPC, async `MediaCodec` callbacks, physical camera/BLE/GPS passthrough, GMS / Widevine DRM | Unimplemented | — |

---

## 4. Auditing & Diagnostics Quick Reference

`scripts/audit_ndk_abi.py --apk app.apk` separates standalone PIE helper executables packaged as `.so` files from shared libraries so helper imports do not skew DSO gap counts.

```bash
# 1. Audit NDK .so symbol coverage (append --apk app.apk to inspect an APK's arm64-v8a imports)
python3 scripts/audit_ndk_abi.py --ndk "$ANDROID_NDK_ROOT"

# 2. Audit Android Framework JNI coverage against a Runtime Pack
python3 scripts/audit_framework_jni.py --runtime-pack "$ARTLET_RUNTIME_PACK"

# 3. Export a Markdown API gap report from an APK run (--compat trace is enabled by default)
artlet --apk app.apk --runtime-pack "$ARTLET_RUNTIME_PACK" --data-dir ./run
python3 scripts/compat_report.py ./run -o report.md

# 4. Load and hot-reload a custom virtual device profile
artlet --apk app.apk --runtime-pack "$ARTLET_RUNTIME_PACK" --data-dir ./run --device-config device.json
artlet ctl --data-dir ./run device reload
```
