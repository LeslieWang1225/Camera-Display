# Camera-Display

基于 **RK3568 SoC 与 Sony IMX415** 的嵌入式实时视觉终端，支持 1080p60 双路采集、MIPI DSI 竖屏显示、YOLOv8n 目标检测与 Qt 触摸交互。

---

## 一、项目简介

### 1.1 概述

本项目在正点原子 ATK-DLRK3568 开发板上实现了从图像传感器采集到目标检测与屏幕显示的完整链路。IMX415 通过四通道 MIPI CSI-2 接入 RKISP，由 ISP 同时输出两路分辨率不同的 NV12 图像。

- **主路（MainPath）** 保留 1920×1080 画面。RGA 将图像旋转 270° 后写入 NV12 显示缓冲，由 VOP2 完成显示端色彩转换。
- **副路（SelfPath）** 输出 640×360 图像。RGA 完成旋转、转色和补边，生成 640×640 RGB888 输入，交给 NPU 执行 YOLOv8n 推理。

两路独立调度。即使模型每秒只完成约 20 次推理，视频仍可按接近 60 FPS 的速度刷新。用户可以在触摸屏上启停预览、开关检测或切换采集帧率。

### 1.2 系统架构

```mermaid
flowchart TD
    sensor["IMX415"] -->|MIPI CSI-2| isp["RKISP"]
    isp --> main["MainPath · /dev/video0<br/>1920 × 1080 NV12"]
    isp --> sub["SelfPath · /dev/video1<br/>640 × 360 NV12"]
    main -->|DMA-BUF| rotate["RGA 旋转 270°"]
    rotate --> video["DRM 视频层<br/>1080 × 1920 NV12"]
    sub -->|DMA-BUF| prep["RGA 旋转、转色、补边<br/>640 × 640 RGB888"]
    prep --> npu["YOLOv8n 推理 · yolo_detector.cpp<br/>RKNN Runtime · librknnrt.so"]
    model["model/yolov8n.rknn"] -.-> npu
    npu -->|9 个 INT8 张量| post["解码、NMS 与坐标还原<br/>third_party/yolov8/postprocess.cc"]
    labels["model/coco_80_labels_list.txt"] -.-> post
    post --> boxes["目标跟踪 · detection_tracker.hpp"]
    boxes --> osd["Cairo 检测框 + Qt 控件<br/>DRM 图形层 · ARGB8888"]
    video --> kms["DRM Atomic KMS"]
    osd --> kms
    kms --> vop["VOP2 图层合成"]
    vop -->|MIPI DSI| lcd["LCD · 1080 × 1920"]
```

**缓冲区流转**　V4L2 通过 DMA-BUF 将采集缓冲共享给 RGA。主路旋转完成后即可归还源缓冲，副路也在预处理完成后归还源缓冲。视频层和图形层通过 DRM Atomic KMS 一次提交，翻页确认后再复用旧的显示缓冲。

---

## 二、技术亮点

### 2.1 IMX415 驱动扩展与 1080p60 适配

在 Rockchip Linux 5.10 的 IMX415 V4L2 子设备驱动中，保留原有 4K30 和 Binning 30 模式，新增 **2×2 Binning 60 FPS 线性模式**。两种 Binning 模式均输出 1944×1097 RAW12，RKISP 从 `(12, 8)` 裁出 1920×1080。由于尺寸和像素格式相同，驱动需要单独处理帧间隔选择，避免上层重复协商格式时回退到 30 FPS。

| 驱动改动 | 参考板 SDK 实现 |
| --- | --- |
| 寄存器与时序 | 新增含 36 项寄存器写入的模式表，配置水平与垂直合并读出、初始快门、时钟和 CSI-2 时序。设置 HMAX 为 550、VMAX 为 2250，对应约 16.67 ms 帧周期 |
| 模式注册与匹配 | 在 `supported_modes` 注册四通道 RAW12 模式，调整 `imx415_find_best_fit()`，相同格式再次协商时保留已选的 60 FPS 模式 |
| 帧间隔接口 | 实现 `imx415_s_frame_interval()`，通过 `VIDIOC_SUBDEV_S_FRAME_INTERVAL` 在停流时选择 30 或 60 FPS。出流期间返回 `-EBUSY`，互斥锁保护模式切换 |
| V4L2 控件联动 | 在 `imx415_apply_mode()` 中同步更新水平消隐、垂直消隐、曝光范围、链路频率与像素速率。60 FPS 模式的默认 VBLANK 为 1153 行，默认帧长下曝光上限为 2242 行 |

