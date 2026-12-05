# Evlers Reel（Allwinner F1C100S）

[English](README.md) | 简体中文

`zephyr-suniv` 模块中的 Evlers Reel F1C100S 多媒体评估板支持，用作背光 PWM、
RGB 显示/DEBE、内部 codec DMA 音频和独立音频应用的驱动验收载体；LVGL 后续
单独做示例。

## 硬件

- 硬件设计文件：`evlers_reel_hw`（独立维护）。
- SoC：Allwinner **F1C100S**，实物芯片丝印确认。
- DRAM：32 MiB，起始 `0x80000000`（`f1c100s.dtsi`）。
- SPI NOR：Winbond W25Q256，32 MiB，SPI0。
- 控制台：UART2 PE7（TX）/ PE8（RX），功能 3，115200 8N1；RX 上拉。
  本板不接 UART0/二维码模块，也没有用户按键。
- TF 卡：4-bit SDC0，PF2（CLK）、PF3（CMD）、PF1（DAT0）、PF0（DAT1）、
  PF5（DAT2）、PF4（DAT3），复用 2；PE4 低有效卡检测，使能上拉。
  SD/MMC 和文件系统由应用按需启用。
- PWR_INT：PE3（低有效）；PE5 备用。目前没有驱动消费者，仅在此记录 GPIO
  分配。
- 面板：P0397BR009-V5-CTP，480x800，ST7701S，RGB565 接线
  （R=D19..D23，G=D10..D15，B=D3..D7）；面板手册写 RGB24，但载板只连接
  16 根数据线。
- TCON 时序：请求 16 MHz（参考 297 MHz PLL / 18 ≈ 实际 16.5 MHz），
  HBP 8 / HFP 40 / HSW 2，VBP 8 / VFP 12 / VSW 2，
  HSYNC/VSYNC 高有效，DE 高有效，DCLK 下降沿。
- 面板控制：CS=PE11，SCK=PA2，SDA=PA1，RST=PE9（低有效）；9-bit 软件
  ST7701S 初始化序列属于独立的 `polcd,p0397br009` 设备，panel 在
  `POST_KERNEL` 自行初始化；DEBE/TCON 驱动本身不含面板命令，display
  节点也不引用 panel。
- 背光：U7 RY3730，PE6/PWM1 使能，R44 100K 下拉；实现为独立的
  `allwinner,suniv-pwm-backlight` 设备，由 display 节点的 `backlight`
  phandle 引用。
- 音频：F1C100S 内部 codec（MICIN + HPL/HPR），NS4150B 功放使能 PE12；
  DAC/ADC 使用 NDMA DRQ 0x0c。
- TWI0：PD0（SDA）/ PD12（SCL），功能 3；PMIC/触摸，本驱动验收镜像不使用。

## 板级文件

```text
boards/allwinner/evlers_reel/
├── README.md
├── README.zh-CN.md
├── board.yml
├── evlers_reel.dts
├── evlers_reel.yaml
└── evlers_reel_defconfig
```

构建目标：`evlers_reel`（SoC 限定 `f1c100s`）。

Bootloader 工作区 profile：`meta/bootloader/evlers_reel/`（UART2 控制台
PE7/PE8，固定 `0x100000` 应用/container 布局）。

## 状态

下表的实测结果为 Evlers Reel 实机验证结果。

| 项目 | 状态 |
| --- | --- |
| 板级 DTS/defconfig、UART2 控制台、SPI NOR、TWI0、FEL RAM 构建 | 2026-12-03 启动/串口已验证 |
| 背光 PWM（PE6/PWM1） | 驱动 + 示例；现场确认 0/100% 与 1 kHz 正常，示波器波形正常 |
| RGB 显示、ST7701S、TCON/DEBE、VSYNC 双缓冲 | 驱动 + 示例；画面、消隐、DEBE 超时、DDMA4 均已验证 |
| 内部音频 codec、录放 DMA、NS4150B 静音 | 驱动 + 示例；DMA/ADC 计数和音量/静音通过；声学细节待确认 |
| TF 卡、4-bit SDC0、PE4 卡检测 | 驱动 + DTS；4-bit SDC0，PE4 卡检测 |
| LVGL v9.6.0 应用 | 后续单独示例，暂缓 |

2026-12-03 Evlers Reel 已从 FEL 加载 32 MiB F1C100S RAM 镜像，`bootinfo`
输出 `DRAM: 32 MiB`，shell `fel` 可回到 Boot ROM，`xfel version` 能重新识别。
显示、音频和 PWM 均通过 FEL RAM 运行；本轮测试未写 NOR，未动产品存储。
