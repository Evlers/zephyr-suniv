# Lichee Pi Nano（Allwinner F1C100s）

[English](README.md) | 简体中文

## 硬件

- SoC：Allwinner F1C100s（suniv，ARM926EJ-S），32 MiB DRAM 起始 `0x80000000`，
  32 KiB SRAM 起始 `0x00000000`
- SPI NOR：16 MiB，支持 SFDP（测试板 JEDEC `0B 40 18`）
- 控制台：UART0，PE0（RX）/ PE1（TX），功能 5，115200 8N1
- SPI0：PC0（CLK）/ PC1（CS0）/ PC2（MISO）/ PC3（MOSI），功能 2
- SDC0：4-bit，PF2（CLK）/ PF3（CMD）/ PF1（D0）/ PF0（D1）/ PF5（D2）/
  PF4（D3），功能 2
- USB：MUSB OTG（PE2 是 OTG ID）
- LCD：RGB666，PD0..PD17 数据、PD18..PD21 时序（`lcd_rgb666_pins`）；
  面板时序和 framebuffer 格式由 display overlay 提供，不在板级 DTS 中
- TWI0：PE12（SDA）/ PE11（SCL），功能 3，板载 NS2009 `0x48`
  （PD0/PD12 是 LCD 网络）
- 看门狗：suniv WDT，基址 `0x01C20CA0`，1–16 s，SoC 复位
- Flash 布局：bootloader `0x000000`–`0x00ffff`，应用镜像
  `0x100000`–`0x8fffff`，storage 分区 `0x900000`–`0xffffff`

## 构建

- 目标：`lichee_nano/f1c100s`
- UART1（PA2/PA3）在板级 DTS 中定义但默认关闭；部分板子把控制台接在那里。
