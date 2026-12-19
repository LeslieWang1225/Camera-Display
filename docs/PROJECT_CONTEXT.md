# RK3568 构建与板端环境

本文列出复现实验所需的工具、依赖和设备映射。硬件配置见 [IMX415 适配](IMX415_1080p60.md)，采集、显示和推理结果见[测试报告](TEST_RESULTS.md)。

## 构建与依赖

参考系统为 ATK-DLRK3568、Rockchip Linux 5.10.160 和 Buildroot。主机使用 CMake 3.13 或更高版本和 Buildroot 交叉工具链，部署时使用 ADB。YOLOv8n 推理依赖位于项目目录内。

| 项目 | 路径或默认值 |
| --- | --- |
| SDK | [构建脚本](../scripts/build.sh) 内的 `sdk`，默认 `$HOME/rk3568_linux5.10_sdk` |
| 交叉工具链 | SDK 下 `buildroot/output/rockchip_atk_dlrk3568/host/bin/aarch64-buildroot-linux-gnu-g++` |
| 构建 | `./scripts/build.sh`，在脚本开头设置 `sdk`、`out` 和 `jobs` |
| 部署 | `./scripts/deploy.sh BOARD_SERIAL [OUTPUT]`，如修改 `out`，请显式传入对应目录 |
| YOLOv8 后处理 | `third_party/yolov8/postprocess.cc` 编入 `camera_app`，`postprocess.h` 定义 9 个 INT8 输出的解码接口 |
| RKNN | `third_party/rknn/include/rknn_api.h` 用于编译，`third_party/rknn/lib/aarch64/librknnrt.so` 复制到程序同级目录 |
| 模型与标签 | `model/yolov8n.rknn`、`model/coco_80_labels_list.txt`，部署时保留相对路径 |
| 构建输出 | 主机 `/tmp/camera-yolo-build`，含 `camera_app`、`librknnrt.so` 和 `model/` |
| 调试部署 | 板端 `/tmp/course-camera`，重启后可能清空。不会替换持久安装 |
| Qt | SDK sysroot 下 `usr/include/qt5`，板端 `/usr/lib/qt/plugins/platforms/libqoffscreen.so` |

使用 `adb devices` 确认序列号。部署脚本检查设备树型号 `Alientek ATK-DLRK3568 Board`。启动时工作目录必须包含模型和标签。详见 [README](../README.md)。

### 运行时依赖

| 组件 | 用途 |
| --- | --- |
| `model/yolov8n.rknn` | 单路 640×640 RGB888 输入，9 个 INT8 输出张量 |
| `model/coco_80_labels_list.txt` | COCO 类别索引与标签映射 |
| `librknnrt.so` | 随应用部署的 AArch64 RKNN 运行库，通过 ELF 的 `$ORIGIN` 加载 |
| Qt 5 Core / Gui、Cairo、中文字体 | 触摸界面、状态栏、检测框和文字 |
| libdrm、librga、RKAIQ | 显示提交、硬件图像处理和 ISP 自动控制 |
| media-ctl、v4l2-ctl | 媒体拓扑查询、传感器格式和帧间隔配置 |

## 已验证的硬件映射

节点可能随内核和枚举顺序变化。通过 `media-ctl -p`、`v4l2-ctl --list-devices` 和 `cat /proc/bus/input/devices` 核对。

| 硬件 | 实测配置 |
| --- | --- |
| 相机 | IMX415，MIPI CSI-2 四通道，D-PHY0 |
| 主路 / 副路 | `/dev/video0` 1920×1080 NV12、`/dev/video1` 640×360 NV12 |
| 传感器 / ISP | 本板曾枚举为 `/dev/v4l-subdev3`、`/dev/v4l-subdev0`，Qt 按实体名查询 |
| ISP 状态 | 采集中读 `/proc/rkisp-vir0`，检查帧率、frameloss、ErrCnt 和 3A 模块 |
| 显示 | `/dev/dri/card0`，DSI-1，VP1，1080×1920，实测约 59.97 Hz |
| 显示状态 | `/sys/kernel/debug/dri/0/summary`、`/sys/kernel/debug/dri/0/state` |
| 触摸 | `dsi1_ts_gt9xx`，BTN_TOUCH、ABS_MT_POSITION_X/Y |
| 3A | `/etc/init.d/S40rkaiq_3A start` 或 `stop`，进程 `rkaiq_3A_server` |

### 数据布局

主路输出 1920×1080 NV12，旋转后有效区域为 1080×1920。参考板的 DRM 视频层实测行跨度为 1088 字节，UV 平面偏移为 2,088,960 字节。缓冲区寻址使用驱动返回的行跨度与偏移，避免将有效宽度作为行跨度。

副路将 640×360 NV12 旋转为 360×640 有效区域，左右各补 140 像素，按 BT.601 全范围转换为 RGB888。模型坐标映射到竖屏时，横坐标减去 140 后乘 3，纵坐标直接乘 3，再裁剪至有效显示区域。实现见[推理模块](../src/inference/yolo_detector.cpp)。

## 参考板的持久安装

本板使用 Buildroot 的 `/etc/init.d/rcS`。独立启动脚本 `/etc/init.d/S99course-camera` 等待设备与 3A 就绪，在 `/opt/course-camera` 运行 `./camera_app --ui`。脚本只安装在参考板，仓库的部署脚本不配置开机启动。

临时调试前，先在触摸界面退出或在板端执行以下命令。调试结束后可手动启动，下一次开机也会启动。

```sh
/etc/init.d/S99course-camera stop
# 调试结束后
/etc/init.d/S99course-camera start
```

只取消自启动时，先停止程序，再删除 `/etc/init.d/S99course-camera`。完全卸载时再删除 `/opt/course-camera`。不要删除系统 3A 服务。