配套的 RKAIQ 服务仅在 60 FPS 模式下固定帧率，曝光与增益仍自动调节。[IQ 适配工具](tools/prepare_imx415_iq.py) 保留原有 4K 表并补充 1080p 镜头阴影校正配置。

[仓库驱动对照稿](bsp/imx415.c) 和实测 SDK 的链路频率菜单存在差异。移植前请核对 [IMX415 板级适配说明](docs/IMX415_1080p60.md)。

### 2.2 双路采集与推理解耦

主路显示和副路推理共用[单槽队列](src/preview_worker.hpp)的调度逻辑。工作线程繁忙时，新帧替换尚未处理的待选帧，正在处理的缓冲保持有效。采集线程统一执行 `DQBUF` 和 `QBUF`，避免慢速推理长期占用 ISP 的采集缓冲。

### 2.3 YOLOv8n 推理与检测框映射

1. **输入预处理**　[推理模块](src/inference/yolo_detector.cpp) 通过 `rknn_set_io_mem` 绑定模型输入缓冲。RGA 把 640×360 的 NV12 图像旋转并转为 360×640 的 RGB888，直接写入缓冲中央。左右各 140 像素的灰边只需初始化一次。
2. **NPU 推理**　RKNN Runtime 加载 `model/yolov8n.rknn`。程序在启动时校验 640×640 输入和 3 个尺度的 9 个 INT8 输出张量。替换模型时需核对检测头布局和类别顺序。
3. **结果映射**　[后处理模块](third_party/yolov8/postprocess.cc) 解码候选框，执行非极大值抑制（NMS），去除水平补边后将坐标放大 3 倍，映射到 1080×1920 竖屏。类别名称取自 [COCO 标签表](model/coco_80_labels_list.txt)。[目标跟踪模块](src/inference/detection_tracker.hpp) 根据检测框重叠程度关联相邻结果，平滑位置并抑制类别标签频繁切换。

模型、标签和 RKNN 依赖来自正点原子 RK3568 配套的 YOLOv8 例程。后处理基于该例程精简，仅支持本项目的 RK3568 量化模型。三个尺度分别为 80×80、40×40 和 20×20，每个尺度包含 64 通道边框分布、80 通道类别分数和 1 通道分数汇总。置信度阈值为 0.25，NMS 的 IoU 阈值为 0.45，每帧最多返回 128 个框。

### 2.4 异步 OSD 与双图层显示

视频层采用 **NV12 双缓冲**，图形层采用 **ARGB8888 三缓冲**。Cairo 绘制检测框，Qt 绘制帧率信息和触摸控件。[OSD 线程](src/display/osd_worker.hpp) 在空闲缓冲上更新图层，显示线程取最新完成的图层。绘制未完成时沿用上一层，视频继续刷新。

### 2.5 模式切换与启动恢复

[Qt 界面](src/ui/camera_ui.cpp) 在切换帧率时先停流，再由[模式管理模块](src/ui/camera_mode.hpp) 配置传感器、ISP、两路裁切和 3A 服务。预热期间检查白平衡增益及统计模块，连续三次异常时停流并重启 3A，最多重试一次。正常退出后恢复启动时的模式与裁切。

---

## 三、目录结构

