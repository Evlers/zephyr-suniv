# MangoPi R3（Allwinner F1C200s）

[English](README.md) | 简体中文

## 硬件

- SoC：Allwinner F1C200s（suniv，ARM926EJ-S），64 MiB DRAM 起始 `0x80000000`，
  32 KiB SRAM 起始 `0x00000000`
- SPI NOR：Winbond W25Q128，16 MiB，JEDEC `EF 40 18`，支持 SFDP
- 控制台：UART1，PA2（RX）/ PA3（TX），功能 5，115200 8N1
- SPI0：PC0（CLK）/ PC1（CS0）/ PC2（MISO）/ PC3（MOSI），功能 2
- TWI0 使用 PD0（SDA）和 PD12（SCL），功能 3，3.3 V、10 kΩ 上拉。
  NS2009 触摸控制器地址为 `0x48`，OV5640 摄像头模块（U8）地址为 `0x3c`。
- DVP 摄像头使用 PE0（HREF）、PE1（VSYNC）、PE2（PCLK）和 PE3–PE10
  （D0–D7，接模块 Y2–Y9）。PE11 输出 24 MHz XCLK。以上引脚均使用功能 2。
  PWDN 接地，DVP_RST 经 R45 接 RSTN，连接 PA1 的 R44 未贴。
- [板级设备树](mangopi_r3.dts) 预设 CSI 引脚和时钟。应用通过 overlay 启用
  CSI 并连接传感器端点。RGB888 面板占用 PE0–PE5，与 DVP 冲突，请使用 RGB565。
- SDC0：4-bit，PF2（CLK）/ PF3（CMD）/ PF1（D0）/ PF0（D1）/ PF5（D2）/
  PF4（D3），功能 2，无卡检测
- Flash 布局：bootloader `0x000000`–`0x00ffff`，应用镜像
  `0x100000`–`0x8fffff`，storage 分区 `0x900000`–`0xffffff`

## 构建

- 目标：`mangopi_r3`
- 公共 suniv 节点在 `dts/arm/allwinner/suniv/f1c100s.dtsi`，只有 DRAM
  大小在 `f1c200s.dtsi` 中覆盖。
