# 项目环境信息

维护日期：2026-12-18。用于跨对话复用环境信息，不替代 README 和实施计划。仅在相关信息变化或经核实补充时更新。

## 宿主机与构建

以下路径已在宿主机确认存在；构建和部署默认值已对照仓库脚本。

| 项目 | 路径或入口 |
| --- | --- |
| 项目目录 | `/home/leslie/Course_Project` |
| SDK 目录 | `/home/leslie/rk3568_linux5.10_sdk`；构建脚本可通过 `RK3568_SDK` 覆盖 |
| 交叉编译器 | SDK 下 `buildroot/output/rockchip_atk_dlrk3568/host/bin/aarch64-buildroot-linux-gnu-g++` |
| SDK 内核驱动 | SDK 下 `kernel/drivers/media/i2c/imx415.c` |
| SDK IQ 源文件 | SDK 下 `external/camera_engine_rkaiq/rkaiq/iqfiles/isp21/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json`；持久保存适配应同步这里 |
| Buildroot IQ 构建副本 | SDK 下 `buildroot/output/rockchip_atk_dlrk3568/build/camera-engine-rkaiq-1.0/rkaiq/iqfiles/isp21/` 中同名 JSON；增量安装可能继续使用该副本 |
| Buildroot 根文件系统 IQ | SDK 下 `buildroot/output/rockchip_atk_dlrk3568/target/etc/iqfiles/` 中同名 JSON；是镜像生成目录，不替代源文件 |
| 仓库驱动对照文件 | `bsp/imx415.c`；不代表 SDK 或板端已同步 |
| 默认构建目录 | 宿主机 `/tmp/course-camera-build` |
| 构建入口 | `./tools/build_rk3568.sh` |
| 部署入口 | `./tools/deploy_rk3568.sh BOARD_SERIAL` |
| 1080p LSC 候选生成 | `python3 tools/prepare_imx415_iq.py INPUT.json OUTPUT.json`；从板端取回实际 IQ 文件作输入，输出到独立文件，不自动部署 |

仓库驱动修改不会自动应用到 SDK 或板端；内核编译、烧录按开发者实际操作确认。

已核对 `buildroot/package/rockchip/camera-engine-rkaiq/camera-engine-rkaiq.mk`：源目录为 `external/camera_engine_rkaiq`，当前配置为 RK3568/ISP21、直接安装 `isp21/*.json`，未启用 IQ 二进制转换。SDK IQ 源文件、Buildroot 构建副本、target 和板端四份 JSON 的 SHA-256 一致，均含 4K 和 1080p LSC。完整同步命令见实施文档；更新后须重新生成并烧录根文件系统镜像，仅重编内核不包含 IQ JSON。

## 板端入口

以下由本次板端输出确认。设备序列号、节点及实体编号可能随设备、内核和枚举变化，使用前按需复查。

| 项目 | 已确认信息 |
| --- | --- |
| 开发板 | 正点原子 ATK-DLRK3568，RK3568 + IMX415 |
| 部署脚本校验型号 | `Alientek ATK-DLRK3568 Board` |
| 本次 ADB 序列号 | `971fd458b2dc62b0`；用 `adb devices` 复查 |
| 默认部署程序 | `/tmp/course-camera/camera_app`；重启后可能丢失，需重新部署 |
| 主路 / 副路 | `/dev/video0` / `/dev/video1` |
| Sensor | `/dev/v4l-subdev3`，实体 `76`，名称 `m00_b_imx415 4-001a-1` |
| ISP | `/dev/v4l-subdev0`，实体 `1`，名称 `rkisp-isp-subdev` |
| RKAIQ 程序 | `/usr/bin/rkaiq_3A_server` |
| RKAIQ 服务源码 | SDK 下 `external/camera_engine_rkaiq/rkaiq_3A_server/rkaiq_3A_server.cpp` |
| 实际加载的 IQ 文件 | `/etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json`；板端 RKAIQ 日志确认 |
| 当前板端 IQ 配置 | 用户已部署脚本生成的 4K+1080p LSC 配置；两种输入模式均画面正常、LSC ON、30 FPS 已实测，共用 IQ 保留 isFpsFix=0、FpsValue=30 |
| 板端 IQ 备份现状 | 用户保留 `.before-lsc-test` 原版备份（4K LSC、开启），已删除 `.before-1080p-lsc` 中间备份；后缀追加在实际 IQ 文件路径后，恢复前核实存在。另见 `.bak` 文件，具体内容和来源待核对 |
| RKAIQ 服务脚本 | `/etc/init.d/S40rkaiq_3A`；切换前停流并执行 `stop`，设置模式和帧率后执行 `start` |
| 3A 服务适配 | 已同步 SDK 源码、Buildroot 构建源码、target 和板端。板端原程序备份为 `/usr/bin/rkaiq_3A_server.before-imx415-60`，未重新生成镜像 |
| ISP 状态入口 | `/proc/rkisp*` |
| RKAIQ 日志获取 | 板端没有 `logread`；退出采集并停止服务后，可前台运行 `/usr/bin/rkaiq_3A_server 2>&1 \| tee /tmp/rkaiq-binning.log`；结束前台调试后再通过服务脚本 `start` 恢复 |
| 显示状态入口 | `/sys/kernel/debug/dri/0/summary`、`/sys/kernel/debug/dri/0/state` |
| DSI 屏幕 | `DSI-1`，本次 connector ID 为 `180`，DRM 驱动名 `rockchip` |
| 屏幕模式 | `1080×1920p60`，总时序 1144×1943。DTS 请求 133.368 MHz，板端启动时 `dclk_vop1` 报告 133.300 MHz，推算约 59.97 Hz。原厂 121 MHz 约 54.44 Hz |
| LCD 时序入口 | SDK 下 `kernel/arch/arm64/boot/dts/rockchip/rk3568-atk-evb1-ddr4-v10.dtsi` 的 `dsi1_timing0`，由 `rk3568-lcds.dtsi` 的 1080P 分支选中 |
| DSI 链路 | 板端 `dsi@fe070000`，VP1、RGB888、4 lane，未指定 `rockchip,lane-rate`。可通过 `/sys/kernel/debug/clk/clk_summary` 查看 `dclk_vop1` |
| 已安装测试工具 | `media-ctl`、`v4l2-ctl`、`gst-launch-1.0`、`gst-inspect-1.0`、`modetest`、`ffplay` |

