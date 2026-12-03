# zephyr-suniv

[English](README.md) | 简体中文

Allwinner **suniv** 系列（F1C100s / F1C200s，ARM926EJ-S，ARMv5TEJ）的
树外 Zephyr 适配模块。

本仓库包含 SoC、板级、devicetree、驱动和 ARM9 补丁。

## 支持情况

状态说明：`verified` 表示已在硬件验证；`implemented` 表示代码已实现但当前
变体尚未验证；`planned` 表示尚未实现。

### SoC 和板级

| 板级 | SoC | 状态 |
| --- | --- | --- |
| `mangopi_r3` | F1C200s | verified |
| `lichee_nano` | F1C100s | verified |

### 外设

| 子系统 | F1C100s | F1C200s | 说明 |
| --- | --- | --- | --- |
| UART / console | verified | verified | 16550 兼容 UART0/UART1 |
| INTC / 异常 | verified | verified | |
| MMU / I-D cache | verified | verified | ARMv5 flat mapping |
| Timer / system clock | verified | verified | timer0 tick，timer1 clocksource |
| Counter | verified | verified | timer1 只读，timer2 alarm |
| Pinctrl | verified | verified | |
| GPIO | verified | verified | PA-PF bank，PD/PE/PF 中断 |
| Clock control / reset | verified | verified | |
| SPI | verified | verified | SPI0/SPI1，手动 CS |
| DMA | verified | verified | NDMA 0-3 + DDMA 4-7，block list |
| SPI RX/TX/全双工 DMA | verified | verified | NDMA |
| SD/MMC | verified | verified | SDC0，4-bit，IDMAC，400 kHz / 25 MHz |
| I2C | verified | verified | TWI0，中断 + 异步回调，重复 START / NACK / 超时恢复 |
| Boot mailbox | verified | verified | SRAM 0x7fe0，`fel`，`bootinfo` |
| USB device (MUSB) | verified | verified | Zephyr device-next UDC + UTMI PHY；HS 480 Mbit/s、CDC ACM、MSC RAM disk、HID 自定义报告 |
| USB host (MUSB) | prepared | prepared | Zephyr UHC PIO 驱动、Host MSC (BOT/SCSI) 类 |

还没有驱动的模块见下表。

### 尚未适配

这些是 SoC 内已有、但本仓库还没有驱动的模块，两个变体都尚未实现；
MangoPi R3 不一定引出所有接口。

| 模块 | 外设 | 说明 |
| --- | --- | --- |
| 显示 | Display Engine（DEBE/DEFE）、TCON、LCD RGB/i8080、TV CVBS 输出 | 下一个驱动里程碑 |
| 视频输入 | CSI、CVBS/TVD | |
| 视频编解码 | H.264/MPEG/JPEG 解码，MJPEG/JPEG 编码 | |
| 音频 | Audio codec、I2S/PCM、OWA/S/PDIF | 下一个驱动里程碑 |
| 输入 | KEYADC、触摸屏（TP）、CIR 接收 | |
| 其他 | PWM、看门狗（WDT API）、智能卡（RSBTM） | WDT 寄存器目前只被 reboot 路径使用 |

## 目录

```text
zephyr-suniv/
├── zephyr/module.yml          # Zephyr module 根目录（board/soc/dts）
├── boards/allwinner/          # 板级定义
├── soc/allwinner/suniv/       # SoC 公共代码和 Kconfig
│   ├── soc.yml                # SoC 元数据
│   ├── Kconfig.soc            # SoC 功能配置
│   ├── Kconfig.defconfig      # SoC 默认配置
│   ├── soc.c                  # SoC 早期初始化
│   ├── soc.h                  # SoC 接口
│   └── pinctrl_soc.h          # pinctrl 定义
├── drivers/                   # 按外设类别划分的驱动
├── dts/
│   ├── arm/allwinner/suniv/
│   │   ├── f1c100s.dtsi       # 公共 F1C100s/F1C200s SoC
│   │   └── f1c200s.dtsi       # F1C200s 64 MiB DRAM 覆盖
│   └── bindings/              # devicetree binding
├── include/zephyr/dt-bindings/ # 公共 DT 宏
└── patches/arm9/              # Zephyr v4.5 的 ARM9 补丁系列
```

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
```

后续 F1C100s 板在 `boards/allwinner/<board>/` 下增加，板级 `defconfig` 选择
`CONFIG_SOC_F1C100S=y`。

## 环境搭建

需要 Zephyr v4.5.0 west 工作区、Python/west、ARM GNU `arm-none-eabi`
工具链；使用 FEL 时还需要 `xfel`。

1. 准备 Zephyr v4.5.0 检出和 west 工作区。
2. 应用本仓库的 ARM9 补丁：

   ```sh
   patches/arm9/apply.sh "$ZEPHYR_BASE"
   ```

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
