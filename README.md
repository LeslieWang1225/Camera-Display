# RK3568 IMX415 相机采集与显示

基于 V4L2、DMA-BUF 和 DRM/KMS 的相机采集与实时预览程序，适配正点原子 ATK-DLRK3568、Sony IMX415 和 MIPI DSI 屏。

应用使用 C++17，支持仅采集、CPU 拷贝基线、NV12 直显和 RGA 双缓冲预览。仓库包含应用源码、板级设备树片段、配套内核配置和构建部署脚本。

## 当前主线

IMX415 1080p60 双路采集、竖屏预览与 YOLOv8n 检测已跑通。课设接下来按 **P2 显示优化 → P6 最小交互 → 演示验收** 推进，详见[课设计划与板端验收步骤](./docs/IMX415_1080p60.md)。

[驱动对照源码](./bsp/imx415.c)保留 RAW12 60 FPS 候选改动，SDK 默认仍为原厂 4K30。板端补齐 1080p LSC 配置后，已验证 Binning 1080p30 与切回 4K30 均画面正常、LSC ON、30 FPS；新版 3A 服务仅在 IMX415 Binning 60 模式固定帧率，开启自动曝光后主路连续采集 3600 帧，末次统计为 60.00 FPS。

正式检测沿用 ISP 双路，主路保留 NV12 到 VOP2，副路仅为模型生成 RGB888。CPU、NV12 直显、RGA 和竖屏转色路径保留作对照。

## 功能特性

- **V4L2 采集**。从 RKISP 获取 NV12 图像，记录帧率、帧序号缺口、错误帧和超时，可保存一帧原始图像。
- **默认竖屏预览**。ISP 主路输出 1920×1080 NV12，可来自 Binning 或 4K 缩放，RGA 逆时针旋转 90°，保留 NV12，由显示控制器转色，DSI 按原生 1080×1920 显示。
- **CPU 拷贝基线**。通过 V4L2 MMAP 访问 4K NV12，CPU 逐行拷贝裁切区域，经最近邻缩放和 BT.601 全范围转色后交替写入两块 XRGB8888 显示缓冲。
- **NV12 零拷贝直显**。由 ISP 裁切并缩放，DRM 显示图层通过 DMA-BUF 共享采集缓冲并直接扫描输出。
- **RGA 双缓冲预览**。RGA 读取 4K NV12 采集缓冲，完成裁切、缩放和色彩转换，将 XRGB8888 写入两块交替使用的 DRM 显示缓冲，全程无需 CPU 拷贝相机帧的像素。
- **异步预览**。采集和显示分线程运行，待显示队列只保留最新一帧。保留原有同步路径用于对照。
- **YOLOv8n 实时检测**。可选推理版从 ISP 副路取帧，在竖屏上叠加检测框、COCO 类别和置信度。
- **双图层显示**。VOP2 将相机画面和半透明中文状态条合成，显示处理路径、采集与显示帧率、累计主动跳帧数。
- **资源管理**。依据 CPU 或 RGA 处理完成和 DRM 翻页事件归还缓冲，退出时释放资源并恢复采集格式和裁切配置。

## 环境要求

| 项目 | 要求 |
| --- | --- |
| 开发板 | 正点原子 ATK-DLRK3568 |
| 相机 | Sony IMX415，四条 MIPI CSI-2 数据线接入 D-PHY0 |
| 内核与系统 | Rockchip Linux 5.10.160 BSP、Buildroot，启用 IMX415、D-PHY、RKISP 和 IOMMU |
| 显示 | 支持原生 `1080×1920` 模式的 MIPI DSI 屏，应用需能取得 DRM master |
| 宿主机 | CMake、板卡 SDK 提供的 AArch64 交叉工具链和 ADB |
| 预览库 | SDK 与板端对应的 libdrm、librga、Cairo 和线程库，状态条使用 Noto Sans SC、DejaVu Sans 字体 |

## 快速开始

### 1. 配置板端相机

板端已有可用的 IMX415 媒体链路时，可直接构建应用。需要适配设备树时，把 [rk3568-atk-imx415.dtsi](./bsp/rk3568-atk-imx415.dtsi) 放入 SDK 内核的 `arch/arm64/boot/dts/rockchip/`，并在实际启动的板级 DTS 末尾包含该片段。

```dts
#include "rk3568-atk-imx415.dtsi"
```

