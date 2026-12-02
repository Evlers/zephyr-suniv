# MangoPi R3 (Allwinner F1C200s)

[English](README.md) | [简体中文](README.zh-CN.md)

MangoPi R3 board support inside the `zephyr-suniv` module.

## Hardware

- SoC: Allwinner F1C200s (suniv, ARM926EJ-S, ARMv5TEJ)
- DRAM: 64 MiB at `0x80000000`
- SRAM: 32 KiB at `0x00000000`
- SPI NOR: Winbond W25Q128, 16 MiB, JEDEC `EF 40 18`, SFDP capable
- Console: UART1, PA2 (RX) / PA3 (TX), 115200 8N1, pinmux function 5
- SPI0: PC0 (CLK) / PC1 (CS0) / PC2 (MISO) / PC3 (MOSI), pinmux function 2
- I2C0/TWI0: PD0 (SDA) / PD12 (SCL), pinmux function 3, onboard NS2009
  touch controller at 7-bit address `0x48`, 3.3 V with 10K pull-ups
- SD card: SDC0, 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (D0) / PF0 (D1) /
  PF5 (D2) / PF4 (D3), pinmux function 2, no card-detect GPIO
- Flash layout: bootloader `0x000000`-`0x00ffff`, application image
  `0x100000`-`0x8fffff`, storage partition `0x900000`-`0xffffff`

## Board files

```text
boards/allwinner/mangopi_r3/
├── README.md
├── README.zh-CN.md
├── board.yml
├── mangopi_r3.dts
├── mangopi_r3.yaml
└── mangopi_r3_defconfig
```

- `mangopi_r3.dts` includes `allwinner/suniv/f1c200s.dtsi`;
- `mangopi_r3_defconfig` selects `CONFIG_SOC_F1C200S=y`;
- board build target: `mangopi_r3`.

## Notes

- Common suniv nodes live in `dts/arm/allwinner/suniv/f1c100s.dtsi`;
- F1C200s DRAM differences are overridden only in `f1c200s.dtsi`;
- the bootloader occupies SPI NOR offset 0; the application image starts at
  `0x100000` and storage at `0x900000`. Reset returns to FEL when no valid
  application image is present or when the application requests it.
