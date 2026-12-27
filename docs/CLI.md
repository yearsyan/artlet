# CLI & Environment Variable Reference

Complete reference for the `artlet` command-line interface, control subcommands (`artlet ctl`), diagnostics (`artlet doctor`, `artlet prepare`), and runtime environment variables.

For architectural context, see [ARCHITECTURE.md](ARCHITECTURE.md). Subsystem-specific details are documented in [COMPATIBILITY.md](COMPATIBILITY.md), [MEDIA.md](MEDIA.md), and [WEBVIEW.md](WEBVIEW.md).

---

## 1. Command Overview & Exit Codes

```text
artlet <app.apk> [options]
artlet --apk <app.apk> [options]
artlet ctl [--data-dir <dir>] <subcommand> [args]
artlet doctor [--runtime-pack <dir>] [--webview-plugins <dir>]
artlet prepare [--runtime-pack <dir>]              # macOS only
artlet --version | -V
artlet --help | -h
```

All long options accept both `--flag value` and `--flag=value`.

### Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | Normal completion (app exited cleanly without uncaught errors, `ctl` succeeded, `doctor` found a valid Runtime Pack, or `prepare` loaded all libraries). |
| `1` | Runtime failure: backend/VM/window initialization failed, app recorded an uncaught exception during execution, `ctl` RPC/connection/I/O error, `ctl wait-for` timed out (`matched: false`), `doctor` could not resolve a valid Runtime Pack, or `prepare` failed to load a library. |
| `2` | Invalid CLI usage, missing required arguments, conflicting flags, or out-of-range option values. |
| `124` | Forced exit after the standalone CLI shutdown watchdog timed out (Java teardown hung or `DestroyJavaVM` stalled past 4 s). |
| `137` | Process terminated by the memory watchdog (`--max-memory` / `ARTLET_MAX_MEMORY`) after physical memory footprint sustained above the configured hard limit. |

---

## 2. Configuration Precedence & Path Discovery

Launch configuration resolves in strict order:

```text
CLI flag  >  Environment variable  >  Auto-discovery  >  Built-in default
```

Explicit CLI or environment paths are **fail-fast**: Artlet does not silently fall back to an auto-discovered path if an explicitly configured directory or manifest is missing or invalid.

| Resource | Resolution Order |
| --- | --- |
| **Runtime Pack** | 1. `--runtime-pack <dir>` → 2. `ARTLET_RUNTIME_PACK` → 3. `<exe_dir>/runtime` |
| **Container Data Dir** (launch) | 1. `--data-dir <dir>` → 2. `--ephemeral` (cannot combine with `--data-dir`) → 3. `ARTLET_DATA_DIR` → 4. `<state_root>/apps/<sanitized-stem>-<12-hex-hash>` |
| **Container Data Dir** (`artlet ctl`) | 1. `--data-dir <dir>` → 2. `ARTLET_DATA_DIR` → 3. Single live `artlet.sock` auto-discovered under `<state_root>/apps/*/` (errors if 0 or >1 live instances exist) |
| **WebView Plugins Dir** | 1. `--webview-plugins <dir>` → 2. `ARTLET_WEBVIEW_PLUGINS` → 3. `<exe_dir>/plugins` → 4. `<exe_dir>/../plugins` |
| **Device Profile JSON** | 1. `--device-config <json>` → 2. `ARTLET_DEVICE_CONFIG` → 3. `<data-dir>/device-env.json` → 4. Built-in defaults |
| **Framework JAR/DEX** | 1. `ARTLET_FRAMEWORK_JAR` → 2. `ARTLET_FRAMEWORK_DEX` → 3. `<exe_dir>/artlet-framework.{jar,dex}` → 4. `<runtime_pack>/framework/artlet-framework.{jar,dex}` |

`<state_root>` resolves to `$XDG_DATA_HOME/artlet` (when `XDG_DATA_HOME` is an absolute path), otherwise `$HOME/.local/share/artlet`.

---

## 3. Launching APKs (`artlet <app.apk> [options]`)

### 3.1 Target & Paths

