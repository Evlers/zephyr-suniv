# MangoPi R3 (Allwinner F1C200s)

[简体中文](README.zh-CN.md) | English

## Hardware

- SoC: Allwinner F1C200s (suniv, ARM926EJ-S), 64 MiB DRAM at `0x80000000`,
  32 KiB SRAM at `0x00000000`
- SPI NOR: Winbond W25Q128, 16 MiB, JEDEC `EF 40 18`, SFDP
- Console: UART1, PA2 (RX) / PA3 (TX), function 5, 115200 8N1
- SPI0: PC0 (CLK) / PC1 (CS0) / PC2 (MISO) / PC3 (MOSI), function 2
- TWI0 uses PD0 (SDA) and PD12 (SCL), function 3, with 10 kΩ pull-ups to
  3.3 V. The NS2009 touch controller is at `0x48` and the OV5640 module (U8)
  is at `0x3c`.
- The DVP camera uses PE0 (HREF), PE1 (VSYNC), PE2 (PCLK) and PE3–PE10
  (D0–D7 wired to Y2–Y9). PE11 supplies a 24 MHz XCLK. All use function 2.
  PWDN is grounded. R45 connects DVP_RST to RSTN. R44 to PA1 is unpopulated.
- The [board devicetree](mangopi_r3.dts) assigns CSI pins and clocks. Enable
  CSI and connect the sensor endpoints in an application overlay. Use RGB565
  for the panel because RGB888 shares PE0–PE5 with DVP.
- PE11 is shared between the CSI sensor XCLK (CLK_OUT, function 2) and the
  CIR receiver input (IR_RX, function 4). Use one at a time; the CIR example
  keeps CSI disabled. PA3 is the UART1 console TX, so an external IR
  receiver must use PE11 or another unused IR_RX pin.
- SDC0: 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (D0) / PF0 (D1) / PF5 (D2) /
  PF4 (D3), function 2, no card detect
- Flash layout: bootloader `0x000000`-`0x00ffff`, application image
  `0x100000`-`0x8fffff`, storage partition `0x900000`-`0xffffff`

## Build

- Target: `mangopi_r3`
- Common suniv nodes are in `dts/arm/allwinner/suniv/f1c100s.dtsi`; only the
  DRAM size differs in `f1c200s.dtsi`.
