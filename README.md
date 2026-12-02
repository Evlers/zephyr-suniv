# zephyr-suniv

[简体中文](README.zh-CN.md) | English

Out-of-tree Zephyr support for the Allwinner **suniv** family
(F1C100s / F1C200s, ARM926EJ-S, ARMv5TEJ).

This repository contains the SoC support, boards, devicetree, drivers and the
ARM9 patch series.

## Support

Status: `verified` means tested on hardware; `implemented` means code is
present but the current variant has not been verified; `planned` means not
implemented yet.

### SoCs and boards

| Board | SoC | Status |
| --- | --- | --- |
| `mangopi_r3` | F1C200s | verified |
| future F1C100s board | F1C100s | planned |

### Peripherals

| Subsystem | F1C100s | F1C200s | Notes |
| --- | --- | --- | --- |
| UART / console | planned | verified | UART1 console |
| INTC / exceptions | planned | verified | |
| MMU / I-D cache | planned | verified | ARMv5 flat mapping |
| Timer / system clock | planned | verified | timer0 tick, timer1 clocksource |
| Counter | planned | verified | timer1 read-only, timer2 alarm |
| Pinctrl | planned | verified | |
| GPIO | planned | verified | PA-PF banks, PD/PE/PF interrupts |
| Clock control / reset | planned | verified | |
| SPI | planned | verified | SPI0/SPI1, manual CS |
| DMA | planned | verified | NDMA 0-3 + DDMA 4-7, block lists |
| SPI RX/TX/full-duplex DMA | planned | verified | NDMA |
| SD/MMC | planned | verified | SDC0, 4-bit, IDMAC, 400 kHz / 25 MHz |
| I2C | planned | verified | TWI0, IRQ + async callback, NS2009 @ 0x48, repeated START / NACK / timeout recovery |
| Boot mailbox | planned | verified | SRAM 0x7fe0, `fel`, `bootinfo` |
| USB device (MUSB) | planned | verified | Zephyr device-next UDC + UTMI PHY; HS 480 Mbit/s, CDC ACM, MSC RAM disk, HID vendor reports |
| USB host (MUSB) | planned | prepared | Zephyr UHC PIO driver, host MSC (BOT/SCSI) class and read-only FAT sample; host-mode entry verified, U-disk test pending |

Blocks without a driver yet are listed below.

### Not yet implemented

These SoC blocks do not have a driver in this repository yet; they are not
implemented for either variant. The MangoPi R3 board does not necessarily
expose every interface.

| Block | Peripherals | Notes |
| --- | --- | --- |
| Display | Display Engine (DEBE/DEFE), TCON, LCD RGB/i8080, TV CVBS output | next driver milestone |
| Video input | CSI, CVBS/TVD | |
| Video codec | H.264/MPEG/JPEG decoder, MJPEG/JPEG encoder | |
| Audio | Audio codec, I2S/PCM, OWA/S/PDIF | next driver milestone |
| Input | KEYADC, touch panel (TP), CIR receiver | |
| Other | PWM, watchdog (WDT API), smart card (RSBTM) | WDT registers are used by the reboot path only |

## Layout

```text
zephyr-suniv/
├── zephyr/module.yml
├── boards/allwinner/
├── soc/allwinner/suniv/
│   ├── soc.yml
│   ├── Kconfig.soc
│   ├── Kconfig.defconfig
│   ├── soc.c
│   ├── soc.h
│   └── pinctrl_soc.h
├── drivers/
├── dts/
│   ├── arm/allwinner/suniv/
│   │   ├── f1c100s.dtsi
│   │   └── f1c200s.dtsi
│   └── bindings/
├── include/zephyr/dt-bindings/
└── patches/arm9/
```

- `soc/allwinner/suniv/` is the series-level common code;
- `f1c100s.dtsi` describes the common SoC and 32 MiB DRAM;
- `f1c200s.dtsi` only overrides the F1C200s 64 MiB DRAM;
- `boards/allwinner/mangopi_r3/` is the MangoPi R3 board;
- `patches/arm9/` contains the ARM9 patch series needed by Zephyr v4.5.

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

Board build target:

```text
mangopi_r3
```

Future F1C100s boards go under `boards/allwinner/<board>/` and select
`CONFIG_SOC_F1C100S=y` in their `defconfig`.

## Environment setup

Requirements: a Zephyr v4.5.0 west workspace, Python/west, an ARM GNU
`arm-none-eabi` toolchain, and `xfel` if FEL loading is used.

1. Prepare the Zephyr v4.5.0 checkout and its west workspace.
2. Apply the ARM9 patch series from this repository:

   ```sh
   patches/arm9/apply.sh "$ZEPHYR_BASE"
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