```text
camera-display/
├── bsp/                         # 板级适配参考
│   ├── imx415.c                 # IMX415 驱动对照源码
│   ├── imx415.config            # 内核配置片段
│   └── rk3568-atk-imx415.dtsi   # 摄像头设备树片段
├── model/
│   ├── yolov8n.rknn             # RK3568 量化模型
│   └── coco_80_labels_list.txt  # COCO 80 类标签
├── third_party/
│   ├── rknn/
│   │   ├── include/rknn_api.h
│   │   └── lib/aarch64/librknnrt.so
│   └── yolov8/
│       ├── postprocess.cc       # RK3568 INT8 解码与 NMS
│       └── postprocess.h        # 输出结构与解码接口
├── src/
│   ├── capture/                 # V4L2、DMA-BUF 和帧统计
│   ├── display/                 # RGA、DRM/KMS 和异步 OSD
│   ├── inference/
│   │   ├── yolo_detector.cpp    # 副路调度、RGA 预处理与 RKNN 推理
│   │   ├── yolo_detector.hpp    # 检测接口
│   │   └── detection_tracker.hpp # 检测结果跟踪
│   ├── ui/                      # Qt 界面与模式切换
│   ├── main.cpp                 # 程序入口和命令行参数
│   ├── preview_worker.hpp       # 最新帧队列与缓冲归还
│   └── pipeline_profile.hpp     # 分阶段性能统计
├── scripts/
│   ├── build.sh                 # AArch64 交叉编译
│   └── deploy.sh                # ADB 部署
├── tools/
│   └── prepare_imx415_iq.py     # 生成 1080p LSC 配置
├── docs/
│   ├── PROJECT_CONTEXT.md       # 构建环境与硬件映射
│   ├── IMX415_1080p60.md        # 传感器、ISP 和屏幕适配
│   └── TEST_RESULTS.md          # 测试方法与实测数据
├── CMakeLists.txt
└── README.md
```

---

## 四、使用方式

### 4.1 硬件与软件环境

| 项目 | 参考配置 |
| --- | --- |
| 主控与相机 | ATK-DLRK3568、Sony IMX415、四通道 MIPI CSI-2 |
| 显示与触摸 | 1080×1920 MIPI DSI 屏、GT9xx |
| 系统 | Rockchip Linux 5.10.160、Buildroot、RKISP、RKAIQ、RKNPU |
| 板端依赖 | libdrm、librga、Qt 5 Gui（offscreen）、Cairo、中文字体、media-ctl、v4l2-ctl |
| 主机依赖 | Linux、Buildroot AArch64 工具链、CMake ≥ 3.13、ADB（部署时使用） |
| 模型与运行库 | 项目内的 `model/` 与 `third_party/rknn/` |

### 4.2 设备树与视频节点

首次适配时，参考 [设备树片段](bsp/rk3568-atk-imx415.dtsi) 和 [内核配置](bsp/imx415.config)，核对 IMX415、CSI-2 D-PHY 和 RKISP 之间的连接。应用构建脚本只编译用户态程序。60 FPS 需要提前完成传感器、IQ、3A 服务和屏幕时序适配。

在板端检查媒体拓扑与视频节点。

```sh
media-ctl -p
v4l2-ctl --list-devices
```

| 节点 | 作用 |
| --- | --- |
| `/dev/video0` | RKISP MainPath，主路预览 |
| `/dev/video1` | RKISP SelfPath，副路推理 |
| `/dev/dri/card0` | DRM/KMS 显示 |
| `/proc/rkisp-vir0` | ISP 输入、帧率、丢帧计数和 3A 模块状态 |

以上为参考板的设备映射。不同 BSP 的枚举结果可能变化，详见[板端环境](docs/PROJECT_CONTEXT.md)。

### 4.3 编译与部署

在 [scripts/build.sh](scripts/build.sh) 开头设置 SDK 目录 `sdk`、输出目录 `out` 和并行任务数 `jobs`。在项目根目录直接构建，无需传入参数。

```sh
./scripts/build.sh
```

[CMake](CMakeLists.txt) 将项目内的 YOLOv8 后处理源码编入 `camera_app`，并复制模型、标签和 AArch64 运行库。构建结果默认位于 `/tmp/camera-yolo-build`，包含 `camera_app`、`librknnrt.so` 和 `model/`。部署时将 `BOARD_SERIAL` 替换为实际序列号。若修改了 `out`，将新目录作为部署脚本的第二个参数。

```sh
adb devices
./scripts/deploy.sh BOARD_SERIAL
```

部署目录为板端 `/tmp/course-camera`，重启后可能清空。部署脚本不会配置开机启动或覆盖参考板的持久安装。

### 4.4 Qt 触摸操作

退出占用摄像头或 DRM 的其他程序，保持 RKAIQ 运行。参考板开机运行的是 `/opt/course-camera` 下的持久安装。验证新构建时，先在触摸屏退出旧程序，再启动调试目录中的程序。手动启动时，在板端进入包含 `model/` 的程序目录。

