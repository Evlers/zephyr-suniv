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
- PWR_INT: PE3 (active low); PE5 is spare. No driver consumes these pins yet;
  they are recorded here for board bring-up.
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
- TWI0: PD0 (SDA) / PD12 (SCL), function 3; PMIC/touch, not used by the
  driver acceptance images.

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
PE7/PE8, fixed `0x100000` application/container layout).

## Status

The measured results below were verified on Evlers Reel hardware.

| Area | Status |
| --- | --- |
| Board DTS/defconfig, UART2 console, SPI NOR, TWI0, FEL RAM build | boot/UART verified 2026-12-03 |
| Backlight PWM (PE6/PWM1) | driver + sample; visual off/on, 1 kHz and scope waveform confirmed |
| RGB display, ST7701S, TCON/DEBE, VSYNC double buffer | driver + sample; visual, blanking, DEBE-timeout and DDMA4 verified |
| Internal audio codec, playback/capture DMA, NS4150B mute | driver + sample; DMA/ADC counters and volume/mute pass; acoustic details pending |
| TF card, 4-bit SDC0, PE4 card detect | driver + DTS; 4-bit SDC0 with PE4 card detect |
| LVGL v9.6.0 application | deferred to a later separate sample |

On 2026-12-03 Evlers Reel booted a 32 MiB F1C100S FEL RAM image, `bootinfo`
reported `DRAM: 32 MiB`, and the shell `fel` command returned to the Boot ROM;
`xfel version` then detected the device again. Display, audio and PWM were
exercised from FEL RAM; during that run no NOR or product-storage write was
performed.
