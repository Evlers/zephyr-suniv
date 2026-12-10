# Evlers Reel（Allwinner F1C100S）

[English](README.md) | 简体中文

## 硬件

- SoC：Allwinner F1C100S（suniv，ARM926EJ-S），32 MiB DRAM 起始 `0x80000000`；
  硬件设计文件在 `evlers_reel_hw` 独立维护。
- SPI NOR：Winbond W25Q128，16 MiB，SPI0。
- 控制台：UART2，PE7（TX）/ PE8（RX），功能 3，115200 8N1，RX 上拉。
- SDC0：4-bit，PF2（CLK）/ PF3（CMD）/ PF1（DAT0）/ PF0（DAT1）/
  PF5（DAT2）/ PF4（DAT3），功能 2；PE4 低有效卡检测。
- PWR_INT：PE3（低有效），BQ24259 `int-gpios` 和 MAX17055 `alert-gpios`
  共用；充电器保留轮询兜底。
- 面板：P0397BR009-V5-CTP，480x800 ST7701S，16 根数据线的 RGB565
  （R=D19..D23，G=D10..D15，B=D3..D7）；手册写 RGB24，载板只接 16 根。
- TCON：请求 16 MHz（297 MHz PLL / 18 ≈ 实际 16.5 MHz），HBP 8 / HFP 40 / HSW 2，
  VBP 8 / VFP 12 / VSW 2，HSYNC/VSYNC 和 DE 高有效，DCLK 下降沿。
- 面板控制：CS=PE11，SCK=PA2，SDA=PA1，RST=PE9（低有效）。
  `polcd,p0397br009` 设备在 `POST_KERNEL` 自行完成 9-bit 初始化，
  display 节点不引用它。
- 背光：RY3730 使能 PE6/PWM1（R44 100K 下拉），实现为
  `allwinner,suniv-pwm-backlight`，由 display 节点引用。
- 音频：内部 codec（MICIN、HPL/HPR），NS4150B 使能 PE12；DAC/ADC 使用
  NDMA DRQ 0x0c。
- TWI0：PD0（SDA）/ PD12（SCL），功能 3；BQ24259 `0x6b`、EA3056 PMIC `0x35`、
  MAX17055 `0x36`、GT911 `0x5D`（PE9 复位期间把 INT PE10 拉低；`0x14`
  不扫描触摸）。
- BQ24259：1.024 A / 4.208 V / 128 mA 终止电流，看门狗关闭；不写 REG00，
  保留 HIZ 和 PSEL/OTG 限流。

## 构建

- 目标：`evlers_reel/f1c100s`
