# MangoPi R3 (Allwinner F1C200s)

[简体中文](README.zh-CN.md) | English

## Hardware

- SoC: Allwinner F1C200s (suniv, ARM926EJ-S), 64 MiB DRAM at `0x80000000`,
  32 KiB SRAM at `0x00000000`
- SPI NOR: Winbond W25Q128, 16 MiB, JEDEC `EF 40 18`, SFDP
- Console: UART1, PA2 (RX) / PA3 (TX), function 5, 115200 8N1
- SPI0: PC0 (CLK) / PC1 (CS0) / PC2 (MISO) / PC3 (MOSI), function 2
- TWI0: PD0 (SDA) / PD12 (SCL), function 3; onboard NS2009 touch at `0x48`,
  3.3 V with 10K pull-ups
- SDC0: 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (D0) / PF0 (D1) / PF5 (D2) /
  PF4 (D3), function 2, no card detect
- Flash layout: bootloader `0x000000`-`0x00ffff`, application image
  `0x100000`-`0x8fffff`, storage partition `0x900000`-`0xffffff`

## Build

- Target: `mangopi_r3`
- Common suniv nodes are in `dts/arm/allwinner/suniv/f1c100s.dtsi`; only the
  DRAM size differs in `f1c200s.dtsi`.