该片段配置 I²C4 上的 IMX415（`0x1a`）和 D-PHY0 到 `rkisp_vir0` 的连接。合入时检查原板级设备树中是否已有同地址设备或重复的相机端点。将 [imx415.config](./bsp/imx415.config) 的选项合入板级内核配置，然后用配套 SDK 编译并部署实际使用的 DTB。

板端启动后，可用以下命令确认 IMX415 到 `rkisp_mainpath` 的连接和视频节点。若实际媒体节点不是 `/dev/media0`，请根据设备枚举结果替换。

```sh
v4l2-ctl --list-devices
media-ctl -d /dev/media0 -p
```

### 2. 构建与部署

在宿主机的仓库根目录执行。构建脚本默认从 `~/rk3568_linux5.10_sdk` 查找工具链，SDK 在其他位置时可设置 `RK3568_SDK`。

```sh
./tools/build_rk3568.sh
adb devices
./tools/deploy_rk3568.sh BOARD_SERIAL
```

将 `BOARD_SERIAL` 替换为 `adb devices` 列出的板端序列号。程序默认构建到 `/tmp/course-camera-build/camera_app`，部署脚本校验开发板型号后，将程序安装到板端的 `/tmp/course-camera/camera_app`。

若只需要在 Linux 宿主机编译采集程序，可关闭预览依赖。

```sh
cmake -S . -B build -DCOURSE_BUILD_DISPLAY_ONCE=OFF
cmake --build build
```

### 3. 采集与预览验证

在开发板上执行。预览前确保应用能取得 DRM master。

```sh
cd /tmp/course-camera
./camera_app --mode preview --path portrait --async --osd --duration 60
./camera_app --mode capture --frames 60 --save-frame sample.nv12
./camera_app --mode preview --path cpu --duration 20
./camera_app --mode preview --path nv12 --duration 20
./camera_app --mode preview --path rga --duration 20
./camera_app --mode preview --path nv12 --async --osd --duration 60
```

采集默认使用 `/dev/video0`。预览默认使用 `/dev/dri/card0`，也可用 `--device` 和 `--drm-device` 指定实际节点。重复保存时请换一个文件名，已有样帧会被保留。运行中按 Ctrl+C 退出。

预览结束后会输出 `displayed`、`display_fps`、`gaps`、`errors` 和 `timeouts`。`cpu_mean_ms` 统计 CPU 路径每个显示帧的拷贝与软件处理耗时，`rga_mean_ms` 统计 RGA 路径的处理耗时，翻页等待单独计时。在已解除 RKAIQ 帧率限制的实板上，竖屏异步预览带状态条运行 65 秒，采集和显示各 1951 帧，RGA 平均耗时 4.988 ms，未见序号缺口、主动跳帧、错误帧或超时。

## 实现说明

图像经 `IMX415 → CSI-2 / D-PHY0 → RKISP` 进入 V4L2 采集缓冲。硬件预览路径通过 DMA-BUF 将采集缓冲交给下游设备。CPU 路径通过 V4L2 MMAP 读取像素，导出的 DMA-BUF fd 用于同步 CPU 读访问。

| 路径 | 运行模式 | 数据传输和缓冲归还时机 |
| --- | --- | --- |
| V4L2 → RGA → DRM | `preview --path portrait` | 竖屏全视野，RGA 将完整 1080p 图像旋转并写入两块交替显示的 NV12 缓冲，处理完成后归还源帧 |
| V4L2 → RGA → DRM | `preview --path portrait-rgb` | 竖屏对照路径，由 RGA 同时旋转并转换为 XRGB8888 |
| V4L2 → CPU → DRM | `preview --path cpu` | 传统 CPU 拷贝基线。CPU 将 `3840×2160 NV12` 中的裁切区域逐行拷贝到中间缓冲，软件缩放并转色为 `1080×1920 XRGB8888`，直接写入 DRM 显示缓冲。处理完成后归还采集缓冲，旧显示缓冲在翻页完成后恢复可写 |
| V4L2 → DRM | `preview --path nv12` | 共享采集缓冲的零拷贝直显。DRM overlay 直接从 ISP 输出的 `1080×1920 NV12` 采集缓冲扫描，收到下一帧的翻页完成事件后归还上一帧的采集缓冲 |
| V4L2 → RGA → DRM | `preview --path rga` | 无 CPU 像素拷贝的硬件加速通路。RGA 读取 `3840×2160 NV12` 源缓冲，将处理后的 `1080×1920 XRGB8888` 写入独立的 DRM 显示缓冲。RGA 同步处理结束后归还采集缓冲，旧显示缓冲在翻页完成后恢复可写 |
| 仅采集 | `capture` | 应用取帧并统计，随后归还采集缓冲 |
| 保存 NV12 文件 | `capture --save-frame PATH` | 涉及 CPU 访问与文件写入。应用映射采集缓冲，通过 `DMA_BUF_IOCTL_SYNC` 同步 CPU 读访问，并用 `write()` 保存原始 NV12，随后归还采集缓冲 |

