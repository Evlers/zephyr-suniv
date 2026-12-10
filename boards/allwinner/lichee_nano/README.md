# Lichee Pi Nano (Allwinner F1C100s)

[简体中文](README.zh-CN.md) | English

## Hardware

- SoC: Allwinner F1C100s (suniv, ARM926EJ-S), 32 MiB DRAM at `0x80000000`,
  32 KiB SRAM at `0x00000000`
- SPI NOR: 16 MiB, SFDP (test unit JEDEC `0B 40 18`)
- Console: UART0, PE0 (RX) / PE1 (TX), function 5, 115200 8N1
- SPI0: PC0 (CLK) / PC1 (CS0) / PC2 (MISO) / PC3 (MOSI), function 2
- SDC0: 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (D0) / PF0 (D1) / PF5 (D2) /
  PF4 (D3), function 2
- USB: MUSB OTG (PE2 is the OTG ID pin)
- LCD: RGB666, PD0..PD17 data and PD18..PD21 timing (`lcd_rgb666_pins`);
  panel timing and framebuffer format come from the display overlay, not the
  board DTS
- TWI0: PE12 (SDA) / PE11 (SCL), function 3, onboard NS2009 at `0x48`
  (PD0/PD12 are LCD nets)
- Watchdog: suniv WDT at `0x01C20CA0`, 1-16 s, SoC reset
- Flash layout: bootloader `0x000000`-`0x00ffff`, application image
  `0x100000`-`0x8fffff`, storage partition `0x900000`-`0xffffff`

## Build

- Target: `lichee_nano/f1c100s`
- UART1 (PA2/PA3) is defined but disabled in the board DTS; some boards route
  the console there.