```sh
cd /tmp/course-camera
./camera_app --ui
```

| 屏幕操作 | 终端按键加回车 | 行为 |
| --- | --- | --- |
| 启动 / 停止预览 | `p` | 打开主路或释放相机返回待机 |
| 开启 / 关闭检测 | `d` | 待机时可直接进入检测。预览中切换只启停副路，关闭时清除检测框 |
| 切到 60 帧 / 切到 30 帧 | `f` | 在 1080p Binning 60 与 30 之间切换，保留原来的待机、预览或检测状态 |
| 退出 | `q` 或 Ctrl+C | 停流、解绑图层。若切换过帧率则恢复启动模式及两路裁切 |

界面沿用当前输入模式。若从 4K30 启动，先点“切到 60 帧”，再点“开启检测”。切回 30 帧使用 1080p30，正常退出后恢复 4K30。

### 4.5 命令行调试

命令行沿用当前传感器模式。`--path` 仅选择显示路径，默认为 `rga`。Qt 和 YOLOv8n 均使用该路径。

| `--path` | 图像处理 | 显示缓冲 |
| --- | --- | --- |
| `cpu` | CPU 从 4K NV12 中拷贝裁切区域，软件缩放并转色 | XRGB8888 双缓冲 |
| `dmabuf-direct` | ISP 裁切、缩放，DRM 通过 DMA-BUF 直接扫描采集缓冲 | 复用 V4L2 的 NV12 缓冲 |
| `rga` | ISP 输出全视野 1920×1080，RGA 旋转 270°，保留 NV12 | NV12 双缓冲 |

在 4K30 输入下分别运行以下命令，保持调度方式和测试时长一致。`cpu` 与 `dmabuf-direct` 使用相同的默认裁切区域，可通过 `--crop` 修改。`rga` 保留全视野，不接受 `--crop`。三组结果用于比较整条预览路径的开销，处理的像素数量和视野不同。

```sh
./camera_app --mode preview --path cpu --async --duration 60
./camera_app --mode preview --path dmabuf-direct --async --duration 60
./camera_app --mode preview --path rga --async --duration 60
```

其他常用命令包括采集验证和开启推理时的分段计时。

```sh
./camera_app --help
./camera_app --mode capture --frames 300
COURSE_PROFILE=1 ./camera_app --mode preview --yolo --duration 60
```

开启 `COURSE_PROFILE=1` 后，可分别加 `COURSE_PROFILE_SYNC_OSD=1` 或 `COURSE_PROFILE_NO_BOXES=1` 对照同步绘制和不画框时的性能。统计采样会占用内存，建议限定时长。

`gaps` 表示采集序号缺口，`skipped` 表示应用主动替换待处理帧。Qt 主路结合时间戳将相邻跳号后重号单列为 `sequence_pairs`。显示帧率与推理帧率独立统计。

### 4.6 测试验证

切换至 1080p60 并开启检测。屏幕顶部显示采集、显示和推理帧率，画面中叠加检测框、类别与跟踪编号。可在另一个终端检查 ISP、显示图层及 NPU 负载。

```sh
cat /proc/rkisp-vir0
cat /sys/kernel/debug/dri/0/summary
cat /sys/kernel/debug/rknpu/load
```

当前后处理已通过 RK3568 离线对照。37 组输入共输出 72 个框，与厂商原版逐框一致。详见[后处理验证](docs/TEST_RESULTS.md#5-yolov8n-后处理一致性)。

当前版本在 1080p60 模式下完成三轮 Qt 实机复测，每轮有效采集超过 70 秒。帧率单位为 FPS。

| 测试场景 | 主路采集 | 副路采集 | 显示 | 推理 |
| --- | ---: | ---: | ---: | ---: |
| 纯预览 | 60.00 | — | 59.87 | — |
| 待机开启检测 | 60.00 | 60.00 | 59.79 | 20.23 |
| 停止后再次检测 | 60.00 | 60.00 | 59.80 | 20.21 |

两轮检测平均每次重绘约 1 个框，均达到显示 59.5 FPS、推理 15 FPS 的目标。主路无错误帧或超时，第一轮检测的副路记录到 3 个序号缺口。详见[测试报告](docs/TEST_RESULTS.md)中的计数说明与适用范围。