### 异步调度与状态条

五条预览路径均支持独立开关 `--async` 和 `--osd`。默认同步预览使用 4 个采集缓冲，NV12 同步直显叠加状态条时申请 5 个。异步模式申请 6 个，主线程负责取帧和还帧，显示线程负责处理、提交和等待翻页。显示繁忙时，主线程只替换尚未取走的待显示帧。直显仍须等翻页完成才能释放旧帧。退出时先处理最后的待显示帧并等待显示线程结束，再解绑图层、回收缓冲。

`capture_fps` 按驱动时间戳计算，`display_fps` 按运行时间统计。正常结束时 `captured = displayed + skipped + errors`。`skipped` 是应用主动替换的帧数，`gaps` 是采集序号缺口。两者分别计数。状态条每秒左右更新一次，首个统计窗口内帧率显示为 `--`。

仅启用状态条时，视频使用空闲 overlay，主图层显示两块交替更新的 ARGB8888 小缓冲。Cairo 只绘制左上角的状态条（竖屏 704×80，横屏 80×704），视频和状态条一起通过 DRM Atomic 提交。若缺少可用图层或原子检查失败，程序报错退出。退出时恢复原图层，若 BSP 已释放开机 Logo 则解绑并交还系统显示。

## 命令行选项

| 选项 | 用途 |
| --- | --- |
| `--mode capture\|preview` | 运行模式，默认 `capture` |
| `--device PATH` | 采集设备，默认 `/dev/video0` |
| `--frames N`、`--width N`、`--height N` | 采集模式的帧数和输出尺寸，默认尺寸为 `1920×1080` |
| `--duration SECONDS` | 运行时长。预览默认 10 秒，支持 1 至 1800 秒 |
| `--save-frame PATH` | 在采集模式保存一帧原始 NV12 |
| `--path portrait\|portrait-rgb\|cpu\|nv12\|rga`、`--drm-device PATH` | 预览路径与 DRM 设备，默认 `portrait` 和 `/dev/dri/card0` |
| `--crop LEFT,TOP,WIDTH,HEIGHT` | 指定源画面裁切区域 |
| `--async` | 仅预览，启用采集与显示分线程调度 |
| `--osd` | 仅预览，启用独立的 DRM 状态图层 |
| `--yolo` | 推理版竖屏实时检测，使用 `/dev/video0` 和 `/dev/video1`，自动启用异步预览和 OSD |
| `--help` | 查看使用说明 |

竖屏 `portrait` 和 `portrait-rgb` 使用完整视野，不接受 `--crop`。横屏 `nv12`、`rga` 和 `cpu` 的默认裁切均为 `1316,8,1206,2144`。坐标和尺寸须为偶数，区域须位于 `3840×2160` 内，且宽高比为 `9:16`。

## YOLOv8n 实时检测

双路 YOLO 的既有基线使用 IMX415 4K RAW10。原生 1080p RAW12 的近黑偏绿问题已通过补齐 IQ 中的 LSC 分辨率配置解决，1080p30 与切回 4K30 已通过基本画面验证；早期黑条和 IOMMU 页错误的历史记录不作为本次 LSC 根因结论。当前应用不自动切换传感器模式，手动切换与 IQ 适配步骤见[实施文档](./docs/IMX415_1080p60.md)。

在主机项目根目录执行以下命令构建推理版，替代上面的普通构建步骤。需要正点原子配套例程、`unzip` 和 RK3568 SDK。将 BOARD_SERIAL 换成开发板序列号。

```sh
./tools/build_selfpath.sh "$HOME/Alientek_Documents/01、程序源码/01、AI例程/01、源码/10_yolov8/yolov8.zip" /tmp/course-yolo-live
./tools/deploy_rk3568.sh BOARD_SERIAL /tmp/course-yolo-live
```

