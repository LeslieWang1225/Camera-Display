# RK3568 IMX415 相机采集与显示

基于 V4L2、DMA-BUF 和 DRM/KMS 的相机采集与实时预览程序，适配正点原子 ATK-DLRK3568、Sony IMX415 和 MIPI DSI 屏。

应用使用 C++11，支持仅采集、NV12 直显和 RGA 双缓冲预览。仓库包含应用源码、板级设备树片段、配套内核配置和构建部署脚本。

## 功能特性

- **V4L2 采集**。从 RKISP 获取 NV12 图像，记录帧率、帧序号缺口、错误帧和超时，可保存一帧原始图像。
- **NV12 直显**。由 ISP 裁切并缩放，DRM 显示图层通过 DMA-BUF 直接使用采集缓冲。
- **RGA 双缓冲预览**。从 4K NV12 裁切并缩放，硬件转换为 XRGB8888 后写入两块交替使用的 DRM 显示缓冲。
- **资源管理**。依据 RGA 完成和 DRM 翻页事件归还缓冲，退出时释放资源并恢复采集格式和裁切配置。

## 环境要求

| 项目 | 要求 |
| --- | --- |
| 开发板 | 正点原子 ATK-DLRK3568 |
| 相机 | Sony IMX415，四条 MIPI CSI-2 数据线接入 D-PHY0 |
| 内核与系统 | Rockchip Linux 5.10.160 BSP、Buildroot，启用 IMX415、D-PHY、RKISP 和 IOMMU |
| 显示 | 支持原生 `1080×1920` 模式的 MIPI DSI 屏，应用需能取得 DRM master |
| 宿主机 | CMake、板卡 SDK 提供的 AArch64 交叉工具链和 ADB |
| 预览库 | SDK 与板端对应的 libdrm、librga |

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
./camera_app --mode capture --frames 60 --save-frame sample.nv12
./camera_app --mode preview --path nv12 --duration 20
./camera_app --mode preview --path rga --duration 20
```

采集默认使用 `/dev/video0`。预览默认使用 `/dev/dri/card0`，也可用 `--device` 和 `--drm-device` 指定实际节点。重复保存时请换一个文件名，已有样帧会被保留。运行中按 Ctrl+C 退出。

预览结束后会输出 `displayed`、`display_fps`、`gaps`、`errors` 和 `timeouts`。已有约 20 秒的实板联调中，两条路径均达到约 25 FPS，未记录到序号缺口、错误帧和超时。长时稳定性以最终板端验收为准。

## 实现说明

图像经 `IMX415 → CSI-2 / D-PHY0 → RKISP` 进入 V4L2 采集缓冲。应用通过 `VIDIOC_EXPBUF` 导出 DMA-BUF fd，并向下游传递 fd、stride 和图像平面的偏移。实时预览由硬件读写像素，CPU 负责缓冲管理和显示提交。

| 运行模式 | 数据路径和缓冲归还时机 |
| --- | --- |
| `capture` | 应用取帧并统计，可选保存原始 NV12，随后归还采集缓冲 |
| `preview --path nv12` | ISP 输出 `1080×1920 NV12` 给 DRM overlay，收到下一帧的翻页完成事件后，归还上一帧的采集缓冲 |
| `preview --path rga` | RGA 处理 `3840×2160 NV12` 并写入 `1080×1920 XRGB8888`，同步处理结束即归还采集缓冲，旧 RGB 缓冲在翻页完成后恢复可写 |

## 命令行选项

| 选项 | 用途 |
| --- | --- |
| `--mode capture\|preview` | 运行模式，默认 `capture` |
| `--device PATH` | 采集设备，默认 `/dev/video0` |
| `--frames N`、`--width N`、`--height N` | 采集模式的帧数和输出尺寸，默认尺寸为 `1920×1080` |
| `--duration SECONDS` | 运行时长。预览默认 10 秒，支持 1 至 1800 秒 |
| `--save-frame PATH` | 在采集模式保存一帧原始 NV12 |
| `--path nv12\|rga`、`--drm-device PATH` | 预览路径与 DRM 设备，默认 `nv12` 和 `/dev/dri/card0` |
| `--crop LEFT,TOP,WIDTH,HEIGHT` | 指定源画面裁切区域 |
| `--help` | 查看使用说明 |

预览的默认裁切为 `1344,56,1152,2048`。坐标和尺寸须为偶数，区域须位于 `3840×2160` 内，且宽高比为 `9:16`。

## 项目文件

| 文件 | 用途 |
| --- | --- |
| [src/main.cpp](./src/main.cpp) | 参数解析、采集入口和统计 |
| [src/v4l2_capture.cpp](./src/v4l2_capture.cpp) | V4L2 配置、采集队列和 DMA-BUF 导出 |
| [src/display_preview.cpp](./src/display_preview.cpp) | RGA 处理、DRM/KMS 显示和翻页同步 |
| [inc/](./inc/) | 采集和预览的头文件 |
| [bsp/](./bsp/) | 设备树片段、内核配置及 SDK 的 IMX415 驱动源码 |
| [tools/](./tools/) | RK3568 交叉编译与 ADB 部署脚本 |
| [CMakeLists.txt](./CMakeLists.txt) | 应用构建规则 |
