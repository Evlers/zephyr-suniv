# zephyr-suniv

[English](README.md) | 简体中文

Allwinner **suniv** 系列（F1C100s / F1C200s，ARM926EJ-S，ARMv5TEJ）的
树外 Zephyr 适配模块。

本仓库包含 SoC、板级、devicetree、驱动和 ARM9 补丁。

本仓库是 **suniv Zephyr 工作区**的一部分：west manifest、环境设置以及完整的
构建和烧录流程见
[suniv-zephyr-meta](https://github.com/Evlers/suniv-zephyr-meta)。

## 目录

```text
zephyr-suniv/
├── zephyr/module.yml            # Zephyr module 根目录（board/soc/dts）
├── boards/allwinner/            # 板级定义
├── doc/video/                   # CSI 采集与 VE 解码指南
├── soc/allwinner/suniv/         # SoC 公共代码和 Kconfig
│   ├── soc.yml                  # SoC 元数据
│   ├── Kconfig.soc              # SoC 功能配置
│   ├── Kconfig.defconfig        # SoC 默认配置
│   ├── soc.c                    # SoC 早期初始化
│   ├── soc.h                    # SoC 接口
│   └── pinctrl_soc.h            # pinctrl 定义
├── drivers/                     # 按外设类别划分的驱动
├── dts/
│   ├── arm/allwinner/suniv/
│   │   ├── f1c100s.dtsi         # 公共 F1C100s/F1C200s SoC
│   │   └── f1c200s.dtsi         # F1C200s 64 MiB DRAM 覆盖
│   └── bindings/                # devicetree binding
├── include/zephyr/dt-bindings/  # 公共 DT 宏
└── patches/
    ├── apply.py                 # 所有补丁系列共用的运行器
    ├── series                   # apply.py 使用的系列顺序
    └── arm9/                    # Zephyr v4.5 的 ARM9 补丁系列
```

## 支持情况

状态说明：`verified` 表示已在硬件验证；`implemented` 表示代码已实现但尚未
在硬件验证；`planned` 表示尚未实现。

### SoC 和板级

| 板级 | SoC | 状态 |
| --- | --- | --- |
| [`mangopi_r3`](boards/allwinner/mangopi_r3/README.md) | [F1C200s](dts/arm/allwinner/suniv/f1c200s.dtsi) | verified |
| [`lichee_nano`](boards/allwinner/lichee_nano/README.md) | [F1C100s](dts/arm/allwinner/suniv/f1c100s.dtsi) | verified |
| [`evlers_reel`](boards/allwinner/evlers_reel/README.md) | [F1C100s](dts/arm/allwinner/suniv/f1c100s.dtsi) | verified |

### 外设

| 子系统 | 状态 | 说明 |
| --- | --- | --- |
| UART / console | verified | UART0/UART1 |
| INTC / 异常 | verified | |
| MMU / I-D cache | verified | ARMv5 flat mapping |
| Timer / system clock | verified | timer0 tick |
| Counter | verified | timer2 alarm |
| Pinctrl | verified | |
| GPIO | verified | PA-PF，bank 中断 |
| Clock control / reset | verified | |
| SPI | verified | SPI0/SPI1 |
| DMA | verified | NDMA + DDMA，block list |
| SPI DMA | verified | RX/TX/全双工 |
| SD/MMC | verified | SDC0 4-bit |
| I2C | verified | TWI0，中断 + 异步 |
| CIR 接收 | verified | 64 B RLC FIFO，NEC/NECX/NEC32 及重复帧，input 子系统 |
| PWM | verified | |
| LRADC | verified | 6-bit ADC |
| RGB 显示 | verified | DEBE/TCON0，DEFE 缩放/CSC 与写回 |
| CSI 摄像头采集 | verified | 8 位 DVP，RGB565 和 YUYV 单帧采集，支持传感器时钟输出 |
| 音频 codec | verified | 内部 DAC/ADC |
| 视频引擎 (VE) | verified | 已完成 bring-up：PLL_VE 312 MHz、bus/mod/DRAM 时钟门控、复位、SRAM C1、IRQ 34，`VE_VERSION 0x1663`；baseline JPEG 解码（4:2:0/4:2:2/4:4:4 输出 MB32 tiled NV12/NV16） |
| VE MJPEG 连续播放 | verified | 帧边界扫描、默认 Huffman 表、损坏/截断帧重同步、双缓冲连续播放示例；内置流与 FAT/SD/USB 文件播放均已上板验证 |
| VE H.264 I/P/B 帧 | verified | [解码接口](include/zephyr/drivers/video/suniv_ve_h264.h)，逐行 8 位 4:2:0，多切片，输出 MB32 分块 NV12。参见[色度限制](doc/video/README.zh-CN.md#h264-解码范围) |
| VE Video M2M | verified | 可选的 Zephyr 视频队列，支持基线 JPEG、H.264、MB32 输出与只读 AVC 帧引用。 |
| Watchdog | verified | 1..16 s |
| Boot mailbox | verified | `fel`，`bootinfo` |
| USB device (MUSB) | verified | HS，CDC/MSC/HID |
| USB host (MUSB) | verified | HS；MSC/FAT32（MSC class 与 disk bridge 在 [zephyr-components](https://github.com/Evlers/zephyr-components)） |

VE 驱动的详细说明（缓存维护、Zephyr Video M2M 队列用法、缓冲预算、H.264
解码范围及 VE 0x1663 色度限制）见
[doc/video/README.zh-CN.md](doc/video/README.zh-CN.md)。

### 尚未适配

这些是 SoC 内已有、但本仓库还没有驱动的模块。

| 模块 | 外设 |
| --- | --- |
| 显示扩展 | i8080、CVBS 输出（TVE）、去隔行 |
| 模拟视频输入 | CVBS 解码（TVD） |
| 音频扩展 | I2S/PCM、OWA/S/PDIF |
| 其他 | 智能卡（RSBTM） |

## 模块

`zephyr/module.yml`：

```yaml
name: allwinner-suniv

build:
  cmake: .
  kconfig: Kconfig
  settings:
    board_root: .
    soc_root: .
    dts_root: .
```

板级构建目标：

```text
mangopi_r3
lichee_nano
evlers_reel
```

后续 F1C100s 板在 `boards/allwinner/<board>/` 下增加，板级 `defconfig` 选择
`CONFIG_SOC_F1C100S=y`。

## 环境搭建

需要 Zephyr v4.5.0 west 工作区、Python/west、ARM GNU `arm-none-eabi`
工具链；使用 FEL 时还需要 `xfel`。

1. 准备 Zephyr v4.5.0 检出和 west 工作区。
2. 在本仓库根目录使用工作区的 Python 应用所有补丁系列，并传入 Zephyr 检出路径：

   ```sh
   python patches/apply.py "/path/to/zephyr"
   ```

   `python patches/apply.py "/path/to/zephyr" status` 可以查看已应用情况。

3. 导出工具链和 Zephyr 路径：

   ```sh
   export ZEPHYR_BASE=/path/to/zephyr
   export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile
   export CROSS_COMPILE=/path/to/gcc-arm-none-eabi/bin/arm-none-eabi-
   ```

4. 在应用的 `CMakeLists.txt` 中、`find_package(Zephyr)` 之前加入本模块：

   ```cmake
   list(APPEND EXTRA_ZEPHYR_MODULES "/path/to/zephyr-suniv")
   find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
   ```

5. 为板级目标构建应用：

   ```sh
   west build -b mangopi_r3 <application>
   ```

本模块通过 `zephyr/module.yml` 提供 `board_root`、`soc_root` 和 `dts_root`；
除 ARM9 补丁外，不需要修改上游 Zephyr 树。

本仓库是树外 Zephyr module。工作区的 `modules/` 由 `west update` 根据
Zephyr manifest 自动填充；不要手工创建，也不要把本仓库复制进去。按上面的
方式通过 `EXTRA_ZEPHYR_MODULES` 引用。

## 命名约定

- 系列和通用命名使用 `suniv`；
- 公共/基础 SoC 使用 `f1c100s`；
- `f1c200s` 只用于 F1C200s 的差异（DRAM 大小、板级 compatible、defconfig）；
- 驱动文件名统一 `*_suniv.c`，binding 统一 `allwinner,suniv-*`。
