# Evlers Reel (Allwinner F1C100S)

[简体中文](README.zh-CN.md) | English

Evlers Reel F1C100S multimedia evaluation board support in the `zephyr-suniv`
module. It is used as a driver acceptance target for backlight PWM, RGB/DEBE
display, internal-codec DMA audio and the independent audio application. LVGL
is deferred to a separate sample.

## Hardware

- Hardware design files: `evlers_reel_hw` (maintained separately).
- SoC: Allwinner **F1C100S**, confirmed by the populated chip marking.
- DRAM: 32 MiB at `0x80000000` (`f1c100s.dtsi`).
- SPI NOR: Winbond W25Q256, 32 MiB, SPI0.
- Console: UART2 on PE7 (TX) / PE8 (RX), function 3, 115200 8N1; RX has a
  pull-up. UART0 and the QR scanner interface are not populated, and there are
  no user buttons on this board.
- TF card: 4-bit SDC0 on PF2 (CLK), PF3 (CMD), PF1 (DAT0), PF0 (DAT1),
  PF5 (DAT2), PF4 (DAT3), function 2. PE4 is active-low card detect with a
  pull-up. SD/MMC and filesystem support are enabled by the application.
- PWR_INT: PE3 (active low); PE5 is spare. The BQ24259 power path uses
  `int-gpios`, the MAX17055 fuel gauge uses `alert-gpios`, and both share
  the same line; the BQ24259 keeps a polling fallback.
- Panel: P0397BR009-V5-CTP, 480x800, ST7701S, RGB565 wiring
  (R=D19..D23, G=D10..D15, B=D3..D7) although the panel datasheet describes a
  RGB24 interface; the board connects 16 data lines.
- TCON timing: requested 16 MHz (reference 297 MHz PLL / 18 ≈ 16.5 MHz actual),
  HBP 8 / HFP 40 / HSW 2, VBP 8 / VFP 12 / VSW 2,
  HSYNC/VSYNC active high, DE active high, DCLK falling edge.
- Panel control: CS=PE11, SCK=PA2, SDA=PA1, RST=PE9 (active low); 9-bit
  bit-banged panel-specific sequence owned by a separate
  `polcd,p0397br009` device. The panel initializes itself at `POST_KERNEL`;
  the DEBE/TCON driver contains no panel commands and the display node does
  not reference the panel.
- Backlight: U7 RY3730, enable on PE6/PWM1, R44 100K pull-down; implemented
  as a separate `allwinner,suniv-pwm-backlight` device referenced by the
  display node's `backlight` phandle.
- Audio: internal F1C100S codec (MICIN + HPL/HPR), NS4150B speaker amplifier
  enable on PE12, DAC and ADC use NDMA DRQ 0x0c.
- TWI0: PD0 (SDA) / PD12 (SCL), function 3. The BQ24259 power path is at
  `0x6b` and the MAX17055 fuel gauge at `0x36`; the GT911 touch controller
  shares the bus.  The GT911 must run at `0x5D`: the application holds INT
  (PE10) low across the shared active-low PE9 reset to select that address
  (see the LVGL example); at `0x14` the controller reports an empty
  configuration block and does not scan for touches.  The node is part of
  `evlers_reel.dts`.
- Power path management: BQ24259 at `0x6b`, 1.024 A / 4.208 V / 128 mA
  termination, watchdog off. REG00 is left alone so the chip keeps its HIZ
  and PSEL/OTG source limit.

## Board files

```text
boards/allwinner/evlers_reel/
├── README.md
├── README.zh-CN.md
├── board.yml
├── evlers_reel.dts
├── evlers_reel.yaml
└── evlers_reel_defconfig
```

Build target: `evlers_reel` (SoC qualifier `f1c100s`).

Bootloader workspace profile: `meta/bootloader/evlers_reel/` (UART2 console
PE7 (TX) / PE8 (RX), fixed `0x100000` application/container layout).
