# Lichee Pi Nano（Allwinner F1C100s）

[English](README.md) | 简体中文

`zephyr-suniv` 模块中的 Lichee Pi Nano 板级支持。

## 硬件

- SoC：Allwinner F1C100s（suniv，ARM926EJ-S，ARMv5TEJ）
- DRAM：32 MiB，起始 `0x80000000`
- SRAM：32 KiB，起始 `0x00000000`
- SPI NOR：16 MiB，支持 SFDP（测试板 JEDEC `0B 40 18`）
- 控制台：UART0，PE0（RX）/ PE1（TX），115200 8N1，引脚复用功能 5
- SPI0：PC0（CLK）/ PC1（CS0）/ PC2（MISO）/ PC3（MOSI），引脚复用功能 2
- SD 卡：SDC0，4-bit，PF2（CLK）/ PF3（CMD）/ PF1（D0）/ PF0（D1）/
  PF5（D2）/ PF4（D3），引脚复用功能 2
- USB：MUSB OTG
- 看门狗：suniv WDT，基址 `0x01C20CA0`，1–16 s 档位，SoC reset
- Flash 布局：bootloader `0x000000`–`0x00ffff`，应用镜像
  `0x100000`–`0x8fffff`，storage 分区 `0x900000`–`0xffffff`

## 板级文件

```text
boards/allwinner/lichee_nano/
├── README.md
├── README.zh-CN.md
├── board.yml
├── lichee_nano.dts
├── lichee_nano.yaml
└── lichee_nano_defconfig
```

- `lichee_nano.dts` 包含 `allwinner/suniv/f1c100s.dtsi`；
- `lichee_nano_defconfig` 选择 `CONFIG_SOC_F1C100S=y`；
- 板级构建目标：`lichee_nano/f1c100s`。

## 备注

- 标准 Nano 调试口是 UART0 PE0/PE1，也是默认控制台。UART1 PA2/PA3
  的 pin group 已在板级 DTS 中定义但默认关闭，部分板子会把控制台接到那里。
- bootloader 工作区 profile 为 `meta/bootloader/lichee_nano/`（UART0
  PE0/PE1）。
- GPIO PE0 是 UART0 RX；边沿中断自测使用 PD0。PE2 是 USB OTG ID 检测脚，
  不是空闲 GPIO。
- TWI0 通过 PE12（SDA）/ PE11（SCL）连接到板载 U4 NS2009（0x48），
  引脚复用功能 3。PD0/PD12 是 LCD_D2/LCD_D18。

## 测试状态

- 已验证：UART0 控制台、SPI NOR/Flash、SD/MMC、DMA、GPIO API、I2C/NS2009
  （100/400 kHz、重复 START、异步回调和恢复）、counter、看门狗喂狗/复位/
  disable、USB CDC/MSC/HID、LittleFS；
- USB host 模式已用 SanDisk 128 GB U 盘验证：HS MSC 枚举、FAT32 只读挂载、
  目录/文件读取和热插拔恢复；
- GPIO 边沿中断自测已在 PD0 通过（`irq_count=7`），UART0 RX 仍在 PE0。
