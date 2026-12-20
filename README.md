# Camera-Display

基于 **RK3568 SoC 与 Sony IMX415** 的嵌入式 Linux 实时视觉与边缘推理终端，涵盖 **V4L2 Sensor 驱动扩展、Media Controller 拓扑控制、进程内 RKAIQ 3A、DMA-BUF 零拷贝、RGA 硬件加速、RKNPU 双缓冲流水线推理与 DRM Atomic KMS 多图层合成** 全链路实现。

[性能总览](#核心性能表现) · [技术亮点](#二核心技术亮点) · [构建与部署](#四构建与使用) · [板级适配](docs/IMX415_1080p60.md) · [环境与自启](docs/PROJECT_CONTEXT.md) · [测试报告](docs/TEST_RESULTS.md)

---

### 核心性能表现

> 测试平台：正点原子 ATK-DLRK3568（Linux 5.10.160 / Buildroot）、Sony IMX415（4-lane MIPI CSI-2）、1080×1920 MIPI DSI 屏、YOLOv8n INT8。

| 核心指标 | 初始基线 | 优化后实测 | 关键技术手段 |
| :--- | :---: | :---: | :--- |
| **1080p60 双路采集 / 显示** | 60.00 / 59.80 FPS | **60.00 / 59.96 FPS** | IMX415 2×2 Binning 60fps 驱动 + DSI 60Hz 时序 + DRM Atomic KMS |
| **3A 首次启动 / 切帧率成功率** | 6/12（依赖重启重试） | **20/20（冷启动 & 切换均零重试）** | 原生 Media/Subdev ioctl + 进程内 `librkaiq` 状态机时序收敛 |
| **YOLOv8n 推理吞吐 / NPU 负载** | 20.22 FPS / 71%–75% | **26.35 FPS / 91.4%**（+30.3%） | `rknn_dup_context` 双缓冲流水线 + `NC1HWC2` 零拷贝 + NEON/LUT 解码 |
| **主路旋转（RGA vs NEON CPU）** | 20.42 ms / 65.9% CPU | **5.02 ms / 15.5% CPU**（耗时 -75.4%） | V4L2 → RGA → DRM PRIME 全硬件 DMA-BUF 零拷贝 |
| **OSD 图层重绘均值** | 18.7 ms | **1.67 ms**（降幅 91%） | 统一渲染栈 + 三缓冲独立脏区与图元缓存 |

---

## 一、项目简介

### 1.1 概述

本项目面向**边缘智能监控、工业视觉巡检与嵌入式人机交互**等低延迟视觉场景，在 RK3568 平台上构建了一套从图像传感器驱动采集、NPU 实时目标检测到高清屏显的完整端侧视觉终端。

IMX415 通过 4-lane MIPI CSI-2 接入 RKISP21，借助 ISP 片上双缩放通道将高速显示与低频 AI 推理硬件隔离：
- **主路（MainPath）**：输出全视野 `1920×1080 NV12 @ 60fps`，通过 DMA-BUF 共享给 RGA 硬件完成 270° 旋转，直接写入 DRM 视频层缓冲，由 VOP2 硬件完成 YUV→RGB 色彩转换与扫描输出。
- **副路（SelfPath）**：ISP 片上硬件降采样至 `640×360 NV12 @ 60fps`，经 RGA 完成旋转、BT.601 转色与 Letterbox 补边后零拷贝写入 RKNPU 输入缓冲，运行 YOLOv8n INT8 检测与多目标平滑跟踪，再经独立 ARGB8888 图层由 VOP2 硬件叠加至屏幕。

### 1.2 系统架构

```text
┌──────────────────────────────────────────────────────────────────────────────┐
│                              用户态 (Userspace)                              │
│                                                                              │
│  ┌──────────────────────┐   eventfd / QSocketNotifier   ┌─────────────────┐ │
│  │  交互控制与状态机     │ ◄───────────────────────────► │ Touch / Signal  │ │
│  │  (UI / CLI 统一入口)  │                               │ (evdev/SIGINT)  │ │
│  └──────┬───────────────┴───────────────────────────────┴─────────────────┘ │
│         │ 严格时序：配拓扑 → 启动 AIQ → 开流 → 停流 → 释放 AIQ               │
│         ▼                                                                    │
│  ┌──────────────────────────┐        ┌────────────────────────────────────┐ │
│  │ MediaController          │        │ AiqManager (进程内 librkaiq uAPI2) │ │
│  │ (MEDIA_IOC / SUBDEV_IOC) │        │ init → AE 60fps → prepare → start  │ │
│  └────────────┬─────────────┘        └─────────────────┬──────────────────┘ │
│               │                                        │                    │
│  ┌────────────▼────────────────────┐  ┌────────────────▼──────────────────┐ │
│  │ MainPath 60fps (1920×1080 NV12) │  │ SelfPath 60fps (640×360 NV12)     │ │
│  │  └─ V4L2 MPLANE + EXPBUF        │  │  └─ V4L2 MPLANE + EXPBUF          │ │
│  │     └─ RGA 硬件旋转 270°        │  │     └─ RGA 旋转/转色/补边(640×640)│ │
│  │        └─ DRM NV12 双缓冲       │  │        └─ RKNN 双上下文流水线     │ │
│  │           │                     │  │           ├─ NPU: rknn_run (INT8) │ │
│  │           │                     │  │           └─ CPU: NC1HWC2+NEON+LUT│ │
│  │           │                     │  │              └─ Tracker → OSD 3缓冲│ │
│  └───────────┼─────────────────────┘  └─────────────────────────┬─────────┘ │
│              └──────────────► DRM Atomic KMS ◄──────────────────┘           │
└────────────────────────────────────┬─────────────────────────────────────────┘
                                     │ ioctl / DMA-BUF / PRIME
┌────────────────────────────────────▼─────────────────────────────────────────┐
│                          内核态与硬件 (Kernel & SoC)                         │
│   IMX415 (V4L2 Subdev) ─► MIPI CSI-2 D-PHY0 ─► RKISP21 (MP/SP) ─► RGA / NPU │
│                                                                ─► VOP2 ─► DSI│
└──────────────────────────────────────────────────────────────────────────────┘
```

**核心数据流**：
- **视频零拷贝路径**：`IMX415 (RAW12) → RKISP MainPath (DMA-BUF) → RGA 270° 旋转 → DRM PRIME NV12 Plane → VOP2 合成 → MIPI DSI`。
- **AI 零拷贝流水线**：`RKISP SelfPath (DMA-BUF) → RGA 预处理 → RKNN Non-Cacheable 输入 → RKNPU (双上下文交替推理) → Cacheable NC1HWC2 输出 (`rknn_mem_sync`) → CPU NEON/LUT 解码 + 分类 NMS + Tracker → 异步 ARGB8888 OSD Plane`。

---

## 二、核心技术亮点

### 2.1 IMX415 内核驱动扩展与并发规范化（Linux V4L2 Subdev）

在 Rockchip Linux 5.10 的 [bsp/imx415.c](bsp/imx415.c) 中保留原有 4K30 与 Binning 30 模式，新增 **2×2 Binning 1080p60 线性模式**，并按内核规范梳理帧间隔接口、寄存器写入原子性与并发锁：

- **1080p60 硬件时序与寄存器配置**：新增 36 项 Binning 60fps 寄存器序列，配置水平/垂直合并读出、4-lane 891 Mbps/lane 链路及 CSI-2 D-PHY 时序；设置 `HMAX = 550`、`VMAX = 2250`（行计数时钟 74.25 MHz，对应 16.67 ms 帧周期，默认 VBLANK 1153 行，最大曝光 2242 行）。
- **无溢出精确帧间隔选择**：实现 `VIDIOC_SUBDEV_S_FRAME_INTERVAL`，停流状态下在同 `bus_fmt/width/height/hdr_mode` 模式中，采用 `div_u64_rem()` 约分比较商与余数，**零浮点、防 64 位溢出**地匹配最近合法帧间隔并回写；`G_FRAME_INTERVAL` 统一返回标称 `max_fps`，避免暗光下 AE 拉长 VBLANK 干扰模式识别，动态帧长由 `V4L2_CID_VBLANK` 表达。
- **声明式模式约束与同规格保持**：在 `imx415_mode` 中引入 `vblank_min` 替代硬编码判断；优化 `imx415_find_best_fit()`，相同格式重复协商时保持已选的 60 FPS 模式。
- **寄存器原子写入与锁序列化**：使用 `GROUP_HOLD`（`0x3001`）保护线性模式 3 字节 `SHR0` / `VMAX` 写入，异常路径确保释放保持并保留首个错误码；将 HDR 模式切换与曝光更新全路径纳入 `imx415->mutex` 保护，配合 `lockdep_assert_held()` 校验锁不变式。驱动差异通过内核 `checkpatch` 零错误、零警告校验。
- **配套 ISP 与屏参适配**：编写 [prepare_imx415_iq.py](tools/prepare_imx415_iq.py) 为 ISP21 IQ 补充 1080p LSC 网格与 21 张校正表（解决低分偏色）；调整 DSI 面板像素时钟（121 MHz → 133.3 MHz），将屏刷新率由 54.44 Hz 提升至 59.97 Hz。

### 2.2 原生 Media Controller 控制与进程内 RKAIQ 3A 管控

- **纯 Linux ioctl 拓扑发现与模式切换**：[MediaController](src/camera/media_controller.cpp) 脱离 `media-ctl`/`v4l2-ctl` 外部命令与文本解析，直接调用 `MEDIA_IOC_ENUM_ENTITIES` / `MEDIA_IOC_ENUM_LINKS` 构建反向链路图，由 `rkisp-isp-subdev` 溯源解析 Sensor、ISP、MainPath 与 SelfPath 设备节点；通过 `flock(LOCK_EX | LOCK_NB)` 防止多实例冲突，所有格式、裁切与帧间隔写入后逐项回读验证，支持失败自动回滚与退出恢复初始状态。
- **进程内 RKAIQ 消除启动竞态**：[AiqManager](src/camera/aiq_manager.cpp) 直接集成 `librkaiq`（uAPI2 `sysctl` + `AE` 接口），由单一状态机严格控制 `配置拓扑 → AIQ init → Bin60 固定 AE 帧率 → prepare → start → 视频 STREAMON` 时序，彻底消除外部 `rkaiq_3A_server` 进程竞态导致的 `waiting on params stream on event timeout`。冷启动 20/20、30/60 FPS 切换 20/20 均在第 5 帧一次就绪，**零超时重试**。

### 2.3 RKNPU 零拷贝与双上下文三阶段流水线优化

针对单线程串行推理存在 NPU 硬件空等（初始负载仅 71%–75%）的瓶颈，[YoloDetector](src/inference/yolo_detector.cpp) 与 [YoloDecoder](src/inference/yolo_decoder.cpp) 从内存、并发与算法三个层面完成深度优化：

- **端到端零拷贝与精准 Cache 策略**：
  - **输入端（硬件写 → 硬件读）**：分配 `RKNN_FLAG_MEMORY_NON_CACHEABLE` 缓冲并通过 `rknn_set_io_mem` 绑定，开机一次初始化灰边并做 `DMA_BUF_IOCTL_SYNC` 同步，运行期 RGA 直接 DMA 写入有效区，关闭冗余输入 Cache 刷新。
  - **输出端（硬件写 → CPU 密集读）**：按 `RKNN_QUERY_NATIVE_OUTPUT_ATTR` 分配 `RKNN_FLAG_MEMORY_CACHEABLE` 内存绑定 9 个原生 `NC1HWC2` 输出张量，推理后通过 `rknn_mem_sync(FROM_DEVICE)` 失效旧缓存供 CPU 高速读取，输出获取耗时从 `7.73 ms` 降至 **`0.27 ms`**（保留预分配 NCHW 自动回退机制）。
- **双上下文固定绑定三阶段流水线**：通过 `rknn_dup_context` 创建共享权重的双 RKNN Context，各自永久绑定一套输入与 9 个原生输出缓冲，规避每帧重绑开销（~1.15 ms/帧）；RGA 预处理、NPU 推理与 CPU 解码跟踪三线程严格交替并行，推理吞吐由 **20.22 FPS 提升至 26.35 FPS**，NPU 负载从 **73% 提升至 91.4%**（逼近 37.35 ms 单次推理对应的 26.77 FPS 硬件上限）。
- **后处理算法修复与微优化**：
  - 修复原厂例程 NMS 排序索引错位 Bug，实现标准**按类别抑制（Class-Aware NMS）**；
  - DFL Softmax 先减最大值使量化零点 `zp` 数学相消并防指数上溢，预建 3 组 256 项 `float` 指数查表（LUT）消除热路径 `std::exp()`；
  - 在 `NC1HWC2`（C2=8）原生布局下使用 **AArch64 NEON 指令**（`vld1_s8` / `vmaxv_s8` / `vceq_s8` / `vminv_u8`）一次完成 8 通道 argmax，复用候选内存容器，解码耗时由 `2.10 ms` 降至 **`1.19 ms`**。

### 2.4 DMA-BUF 硬件加速、Atomic KMS 与局部脏区 OSD

- **DMA-BUF + RGA 硬件加速**：主路采集缓冲经 `VIDIOC_EXPBUF` 共享给 RGA 硬件完成 270° 旋转，直接写入 PRIME 导出的 DRM NV12 显示缓冲。在 4K30 同视野、同方向对比中，即便 CPU 路径采用手写 **AArch64 NEON 8×8 分块转置（`vqtbl4_u8`）**，DMA-BUF + RGA 仍将每帧处理均值从 `20.42 ms` 降至 **`5.02 ms`**（-75.4%），进程 CPU 占用从 `65.93%` 降至 **`15.45%`**（-76.6%）。
- **全链路 DRM Atomic KMS**：[DsiOutput](src/display/drm_display.cpp) 统一采用 Atomic modeset（`MODE_ID` blob）、`TEST_ONLY` 校验、`NONBLOCK` 翻页事件及 `COLOR_SPACE` / `COLOR_ENCODING` 属性枚举解析；UI 会话常驻单一 DRM Master，通过 `std::shared_ptr<FrameBuffer>` 跨模式切换保活当前扫描帧，退出完整恢复原显示状态。
- **异步三缓冲局部脏区 OSD**：[OsdRenderer](src/display/osd_renderer.cpp) 移除冗余渲染库，统一在普通内存预绘并缓存状态栏数字、边框条与标签；三块 ARGB8888 缓冲各自维护 `uiVersion` 与旧框脏区差集，仅向 DRM 显存写入变化区域，将重绘均值从 `18.7 ms` 压降至 **`1.67 ms`**。

### 2.5 全事件驱动异步架构

- **微秒级 `eventfd` 停流唤醒**：[StopEvent](src/stop_event.cpp) 封装非阻塞 `eventfd`，主副路 V4L2 采集及待机循环通过 `poll(dev_fd, stop_fd)` 统一阻塞等待；`sigaction` 信号处理器仅安全写入 8 字节并保护 `errno`，稳态信号响应 **< 1.2 ms**。
- **零轮询输入与资源常驻**：UI 层使用 `QSocketNotifier` 监听触摸设备、终端输入、退出信号与会话完成事件，按 `EVIOCGBIT` / `INPUT_PROP_DIRECT` 能力位自动发现触屏（兼容 MT 协议 A/B）；YOLOv8n 模型首次加载后常驻复用，按 `/proc/self/exe` 定位模型资源，检测开关请求耗时 **< 0.2 ms**。

---

## 三、目录结构

```text
camera-display/
├── bsp/                              # 内核驱动与板级硬件配置
│   ├── imx415.c                      # IMX415 V4L2 子设备驱动（含 1080p60 线性模式与并发加固）
│   ├── imx415.config                 # 相关内核 Kconfig 片段
│   └── rk3568-atk-imx415.dtsi        # IMX415 + CSI-2 D-PHY0 + RKISP 设备树片段
├── src/
│   ├── camera/                       # 原生 Media Controller 拓扑控制与进程内 RKAIQ 3A 管理
│   │   ├── media_controller.{hpp,cpp}
│   │   └── aiq_manager.{hpp,cpp}
│   ├── capture/                      # V4L2 MPLANE 采集、DMA-BUF 导出与帧率/序号统计
│   │   ├── v4l2_capture.{hpp,cpp}
│   │   └── capture_stats.hpp
│   ├── inference/                    # RKNPU 双上下文流水线、NEON/LUT 解码器与目标跟踪
│   │   ├── yolo_detector.{hpp,cpp}
│   │   ├── yolo_decoder.{hpp,cpp}
│   │   └── detection_tracker.hpp
│   ├── display/                      # DRM Atomic KMS、RGA/NEON 帧处理、异步三缓冲 OSD
│   │   ├── drm_display.{hpp,cpp}
│   │   ├── frame_processor.{hpp,cpp}
│   │   ├── osd_renderer.{hpp,cpp}
│   │   ├── osd_worker.hpp
│   │   └── display_preview.{hpp,cpp}
│   ├── ui/camera_ui.cpp              # 事件驱动交互前端（Qt5 offscreen + evdev 触屏）
│   ├── stop_event.{hpp,cpp}          # eventfd 异步停流原语
│   ├── preview_worker.hpp            # 主路最新帧单槽队列与缓冲归还
│   ├── pipeline_profile.hpp          # 分阶段耗时与 P95 性能统计
│   └── main.cpp                      # CLI / UI 统一入口与信号处理
├── model/                            # YOLOv8n INT8 模型与 COCO 80 类标签
├── rknn/                             # RKNN Runtime 头文件与 AArch64 运行库
├── tools/prepare_imx415_iq.py        # ISP21 1080p LSC 镜头阴影校正表生成脚本
├── scripts/                          # AArch64 交叉编译、ADB 部署与 Buildroot 启动脚本
│   ├── build.sh
│   ├── deploy.sh
│   └── S99course-camera
├── docs/                             # 板级适配、构建环境与完整性能测试报告
└── CMakeLists.txt
```

---

## 四、构建与使用

### 4.1 软硬件环境

| 项目 | 配置说明 |
| :--- | :--- |
| **硬件平台** | 正点原子 ATK-DLRK3568（RK3568）、Sony IMX415（4-lane MIPI CSI-2）、1080×1920 MIPI DSI 屏 |
| **系统环境** | Rockchip Linux 5.10.160、Buildroot、RKISP21、RKAIQ uAPI2、RKNPU、RGA、DRM/KMS |
| **板端依赖** | `libdrm`、`librga`、`librkaiq.so`、`Qt5Core / Qt5Gui (offscreen)`、`/etc/iqfiles/` 配套 IQ |
| **主机依赖** | Linux、Buildroot AArch64 交叉工具链、CMake ≥ 3.13、ADB |

### 4.2 设备树与硬件节点

内核与设备树适配参考 [bsp/rk3568-atk-imx415.dtsi](bsp/rk3568-atk-imx415.dtsi)、[bsp/imx415.config](bsp/imx415.config) 与 [IMX415 板级适配说明](docs/IMX415_1080p60.md)。应用运行时通过 Media Controller 自动解析硬件节点，参考板常见映射如下：

| 节点 | 说明 |
| :--- | :--- |
| `/dev/media0` | RKISP 媒体拓扑设备（应用自动发现 Sensor / ISP / MainPath / SelfPath） |
| `/dev/video0` / `/dev/video1` | RKISP MainPath（主路预览） / SelfPath（副路推理） |
| `/dev/dri/card0` | DRM/KMS 显示控制器（DSI-1 / VP1） |
| `/proc/rkisp-vir0` | ISP 实时帧率、3A 模块状态与丢帧计数 |

### 4.3 交叉编译与部署

```bash
# 1. 在 scripts/build.sh 开头确认 SDK 路径后执行交叉编译（默认输出至 /tmp/camera-yolo-build）
./scripts/build.sh

# 2. 通过 ADB 部署至开发板 /tmp/course-camera（含 camera_app、librknnrt.so 与 model/）
adb devices
./scripts/deploy.sh <BOARD_SERIAL>
```

### 4.4 运行与调试

应用内独占 RKAIQ 3A，手动调试前先停止开机自启服务及冲突的外部 3A 进程：

```bash
/etc/init.d/S99course-camera stop

# 交互模式（支持触摸屏或终端按键 p/d/f/q + 回车）
cd /tmp/course-camera
./camera_app --ui
```

| 交互操作 | 终端按键 | 功能说明 |
| :--- | :---: | :--- |
| 启动 / 停止预览 | `p` | 启停主路采集与预览，停止后返回待机 |
| 开启 / 关闭检测 | `d` | 启停副路 YOLOv8n 检测（待机可直接开启；关闭自动清框，模型常驻） |
| 切到 60 帧 / 30 帧 | `f` | 1080p Binning 60 FPS 与 30 FPS 动态切换，保持当前业务状态 |
| 退出 | `q` / `Ctrl+C` | 安全停流、释放图层并恢复启动前的传感器模式与两路裁切 |

**命令行调试与性能采样**：

```bash
# 纯采集测试
./camera_app --mode capture --frames 300

# 预览路径对照（RGA 硬件加速 vs NEON CPU 旋转）
COURSE_PROFILE=1 ./camera_app --mode preview --path rga --async --duration 60
COURSE_PROFILE=1 ./camera_app --mode preview --path cpu --async --duration 60

# 开启双路 YOLOv8n 推理并打印全链路分段统计（均值 / P95）
COURSE_PROFILE=1 ./camera_app --mode preview --yolo --duration 60
```

### 4.5 单元测试与板端状态观测

**历史主机离线解码器单元测试**（无需板端 SDK，覆盖 LUT 精度、分类 NMS、NC1HWC2 布局与边界条件）。测试源码已从当前目录移除，可从提交 `d37eb76` 取出复测：

```bash
git show d37eb76:tests/test_postprocess.cpp > /tmp/test_postprocess.cpp
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -fsanitize=address,undefined \
    -Isrc /tmp/test_postprocess.cpp src/inference/yolo_decoder.cpp -o /tmp/test_postprocess
/tmp/test_postprocess
```

**板端运行态硬件观测**：

```bash
cat /proc/rkisp-vir0                 # 核对 ISP 输入 1920x1080@60fps、3A 模块状态与丢帧计数
cat /sys/kernel/debug/dri/0/summary  # 核对 VOP2 NV12 视频层与 ARGB8888 图形层双层合成
cat /sys/kernel/debug/rknpu/load     # 实时观测 RKNPU 利用率
```

---

## 五、性能测试摘要

### 5.1 1080p60 双路检测整机性能（180 秒实测）

| 指标 | 初始基线 / 串行方案 | 优化后实测 | 提升说明 |
| :--- | ---: | ---: | :--- |
| 主路采集 / 显示帧率 | 60.00 / 59.80 FPS | **60.00 / 59.96 FPS** | 10,767 帧零缺口、零错误、零超时 |
| 副路采集 / 有效推理帧率 | 60.00 / 20.22 FPS | **60.00 / 26.35 FPS** | 吞吐提升 **+30.3%**，逼近硬件极限 |
| RKNPU 平均负载 | 71%–75% | **91.38%**（88%–93%） | 双上下文三阶段流水线充分隐藏 CPU 开销 |
| 输出同步 / 后处理解码均值 | 7.73 ms / 2.10 ms | **0.27 ms / 1.19 ms** | `NC1HWC2` 零拷贝 + NEON + 256 项 LUT |
| OSD 重绘均值 | 18.7 ms | **1.67 ms** | 三缓冲独立脏区与图元缓存，耗时下降 **91%** |
| 检测结果发布至翻页 P95 | 73.92 ms | **50.18 ms** | 端到端显示响应缩短 **23.7 ms** |

### 5.2 主路图像处理对比：DMA-BUF + RGA vs NEON CPU（4K30 全视野，60 秒 × 3 轮均值）

| 处理路径 | 图像旋转均值 | 出队至翻页均值 / P95 | 进程 CPU 占用 | 显示帧率 |
| :--- | ---: | ---: | ---: | ---: |
| **CPU（ARM64 NEON 8×8 转置）** | 20.42 ms | 49.42 / 64.97 ms | 65.93% | 29.95 FPS |
| **DMA-BUF + RGA 硬件旋转** | **5.02 ms** | **15.20 / 22.48 ms** | **15.45%** | **29.99 FPS** |
| **优化收益** | **-75.4%** | **-69.2% / -65.4%** | **-76.6%** | 零主动跳帧 |

更多分项数据（20/20 3A 启动与切换实测、双缓冲原生输出验证、150 秒内存/FD/DMA-BUF 稳定性数据）见 [完整性能测试报告](docs/TEST_RESULTS.md)。

---

<p align="center">Developed by <b>Leslie Wang</b></p>
