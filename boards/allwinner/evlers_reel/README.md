# Evlers Reel (Allwinner F1C100S)

[简体中文](README.zh-CN.md) | English

## Hardware

- SoC: Allwinner F1C100S (suniv, ARM926EJ-S); 32 MiB DRAM at `0x80000000`.
  Board design files are maintained separately in `evlers_reel_hw`.
- SPI NOR: Winbond W25Q128, 16 MiB, SPI0.
- Console: UART2, PE7 (TX) / PE8 (RX), function 3, 115200 8N1, RX pull-up.
- SDC0: 4-bit, PF2 (CLK) / PF3 (CMD) / PF1 (DAT0) / PF0 (DAT1) /
  PF5 (DAT2) / PF4 (DAT3), function 2; PE4 active-low card detect.
- PWR_INT: PE3 (active low), shared by the BQ24259 `int-gpios` and MAX17055
  `alert-gpios`; the charger keeps a polling fallback.
- Panel: P0397BR009-V5-CTP, 480x800 ST7701S, RGB565 on 16 data lines
  (R=D19..D23, G=D10..D15, B=D3..D7); the datasheet describes RGB24, but the
  board wires only 16 lines.
- TCON: 16 MHz requested (297 MHz PLL / 18 ≈ 16.5 MHz actual), HBP 8 / HFP 40 / HSW 2,
  VBP 8 / VFP 12 / VSW 2, HSYNC/VSYNC and DE active high, DCLK falling edge.
- Panel control: CS=PE11, SCK=PA2, SDA=PA1, RST=PE9 (active low). The
  `polcd,p0397br009` device runs its 9-bit init at `POST_KERNEL`; the display
  node does not reference it.
- Backlight: RY3730 enable on PE6/PWM1 (R44 100K pull-down), exposed as
  `allwinner,suniv-pwm-backlight` and referenced by the display node.
- Audio: internal codec (MICIN, HPL/HPR), NS4150B enable on PE12; DAC/ADC
  use NDMA DRQ 0x0c.
- TWI0: PD0 (SDA) / PD12 (SCL), function 3; BQ24259 at `0x6b`, EA3056 PMIC at
  `0x35`, MAX17055 at `0x36`, GT911 at `0x5D` (INT PE10 held low across the
  PE9 reset; `0x14` does not scan).
- BQ24259: 1.024 A / 4.208 V / 128 mA termination, watchdog off; REG00 is
  left untouched for HIZ and PSEL/OTG limits.

## Build

- Target: `evlers_reel/f1c100s`
