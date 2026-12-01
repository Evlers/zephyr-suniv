# MangoPi R3（Allwinner F1C200s）

[English](README.md) | [简体中文](README.zh-CN.md)

`zephyr-suniv` 模块中的 MangoPi R3 板级支持。

## 硬件

- SoC：Allwinner F1C200s（suniv，ARM926EJ-S，ARMv5TEJ）
- DRAM：64 MiB，起始 `0x80000000`
- SRAM：32 KiB，起始 `0x00000000`
- SPI NOR：Winbond W25Q128，16 MiB，JEDEC `EF 40 18`，支持 SFDP
- 控制台：UART1，PA2（RX）/ PA3（TX），115200 8N1，引脚复用功能 5
- SPI0：PC0（CLK）/ PC1（CS0）/ PC2（MISO）/ PC3（MOSI），引脚复用功能 2
- SD 卡：SDC0，4-bit，PF2（CLK）/ PF3（CMD）/ PF1（D0）/ PF0（D1）/
  PF5（D2）/ PF4（D3），引脚复用功能 2，无卡检测 GPIO
- 存储分区：`0x100000`–`0xffffff`；`0x000000`–`0x0fffff` 保持空白，
  没有启动镜像时复位会回到 FEL

## 板级文件

```text
boards/allwinner/mangopi_r3/
├── README.md
├── README.zh-CN.md
├── board.yml
├── mangopi_r3.dts
├── mangopi_r3.yaml
└── mangopi_r3_defconfig
```

- `mangopi_r3.dts` 包含 `allwinner/suniv/f1c200s.dtsi`；
- `mangopi_r3_defconfig` 选择 `CONFIG_SOC_F1C200S=y`；
- 板级构建目标：`mangopi_r3`。

## 备注

- 公共 suniv 节点在 `dts/arm/allwinner/suniv/f1c100s.dtsi`；
- F1C200s 的 DRAM 差异只在 `f1c200s.dtsi` 中覆盖；
- 不要把可启动镜像写到 SPI NOR 偏移 0，否则复位不会自动回到 FEL。
