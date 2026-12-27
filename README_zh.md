# Artlet

[English](README.md) | 简体中文

Artlet 是一个开源的用户态 Android 运行时，定位类似于 Google Android CLI 内置的实验性工具 `droidsim`（`android apksim`），可在 Linux（`x86_64`，含 WSL 2）和 macOS（`arm64` Apple Silicon）上直接将 Android APK 作为普通宿主机进程运行。

## 实现原理

Artlet 不启动虚拟机或容器，也不依赖内核 `/dev/binder` 驱动与后台 `system_server`。每次执行 `artlet` 会创建一个独立的宿主机进程，加载基于 AOSP Android 17（API 37）编译的 Host ART 与 Framework，并在进程内提供裁剪后的系统服务与独立的虚拟挂载目录（`/data`、`/sdcard`、`/proc`）。

图形渲染支持 Skia CPU 绘制与宿主机 GPU 加速（Linux 下走 EGL/GLES，macOS 下通过 ANGLE Metal 与 `IOSurface` 共享纹理）。APK 内的 `.so` 原生库由自研 ELF 加载器映射并链接到进程内的 Bionic/NDK 兼容层：Linux `x86_64` 可直接运行同架构库或通过 Dynarmic 转译执行 `arm64-v8a` 库，Apple Silicon 则通过内置静态指令改写器原生运行 `arm64-v8a` 代码。可选的 Android System WebView APK 在应用进程内渲染网页。未安装时 WebView 回退到空实现。每个进程同时暴露本地 JSON-RPC 控制 socket（`<data-dir>/artlet.sock`）和按需激活的 ADB / `scrcpy` 端点。

## 与 `droidsim` 对比

两者思路一致（均在宿主机单进程上运行 Android 17 Host ART 与进程内服务，均不支持 GMS 和相机等硬件直通），主要差异如下：

| | Artlet | Google `droidsim` (`apksim`) |
| --- | --- | --- |
| **开源情况** | 开源（MIT + AOSP 补丁与构建配方） | 闭源二进制（Android CLI 实验功能） |
| **原生库 (`.so`)** | Linux `x86_64` 直跑 + Dynarmic `arm64-v8a` 转译；macOS `arm64-v8a` 指令改写 | 加载宿主同架构 ELF（Linux `x86_64`、macOS `arm64-v8a`） |
| **图形与多媒体** | Skia CPU、宿主 GPU（EGL/GLES、ANGLE Metal）、应用侧 Vulkan 最高支持 1.1 与 FIFO 呈现、可选硬件 AVC/HEVC | 宿主窗口 + ANGLE GPU 渲染 |
| **WebView 实现** | 可选独立版 Android WebView APK，单进程运行，支持 HWUI GPU 绘制和软件回退 | 内置 Android `webview.apk`，直接加载 `libwebviewchromium.so` 对接 ANGLE |
| **调试与控制** | 本地 JSON-RPC + 共享内存同帧 UI 树/截图、基础 ADB / `scrcpy`（不支持 `am instrument`） | 内置 `adbd`，直接支持 `adb install` 与 `am instrument` 测试 |
| **软件兼容性** | 系统服务部分实现，不支持多进程和 DRM，加固壳 APK 易失败 | 较高；官方 AOSP 桩与原生 WebView 更成熟，但 Linux 下需 APK 自带 `x86_64` 库 |

