# zephyr-suniv

[简体中文](README.zh-CN.md) | English

Out-of-tree Zephyr support for the Allwinner **suniv** family
(F1C100s / F1C200s, ARM926EJ-S, ARMv5TEJ).

This repository contains the SoC support, boards, devicetree, drivers and the
ARM9 patch series.

## Support

Status: `verified` means tested on hardware; `implemented` means code is
present but not yet verified on hardware; `planned` means not implemented
yet.

### SoCs and boards

| Board | SoC | Status |
| --- | --- | --- |
| `mangopi_r3` | F1C200s | verified |
| `lichee_nano` | F1C100s | verified |
| `evlers_reel` | F1C100s | verified |

### Peripherals

| Subsystem | Status | Notes |
| --- | --- | --- |
| UART / console | verified | 16550-compatible UART0/UART1 |
| INTC / exceptions | verified | |
| MMU / I-D cache | verified | ARMv5 flat mapping |
| Timer / system clock | verified | timer0 tick, timer1 clocksource |
| Counter | verified | timer1 read-only, timer2 alarm |
| Pinctrl | verified | |
| GPIO | verified | PA-PF banks, PD/PE/PF interrupts |
| Clock control / reset | verified | |
| SPI | verified | SPI0/SPI1, manual CS |
| DMA | verified | NDMA 0-3 + DDMA 4-7, block lists |
| SPI RX/TX/full-duplex DMA | verified | NDMA |
| SD/MMC | verified | SDC0, 4-bit, IDMAC, 400 kHz / 25 MHz |
| I2C | verified | TWI0, IRQ + async callback, repeated START / NACK / timeout recovery |
| PWM | verified | Two-channel PWM |
| LRADC | verified | Single-channel 6-bit ADC, 250 Hz continue mode; ADC reads verified, key IRQ not implemented |
| RGB display | verified | DEBE/TCON0 RGB, VSYNC double buffer; visual/blanking/DEBE-timeout/DDMA4 tested, scope/long-run checks remain |
| Audio codec | verified | Internal DAC/ADC, NDMA playback/capture; DMA, ADC and volume/mute tested, acoustic details remain |
| Watchdog | verified | WDT, 1..16 s, SoC reset |
| Boot mailbox | verified | SRAM 0x7fe0, `fel`, `bootinfo` |
| USB device (MUSB) | verified | Zephyr device-next UDC + UTMI PHY; HS 480 Mbit/s, CDC ACM, MSC RAM disk, HID vendor reports |
| USB host (MUSB) | verified | Zephyr UHC PIO driver, host MSC (BOT/SCSI) class; HS U-disk, read-only FAT32, hot-plug recovery |

Blocks without a driver yet are listed below.

### Not yet implemented

These SoC blocks do not have a driver in this repository yet.

| Block | Peripherals | Notes |
| --- | --- | --- |
| Display extras | i8080, TV CVBS output, DE scaling/write-back | RGB DEBE/TCON0 verified; these variants remain |
| Video input | CSI, CVBS/TVD | |
| Video codec | H.264/MPEG/JPEG decoder, MJPEG/JPEG encoder | |
| Audio extras | I2S/PCM, OWA/S/PDIF | internal codec verified; these remain |
| Input | CIR receiver | |
| Other | smart card (RSBTM) | |

## Layout

```text
zephyr-suniv/
├── zephyr/module.yml          # Zephyr module roots (board/soc/dts)
├── boards/allwinner/          # board definitions
├── soc/allwinner/suniv/       # SoC common code and Kconfig
│   ├── soc.yml                # SoC metadata
│   ├── Kconfig.soc            # SoC feature symbols
│   ├── Kconfig.defconfig      # SoC defaults
│   ├── soc.c                  # early SoC initialization
│   ├── soc.h                  # SoC interface
│   └── pinctrl_soc.h          # pinctrl definitions
├── drivers/                   # peripheral drivers by class
├── dts/
│   ├── arm/allwinner/suniv/
│   │   ├── f1c100s.dtsi       # common F1C100s/F1C200s SoC
│   │   └── f1c200s.dtsi       # F1C200s 64 MiB DRAM override
│   └── bindings/              # devicetree bindings
├── include/zephyr/dt-bindings/ # public DT macros
└── patches/arm9/              # ARM9 patch series for Zephyr v4.5
```

## Module

`zephyr/module.yml`:

```yaml
name: allwinner-suniv

build:
  cmake: .
  kconfig: Kconfig
  settings:
    board_root: .
    soc_root: .
    dts_root: .
```

Board build targets:

```text
mangopi_r3
lichee_nano
evlers_reel
```

Future F1C100s boards go under `boards/allwinner/<board>/` and select
`CONFIG_SOC_F1C100S=y` in their `defconfig`.

## Environment setup

Requirements: a Zephyr v4.5.0 west workspace, Python/west, an ARM GNU
`arm-none-eabi` toolchain, and `xfel` if FEL loading is used.

1. Prepare the Zephyr v4.5.0 checkout and its west workspace.
2. From this repository's root, apply the ARM9 patches with the workspace Python.
   Pass the path to your Zephyr checkout:

   ```sh
   python patches/arm9/apply.py "/path/to/zephyr"
   ```

3. Export the toolchain and Zephyr paths:

   ```sh
   export ZEPHYR_BASE=/path/to/zephyr
   export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile
   export CROSS_COMPILE=/path/to/gcc-arm-none-eabi/bin/arm-none-eabi-
   ```

4. Add this module in the application's `CMakeLists.txt` before
   `find_package(Zephyr)`:

   ```cmake
   list(APPEND EXTRA_ZEPHYR_MODULES "/path/to/zephyr-suniv")
   find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
   ```

5. Build the application for the board target:

   ```sh
   west build -b mangopi_r3 <application>
   ```

The module provides `board_root`, `soc_root` and `dts_root` through
`zephyr/module.yml`; no changes to the upstream Zephyr tree are needed beyond
the ARM9 patch series.

This repository is an out-of-tree Zephyr module. The workspace `modules/`
directory is populated by `west update` from Zephyr's manifest; do not create
it manually and do not copy this repository into it. Reference it with
`EXTRA_ZEPHYR_MODULES` as shown above.

## Naming

- Use `suniv` for family-wide and generic names;
- use `f1c100s` for the common/base SoC;
- use `f1c200s` only for F1C200s-specific data (DRAM size, board compatible,
  defconfig);
- driver files use `*_suniv.c`; bindings use `allwinner,suniv-*`.
