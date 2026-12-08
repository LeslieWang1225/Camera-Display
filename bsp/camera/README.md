# ATK-DLRK3568 IMX415 配置

适用于正点原子 ATK-DLRK3568、Sony IMX415 和 Rockchip Linux 5.10.160 SDK。SDK 内核基线提交为 `d5eb2c1fedae5df289cceeb926e1eb4f6b8f74f4`。本目录供移植和复现参考，独立于应用的 CMake 构建。

| 文件 | 用途 |
| --- | --- |
| [rk3568-atk-imx415.dtsi](rk3568-atk-imx415.dtsi) | 板级设备树片段，包含传感器、D-PHY0、RKISP 和 IOMMU 的配置 |
| [imx415.config](imx415.config) | 从 SDK 内核配置整理的相关 Kconfig 选项，合入同版本的板级配置使用 |

## 板级连接

- I²C4 地址为 `0x1a`。输入时钟为 `CLK_CIF_OUT`，由驱动设置为 37.125 MHz。复位使用 `GPIO3_B6`（低有效），电源控制使用 `GPIO4_B4`（高有效）。
- 图像从 IMX415 通过四条 MIPI CSI-2 数据线进入 D-PHY0，再接入 `rkisp_vir0`，由 `rkisp_mainpath` 输出。RKISP 的 IOMMU 同时启用。
- SDK 原板级文件在 I²C4 上还定义了 IMX335、OV13850 和 VM149C。片段移除这三个设备及另外两条传感器端点连接，使 `0x1a` 只注册给 IMX415。IMX415 的模组名和镜头名沿用 SDK 配置。

## 在 SDK 中复现

1. 将 `rk3568-atk-imx415.dtsi` 放到 SDK 内核的 `arch/arm64/boot/dts/rockchip/`，在 `rk3568-atk-evb1-ddr4-v10-linux.dts` 末尾添加 `#include "rk3568-atk-imx415.dtsi"`。片段依赖该板级 DTS 及其包含文件定义的 SoC 节点和引脚。若使用其他屏幕，先在 SDK 中选择对应的屏幕配置，再生成板级 DTB。
2. 将 `imx415.config` 中的选项合入 SDK 的板级内核配置，再通过 SDK 的内核构建流程生成 `rk3568-atk-evb1-ddr4-v10-linux.dtb`。使用已配置的 SDK 内核构建环境时，也可在内核目录执行 `make ARCH=arm64 rockchip/rk3568-atk-evb1-ddr4-v10-linux.dtb`，沿用 SDK 的交叉编译环境。运行应用的预览模式时，板端须提供原生 `1080×1920` DSI 显示模式。
3. 板端启动后，用 `media-ctl -d /dev/media0 -p` 核对 IMX415、D-PHY0 和 RKISP 的链路，并根据输出确认 `rkisp_mainpath` 对应的视频节点。

## SDK 源码位置

| 组件 | SDK 根目录下的路径 |
| --- | --- |
| 板级设备树来源 | `kernel/arch/arm64/boot/dts/rockchip/rk3568-atk-evb1-ddr4-v10.dtsi` |
| SoC 节点与时钟引脚 | `kernel/arch/arm64/boot/dts/rockchip/rk3568.dtsi`、`rk3568-pinctrl.dtsi` |
| IMX415 驱动 | `kernel/drivers/media/i2c/imx415.c` |
| D-PHY 驱动 | `kernel/drivers/phy/rockchip/phy-rockchip-csi2-dphy.c`、`phy-rockchip-csi2-dphy-hw.c` |
| RKISP 驱动 | `kernel/drivers/media/platform/rockchip/isp/` |
| RKAIQ 模组调参 | `external/camera_engine_rkaiq/rkaiq/iqfiles/isp21/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json` |
