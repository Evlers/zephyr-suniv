# ARMv5 / ARM9 patch series

[English](README.md) | [简体中文](README.zh-CN.md)

Zephyr v4.5.0 provides the ARM9 Kconfig scaffolding and the
`add_subdirectory_ifdef(CONFIG_CPU_AARCH32_ARM9 arm9)` hook, but not the full
ARM9 implementation. This directory carries the minimal patch series needed
for that implementation.

The ARM9 core cannot be shipped as a Zephyr module: the CPU core is dispatched
directly from `arch/arm/core/CMakeLists.txt`, uses generic ARM headers
(`exception.h`, `structs.h`, `arch.h`, `asm_inline_gcc.h`, ...), and changes
the kernel ABI (exception frame layout and offsets). Those files must be
patched into the Zephyr tree; there is no module hook for them.

This directory therefore carries only the minimum patch series. The SoC,
boards, devicetree and drivers live in the other directories of this
repository.

## Patches

| File | Contents |
| --- | --- |
| `0001-arch-arm-mmu-...` | ARMv5 VMSA must not select the ARMv7 MMU |
| `0002-arch-arm-arm9-add-ARMv5-core-support` | reset/vectors, exceptions, IRQ dispatch, context switch, threads, stacks, idle, reboot |
| `0003-arch-arm-arm9-add-a-flat-MMU-mapping` | flat identity map (`CONFIG_ARMV5_FLAT_MMU`) |
| `0004-arch-arm-arm9-add-cache-management` | I/D cache maintenance and enable (`CONFIG_CACHE_MANAGEMENT`) |
