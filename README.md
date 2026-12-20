# Camera-Display

基于 **RK3568 SoC 与 Sony IMX415** 的嵌入式实时视觉终端，支持 1080p60 双路采集、MIPI DSI 竖屏显示、YOLOv8n 目标检测与 Qt 触摸交互。

[编译部署](#43-编译与部署) · [板级适配](docs/IMX415_1080p60.md) · [环境与回退](docs/PROJECT_CONTEXT.md) · [性能对比](docs/TEST_RESULTS.md#13-集成验收)

参考板 1080p60 双路检测约 180 秒，显示 **59.96 FPS**，有效推理 **26.35 FPS**，NPU 平均负载 **91.38%**。数据来自指定模型和实景输入，复现条件与限制见测试报告。

---

## 一、项目简介

### 1.1 概述

本项目在正点原子 ATK-DLRK3568 开发板上实现了从图像传感器采集到目标检测与屏幕显示的完整链路。IMX415 通过四通道 MIPI CSI-2 接入 RKISP，由 ISP 同时输出两路分辨率不同的 NV12 图像。

- **主路（MainPath）** 保留 1920×1080 画面。RGA 将图像旋转 270° 后写入 NV12 显示缓冲，由 VOP2 完成显示端色彩转换。
- **副路（SelfPath）** 输出 640×360 图像。RGA 完成旋转、转色和补边，生成 640×640 RGB888 输入，交给 NPU 执行 YOLOv8n 推理。

两路独立调度。模型每秒完成约 26 次推理时，视频仍可按接近 60 FPS 的速度刷新。用户可以在触摸屏上启停预览、开关检测或切换采集帧率。

### 1.2 系统架构

```mermaid
flowchart TD
    control["UI / CLI"] --> media["MediaController · 模式与裁切"]
    media -.-> sensor
    media -.-> aiq["AiqManager · 进程内 RKAIQ"]
    aiq -.-> isp
    sensor["IMX415"] -->|MIPI CSI-2| isp["RKISP"]
    isp --> main["MainPath · /dev/video0<br/>1920 × 1080 NV12"]
    isp --> sub["SelfPath · /dev/video1<br/>640 × 360 NV12"]
    main -->|DMA-BUF| rotate["RGA 旋转 270°"]
    rotate --> video["DRM 视频层<br/>1080 × 1920 NV12"]
    sub -->|DMA-BUF| prep["RGA 旋转、转色、补边<br/>640 × 640 RGB888"]
    prep --> npu["YOLOv8n 推理 · yolo_detector.cpp<br/>RKNN Runtime · librknnrt.so"]
    model["model/yolov8n.rknn"] -.-> npu
    npu -->|9 个 INT8 张量| post["解码、NMS 与坐标还原<br/>src/inference/yolo_decoder.cpp"]
    labels["model/coco_80_labels_list.txt"] -.-> post
    post --> boxes["目标跟踪 · detection_tracker.hpp"]
    boxes --> osd["Qt 检测框与控件<br/>DRM 图形层 · ARGB8888"]
    video --> kms["DRM Atomic KMS"]
    osd --> kms
    kms --> vop["VOP2 图层合成"]
    vop -->|MIPI DSI| lcd["LCD · 1080 × 1920"]
```

**控制顺序**　UI 和 CLI 共用媒体拓扑与 3A 管理。虚线表示配置关系。应用先确认传感器模式，再启动 RKAIQ 和视频流。UI 在待机与预览间保留同一个显示实例。

**缓冲区流转**　V4L2 通过 DMA-BUF 将采集缓冲共享给 RGA。主路旋转完成后即可归还源缓冲，副路也在预处理完成后归还源缓冲。视频层和图形层通过 DRM Atomic KMS 一次提交，翻页确认后再复用旧的显示缓冲。

---

## 二、技术亮点

### 2.1 IMX415 驱动扩展与 1080p60 适配

在 Rockchip Linux 5.10 的 IMX415 V4L2 子设备驱动中，保留原有 4K30 和 Binning 30 模式，新增 **2×2 Binning 60 FPS 线性模式**。两种 Binning 模式均输出 1944×1097 RAW12，RKISP 从 `(12, 8)` 裁出 1920×1080。由于尺寸和像素格式相同，驱动需要单独处理帧间隔选择，避免上层重复协商格式时回退到 30 FPS。

| 驱动改动 | 参考板 SDK 实现 |
| --- | --- |
| 寄存器与时序 | 新增含 36 项寄存器写入的模式表，配置水平与垂直合并读出、初始快门、时钟和 CSI-2 时序。设置 HMAX 为 550、VMAX 为 2250，对应约 16.67 ms 帧周期 |
| 模式注册与匹配 | 在 `supported_modes` 注册四通道 RAW12 模式，调整 `imx415_find_best_fit()`，相同格式再次协商时保留已选的 60 FPS 模式 |
| 帧间隔接口 | 实现 `imx415_s_frame_interval()`，停流后在同规格模式中选择最接近请求的帧间隔，并回写实际值。查询返回标称间隔，AE 通过 VBLANK 延长帧期。出流期间返回 `-EBUSY`，互斥锁保护模式切换 |
| V4L2 控件联动 | 在 `imx415_apply_mode()` 中同步更新水平消隐、垂直消隐、曝光范围、链路频率与像素速率。60 FPS 模式的默认 VBLANK 为 1153 行，默认帧长下曝光上限为 2242 行 |

应用内的 RKAIQ 仅在 60 FPS 模式下固定帧率，曝光与增益仍自动调节。[IQ 适配工具](tools/prepare_imx415_iq.py) 保留原有 4K 表并补充 1080p 镜头阴影校正配置。

[仓库驱动](bsp/imx415.c) 已与本机 SDK 逐字节核对一致，60 FPS 使用 446 MHz 菜单项。移植前请核对 [IMX415 板级适配说明](docs/IMX415_1080p60.md)。

### 2.2 双路采集与推理解耦

[预览流水线](src/display/display_preview.cpp) 负责采集、图层提交和统计，[帧处理器](src/display/frame_processor.cpp) 负责 RGA 或 CPU 旋转。主路异步显示使用[单槽队列](src/preview_worker.hpp)。副路使用两块输入和两组输出。RGA 只替换尚未被 NPU 领取的输入，CPU 取走一组输出后，NPU 才能写另一组。采集线程统一执行 `DQBUF` 和 `QBUF`，避免慢速推理长期占用 ISP 的采集缓冲。

### 2.3 YOLOv8n 推理与检测框映射

1. **输入预处理**　[推理模块](src/inference/yolo_detector.cpp) 通过 `rknn_set_io_mem` 绑定模型输入缓冲。RGA 把 640×360 的 NV12 图像旋转并转为 360×640 的 RGB888，直接写入缓冲中央。左右各 140 像素的灰边只需初始化一次。
2. **NPU 推理**　RKNN Runtime 加载 `model/yolov8n.rknn`。程序在启动时校验 640×640 输入和 3 个尺度的 9 个 INT8 输出张量。通过 `rknn_dup_context` 创建第二个上下文，每个上下文固定绑定一组输入输出，单线程交替推理。完成后通过 `rknn_mem_sync` 同步输出，CPU 并行解码和跟踪前一帧。原生布局为紧排 NC1HWC2（C2=8），初始化遇到不支持的布局或绑定失败时回退至预分配 NCHW。
3. **结果映射**　[后处理模块](src/inference/yolo_decoder.cpp) 为三个检测头分别预计算 DFL 指数表，复用候选框和排序索引。仅同类且 IoU 大于 0.45 的低分框会被抑制。去除补边后按实际显示尺寸缩放，再四舍五入并裁切。类别名称取自 [COCO 标签表](model/coco_80_labels_list.txt)。[目标跟踪模块](src/inference/detection_tracker.hpp) 根据检测框重叠程度关联相邻结果，平滑位置并抑制类别标签频繁切换。

模型、标签和 RKNN 依赖来自正点原子 RK3568 配套的 YOLOv8 例程。后处理基于该例程精简，仅支持本项目的 RK3568 量化模型。三个尺度分别为 80×80、40×40 和 20×20，每个尺度包含 64 通道边框分布、80 通道类别分数和 1 通道分数汇总。置信度阈值为 0.25，NMS 的 IoU 阈值为 0.45，每帧最多返回 128 个框。

### 2.4 异步 OSD 与双图层显示

视频层采用 **NV12 双缓冲**，图形层采用 **ARGB8888 三缓冲**。[OSD 渲染器](src/display/osd_renderer.cpp) 统一用 Qt QPainter 在普通内存中生成框边、标签和状态栏，命令行开启 OSD 时使用 offscreen。每块图层各自记录上次的检测框区域、栏版本和待更新区域，按 DRM 实际行跨度写入。[OSD 线程](src/display/osd_worker.hpp) 在空闲缓冲上更新图层，显示线程取最新完成的图层。绘制未完成时沿用上一层，视频继续刷新。详见[重绘开销与测试范围](docs/TEST_RESULTS.md#11-osd-局部更新)。

主副路分别使用 eventfd 中断采集等待。Qt 通过 QSocketNotifier 接收触摸、标准输入、退出信号和会话结束通知。检测首次开启后，模型、标签和 RKNN 输入输出缓冲常驻到进程退出。关闭检测时立即清空结果，后台等在途推理结束后释放本次副路导入的 DMA-BUF 句柄。切换帧率会重新建立采集会话，复用已加载的模型。

[显示控制](src/display/drm_display.cpp) 按 DSI 首选模式确定输出尺寸。整个 UI 进程共用一个 DRM master，首次提交和退出恢复使用 Atomic modeset。待机、预览和切帧率期间保留正在扫描的帧，下一次提交成功后再释放。主路仍使用双缓冲，翻页事件到达后才写入上一块缓冲。两条处理路径见 [FrameProcessor](src/display/frame_processor.cpp)。

### 2.5 模式切换与启动恢复

[MediaController](src/camera/media_controller.cpp) 枚举媒体实体与已启用链路，按设备号解析 Sensor、ISP、MainPath 和 SelfPath。它保存原始格式、帧间隔及裁切，停流后通过 ioctl 切换并校验配置。写入失败会尝试回滚，退出时重新核对并恢复初始配置。

[进程内 3A](src/camera/aiq_manager.cpp) 供 UI 预览、命令行采集和预览共用。确认传感器绑定后依次执行 init、prepare、start，再开启视频流。Bin60 在 prepare 前固定 AE 帧率。开流后每 5 个有效帧检查一次 LSC、AWBGAIN、RAWAWB、RAWAE0，首次全部开启即确认，至第 25 帧仍未就绪则报错，不自动重启。短采集可能先结束。切换模式或退出时先停视频，再停止并释放 AIQ。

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
├── rknn/
│   ├── include/rknn_api.h
│   └── lib/aarch64/librknnrt.so
├── tests/test_postprocess.cpp   # 主机解码测试
├── src/
│   ├── camera/                  # 媒体拓扑、模式控制与 RKAIQ
│   ├── capture/                 # V4L2、DMA-BUF 和帧统计
│   ├── display/                 # RGA、DRM/KMS 和异步 OSD
│   ├── inference/
│   │   ├── yolo_decoder.cpp     # INT8 DFL 解码与分类 NMS
│   │   ├── yolo_detector.cpp    # 副路调度、RGA 预处理与 RKNN 推理
│   │   ├── yolo_detector.hpp    # 检测接口
│   │   └── detection_tracker.hpp # 检测结果跟踪
│   ├── ui/                      # Qt 界面与模式切换
│   ├── main.cpp                 # 程序入口和命令行参数
│   ├── stop_event.cpp           # eventfd 停流通知
│   ├── preview_worker.hpp       # 最新帧队列与缓冲归还
│   └── pipeline_profile.hpp     # 分阶段性能统计
├── scripts/
│   ├── build.sh                 # AArch64 交叉编译
│   ├── deploy.sh                # ADB 临时部署
│   └── S99course-camera         # 参考板开机启动脚本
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
| 板端依赖 | libdrm、librga、Qt 5 Gui（offscreen）、中文字体、librkaiq.so、对应的 IQ 配置 |
| 主机依赖 | Linux、Buildroot AArch64 工具链、CMake ≥ 3.13、ADB（部署时使用） |
| 模型与运行库 | 项目内的 `model/` 与 `rknn/` |

### 4.2 设备树与视频节点

首次适配时，参考 [设备树片段](bsp/rk3568-atk-imx415.dtsi) 和 [内核配置](bsp/imx415.config)，核对 IMX415、CSI-2 D-PHY 和 RKISP 之间的连接。应用构建脚本只编译用户态程序。60 FPS 需要提前完成传感器、IQ、RKAIQ 运行库和屏幕时序适配。

以下工具仅用于板端人工核对。应用通过 Linux ioctl 枚举实体、解析设备节点并设置模式。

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

模型及标签按 `/proc/self/exe` 所在目录定位，保持程序同级的 `model/` 目录结构即可。部署目录为板端 `/tmp/course-camera`，重启后可能清空。部署脚本不会配置开机启动或覆盖参考板的持久安装。

### 4.4 Qt 触摸操作

参考板开机自动进入待机。UI 和 CLI 均独占进程内 RKAIQ。手动调试前停止自启动应用，确认没有其他相机进程和外部 3A。若旧系统仍运行 `rkaiq_3A_server`，先停止依赖它的应用，再执行 `/etc/init.d/S40rkaiq_3A stop`。程序检测到冲突时会报错退出。

```sh
/etc/init.d/S99course-camera stop
pidof camera_app
pidof rkaiq_3A_server
cd /opt/course-camera
COURSE_PROFILE=1 ./camera_app --ui
```

测试临时构建时将目录换为 `/tmp/course-camera`。调试结束后，参考板执行 `/etc/init.d/S99course-camera start` 恢复待机。旧系统按原状态恢复，先启动外部 3A 再启动旧应用。详见[开机配置与回退](docs/PROJECT_CONTEXT.md#参考板的持久安装)。

| 屏幕操作 | 终端按键加回车 | 行为 |
| --- | --- | --- |
| 启动 / 停止预览 | `p` | 打开主路或释放相机返回待机 |
| 开启 / 关闭检测 | `d` | 待机时可直接进入检测。预览中切换只启停副路，关闭时清除检测框 |
| 切到 60 帧 / 切到 30 帧 | `f` | 在 1080p Binning 60 与 30 之间切换，保留原来的待机、预览或检测状态 |
| 退出 | `q` 或 Ctrl+C | 停流、解绑图层。若切换过帧率则恢复启动模式及两路裁切 |

界面沿用当前输入模式。若从 4K30 启动，先点“切到 60 帧”，再点“开启检测”。切回 30 帧使用 1080p30，正常退出后恢复 4K30。

### 4.5 命令行调试

命令行沿用当前传感器模式。按上一节先停止冲突服务，进入调试目录。默认使用自动发现的 MainPath，`--device` 可指定该类 IMX415 链路的主路或副路节点。`--yolo` 需要主路作为输入，副路供推理使用。`--path` 仅选择显示路径，默认为 `rga`。Qt 和 YOLOv8n 均使用该路径。

| `--path` | 图像处理 | 显示缓冲 |
| --- | --- | --- |
| `cpu` | CPU 按 8 行分块，用 NEON 旋转 Y 和交错 UV，VOP2 转色 | NV12 双缓冲 |
| `rga` | ISP 输出全视野 1920×1080，RGA 旋转 270°，保留 NV12 | NV12 双缓冲 |

两条路径默认都将完整视野的 1920×1080 NV12 逆时针旋转 90°，输出 1080×1920。CPU 支持用 `--crop` 指定偶数对齐的 ISP 输入区域，旧竖向裁切旋转后可能留边。RGA 使用完整输入。

DMA-BUF 用来共享像素缓冲，RGA 执行旋转。参考板的 NV12 图层无法旋转 90°，已移除会回退到 RGA 的直显入口。对照时在 4K30 下交替执行以下命令，各测三次，保持 OSD 和推理关闭。

```sh
COURSE_PROFILE=1 ./camera_app --mode preview --path rga --async --duration 60
COURSE_PROFILE=1 ./camera_app --mode preview --path cpu --async --duration 60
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

双路检测时主副路采集均为 60.00 FPS，OSD 平均每次绘制 0.99 个框，重绘均值 1.67 ms。主路主动替换 5 帧，无采集缺口、错误或超时。

4K30 全视野预览各三轮，DMA-BUF + RGA 与 CPU 均接近 30 FPS。RGA 将每帧处理均值从 20.42 ms 降到 5.02 ms，进程占用从单核的 65.93% 降到 15.45%。详见[集成验收和测量限制](docs/TEST_RESULTS.md#13-集成验收)及[原生输出校验](docs/TEST_RESULTS.md#10-rknn-双缓冲实测)。

## 五、测试与依赖来源

在项目根目录运行离线解码测试，无需板端 SDK。测试依赖断言，请保留断言检查。

```sh
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Isrc tests/test_postprocess.cpp src/inference/yolo_decoder.cpp -o /tmp/test_postprocess
/tmp/test_postprocess
```

- [IMX415 驱动](bsp/imx415.c) 与[设备树片段](bsp/rk3568-atk-imx415.dtsi) 保留各自的许可声明。
- [解码器](src/inference/yolo_decoder.cpp) 基于 Rockchip 示例改写，保留原版权与 Apache-2.0 声明。
- `rknn/` 和 `model/` 中的厂商依赖及模型沿用原有来源。[RKNN 头文件](rknn/include/rknn_api.h) 含厂商使用与分发限制。使用或再分发前请自行核实相应授权。