## 调试时必须注意

- Sensor 模式切换需停流，并同步配置 ISP 格式和裁切；`camera_app --mode capture/preview` 仅选择应用运行方式。
- 原厂 Binning 30 模式为 `SGBRG12_1X12/1944x1097`，ISP 从 `(12,8)` 裁出 `1920×1080`；4K 恢复步骤见[实施计划](IMX415_1080p60.md)。不要把本次选择的模式当成下次启动后的固定状态。
- 3A 启动时读取 IMX415 的 RAW12 1944×1097 模式和帧间隔，仅在 60 FPS 时向 AE 请求固定帧率。Binning 30 和 60 实测 VBLANK 分别为 2068 和 1153，切换时显式设置帧率并核对采集结果。
- 板端 GStreamer 带定制 RGA 加速。做软件路径对照时使用 `GST_VIDEO_FLIP_USE_RGA=0 GST_VIDEO_CONVERT_USE_RGA=0`；旋转使用 `videoflip video-direction=90l`，并核对输出尺寸。
- 本次独立 NV12 显示需使用 `kmssink driver-name=rockchip connector-id=180 force-modesetting=false`；强制主图层的相机 NV12 管线曾协商失败。RGB 测试图可使用 `force-modesetting=true`。
- RAW12 Binning 的近黑偏绿问题已定位到 LSC 配置。补齐 1080p LSC 后，用户确认 1080p30 和切回 4K30 均画面正常、LSC ON、30 FPS。完整画质及长期稳定性尚未验收；双向切换、IQ 部署及回滚命令见[实施文档](IMX415_1080p60.md)。
- 原 IQ 开启 LSC 时持续报告 `ALSC:E:can't find 1920x1080 in lscResName`；SDK 同名原始 IQ JSON 的 `main_scene[0].sub_scene[0].scene_isp21.lsc_v2.common.resolutionAll` 仅有 `3840x2160`。当前板端已补齐 1080p LSC，并恢复启用，不再处于全局关闭 LSC 的临时状态。
- 仓库提供离线 LSC 适配脚本：保留原 4K 配置，新增 1080p 八段网格 X=`[120]×8`、Y=`[67,68]×4`，复制 4K 表并仅修改其分辨率前缀及 resolution，更新条目数并启用 LSC。参考 IQ 共 21 张 4K 表，生成后共 42 张；光源引用后缀不变。1080p 系数复用 4K 标定数据，已通过基本画面验证，不等同于 Binning 专用标定；脚本只生成候选文件。
- 早期周期性黑带在相机采集文件中可见，RGB/NV12 固定测试图正常；RKAIQ 重启后黑带转为近黑偏绿。黑带与 LSC 的因果关系尚未单独验证，不等同于当前近黑偏绿问题的已确认结论。
- 本地 SDK 的 RKAIQ 服务源码将 prepare 尺寸默认设为 `2688×1520`，本次未修改。已核对 LSC 实际尺寸来源：`CamHwIsp20::getSensorModeData()` 读取 ISP pad0 裁切 → `snsDes.isp_acq_width/height` → `RkAiqHandle::configInparamsCom()` 的 `sns_op_width/height` → LSC prepare 拼接分辨率名称。不是由应用 NV12 输出尺寸或 Python 脚本向运行中的 AIQ 直接传参；详细代码导读见实施文档。

## 信息缺失时的查询命令

宿主机：

```sh
adb devices
```

板端：

```sh
media-ctl -p
v4l2-ctl --list-devices
v4l2-ctl -d /dev/v4l-subdev3 -L
ps -ef | grep '[r]kaiq_3A_server'
grep -l 'rkaiq_3A_server' /etc/init.d/* /etc/inittab 2>/dev/null
modetest -M rockchip -c
```

ISP 运行状态在预览或采集期间读取 `cat /proc/rkisp*`。仅在相关任务需要时查询，核实后更新上方对应条目，不累积完整命令输出。
