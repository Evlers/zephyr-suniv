# Lichee Pi Nano (Allwinner F1C100s)

[简体中文](README.zh-CN.md) | English

Lichee Pi Nano board support inside the `zephyr-suniv` module.

## Hardware

- SoC: Allwinner F1C100s (suniv, ARM926EJ-S, ARMv5TEJ)
- DRAM: 32 MiB at `0x80000000`
- SRAM: 32 KiB at `0x00000000`
- SPI NOR: 16 MiB, SFDP capable (JEDEC `0B 40 18` on the test unit)
- Console: UART0, PE0 (RX) / PE1 (TX), 115200 8N1, pinmux function 5
- SPI0: PC0 (CLK) / PC1 (CS0) / PC2 (MISO) / PC3 (MOSI), pinmux function 2
- SD card: SDC0, 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (D0) / PF0 (D1) /
  PF5 (D2) / PF4 (D3), pinmux function 2
- USB: MUSB OTG
- LCD: RGB666 18-bit connector, PD0..PD17 data and PD18..PD21 timing
  (`lcd_rgb666_pins`); the panel timing and framebuffer format are provided
  by the display sample overlay, not the board DTS; the panel backlight is
  board-specific
- Watchdog: suniv WDT at `0x01C20CA0`, 1-16 s intervals, SoC reset
- Flash layout: bootloader `0x000000`-`0x00ffff`, application image
  `0x100000`-`0x8fffff`, storage partition `0x900000`-`0xffffff`

## Board files

```text
boards/allwinner/lichee_nano/
├── README.md
├── README.zh-CN.md
├── board.yml
├── lichee_nano.dts
├── lichee_nano.yaml
└── lichee_nano_defconfig
```

- `lichee_nano.dts` includes `allwinner/suniv/f1c100s.dtsi`;
- `lichee_nano_defconfig` selects `CONFIG_SOC_F1C100S=y`;
- board build target: `lichee_nano/f1c100s`.

## Notes

- The standard Nano debug header is UART0 on PE0/PE1 and is the default
  console. The UART1 PA2/PA3 group is described in the board DTS but disabled;
  some boards route their console there.
- The bootloader workspace profile is
  `meta/bootloader/lichee_nano/` (UART0 PE0/PE1).
- GPIO PE0 is the UART0 RX pin; the edge-interrupt self-test uses PD0.
  PE2 is the USB OTG ID detect pin, so it is not a free GPIO.
- TWI0 is routed to the on-board U4 NS2009 at 0x48 on PE12 (SDA) /
  PE11 (SCL), pinmux function 3. PD0/PD12 are LCD_D2/LCD_D18 nets.
