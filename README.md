# zephyr-suniv

[简体中文](README.zh-CN.md) | English

Out-of-tree Zephyr support for the Allwinner **suniv** family
(F1C100s / F1C200s, ARM926EJ-S, ARMv5TEJ).

This repository contains the SoC support, boards, devicetree, drivers and the
ARM9 patch series.

This repository is part of the **suniv Zephyr workspace**: see
[suniv-zephyr-meta](https://github.com/Evlers/suniv-zephyr-meta) for the west
manifest, environment setup and the complete build and flashing workflow.

## Layout

```text
zephyr-suniv/
├── zephyr/module.yml            # Zephyr module roots (board/soc/dts)
├── boards/allwinner/            # board definitions
├── doc/video/                   # CSI capture and VE decoding guides
├── soc/allwinner/suniv/         # SoC common code and Kconfig
│   ├── soc.yml                  # SoC metadata
│   ├── Kconfig.soc              # SoC feature symbols
│   ├── Kconfig.defconfig        # SoC defaults
│   ├── soc.c                    # early SoC initialization
│   ├── soc.h                    # SoC interface
│   └── pinctrl_soc.h            # pinctrl definitions
├── drivers/                     # peripheral drivers by class
├── dts/
│   ├── arm/allwinner/suniv/
│   │   ├── f1c100s.dtsi         # common F1C100s/F1C200s SoC
│   │   └── f1c200s.dtsi         # F1C200s 64 MiB DRAM override
│   └── bindings/                # devicetree bindings
├── include/zephyr/dt-bindings/  # public DT macros
└── patches/
    ├── apply.py                 # shared runner for every series
    ├── series                   # series order used by apply.py
    └── arm9/                    # ARM9 patch series for Zephyr v4.5
```

## Support

Status: `verified` means tested on hardware; `implemented` means code is
present but not yet verified on hardware; `planned` means not implemented
yet.

### SoCs and boards

| Board | SoC | Status |
| --- | --- | --- |
| [`mangopi_r3`](boards/allwinner/mangopi_r3/README.md) | [F1C200s](dts/arm/allwinner/suniv/f1c200s.dtsi) | verified |
| [`lichee_nano`](boards/allwinner/lichee_nano/README.md) | [F1C100s](dts/arm/allwinner/suniv/f1c100s.dtsi) | verified |
| [`evlers_reel`](boards/allwinner/evlers_reel/README.md) | [F1C100s](dts/arm/allwinner/suniv/f1c100s.dtsi) | verified |

### Peripherals

| Subsystem | Status | Notes |
| --- | --- | --- |
| UART / console | verified | UART0/UART1 |
| INTC / exceptions | verified | |
| MMU / I-D cache | verified | ARMv5 flat mapping |
| Timer / system clock | verified | timer0 tick |
| Counter | verified | timer2 alarm |
| Pinctrl | verified | |
| GPIO | verified | PA-PF, bank interrupts |
| Clock control / reset | verified | |
| SPI | verified | SPI0/SPI1 |
| DMA | verified | NDMA + DDMA, block lists |
| SPI DMA | verified | RX/TX/full-duplex |
| SD/MMC | verified | SDC0 4-bit |
| I2C | verified | TWI0, IRQ + async |
| CIR receiver | verified | 64-byte RLC FIFO, NEC/NECX/NEC32 + repeat frames, input subsystem |
| PWM | verified | |
| LRADC | verified | 6-bit ADC |
| RGB display | verified | DEBE/TCON0, DEFE scale/CSC and writeback |
| CSI camera capture | verified | 8-bit DVP, single-frame RGB565 and YUYV capture, sensor clock output |
| Audio codec | verified | internal DAC/ADC |
| Video engine (VE) | verified | bring-up: PLL_VE 312 MHz, bus/mod/DRAM gates, reset, SRAM C1, IRQ 34, `VE_VERSION 0x1663`; baseline JPEG decode (4:2:0/4:2:2/4:4:4 to MB32 tiled NV12/NV16) |
| VE MJPEG streaming | verified | frame boundary scanner, default Huffman tables, corrupt/truncated resync, double-buffered continuous playback example; built-in streams and FAT/SD/USB file playback verified on hardware |
| VE H.264 I/P/B pictures | verified | [Decoder API](include/zephyr/drivers/video/suniv_ve_h264.h) for progressive 8-bit 4:2:0, multiple slices and MB32 tiled NV12 output. See the [chroma limitation](doc/video/README.md#h264-decoding-scope). |
| VE Video M2M | verified | Optional Zephyr video queues for baseline JPEG and H.264 with MB32 output and read-only AVC surfaces. |
| Watchdog | verified | 1..16 s |
| Boot mailbox | verified | `fel`, `bootinfo` |
| USB device (MUSB) | verified | HS, CDC/MSC/HID |
| USB host (MUSB) | verified | HS; MSC/FAT32 (MSC class and disk bridge in [zephyr-components](https://github.com/Evlers/zephyr-components)) |

Detailed VE driver documentation (cache maintenance, Zephyr Video M2M queue use,
buffer sizing, H.264 scope and the VE 0x1663 chroma limitation):
[doc/video/README.md](doc/video/README.md).

### Not yet implemented

These SoC blocks do not have a driver in this repository yet.

| Block | Peripherals |
| --- | --- |
| Display extras | i8080, CVBS output (TVE), de-interlacing |
| Analogue video input | CVBS decoding (TVD) |
| Audio extras | I2S/PCM, OWA/S/PDIF |
| Other | smart card (RSBTM) |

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
2. From this repository's root, apply every patch series with the workspace
   Python. Pass the path to your Zephyr checkout:

   ```sh
   python patches/apply.py "/path/to/zephyr"
   ```

   `python patches/apply.py "/path/to/zephyr" status` reports what is applied.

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
