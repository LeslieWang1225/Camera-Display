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
| YOLOv8 后处理 | `src/inference/yolo_decoder.cpp` 编入 `camera_app`，`src/inference/yolo_decoder.hpp` 定义 9 个 INT8 输出的解码接口。配套模型和运行库在 RK3568 上实测为 NC1HWC2、C2=8、w_stride=0，单通道分数图实际分配 16 通道。切换模型或运行库后重新查询 |
| RKNN | `rknn/include/rknn_api.h` 用于编译，`rknn/lib/aarch64/librknnrt.so` 复制到程序同级目录 |
| 模型与标签 | `model/yolov8n.rknn`、`model/coco_80_labels_list.txt`，部署时保留相对路径 |
| 构建输出 | 主机 `/tmp/camera-yolo-build`，含 `camera_app`、`librknnrt.so` 和 `model/` |
| 调试部署 | 板端 `/tmp/course-camera`，重启后可能清空。不会替换持久安装 |
| RKAIQ 开发环境 | 已核对交叉编译器 sysroot 中的 `usr/include/rkaiq/uAPI2/`（sysctl、AE）及 `usr/lib/librkaiq.so`。参考板 `/usr/lib/librkaiq.so` 与 Buildroot target 库内容一致 |
| Qt | SDK sysroot 下 `usr/include/qt5`，板端 `/usr/lib/qt/plugins/platforms/libqoffscreen.so` |

使用 `adb devices` 确认序列号。部署脚本检查设备树型号 `Alientek ATK-DLRK3568 Board`。模型与标签从 /proc/self/exe 对应的程序目录下的 model/ 加载，已验证从根目录启动。详见 [README](../README.md)。

### 运行时依赖

| 组件 | 用途 |
| --- | --- |
| `model/yolov8n.rknn` | 单路 640×640 RGB888 输入，9 个 INT8 输出张量 |
| `model/coco_80_labels_list.txt` | COCO 类别索引与标签映射 |
| `librknnrt.so` | 随应用部署的 AArch64 RKNN 运行库，通过 ELF 的 `$ORIGIN` 加载 |
| Qt 5 Core / Gui（offscreen）、中文字体 | 触摸界面、状态栏、检测框和文字 |
| libdrm、librga、RKAIQ | 显示提交、硬件图像处理和 ISP 自动控制 |
| `/etc/iqfiles/` | IMX415 对应的 IQ 文件，由进程内 AIQ 加载 |

## 已验证的硬件映射

节点可能随内核和枚举顺序变化。通过 `media-ctl -p`、`v4l2-ctl --list-devices` 和 `cat /proc/bus/input/devices` 核对。

| 硬件 | 实测配置 |
| --- | --- |
| 相机 | IMX415，MIPI CSI-2 四通道，D-PHY0 |
| 主路 / 副路 | `/dev/video0` 1920×1080 NV12、`/dev/video1` 640×360 NV12 |
| 传感器 / ISP | 本板曾枚举为 `/dev/v4l-subdev3`、`/dev/v4l-subdev0`，MediaController 按实体、使能链路和设备号解析 |
| ISP 状态 | 采集中读 `/proc/rkisp-vir0`，检查帧率、frameloss、ErrCnt 和 3A 模块 |
| 显示 | `/dev/dri/card0`，DSI-1，VP1，1080×1920，实测约 59.97 Hz。DSI 的 NV12 图层仅支持 rotate-0 和 reflect-y，竖屏需 RGA 或 CPU 旋转 |
| 显示状态 | `/sys/kernel/debug/dri/0/summary`、`/sys/kernel/debug/dri/0/state` |
| 触摸 | `dsi1_ts_gt9xx`，协议 A，BTN_TOUCH、ABS_MT_POSITION_X/Y、ABS_MT_TRACKING_ID，无 ABS_MT_SLOT，按能力位发现 |
| 旧版外部 3A | `/etc/init.d/S40rkaiq_3A start` 或 `stop`，进程 `rkaiq_3A_server` |

### 数据布局

主路两条路径默认使用完整视野，输出 1920×1080 NV12，旋转后有效区域为 1080×1920。参考板的 DRM 视频层实测行跨度为 1088 字节，UV 平面偏移为 2,088,960 字节。缓冲区寻址使用驱动返回的行跨度与偏移，避免将有效宽度作为行跨度。

通过 `modetest -M rockchip -p` 核对图层的 possible_crtcs、formats 和 rotation。运行时按属性名查询，避免固定对象编号。此 SDK 在 `kernel/drivers/gpu/drm/rockchip/rockchip_drm_drv.c` 定义数值范围型 COLOR_SPACE，`rockchip_drm_vop2.c` 按 V4L2_COLORSPACE_JPEG 选择 BT.601 全范围。标准属性按 COLOR_ENCODING、COLOR_RANGE 的枚举名解析。

副路将 640×360 NV12 旋转为 360×640 有效区域，左右各补 140 像素，按 BT.601 全范围转换为 RGB888。模型坐标映射到竖屏时，横坐标减去 140 后乘 3，纵坐标直接乘 3，再裁剪至有效显示区域。实现见[推理模块](../src/inference/yolo_detector.cpp)。

## 参考板的持久安装

本板的 Buildroot `/etc/init.d/rcS` 依次调用 S 开头的服务脚本。持久程序为 `/opt/course-camera/camera_app --ui`，模型和运行库与程序同目录部署。临时部署脚本不更新持久安装。重刷系统镜像后需重新核对启动脚本。

- 板端 `/etc/init.d/S40rkaiq_3A` 保留原服务，在 start 分支开头加 `[ ! -x /etc/init.d/S99course-camera ] || exit 0`，在 stop 分支开头加 `pidof rkaiq_3A_server >/dev/null || exit 0`。新版 S99 存在且可执行时，手动 start 也会跳过外部 3A。
- [S99course-camera](../scripts/S99course-camera) 安装为 `/etc/init.d/S99course-camera`，权限 0755。启动前最多等待约 10 秒，检查 DRM、媒体节点和 rkisp_mainpath。应用自行发现触摸设备，开流前启动进程内 3A。重复 start 跳过已运行的实例，stop 发送 SIGTERM 并等待退出。进入调试前先停 S99，见[操作步骤](../README.md#44-qt-触摸操作)。
- 仅取消应用开机启动时，停止 S99 后将其移出 init.d。下次开机会恢复外部 3A。不要只去掉执行位，rcS 仍会尝试执行脚本。

本板升级前的三个文件保存在 `/opt/course-camera-pre-step8`，旧模型、标签和运行库与新版一致。回退需同时恢复应用和两个脚本。先退出手工运行的实例，再在板端执行以下命令。

```sh
(
    set -e
    cd /opt/course-camera-pre-step8
    for f in camera_app S40rkaiq_3A S99course-camera; do test -x "$f"; done
    /etc/init.d/S99course-camera stop
    /etc/init.d/S40rkaiq_3A stop
    cp -p camera_app /opt/course-camera/
    cp -p S40rkaiq_3A S99course-camera /etc/init.d/
    sync
    /etc/init.d/S40rkaiq_3A start
    /etc/init.d/S99course-camera start
)
```