板端从程序目录启动，以便读取 `model/` 下的模型和标签。按 Ctrl+C 可提前退出。板端 `/tmp` 在重启后可能清空，届时需重新部署。

```sh
cd /tmp/course-camera
./camera_app --mode preview --yolo --duration 60
```

主路保留 NV12 竖屏预览。副路采集线程从 `/dev/video1` 持续读取 640×360 NV12。单槽队列只保留最新待推理帧，采集线程及时归还被替换的旧帧。推理线程完成同步 RGA 后即可交还源帧，再运行 RKNN。RGA 逆时针旋转 90° 并转为 360×640 RGB888，左右各填充 140 像素，形成 640×640 模型输入。后处理去除补边，坐标乘 3 并限制在 1080×1920 内。

OSD 线程读取最新结果，把状态条、边框和标签绘制到空闲的 ARGB8888 图层。完整检测使用三块 OSD 缓冲，视频仍用两块 NV12 旋转缓冲。显示线程在 RGA 完成后取已画好的图层，随视频一起提交 DRM Atomic。没有更新时沿用当前图层，翻页确认后再复用旧缓冲。

框标签显示跟踪 ID。副路按相邻检测框的重叠程度关联目标，随移动幅度调整坐标平滑强度。连续三次未匹配时清除旧框。候选类别连续出现四次后才更新标签。相近目标交叉或快速移出旧框时，ID 可能改变。检测与视频异步，快速移动时框可能略滞后。程序输出的 `yolo samples` 是推理次数，`hits` 是有目标的推理次数。`selfpath` 行的 `skipped` 是副路主动替换的帧数，`gaps` 是采集序号缺口。正常退出时副路 `captured = skipped + samples`。退出时输出同一跟踪目标的原始类别变化次数和实际标签变化次数。

构建目录还保留独立副路测试程序 `selfpath_yolov8n`，需要时可单独传到同一板端目录运行。它预热 30 帧后每 3 帧检测一次，共 80 次。运行推理预览时请勿同时启动该工具占用副路。

### OSD 同步与异步对照

在板端程序目录分别运行两轮，尽量保持相同目标和运动幅度。默认检测走异步绘制，同步对照开关仅在性能统计开启时生效。

```sh
COURSE_PROFILE=1 COURSE_PROFILE_SYNC_OSD=1 ./camera_app --mode preview --yolo --duration 60
COURSE_PROFILE=1 ./camera_app --mode preview --yolo --duration 60
```

`main_osd_redraw` 统计实际绘制耗时，异步时这段耗时发生在绘制线程。`main_osd` 统计视频线程中提交绘制请求或同步绘制的耗时。`main_worker_redraw` 表示随视频提交了新图层的帧。`osd_result_to_flip` 从推理结果发布计到对应图层翻页确认，不含采集和推理。对比时同时检查 `profile osd` 中的绘制次数和平均框数、`osd_updates` 和漏刷新数。异步模式首帧提交预绘状态条，未提交的旧图层可被覆盖，绘制次数与提交次数可能不同。

## 项目文件

| 文件 | 用途 |
| --- | --- |
| [src/main.cpp](./src/main.cpp) | 参数解析、采集入口和统计 |
| [src/v4l2_capture.cpp](./src/v4l2_capture.cpp) | V4L2 配置、采集队列和 DMA-BUF 导出 |
| [src/display_preview.cpp](./src/display_preview.cpp) | CPU 与 RGA 图像处理、DRM/KMS 显示和翻页同步 |
| [src/preview_worker.hpp](./src/preview_worker.hpp) | 单槽待显示队列、显示线程和槽位归还 |
| [src/osd_worker.hpp](./src/osd_worker.hpp) | 独立绘制线程与 OSD 三缓冲归属 |
| [src/preview_osd.hpp](./src/preview_osd.hpp) | 状态条和检测框绘制 |
| [src/yolo_detector.cpp](./src/yolo_detector.cpp) | 副路采集、RGA 预处理、RKNN 推理和结果发布 |
| [inc/](./inc/) | 采集和预览的头文件 |
| [bsp/](./bsp/) | 设备树片段、内核配置及 IMX415 驱动源码 |
| [tools/](./tools/) | RK3568 交叉编译与 ADB 部署脚本 |
| [CMakeLists.txt](./CMakeLists.txt) | 应用构建规则 |
