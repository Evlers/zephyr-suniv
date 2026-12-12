# ARMv5 / ARM9 补丁系列

[English](README.md) | 简体中文

Zephyr v4.5.0 带有 ARM9 的 Kconfig 骨架和
`add_subdirectory_ifdef(CONFIG_CPU_AARCH32_ARM9 arm9)` 入口，但没有完整的
ARM9 实现。本目录保存该实现所需的最小补丁系列。

ARM9 核不能作为 Zephyr module 提供：CPU core 由
`arch/arm/core/CMakeLists.txt` 直接分派，使用通用 ARM 头文件
（`exception.h`、`structs.h`、`arch.h`、`asm_inline_gcc.h` 等），并改变
kernel ABI（异常帧布局和偏移）。这些文件必须直接修改 Zephyr 树，没有
module hook 可用。

因此本目录只携带移植所需的最小补丁；SoC、boards、devicetree 和驱动都在本
仓库的其他目录中。

## 应用和撤销

本目录只保存补丁，由 `patches/apply.py` 统一应用：它按 `patches/series`
给出的顺序遍历所有系列。在工作区根目录执行：

```sh
python zephyr-suniv/patches/apply.py zephyr
```

只处理本系列时加 `--series arm9`；撤销时再加 `revert`：

```sh
python zephyr-suniv/patches/apply.py zephyr revert --series arm9
python zephyr-suniv/patches/apply.py zephyr status
```

省略 Zephyr 目录时，脚本优先使用 `ZEPHYR_BASE`，其次查找同级的 `zephyr`
检出目录。脚本会暂存它应用的改动，并从每个系列已应用的前缀继续；
`status` 只报告进度，不修改工作区。手工用 `git apply` 应用过的系列会显示为
`worktree`，需要先暂存，脚本才会接管。

## 补丁

| 文件 | 内容 |
| --- | --- |
| `0001-arch-arm-mmu-...` | ARMv5 VMSA 不能选中 ARMv7 MMU |
| `0002-arch-arm-arm9-add-ARMv5-core-support` | reset/vectors、异常、IRQ 分派、上下文切换、线程、栈、idle、reboot |
| `0003-arch-arm-arm9-add-a-flat-MMU-mapping` | flat identity map（`CONFIG_ARMV5_FLAT_MMU`） |
| `0004-arch-arm-arm9-add-cache-management` | I/D cache 维护和使能（`CONFIG_CACHE_MANAGEMENT`） |
