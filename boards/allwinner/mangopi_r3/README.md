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
- SD card: SDC0, 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (D0) / PF0 (D1) /
  PF5 (D2) / PF4 (D3), pinmux function 2, no card-detect GPIO
- Storage partition: `0x100000`-`0xffffff`; `0x000000`-`0x0fffff` stays blank
  so a reset without a boot image returns to FEL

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
- do not place a boot image at SPI NOR offset 0 if the reset-to-FEL workflow is
  required.