使用 Vulkan 的 APK 在 Linux 上需要 Vulkan 加载器和驱动，在 Apple Silicon 上需要 MoltenVK（`brew install molten-vk`）。Artlet 按需加载这些库。驱动和运行时包支持时，HWUI 会通过共享 GPU 图像采样 [GLES](docs/COMPATIBILITY.md#guest-gles) 和 Vulkan 的 SurfaceView 画面。Linux 上的 SDL 可通过 [DMA-BUF 或同一显示连接上的 EGLImage](docs/COMPATIBILITY.md#shared-graphics-buffers) 呈现画面。其他配置可回退到像素读回。详见 [Vulkan 支持范围](docs/COMPATIBILITY.md#guest-vulkan)。

用 `artlet doctor` 查看应用可用的 Vulkan 版本、设备类型和 Android 硬件等级。Artlet 使用宿主已安装的驱动，发行包不包含软件 Vulkan 实现。应用运行时，`artlet ctl status` 会分别显示应用渲染和窗口呈现路径。

排查画面卡顿时，可启用 `--vsync-diag`，再用 `artlet ctl frame-stats --samples` 查看逐帧数据。Vulkan 和 macOS I/O 跟踪选项见 [CLI 参考](docs/CLI.md)。

## 基本用法

通过安装脚本从 GitHub Releases 自动下载最新的 CLI、兼容的 Runtime Pack 以及预编译的 Android System WebView 组件（版本号 `x.y.z` 前两位 `x.y` 相同的 CLI 与 Runtime Pack 互相兼容）：

```bash
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash
# 可选：跳过 WebView 组件下载（后续可随时通过 --webview-only 补装或更新）
curl -fsSL https://raw.githubusercontent.com/yearsyan/artlet/main/scripts/install.sh | bash -s -- --no-webview

# 启动桌面窗口运行 APK（CI 或无界面环境可加 --headless）
artlet --apk app.apk --data-dir ./run1

# 可选：通过本机 RTMP/H.264 将 OBS 或 FFmpeg 实时画面推送到虚拟后置摄像头
artlet --apk app.apk --camera-rtmp back
# OBS 自定义推流 -> 服务器: rtmp://127.0.0.1:1935/live，推流码: back
artlet ctl camera status

# 在另一个终端查询状态、读取精简 UI 树、生成标注截图并触发条件等待与交互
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

安装脚本直接读取发布包附带的静态 `release-manifest.json`（不消耗 GitHub API 配额），将 `runtime/` 和 `plugins/webview-system/` 解压到 `artlet` 同级目录（默认 `~/.local/share/artlet`），`artlet` 启动时会自动发现；重复执行仅增量更新版本或 SHA-256 发生变化的组件，CLI 补丁更新不会重复下载 Runtime Pack 或 WebView。如需指向自定义运行包或 WebView 插件目录，可传 `--runtime-pack <dir>` / `--webview-plugins <dir>` 或设置 `ARTLET_RUNTIME_PACK` / `ARTLET_WEBVIEW_PLUGINS`。手动替换 APK、Linux Dynarmic `arm64-v8a` 配置及 WebGL 说明见 [docs/WEBVIEW.md](docs/WEBVIEW.md)。

## 从源码构建

编译需要 C++20 编译器、CMake 3.22+、Ninja、JDK 17+（`JAVA_HOME`，提供 JNI 头文件）与 Android SDK（`ANDROID_SDK_ROOT`，用于编译 `artlet-framework.jar`；仅构建 C++ 单元测试时可传 `-DARTLET_BUILD_FRAMEWORK=OFF`）。

Runtime Pack 需基于 AOSP 17 源码单独构建，详见 [runtime/README.md](runtime/README.md)（Linux）与 [runtime/build/darwin/README.md](runtime/build/darwin/README.md)（macOS）。

### Linux / WSL 2

在 WSL 2 下建议将构建目录和 `--data-dir` 放在原生 Linux ext4 分区，避免跨 `/mnt/c` 影响编译和 I/O 速度。

```bash
# 编译并运行单元测试（输出至 ./build/dev）
cmake --preset dev && cmake --build --preset dev && ctest --preset dev

# 启用 SDL3 桌面窗口构建
cmake --preset sdl && cmake --build --preset sdl
```

### macOS ARM64（Apple Silicon）

```bash
brew install cmake ninja sdl3 capstone
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DARTLET_ENABLE_SDL=ON \
  -DCMAKE_PREFIX_PATH="$(brew --prefix sdl3);$(brew --prefix capstone)"
cmake --build build/release --parallel
ctest --test-dir build/release --output-on-failure

# 可选：打包包含 libSDL3 并完成相对路径改写与本地签名的便携目录
bash scripts/stage-macos-sdl.sh build/release out/portable-bin
```

## 目录结构

```text
artlet/
├── CMakeLists.txt
├── docs/
│   ├── ARCHITECTURE.md      # 进程模型、Host ART 生命周期与 VFS 边界
│   ├── CLI.md               # CLI 参数、artlet ctl 子命令与环境变量参考
│   ├── COMPATIBILITY.md     # NDK .so、Framework JNI 与系统服务支持情况
│   ├── MEDIA.md             # 硬件 AVC/HEVC 视频与压缩音频解码
│   └── WEBVIEW.md           # 可选 Android System WebView
├── include/artlet/
│   └── runtime_api.h        # 引擎与 Runtime Pack 之间的 C ABI 头文件
├── src/
│   ├── platform/            # 跨平台抽象层（内存、共享内存、时钟、路径）
│   ├── graphics/            # 帧缓冲、SDL3 窗口、EGL/GLES 与 Metal 呈现器
│   ├── agent/               # JSON-RPC 控制服务与共享内存快照通道
│   ├── adb/                 # 本地 ADB 设备端点与 scrcpy 桥接
│   ├── shell/               # 虚拟 Android Shell 与虚拟文件系统
│   ├── guest/               # ELF 加载器、Bionic/NDK ABI、Dynarmic 与 ARM64 转译器
│   ├── audio/               # SDL3 音频播放与录音
│   ├── media/               # 硬件视频编解码与音频解码
│   ├── runtime/             # Runtime Pack 加载、Host ART 后端与宿主 JNI
│   └── cli/                 # artlet 主程序与 ctl 控制子命令
├── java/                    # 宿主框架胶水层（artlet-framework.jar）
├── plugins/webview-system/  # 可选 Android System WebView
├── runtime/                 # Runtime Pack 构建脚本、AOSP 清单与补丁
├── scripts/                 # Release 安装脚本、ABI/JNI 覆盖率审计、兼容报告与打包脚本
└── tests/                   # C++ 单元测试、NDK 探针与验证脚本
```

## 更多文档（英文）

- [架构与安全边界 (ARCHITECTURE.md)](docs/ARCHITECTURE.md)
- [CLI 参数与环境变量参考 (CLI.md)](docs/CLI.md)
- [兼容性矩阵 (COMPATIBILITY.md)](docs/COMPATIBILITY.md)
- [硬件视频与音频解码 (MEDIA.md)](docs/MEDIA.md)
- [可选 Android System WebView (WEBVIEW.md)](docs/WEBVIEW.md)
- [构建 Runtime Pack（Linux）](runtime/README.md) · [Darwin arm64 Runtime Pack](runtime/build/darwin/README.md)

## 许可证

Artlet 自研代码和文档默认采用 [MIT 许可证](LICENSE)。文件或目录标明其他许可的部分、第三方源码及上游补丁各自保留原许可，详见 [NOTICE](NOTICE)。
