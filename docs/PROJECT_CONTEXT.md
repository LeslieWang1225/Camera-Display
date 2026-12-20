# 构建环境、硬件映射与板端自启配置

本文档记录 **ATK-DLRK3568** 的交叉构建依赖、硬件节点映射、内存数据布局及 Buildroot 持久安装与回退方式。驱动适配见 [IMX415_1080p60.md](IMX415_1080p60.md)，测试数据见 [TEST_RESULTS.md](TEST_RESULTS.md)。

---

## 一、构建工具与运行时依赖

| 项目 | 路径 / 说明 |
| :--- | :--- |
| **SDK 与工具链** | 默认 `$HOME/rk3568_linux5.10_sdk`，`aarch64-buildroot-linux-gnu-g++`（C++17） |
| **编译脚本** | `./scripts/build.sh`（默认输出至主机 `/tmp/camera-yolo-build`） |
| **调试部署** | `./scripts/deploy.sh <BOARD_SERIAL> [OUT_DIR]`（部署至板端 `/tmp/course-camera`，不覆盖持久安装） |
| **RKAIQ 依赖** | SDK sysroot `usr/include/rkaiq/uAPI2/` 与 `/usr/lib/librkaiq.so`，配套 `/etc/iqfiles/` |
| **RKNN 依赖** | 仓库 `rknn/include/rknn_api.h`、`rknn/lib/aarch64/librknnrt.so`（通过 ELF `$ORIGIN` 加载） |
| **模型与标签** | `model/yolov8n.rknn`、`model/coco_80_labels_list.txt`（按 `/proc/self/exe` 相对路径定位） |
| **图形与显示** | `libdrm`、`librga`、`Qt5Core / Qt5Gui`（`libqoffscreen.so`） |

---

## 二、硬件节点与数据布局

### 2.1 参考板硬件映射

应用运行时通过 `MediaController` 与 `evdev` 能力位自动发现设备节点，参考板典型映射如下：

| 子系统 | 设备节点 / 实测配置 |
| :--- | :--- |
| **相机链路** | IMX415（4-lane MIPI CSI-2, D-PHY0）→ RKISP21（`/dev/media0`） |
| **视频流节点** | MainPath `/dev/video0`（1920×1080 NV12）、SelfPath `/dev/video1`（640×360 NV12） |
| **ISP 运行态** | `/proc/rkisp-vir0`（帧率、`ErrCnt`、`frameloss`、`LSC`/`AWBGAIN`/`RAWAWB`/`RAWAE0`） |
| **显示输出** | `/dev/dri/card0`（DSI-1 / VP1，1080×1920 @ 59.97 Hz，NV12 Overlay + ARGB8888 Primary） |
| **触摸输入** | `dsi1_ts_gt9xx`（按 `EVIOCGBIT` / `INPUT_PROP_DIRECT` 自动识别，兼容 MT 协议 A/B） |

### 2.2 缓冲区与坐标布局

- **主路 NV12**：ISP 输出 1920×1080 NV12，经 RGA（或 NEON CPU）逆时针旋转 90° 后写入 1080×1920 DRM 视频层（板端实测行跨度 `pitch = 1088` 字节，UV 偏移 `2,088,960` 字节，全程按驱动返回步长寻址）。DRM 色彩属性按名称解析 Rockchip `COLOR_SPACE`（`V4L2_COLORSPACE_JPEG`）或标准 `COLOR_ENCODING` / `COLOR_RANGE`。
- **副路 RGB888 & 原生张量**：ISP SelfPath 输出 640×360 NV12，RGA 旋转 270°、BT.601 全范围转色并居中写入 640×640 RGB888 RKNN 输入缓冲（左右各 140 像素灰边仅初始化一次）。NPU 原生输出为紧排 `NC1HWC2`（`C2 = 8`，`w_stride = 0`），解码还原坐标时先做浮点去补边缩放 `(x - 140) * scaleX`、`y * scaleY` 再取整裁切。

---

## 三、Buildroot 持久安装与回退

参考板通过 `/etc/init.d/rcS` 拉起开机服务，持久程序安装于 `/opt/course-camera/`：

1. **开机自启脚本**：将 [scripts/S99course-camera](../scripts/S99course-camera) 安装为 `/etc/init.d/S99course-camera`（`0755`）。脚本等待 `/dev/dri/card0`、`/dev/media*` 及 `rkisp_mainpath` 就绪后后台启动 `/opt/course-camera/camera_app --ui`，支持防重复启动及 `SIGTERM` 平滑退出。
2. **与系统外部 3A 互斥**：由于新版应用进程内独占 RKAIQ，在 `/etc/init.d/S40rkaiq_3A` 的 `start` 分支开头增加 `[ ! -x /etc/init.d/S99course-camera ] || exit 0`，避免双 3A 冲突；同时保留原脚本以便随时切回。
3. **手动调试流程**：

```bash
/etc/init.d/S99course-camera stop
cd /tmp/course-camera && ./camera_app --ui
# 调试完成后恢复开机自启待机
/etc/init.d/S99course-camera start
```

4. **切回系统外部 3A 服务**：若需恢复系统默认的 `rkaiq_3A_server`，停止并移出 `/etc/init.d/S99course-camera` 后，执行 `/etc/init.d/S40rkaiq_3A start` 即可。
