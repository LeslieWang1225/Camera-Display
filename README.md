# RK3568 IMX415 相机采集与显示

面向正点原子 ATK-DLRK3568、Sony IMX415 和 MIPI DSI 屏的 C++11 应用。使用 Rockchip Linux 5.10 / Buildroot SDK，在板端进行 NV12 采集和实时预览。

- **采集**通过 V4L2 取帧，统计帧率和采集异常，可选保存一帧原始 NV12。
- **NV12 直显**由 ISP 裁切并缩放，DRM/KMS 通过 DMA-BUF 直接扫描采集缓冲。
- **RGA 预览**由 RGA 同步裁切、缩放并转换为 XRGB8888，DRM/KMS 交替扫描两块显示缓冲。

实时预览通过 DMA-BUF 在硬件之间共享缓冲，省去 CPU 整帧复制。

## 构建与部署

宿主机需要 CMake、板卡 SDK 的 AArch64 交叉编译器和 ADB。预览依赖 SDK 中的 libdrm 和 librga。构建脚本默认读取 `~/rk3568_linux5.10_sdk`，可通过 `RK3568_SDK` 指定其他路径。

```sh
./tools/build_rk3568.sh
adb devices
./tools/deploy_rk3568.sh BOARD_SERIAL
```

将 `BOARD_SERIAL` 替换为板端的 ADB 序列号。部署脚本校验目标板型号，并将程序安装到 `/tmp/course-camera/camera_app`。仅编译采集功能时，可在 CMake 中设置 `-DCOURSE_BUILD_DISPLAY_ONCE=OFF`。

## 板端运行

默认采集节点为 `/dev/video0`。预览还要求程序能取得 `/dev/dri/card0` 的 DRM master，且 DSI 支持原生 `1080×1920` 模式。可用 `--device` 和 `--drm-device` 选择实际设备节点。

```sh
cd /tmp/course-camera
./camera_app --mode capture --frames 60
./camera_app --mode capture --frames 60 --save-frame sample.nv12
./camera_app --mode preview --duration 20
./camera_app --mode preview --path rga --duration 20
./camera_app --help
```

预览默认使用 NV12 直显。可用 `--crop LEFT,TOP,WIDTH,HEIGHT` 覆盖默认裁切 `1344,56,1152,2048`。坐标和尺寸须为偶数，裁切区域须位于 `3840×2160` 内，宽高比为 `9:16`。可按 Ctrl+C 退出。

## 工程结构

| 路径 | 内容 |
| --- | --- |
| `src/main.cpp` | 参数解析、采集入口和统计 |
| `src/capture/`、`include/capture/` | V4L2 采集与帧描述 |
| `src/display/`、`include/display/` | RGA 处理和 DRM/KMS 预览 |
| `tools/` | 交叉编译与 ADB 部署 |
| [`bsp/camera/`](bsp/camera/README.md) | IMX415 设备树片段、内核配置及复现步骤 |

采集与显示的实现参考了 [Reynor-0/camera](https://github.com/Reynor-0/camera/tree/12a34f1dd322a9445eff59da9151e84d911a128b) 和 [Rockchip librga](https://github.com/airockchip/librga)。
