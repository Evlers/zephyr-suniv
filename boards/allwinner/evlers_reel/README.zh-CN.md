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
- PWR_INT：PE3（低有效）；PE5 备用。BQ24259 电源路径管理使用 `int-gpios`，
  MAX17055 电量计使用 `alert-gpios`，两者共用这条线；BQ24259 保留轮询兜底。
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
- TWI0：PD0（SDA）/ PD12（SCL），功能 3。BQ24259 电源路径管理地址 `0x6b`，
  MAX17055 电量计地址 `0x36`；GT911 触摸共用该总线。GT911 必须使用
  `0x5D`：应用在 PE9 共享复位期间把 INT（PE10）拉低来选择该地址
  （见 LVGL 示例）；`0x14` 下配置块为空且不扫描触摸；
  节点直接写在 `evlers_reel.dts` 中。
- 电源路径管理：BQ24259 `0x6b`，1.024 A / 4.208 V / 128 mA 终止电流，
  看门狗关闭。驱动默认不写 REG00，保留芯片的 HIZ 和 PSEL/OTG 来源限流。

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
PE7（TX）/ PE8（RX），固定 `0x100000` 应用/container 布局）。