| Flag | Value | Default | Env Var | Description |
| --- | --- | --- | --- | --- |
| `--apk` | `<path>` | *(required)* | — | Path to the Android APK. May also be passed as a single bare positional argument `<app.apk>`. |
| `--entry` | `<class>` | APK launcher Activity | — | Override the initial Activity class name to launch. |
| `--runtime-pack` | `<dir>` | `<exe_dir>/runtime` | `ARTLET_RUNTIME_PACK` | Path to a compatible Host ART Runtime Pack (must share the CLI's `MAJOR.MINOR` version and `runtime-api`). |
| `--data-dir` | `<dir>` | `<state_root>/apps/<apk-hash>` | `ARTLET_DATA_DIR` | Isolated per-instance container directory backing `/data`, `/sdcard`, `artlet.sock`, and `artlet-compat.json`. Mutually exclusive with `--ephemeral`. |
| `--ephemeral` | *(flag)* | off | — | Allocate a temporary container directory under `TMPDIR` (or `/tmp`) and delete it on exit. Cannot be combined with `--data-dir`. |
| `--packages-dir` | `<dir>` | *(none)* | `ARTLET_PACKAGES_DIR` | Existing directory of additional single-level APKs exposed read-only to `PackageManager` (`HostPackageCatalog`). |
| `--device-config` | `<json>` | `<data-dir>/device-env.json` | `ARTLET_DEVICE_CONFIG` | Virtual device profile JSON (device identity, Wi-Fi, Location, Bluetooth, static Camera2 images, system bars). |

### 3.2 Display & Window

| Flag | Value | Default | Env Var | Description |
| --- | --- | --- | --- | --- |
| `--width` | `240..4096` | `1080` | — | Virtual display width in pixels. |
| `--height` | `240..4096` | `2400` | — | Virtual display height in pixels. |
| `--size` | `<W>x<H>` | `1080x2400` | — | Shorthand setting both `--width` and `--height` (`x` or `X`, each `240..4096`). |
| `--dpi` | `120..640` | `420` | — | Virtual display density in DPI. |
| `--window-mode` | `freeform \| fixed` | `freeform` (SDL), `fixed` (headless) | — | Controls window resizing behavior. `freeform` adapts display dimensions dynamically on window resize or `ctl resize`; `fixed` keeps display dimensions locked. |
| `--refresh-hz` | `15..360` | Host display / `60` | — | Override virtual display VSync refresh rate in Hz (e.g., `60`, `90`, `120`, `144`). |
| `--max-fps` | `0..360` | `0` (uncapped) | — | Cap app frame cadence on high-refresh displays (`0` disables the cap). |
| `--virtual-status-bar` | *(flag)* | off | `ARTLET_VIRTUAL_STATUS_BAR` | Render a synthetic status bar overlay inside the virtual display. |
| `--virtual-nav-bar` | *(flag)* | off | `ARTLET_VIRTUAL_NAV_BAR` | Render a synthetic navigation bar overlay inside the virtual display. |
| `--status-bar-dp` | `0..200` | Profile default | `ARTLET_STATUS_BAR_DP` | Override status bar inset height in `dp`. |
| `--nav-bar-dp` | `0..200` | Profile default | `ARTLET_NAV_BAR_DP` | Override navigation bar inset height in `dp`. |
| `--headless` | *(flag)* | off | `ARTLET_HEADLESS` | Run without opening a host SDL3 desktop window. Required on macOS builds compiled without `-DARTLET_ENABLE_SDL=ON`. |

### 3.3 Rendering, Media & Capabilities

| Flag | Value | Default | Env Var | Description |
| --- | --- | --- | --- | --- |
| `--renderer` | `auto \| gpu \| cpu` | `auto` | `ARTLET_RENDERER` | Android UI rendering. `auto` prefers the host GPU (EGL/GLES on Linux, ANGLE Metal on macOS) and falls back to Skia CPU. APKs select [guest Vulkan](COMPATIBILITY.md#guest-vulkan) independently. |
| `--webview` | `auto \| none \| system \| <id>` | `auto` | `ARTLET_WEBVIEW` | `auto` selects an installed [Android WebView](WEBVIEW.md). `system` requests it explicitly. `none` uses the no-op provider. Other IDs select custom Java plugins. |
| `--webview-plugins` | `<dir>` | `<exe_dir>/plugins` | `ARTLET_WEBVIEW_PLUGINS` | Directory containing trusted `webview-<id>` plugins. Must exist if specified explicitly. |
| `--audio` | `auto \| sdl \| off` | `auto` | `ARTLET_AUDIO` | Host audio backend. `auto` enables SDL3 audio for windowed runs and disables it in `--headless`; `sdl` enables SDL3 audio even in `--headless`; `off` (or any other value) uses a nominal-rate silent clock. |
| `--hw-video` | `1 \| 0` | `1` (probed) | `ARTLET_HW_VIDEO` | Set to `0` to disable hardware AVC/HEVC codecs (VideoToolbox / NVENC+NVDEC / oneVPL) in `MediaCodec`, `scrcpy`, and live camera ingest. Any other value leaves hardware probing enabled. See [MEDIA.md](MEDIA.md). |
| `--camera-rtmp` | `off \| back \| front \| both` | `off` | `ARTLET_CAMERA_RTMP` | Enable the in-process loopback-only (`127.0.0.1`) publish-only RTMP/H.264 live camera receiver for the selected Camera2 slot(s). Stream URL: `rtmp://127.0.0.1:<port>/live` with stream key `back` or `front`. Synthesizes default `1280x720@30` camera metadata for enabled slots when omitted from `--device-config`, and falls back to static/synthetic frames when disconnected or stalled (>750 ms). Requires hardware AVC decoding. |
| `--camera-port` | `auto \| 1..65535` | `1935` | `ARTLET_CAMERA_PORT` | Loopback TCP port for `--camera-rtmp` (`auto` binds an ephemeral port on `127.0.0.1` and prints it in the startup line). |
| `--camera-fit` | `cover \| contain` | `cover` | `ARTLET_CAMERA_FIT` | Aspect-ratio fit mode for live camera frames (`cover` center-crops; `contain` letterboxes/pillarboxes with black bars). |
| `--camera-rotation` | `auto \| 0 \| 90 \| 180 \| 270` | `auto` | `ARTLET_CAMERA_ROTATION` | Clockwise rotation applied to incoming live camera frames. `auto` delivers upright frames directly to preview surfaces (`SurfaceView`/`SurfaceTexture`) and applies sensor-orientation compensation (`(360 - orientation) % 360`) for `ImageReader`/JPEG targets so portrait Android apps see upright previews, analysis frames, and JPEGs. |
| `--adb-port` | `off \| none \| auto \| 1..65535` | `off` | `ARTLET_ADB_PORT` | Start an in-process loopback ADB device endpoint on `127.0.0.1:<port>` (`auto` binds an ephemeral port and prints it in the startup line). Enabling ADB also activates in-process logcat capture. |

### 3.4 Runtime & Diagnostics

| Flag | Value | Default | Env Var | Description |
| --- | --- | --- | --- | --- |
| `--uid` | `10000..19999` | `10000` | — | Logical Android application UID used by all in-process services and Binder identity checks. |
| `--clock` | `realtime \| controlled` | `realtime` | — | Virtual clock mode. `controlled` pauses automatic time progression so tests can drive time and VSync deterministically via `artlet ctl advance-clock`. |
| `--compat` | `trace \| counts \| off` | `trace` | — | API compatibility telemetry level. When not `off`, writes `<data-dir>/artlet-compat.json` on shutdown and serves live reports via `artlet ctl compat`. |
| `--compat-4k-pages` | `[0 \| 1 \| true \| false]` | off | `ARTLET_COMPAT_4K_PAGES` | Opt-in 4 KiB guest VM page compatibility mode on 16 KiB Apple Silicon hosts (no-op on 4 KiB Linux hosts). Accepts bare `--compat-4k-pages`, `--compat-4k-pages=<bool>`, or `--compat-4k-pages <bool>`. Reports 4 KiB guest page size (`sysconf`, `getpagesize`, `AT_PAGESZ`) and manages guest `mmap`/`mprotect`/`munmap`/`madvise`/`mincore`/`msync`/`mlock` at 4 KiB logical granularity with merged 16 KiB host protections (best-effort; sub-16 KiB write/none isolation cannot be enforced in hardware). |
| `--max-memory` | `auto \| off \| 0 \| none \| unlimited \| <size>` | `auto` | `ARTLET_MAX_MEMORY` | Process OOM watchdog limit. Sizes require a unit (`K`/`KB`/`KiB`, `M`/`MB`/`MiB`, `G`/`GB`/`GiB`, base 1024) between `64M` and `1024G`. `auto` computes `clamp(host_ram / 2, 1 GiB, 4 GiB)` (or 75% of host RAM when host RAM < 1 GiB). Dispatches Android `onTrimMemory`/`onLowMemory` at 80%. Further notifications require another 5% of the limit in growth or a drop below 75% followed by a new crossing. Sustained usage above the limit causes exit code `137`. |
| `--vsync-diag` | *(flag)* | off | `ARTLET_VSYNC_DIAG` | Enable detailed VSync and frame-scheduling telemetry queried via `artlet ctl frame-stats`. |
| `--debug-info` | `[compact \| full \| off]` | `off` | `ARTLET_DEBUG_INFO` | Render the top-left live debug HUD in SDL3 windows (FPS, frame-time graph, memory, VSync, GPU, app metadata). Bare `--debug-info` selects `compact` (and consumes a following token only if it is an explicit mode keyword: `compact`/`basic`/`mini`/`short`, `full`/`detail`/`detailed`/`verbose`, or `off`). Enabling this option also activates `F3` (toggle visibility) and `Shift+F3` (switch compact/full). |
| `-V`, `--version` | *(flag)* | — | — | Print build version, `runtime-api`, host ABI, and compiled feature flags (`sdl`, `arm64-translation`, `hw-video`, `audio-decoding`). |
| `-h`, `--help` | *(flag)* | — | — | Print concise CLI usage summary and exit `0`. |

---

## 4. Controlling Running Instances (`artlet ctl`)

`artlet ctl` communicates with a running `artlet` process over its local Unix domain socket (`<data-dir>/artlet.sock`) using JSON-RPC 2.0 (plus `SCM_RIGHTS` shared-memory framebuffers for `snapshot`) and prints the JSON `result` object to stdout.

### Global Options & Parsing Rules

- `--data-dir <dir>` (or `--data-dir=<dir>`): target a specific running instance. If omitted, `ARTLET_DATA_DIR` is checked; if still unset, Artlet scans `<state_root>/apps/*/artlet.sock` and auto-selects when exactly one live instance is running.
- `--`: stops global option parsing (and in `ctl text`, stops text option parsing so literal strings starting with `--` can be typed safely).
- `-h` / `--help`: prints usage and exits `0` (except when passed as literal text to `ctl text`).

### 4.1 Subcommands

| Subcommand | Syntax | Description |
| --- | --- | --- |
| `status` | `status` | Return running instance metadata (package name, foreground Activity, display dimensions, DPI, frame/tree counters, network state). |
| `compat` | `compat` | Print live API compatibility coverage and unimplemented-call counts (`--compat` must not be `off`). |
| `tree` | `tree [--unmerged] [--compact] [--interactive] [--annotate]` | Dump the current Android View + Compose + Accessibility UI hierarchy as JSON. `--unmerged` includes unmerged Compose semantics nodes; `--compact` trims boilerplate fields; `--interactive` filters to interactive elements; `--annotate` assigns 1-based Set-of-Mark `ref` IDs (`annotations[]`). |
| `tap` | `tap <x> <y> [--wait-idle ...]`<br>`tap <selector> [--wait-idle ...]` | Tap screen coordinates `(x, y)` or the clipped on-screen center of a matched UI node. |
| `touch` | `touch <down\|move\|up> <x> <y>`<br>`touch cancel` | Inject raw single-pointer `MotionEvent` actions for custom multi-step gestures. |
| `swipe` | `swipe <x1> <y1> <x2> <y2> [duration_ms] [--wait-idle ...]` | Continuous drag from `(x1, y1)` to `(x2, y2)` (default duration `300` ms). Real-time swipes interpolate position at display refreshes. The controlled clock uses a fixed number of steps. |
| `long-press` | `long-press <x> <y> [duration_ms] [--wait-idle ...]`<br>`long-press <selector> [--duration <ms> \| duration_ms] [--wait-idle ...]` | Press and hold at coordinates or on a matched node (default duration `650` ms; `--duration` / `--duration-ms`). |
| `scroll` | `scroll [<selector>] <--down\|--up\|--left\|--right> [--distance <px>] [--duration <ms>] [--wait-idle ...]` | Scroll the viewport or a matched scrollable container (`down`/`up`/`left`/`right` also accepted without `--`). Direction describes **content movement direction** (`--down` swipes finger upward to reveal content lower on the page). Default distance is 85% of the target axis; default duration is `320` ms. |
| `key` | `key <keycode\|name> [--wait-idle ...]` | Dispatch an Android `KeyEvent` by numeric keycode (`0..1000`) or alias (see [§4.4](#44-key-names--ime-actions)). |
| `text` | `text [<selector>] [--clear\|--replace] [--submit\|--ime-action <act>] [--wait-idle ...] [--] <string...>` | Commit text into the currently focused input or a matched editor (automatically focusing and verifying focus identity before editing). Multiple trailing arguments are joined with single spaces. `--clear` / `--replace` empties the field first; `--submit` triggers the default IME action; `--ime-action <act>` triggers a specific IME action. |
| `clear-text` | `clear-text [<selector>] [--wait-idle ...]` | Clear all text in the currently focused or matched editor. |
| `ime-action` | `ime-action [<selector>] [action] [--wait-idle ...]` | Trigger an IME editor action on the focused or matched editor (default `auto`; see [§4.4](#44-key-names--ime-actions)). |
| `resize` | `resize <width> <height> [dpi]` | Resize the virtual display in `freeform` mode (`width`/`height` `240..4096`, optional `dpi` `120..640`). |
| `advance-clock` | `advance-clock <ms>` | Advance the virtual clock by `<ms>` milliseconds and pump VSync ticks (for `--clock controlled`). |
| `network` | `network <offline \| online \| latency <0..30000> \| status>` | Toggle simulated connectivity, inject artificial network/DNS latency in ms, or query current network state. |
| `picker` | `picker set <path1> [path2...]`<br>`picker <cancel \| clear>` | Pre-populate, cancel, or clear the queued document/file picker response used when an APK launches a system document picker intent. |
| `device reload` | `device reload` | Hot-reload the virtual device profile JSON (`--device-config` or `<data-dir>/device-env.json`) and notify active Location, Wi-Fi, and Bluetooth listeners. |
| `camera status` | `camera status` | Query the loopback RTMP live camera ingest status (listening port, active publisher, state, codec, hardware decoder backend, resolution, FPS, frame age, queue/drop counters). |
| `wait-idle` | `wait-idle [mode] [--timeout-ms <1..600000>] [--after-input <seq>]` | Block until the app reaches the requested idle barrier (`main`, `frame`, `ui`, `test`, or `stable`; default `ui`, default timeout `2000` ms). `--timeout` is an alias for `--timeout-ms`. |
| `wait-for` | `wait-for [<selector>] [--gone] [--activity <substr>] [--change] [--since-tree-version <v>] [--since-frame <id>] [--timeout-ms <ms>] [--interval-ms <ms>] [--include-tree] [--compact] [--interactive]` | Wait non-blockingly until a UI selector appears (or disappears with `--gone`), the foreground Activity matches `<substr>`, or the tree/frame advances. Exits `0` if matched, `1` on timeout (`matched: false`). |
| `snapshot` | `snapshot <out.png> [--unmerged] [--compact] [--interactive] [--annotate] [--max-dim <128..4096>] [--scale <0.1..1.0>]` | Atomically capture the current UI tree and RGBA framebuffer, write `<out.png>`, and print snapshot metadata + tree JSON to stdout. See [§4.5](#45-snapshots--set-of-mark). |
| `frame-stats` | `frame-stats [--reset] [--samples]` | Query VSync scheduling telemetry. `vsync.requestToDispatchMs` measures the time from the first request to dispatch. `vsync.lateLatchesTotal` counts real-time requests served on a pulse whose boundary had just passed. |
| `stop` | `stop` | Request graceful Activity teardown and process exit. |

With `--vsync-diag`, frame timing runs independently of view-tree inspection. Tree timings are zero on frames without an inspection. Metal pixel sampling runs asynchronously. The `frames.visualPending` counter includes queued and active samples. `frames.visualSkippedTotal` counts failed or skipped samples since reset. A frame with `visualSampled=false` and `fingerprintNs=-1` has no pixel result yet or was skipped. Its `visualChanged=false` does not establish that the image was unchanged. On Metal, `fingerprintMs` includes waiting for the texture on the worker and can overlap the next frame.

To measure visible stalls during motion, start a window with `artlet ctl frame-stats --reset`.
Use `artlet ctl frame-stats --samples` and subtract consecutive `commitDoneNs` values
among frames with `visualChanged=true`. Keep long intervals in the distribution.
A repeated SDL presentation can display the same image. At 50 ms and above,
`--vsync-diag` logs gaps between host display callbacks and SDL presentations,
and time spent in Metal `nextDrawable`. The `end_ns` timestamps use the same
host monotonic clock as the frame samples.

`sdl.presentIntervalMs` measures the time between returns from presentation calls for new frames. It does not measure physical display scanout.

### 4.2 Unified Node Selector Flags

Supported by `tap`, `long-press`, `scroll`, `text`, `clear-text`, `ime-action`, and `wait-for`:

| Flag | Value | Description |
| --- | --- | --- |
| `--node`, `--node-id` | `<id>` | Exact `nodeId` from `tree` / `snapshot` (e.g. `view:12`, `win1:view:4`, `compose:12:3`). |
| `--tag` | `<str>` | Matches `testTag`, `nodeId`, exact `text`, or `resourceId` (exact or `:id/<str>` / `/<str>` suffix). |
| `--resource-id`, `--id` | `<str>` | Matches `resourceId` by exact string, `:id/<str>` suffix, or `/<str>` suffix. |
| `--text` | `<str>` | Exact match on node `text`. |
| `--text-contains` | `<str>` | Substring match on node `text`. |
| `--desc` | `<str>` | Exact match on `contentDescription`. |
| `--desc-contains` | `<str>` | Substring match on `contentDescription`. |
| `--hint` | `<str>` | Exact match on editor `hint`. |
| `--hint-contains` | `<str>` | Substring match on editor `hint`. |
| `--role` | `<role>` | Case-insensitive match on inferred semantic role: `button`, `checkbox`, `compose_node`, `container`, `dropdown`, `edit_text`, `heading`, `image`, `list`, `progress`, `radio_button`, `scroll_view`, `slider`, `switch`, `tab`, `text`, `view`, `web_view`. |
| `--ref` | `<int >= 1>` | 1-based Set-of-Mark reference number returned by `tree --annotate` or `snapshot --annotate`. |
| `--nth` | `<int>` | Pick the N-th match (0-based; negative values index from the end, e.g. `-1` for last) sorted top-window first, then top-to-bottom, left-to-right. |
| `--window` | `<int >= 0>` | Restrict matching to a specific `windowIndex` (`0` = base Activity; higher indices = dialogs/popups/overlays). |
| `--tree-version` | `<int >= 0>` | Optimistic concurrency guard: fail with an error if the current `treeVersion` differs from this value. |
| `--enabled` / `--disabled` | *(flag)* | Require `enabled == true` or `enabled == false`. |
| `--clickable` | *(flag)* | Require the node to be clickable (or expose the `click` action). |
| `--checked` / `--unchecked` | *(flag)* | Require `checked == true` or (`checkable == true && checked == false`). |
| `--focused` | *(flag)* | Require `focused == true`. |
| `--ignore-case`, `-i` | *(flag)* | Case-insensitive ASCII matching for text/desc/hint/tag/resource-id/activity criteria. |
| `--unmerged` | *(flag)* | Match against the unmerged Compose semantics tree. |

**Matching & occlusion rules**:
- Off-screen nodes (clipped outside the framebuffer or ancestor `ViewGroup` bounds) are excluded.
- For gesture actions (`tap`, `long-press`, `scroll`, `text`, `clear-text`, `ime-action`), nodes belonging to non-touchable windows or windows behind a foreground modal window are blocked rather than clicked through.
- When multiple nodes match and `--nth` is not set, Artlet prefers the highest `windowIndex`, enabled nodes, nodes matching the action's semantic role (clickable/editable/scrollable), and then the smallest bounding area.

### 4.3 Chained `--wait-idle`, Idle Modes & `wait-for`

Interactive commands (`tap`, `swipe`, `long-press`, `scroll`, `key`, `text`, `clear-text`, `ime-action`) accept:
- `--wait-idle [mode]` (or `--wait-idle=<mode>`): wait for the specified idle barrier after dispatching the action (defaults to `ui` when mode is omitted).
- `--wait-idle-timeout-ms <1..600000>` (alias `--wait-idle-timeout`): timeout for the chained idle wait (default `3000` ms).

| Idle Mode | Behavior |
| --- | --- |
| `main` | Flushes the current main `Looper` queue barrier without forcing extra VSync ticks. |
| `frame` | Pumps one pending VSync + `Choreographer` frame and commits the updated snapshot. |
| `ui` | Pumps VSync, Compose recomposition, and layout/draw traversals until quiescent (or reports continuous animation). Default for `wait-idle` and `--wait-idle`. |
| `test` | Same quiescence barrier as `ui`, labeled for test harness orchestration. |
| `stable` | Achieves `ui` quiescence and verifies two consecutive frames produce identical UI tree JSON. |

`wait-for` defaults to `--timeout-ms 5000` (`1..600000`, alias `--timeout`) and `--interval-ms 100` (`16..5000`, alias `--interval`). It accepts at least one condition: a node selector (optionally inverted with `--gone`), `--activity <substr>`, or `--change` (implied by `--since-tree-version <v>` or `--since-frame <id>`). Add `--include-tree` (with optional `--compact` / `--interactive`) to return the matched UI tree directly in the `wait-for` response without an extra RPC round trip.

### 4.4 Key Names & IME Actions

`artlet ctl key` accepts any numeric Android `KeyEvent` keycode (`0..1000`) or case-insensitive name (optional `KEYCODE_` prefix, `-` treated as `_`):

| Category | Accepted Aliases (Keycode) |
| --- | --- |
| **Navigation** | `home` (3), `back` (4), `menu` (82), `search` (84), `app_switch` / `recent` / `recents` (187), `escape` / `esc` (111) |
| **D-pad & Paging** | `up` / `dpad_up` (19), `down` / `dpad_down` (20), `left` / `dpad_left` (21), `right` / `dpad_right` (22), `center` / `dpad_center` (23), `page_up` (92), `page_down` (93), `move_home` (122), `move_end` (123) |
| **Editing** | `tab` (61), `space` (62), `enter` / `return` (66), `del` / `backspace` (67), `forward_del` / `delete` (112), `clear` (28), `cut` (277), `copy` (278), `paste` (279) |
| **Hardware & Media** | `call` (5), `endcall` (6), `volume_up` / `vol_up` (24), `volume_down` / `vol_down` (25), `power` (26), `camera` (27), `media_play_pause` (85), `media_stop` (86), `media_next` (87), `media_previous` (88) |

`artlet ctl ime-action` and `artlet ctl text --ime-action` accept `0..7` or case-insensitive names (optional `IME_ACTION_` prefix):
`auto` / `unspecified` / `default` (`0`), `none` (`1`), `go` (`2`), `search` (`3`), `send` (`4`), `next` (`5`), `done` (`6`), `previous` / `prev` (`7`).

### 4.5 Snapshots & Set-of-Mark

`artlet ctl snapshot <out.png>` transfers the RGBA framebuffer from the running process via shared memory (`SCM_RIGHTS`) and performs optional client-side area-averaged downscaling and Set-of-Mark rendering before encoding PNG:

- `--max-dim <128..4096>`: downscale proportionally so `max(width, height) <= <px>` (never upscales).
- `--scale <0.1..1.0>`: downscale by a fixed factor (when combined with `--max-dim`, the smaller resulting dimensions apply).
- `--annotate`: assign 1-based `ref` labels to visible interactive elements, draw numbered bounding boxes onto `<out.png>`, and emit the `annotations` array in stdout JSON for direct reuse with `--ref <N>`.
- `--compact`, `--interactive`, `--unmerged`: shape the `nodes` array returned alongside the image metadata.

All node `bounds` and `annotations` coordinates remain in the virtual display's native pixel coordinate space (`sourceWidth` × `sourceHeight`), so coordinates and `--ref` targets work directly with `ctl tap` regardless of `--max-dim` or `--scale`.

---

## 5. Diagnostics & Maintenance Subcommands

### `artlet doctor`

```bash
artlet doctor [--runtime-pack <dir>] [--webview-plugins <dir>]
```

Prints build version/ABI/features, executable directory, resolved Runtime Pack metadata (`hostAbi`, `androidApiLevel`, `aospTag`, `capabilities`), discovered WebView plugins, default apps root, and all currently active standard `ARTLET_*` environment variables. Exits `0` if a valid Runtime Pack is found, `1` otherwise (or `2` on invalid arguments).

The optional Vulkan check creates a temporary instance and checks the graphics
queues on the available devices. It reports the guest API version, the selected
probe device and its Android hardware level. An unavailable driver leaves the
exit code unchanged. A system software driver is identified as `cpu`.

During an APK run, `artlet ctl status` reports the last graphics paths in
`graphics.guestGles`, `graphics.guestVulkan` and `graphics.presentPath`.
Reading status does not initialize Vulkan. See [graphics diagnostics](COMPATIBILITY.md#graphics-diagnostics).

### `artlet prepare` (macOS only)

```bash
artlet prepare [--runtime-pack <dir>]
```

Pre-loads installed macOS host `.dylib` / `.so` libraries across parallel worker processes (`posix_spawn`) to warm dyld/codesign verification caches after installing or moving an Artlet bundle. Uses `--runtime-pack`, `ARTLET_RUNTIME_PACK`, or `<exe_dir>/runtime` if present (absence of a Runtime Pack is allowed; an invalid explicit or bundled manifest fails with exit `1`).

---

## 6. Environment Variables Reference

### 6.1 CLI-Mapped Configuration Variables

Every variable below is inspected by `artlet doctor` and overridden by its corresponding CLI flag. For boolean variables marked `(bool)`, accepted values are case-insensitive `1`/`true`/`yes`/`on` and `0`/`false`/`no`/`off`.

| Variable | CLI Equivalent | Values / Format | Default |
| --- | --- | --- | --- |
| `ARTLET_RUNTIME_PACK` | `--runtime-pack` | Directory path | `<exe_dir>/runtime` |
| `ARTLET_DATA_DIR` | `--data-dir` | Directory path (also read by `artlet ctl`) | `<state_root>/apps/<apk-hash>` |
| `ARTLET_PACKAGES_DIR` | `--packages-dir` | Existing directory path | *(none)* |
| `ARTLET_DEVICE_CONFIG` | `--device-config` | Path to virtual device JSON | `<data-dir>/device-env.json` |
| `ARTLET_RENDERER` | `--renderer` | `auto \| gpu \| cpu` | `auto` |
| `ARTLET_WEBVIEW` | `--webview` | `auto \| none \| system \| <plugin-id>` | `auto` |
| `ARTLET_WEBVIEW_PLUGINS` | `--webview-plugins` | Existing directory path | `<exe_dir>/plugins` |
| `ARTLET_AUDIO` | `--audio` | `auto \| sdl \| off` | `auto` |
| `ARTLET_HW_VIDEO` | `--hw-video` | `0` disables hardware codecs; any other value enables probing | enabled |
| `ARTLET_CAMERA_RTMP` | `--camera-rtmp` | `off \| back \| front \| both` | `off` |
| `ARTLET_CAMERA_PORT` | `--camera-port` | `auto \| 1..65535` | `1935` |
| `ARTLET_CAMERA_FIT` | `--camera-fit` | `cover \| contain` | `cover` |
| `ARTLET_CAMERA_ROTATION` | `--camera-rotation` | `auto \| 0 \| 90 \| 180 \| 270` | `auto` |
| `ARTLET_ADB_PORT` | `--adb-port` | `off \| none \| auto \| 1..65535` | `off` |
| `ARTLET_HEADLESS` | `--headless` | `(bool)` | `0` |
| `ARTLET_VSYNC_DIAG` | `--vsync-diag` | `(bool)` | `0` |
| `ARTLET_COMPAT_4K_PAGES` | `--compat-4k-pages` | `(bool)` | `0` |
| `ARTLET_DEBUG_INFO` | `--debug-info` | `off \| compact \| full` (and bool/mode aliases) | `off` |
| `ARTLET_VIRTUAL_STATUS_BAR` | `--virtual-status-bar` | `(bool)` | `0` |
| `ARTLET_VIRTUAL_NAV_BAR` | `--virtual-nav-bar` | `(bool)` | `0` |
| `ARTLET_STATUS_BAR_DP` | `--status-bar-dp` | Integer `0..200` | Profile default |
| `ARTLET_NAV_BAR_DP` | `--nav-bar-dp` | Integer `0..200` | Profile default |
| `ARTLET_MAX_MEMORY` | `--max-memory` | `auto \| off \| 0 \| none \| unlimited \| <size>` (`64M..1024G`) | `auto` |

### 6.2 Runtime & Platform Tuning Variables

These variables tune host rendering, framework loading, storage, and guest execution behavior without dedicated CLI flags.

| Variable | Platform | Values | Default | Effect |
| --- | --- | --- | --- | --- |
| `ARTLET_STATE_HOME` | All | Absolute directory path | `<data-dir>/host/secure` | External directory for the host wrapping key (`storage.key`) protecting software `AndroidKeyStore` entries and encrypted WebView cookies. Listed by `artlet doctor`. |
| `ARTLET_FRAMEWORK_JAR` | All | File path | `<exe_dir>/artlet-framework.jar` | Override path to `artlet-framework.jar` (checked before `ARTLET_FRAMEWORK_DEX`). Listed by `artlet doctor`. |
| `ARTLET_FRAMEWORK_DEX` | All | File path | `<exe_dir>/artlet-framework.dex` | Override path to a standalone framework DEX file. Listed by `artlet doctor`. |
| `ARTLET_ANGLE_BACKEND` | macOS | `vulkan \| metal` | `metal` (auto-switches to `vulkan` for GLES 3.1+ requests) | Override guest ANGLE backend selection on macOS (`vulkan` uses MoltenVK via `VK_DRIVER_FILES` / `VK_ICD_FILENAMES`, falling back to Homebrew's `MoltenVK_icd.json`). Listed by `artlet doctor`. |
| `ARTLET_GLES_SHARING` | Linux, macOS | `0 \| 1` | unset | Share eligible [GLES SurfaceView frames](COMPATIBILITY.md#guest-gles) with HWUI by default. Set to `0` to force pixel readback, or `1` to opt out of the Mesa D3D12 23.2 shadow rendering workaround. |
| `ARTLET_VULKAN_SHARING` | Linux, macOS | `0 \| 1` | `1` | Allow Vulkan SurfaceView frames to use the HWUI buffer drawable. Set to `0` to force pixel readback and Bitmap composition. |
| `ARTLET_VULKAN_ASYNC_CACHE` | macOS | `0 \| 1 \| snapshot` | `0` | Import one large guest pipeline cache per device in the background. With `1`, export waits for the driver. With `snapshot`, early exports return the original input without newly compiled entries. Both modes can increase first-use compilation. See [Vulkan compatibility](COMPATIBILITY.md). |
| `ARTLET_RESIZE_BLUR` | All (SDL) | `1\|true\|on` / `0\|false\|off` | `1` (interactive), `0` (test/dummy driver) | Enable or disable the blurred cross-fade transition during live `freeform` window resizing. Listed by `artlet doctor`. |
| `ARTLET_ANIMATOR_DURATION_SCALE` | All | Non-negative float (e.g. `1.0`) | `0.0` | Set Android `Settings.Global.ANIMATOR_DURATION_SCALE`. Defaults to `0.0` for deterministic UI/CI runs; set `1.0` to observe real `ValueAnimator` / ripple animations. |
| `ARTLET_APK_PREPARE` | All | `0` disables | enabled | Disable background DEX/native-library extraction during early VM startup. |
| `ARTLET_PARALLEL_DEX` | All | `0` disables | enabled | Disable parallel multi-DEX class loader initialization and fall back to serial libcore loading. |
| `ARTLET_DISABLE_DRM_VBLANK` | Linux | `1` disables | enabled | Skip `/dev/dri/card*` DRM vblank pacing. Without vblank timestamps, the timer uses the display refresh rate reported by SDL. A software timer can drive a GPU renderer. |
| `ARTLET_DISABLE_IOSURFACE` | macOS | `1` disables | enabled | Disable zero-copy `IOSurface` Metal frame sharing and fall back to CPU readback. |
| `ARTLET_WEBVIEW_DRAW` | All | `software` | unset | Force the [system WebView](WEBVIEW.md) to draw into a bitmap. The window renderer is unchanged. |
| `ARTLET_DISABLE_DMABUF` | Linux | `1` disables | enabled | Disable both Linux GPU presentation paths and use the RGBA callback. |
| `ARTLET_EGL_PRESENT` | Linux | `0 \| 1` | `1` | Allow [display-local EGLImage presentation](COMPATIBILITY.md#shared-graphics-buffers) when DMA-BUF export is unavailable. Set to `0` to disable this fallback. |
| `ARTLET_D3D12_SHADOW_FILTER` | Linux | `0 \| 1` | `1` | Use implicit sampling for [level-zero shadow comparisons](COMPATIBILITY.md#guest-gles) on Mesa D3D12. |
| `ARTLET_DISABLE_METAL_PRELINK` | macOS | `1` disables | enabled | Disable asynchronous Skia Metal shader pre-linking in the Darwin Runtime Pack. |
| `ARTLET_WAIT_FOR_METAL` | macOS | `1` enables | disabled | Block frame commit until the Metal GPU command buffer completes (benchmarking control). |
| `ARTLET_WAIT_FOR_DMABUF` | Linux | `1` enables | disabled | Block frame commit until `DMA-BUF` GPU rendering completes (benchmarking control). |
| `ARTLET_ARM64_STRICT_ATOMICS` | Linux (Dynarmic) | `1\|true\|on` / `0\|false\|off` | `0` (fast monitor) | Enable strict Dynarmic global exclusive monitor semantics for ARM64 guest atomics. |
| `ARTLET_ARM64_STRICT_FP` | Linux (Dynarmic) | `1\|true\|on` / `0\|false\|off` | `0` (fast FP) | Disable Dynarmic fast-FP optimizations for strict IEEE-754 ARM64 floating-point behavior. |
| `ARTLET_JIT_DISABLE_OSR` | macOS | Set (any value) | unset | Disable ART JIT on-stack replacement (OSR) compilation in the Darwin Runtime Pack. |

### 6.3 Diagnostic & Tracing Variables

Tracing hooks write diagnostic output to `stderr` (except `ARTLET_DUMP_JNI`, which writes to the specified file path).

| Variable | Platform | Trigger | Output / Purpose |
| --- | --- | --- | --- |
| `ARTLET_TRACE_STARTUP` | All | `=1` | Log monotonic timestamps (`[Artlet][STARTUP]`) for major startup phases, DEX loading, first traversal/draw, and ARM64 block translation timings. On macOS, querying `ctl status` logs cumulative translated blocks, decode time and publication time in nanoseconds. |
| `ARTLET_TRACE_VULKAN` | Linux, macOS | `=1` | Log Vulkan version and extension negotiation, device creation results, cache imports and individual pipeline creation calls. Log presentation gaps and waits of at least 50 ms. Every 240 asynchronous presents per swapchain, report the peak number of pending copies and mean worker completion time in microseconds, including fence wait and export cleanup. |
| `ARTLET_TRACE_IO` | macOS | `=1` | Log guest `open`, `openat`, `read`, `pread`, `write`, `pwrite` and `fsync` imports taking at least 50 ms, with duration and monotonic end time. |
| `ARTLET_TRACE_ART_STARTUP` | All | `=1` (requires `ARTLET_TRACE_STARTUP=1`) | Pass `-verbose:startup` to Host ART during VM creation. |
| `ARTLET_TRACE_FRAME_WORK` | All | `=1` | Log per-frame traversal timing in `HostViewRoot` independently of `--vsync-diag`. |
| `ARTLET_TRACE_WEBVIEW` | All | `=1` | Log the WebView drawing path, GLES reset strategy where available, first completed GPU draw and functor draw and sync counts at teardown. |
| `ARTLET_TRACE_AUDIO` | All | Set (any value) | Log audio device period, requested/allocated buffer sizes, effective gain, queued bytes, non-silent counts, and underruns. |
| `ARTLET_TRACE_MEDIA` | All | Non-empty and `!=0` | Log hardware video backend probing, codec dimensions, timestamps, and `Surface` frame publication. |
| `ARTLET_SHUTDOWN_DIAG` | All | `=1` | Log live GPU surface count and `DestroyJavaVM` return code during shutdown. |
| `ARTLET_METAL_CACHE_DIAG` | macOS | `=1` | Log Skia Metal shader pre-link queue statistics (`queued`, `resolved`, `rejected`) on program cache teardown. |
| `ARTLET_DUMP_JNI` | All | `<file-path>` | Record every JNI method registered via `RegisterNatives` during VM/runtime initialization to `<file-path>` (used by `scripts/audit_framework_jni.py`). |
| `ARTLET_TRACE_LINKER` | All | Set (any value) | Trace guest ELF `dlopen` / library resolution calls. |
| `ARTLET_TRACE_JNI` | macOS | Set (any value) | Trace guest ARM64-to-ART JNI call slot dispatch. |
| `ARTLET_TRACE_SYSCALLS` | macOS | Set (any value) | Trace guest Linux syscall calls that return a negative error code. |
| `ARTLET_TRACE_BLOCKS` | macOS | Set (any value) | Trace every newly rewritten ARM64 basic block (`host addr`, `guest PC`, instruction count). |
| `ARTLET_TRACE_SIGNALS` | All | Set (any value) | Trace guest signal queue and delivery events with the target thread ID and host monotonic timestamp in nanoseconds. Standard signals can coalesce before delivery. |

### 6.4 Standard Host & Installer Variables

| Variable | Scope | Effect |
| --- | --- | --- |
| `XDG_DATA_HOME` | Launch, `ctl`, `doctor` | Base directory for default per-APK containers (`$XDG_DATA_HOME/artlet/apps/`). Must be an absolute path; falls back to `$HOME/.local/share`. |
| `HOME` | Launch, `ctl`, `doctor`, `install.sh` | Fallback root for `~/.local/share/artlet` and `~/.local/bin`. |
| `TMPDIR` | `--ephemeral`, `install.sh`, runtime | Base directory for ephemeral data directories and temporary installer staging (falls back to `/tmp`). |
| `VK_DRIVER_FILES` / `VK_ICD_FILENAMES` | macOS (ANGLE Vulkan) | Custom Vulkan ICD manifest path when `ARTLET_ANGLE_BACKEND=vulkan` or GLES 3.1+ is requested. |
| `TZ` / `ANDROID_TZDATA_ROOT` | Guest Bionic | Host timezone / tzdata root consulted by guest Bionic time/timezone shims. |
| `ARTLET_REPO` | `scripts/install.sh` | GitHub `owner/repo` to download releases from (default: `yearsyan/artlet`; overridden by `--repo`). |
| `ARTLET_INSTALL_DIR` | `scripts/install.sh` | Target installation directory (default: `~/.local/share/artlet`; overridden by `--dir`). |
| `ARTLET_BIN_DIR` | `scripts/install.sh` | Directory for the `artlet` symlink (default: `~/.local/bin`; overridden by `--bin-dir`). |
| `ARTLET_VERSION` | `scripts/install.sh` | Exact version (`x.y.z`) or series (`x.y`) to install (default: latest release; overridden by `--version`). |
| `ARTLET_NO_WEBVIEW` | `scripts/install.sh` | Set to `1` to skip installing/updating the prebuilt `webview-system` provider (overridden by `--no-webview` or `*-only` flags). |
| `ARTLET_MANIFEST_URL` | `scripts/install.sh` | Explicit `release-manifest.json` URL or local file path (overridden by `--manifest`). |
| `GITHUB_TOKEN` / `GH_TOKEN` | `scripts/install.sh` | Optional bearer token for fallback GitHub Releases API requests (only used for older releases without `release-manifest.json`). |
| `ARTLET_PREPARE_MACOS` | `scripts/stage-macos-sdl.sh` | Set to `0` to skip running `./artlet prepare` at the end of macOS staging (default: `1`). |
| `CAPSTONE_PREFIX` | `scripts/stage-macos-sdl.sh` | Override Homebrew Capstone prefix when staging macOS redistributable bundles. |

---

## 7. Common Recipes

### Interactive Desktop Run with Debug HUD & ADB

```bash
artlet app.apk \
  --size 1080x2400 --dpi 420 \
  --debug-info=compact \
  --adb-port auto
```

### Headless CI / AI Agent Loop

```bash
# Start isolated headless instance
artlet app.apk --headless --data-dir /tmp/run1 --max-memory 2G &

# Inspect annotated screenshot (downscaled for multimodal models)
artlet ctl --data-dir /tmp/run1 wait-for --activity MainActivity --timeout-ms 10000
artlet ctl --data-dir /tmp/run1 snapshot /tmp/run1/screen.png --annotate --compact --max-dim 1024

# Drive UI using semantic selectors or Set-of-Mark refs
artlet ctl --data-dir /tmp/run1 tap --ref 3 --wait-idle
artlet ctl --data-dir /tmp/run1 text --hint "Search" --clear --ime-action search "artlet"
artlet ctl --data-dir /tmp/run1 wait-for --text-contains "Results" --timeout-ms 5000 --include-tree --compact
artlet ctl --data-dir /tmp/run1 stop
```

### Live Virtual Camera Input via RTMP (OBS / FFmpeg)

```bash
# Start Artlet with loopback RTMP/H.264 ingest on the back camera (rtmp://127.0.0.1:1935/live, key: back)
artlet app.apk --camera-rtmp back

# Push a test stream with FFmpeg (or configure OBS Custom RTMP to Server: rtmp://127.0.0.1:1935/live, Stream Key: back)
ffmpeg -re -f lavfi -i testsrc2=size=1280x720:rate=30 \
  -c:v libx264 -preset veryfast -tune zerolatency -pix_fmt yuv420p -g 30 \
  -f flv rtmp://127.0.0.1:1935/live/back

# Inspect live stream state, decoder backend, resolution, FPS, and frame age
artlet ctl camera status
```

### Deterministic Clock & Network Fault Testing

```bash
artlet app.apk --headless --clock controlled --data-dir /tmp/test-net &
artlet ctl --data-dir /tmp/test-net network offline
artlet ctl --data-dir /tmp/test-net advance-clock 500
artlet ctl --data-dir /tmp/test-net wait-for --text-contains "Offline" --timeout-ms 3000
artlet ctl --data-dir /tmp/test-net network online
artlet ctl --data-dir /tmp/test-net network latency 250
artlet ctl --data-dir /tmp/test-net stop
```
