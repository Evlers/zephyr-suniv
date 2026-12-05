/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s / F1C200s) minimal SoC support.
 *
 * - INTC is the suniv interrupt controller at 0x01C20400.
 * - The ARM9 has no architectural interrupt controller, so the z_soc_irq_*()
 *   hooks are what arch/arm/core/arm9/isr_wrapper.S calls.
 * - The flat ARMv5 MMU maps the 32 KiB SRAM at 0x00000000 (low vectors and
 *   exception stacks) and the DRAM at 0x80000000.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/arch/arm/arm9/mmu.h>

#include "soc.h"

/*
 * PLL_CPU = 24 MHz * N * K / M, with the register fields holding
 * (N - 1), (K - 1) and (M - 1).  K = M = 2 keeps the VCO in the
 * vendor-recommended range.  The requested frequency is rounded down to
 * a 24 MHz step and clamped to the 5-bit N field (24..768 MHz).
 */
#define CPU_FREQ_HZ DT_PROP(DT_NODELABEL(cpu0), clock_frequency)
#define CPU_PLL_N   (CLAMP(CPU_FREQ_HZ / 24000000U, 1U, 32U) - 1U)
#define CPU_PLL_CFG (PLL_ENABLE | (1U << 4) | (1U << 0) | (CPU_PLL_N << 8))

/* ---- interrupt controller -------------------------------------------- */

#define INTC_VECTOR   0x00U
#define INTC_BASE_REG 0x04U
#define INTC_PEND(n)  (0x10U + (n) * 4U)
#define INTC_EN(n)    (0x20U + (n) * 4U)
#define INTC_MASK(n)  (0x30U + (n) * 4U)
#define INTC_RESP(n)  (0x40U + (n) * 4U)
#define INTC_FF(n)    (0x50U + (n) * 4U)

static inline uint32_t intc_rd(uint32_t off)
{
	return sys_read32(INTC_BASE + off);
}

static inline void intc_wr(uint32_t off, uint32_t val)
{
	sys_write32(val, INTC_BASE + off);
}

void z_soc_irq_init(void)
{
	intc_wr(INTC_BASE_REG, 0U);
	for (unsigned int bank = 0U; bank < 2U; bank++) {
		intc_wr(INTC_EN(bank), 0U);
		intc_wr(INTC_MASK(bank), 0xffffffffU);
		intc_wr(INTC_PEND(bank), 0U);
		intc_wr(INTC_RESP(bank), 0U);
		intc_wr(INTC_FF(bank), 0U);
	}
}

void z_soc_irq_enable(unsigned int irq)
{
	unsigned int bank = irq >> 5;
	unsigned int bit = irq & 0x1fU;

	intc_wr(INTC_EN(bank), intc_rd(INTC_EN(bank)) | BIT(bit));
	intc_wr(INTC_MASK(bank), intc_rd(INTC_MASK(bank)) & ~BIT(bit));
}

void z_soc_irq_disable(unsigned int irq)
{
	unsigned int bank = irq >> 5;
	unsigned int bit = irq & 0x1fU;

	intc_wr(INTC_EN(bank), intc_rd(INTC_EN(bank)) & ~BIT(bit));
	intc_wr(INTC_MASK(bank), intc_rd(INTC_MASK(bank)) | BIT(bit));
}

int z_soc_irq_is_enabled(unsigned int irq)
{
	unsigned int bank = irq >> 5;
	unsigned int bit = irq & 0x1fU;

	return (intc_rd(INTC_EN(bank)) & BIT(bit)) != 0U;
}

void z_soc_irq_priority_set(unsigned int irq, unsigned int prio, unsigned int flags)
{
	ARG_UNUSED(irq);
	ARG_UNUSED(prio);
	ARG_UNUSED(flags);
}

unsigned int z_soc_irq_get_active(void)
{
	uint32_t vector = intc_rd(INTC_VECTOR);
	uint32_t base = intc_rd(INTC_BASE_REG);
	unsigned int irq;

	if (vector == 0U) {
		/*
		 * IRQ 0 (NMI) has vector address 0x0000, which is
		 * indistinguishable from "no active interrupt". Dispatch it
		 * when it is pending and unmasked.
		 */
		if (((intc_rd(INTC_PEND(0)) & BIT(0)) != 0U) &&
		    ((intc_rd(INTC_MASK(0)) & BIT(0)) == 0U)) {
			return 0U;
		}

		return CONFIG_NUM_IRQS;
	}

	irq = (vector - base) >> 2;

	return irq < CONFIG_NUM_IRQS ? irq : CONFIG_NUM_IRQS;
}

void z_soc_irq_eoi(unsigned int irq)
{
	unsigned int bank;
	unsigned int bit;

	/* z_soc_irq_get_active() returns CONFIG_NUM_IRQS for a spurious IRQ. */
	if (irq >= CONFIG_NUM_IRQS) {
		return;
	}

	bank = irq >> 5;
	bit = irq & 0x1fU;

	intc_wr(INTC_PEND(bank), intc_rd(INTC_PEND(bank)) & ~BIT(bit));
}

void z_soc_irq_clear_pending(unsigned int irq)
{
	z_soc_irq_eoi(irq);
}

void z_soc_irq_set_pending(unsigned int irq)
{
	unsigned int bank = irq >> 5;
	unsigned int bit = irq & 0x1fU;

	intc_wr(INTC_PEND(bank), intc_rd(INTC_PEND(bank)) | BIT(bit));
}

bool z_soc_irq_is_pending(unsigned int irq)
{
	unsigned int bank = irq >> 5;
	unsigned int bit = irq & 0x1fU;

	return (intc_rd(INTC_PEND(bank)) & BIT(bit)) != 0U;
}

/* ---- flat ARMv5 MMU map ----------------------------------------------- */

#if defined(CONFIG_ARMV5_FLAT_MMU)
static const struct armv5_mmu_region suniv_mmu_regions[] = {
	ARMV5_MMU_REGION("sram", 0x00000000U, 0x00008000U, ARMV5_MMU_MEM_CACHED),
	ARMV5_MMU_REGION("dram", DT_REG_ADDR(DT_NODELABEL(dram)), DT_REG_SIZE(DT_NODELABEL(dram)),
			 ARMV5_MMU_MEM_CACHED),
};

const struct armv5_mmu_config soc_mmu_config = {
	.regions = suniv_mmu_regions,
	.num_regions = ARRAY_SIZE(suniv_mmu_regions),
};
#endif /* CONFIG_ARMV5_FLAT_MMU */

/* ---- board-level pin/clock bring-up ---------------------------------- */

static int soc_wait_pll_stable(uint32_t reg)
{
	for (uint32_t timeout = 0x10000U; timeout != 0U; timeout--) {
		if ((sys_read32(reg) & PLL_STABLE) != 0U) {
			return 0;
		}
	}

	return -1;
}

static bool soc_pll_ready(uint32_t reg, uint32_t target, uint32_t mask)
{
	uint32_t value = sys_read32(reg);

	return (value & (PLL_ENABLE | PLL_STABLE)) == (PLL_ENABLE | PLL_STABLE) &&
	       (value & mask) == (target & mask);
}

static bool soc_clocks_ready(void)
{
	uint32_t ahb_apb = sys_read32(CCU_BASE + CCU_AHB_APB_CFG);

	return soc_pll_ready(CCU_BASE + CCU_PLL_PERIPH_CTRL, PLL_PERIPH_600M,
			     PLL_PERIPH_CFG_MASK) &&
	       soc_pll_ready(CCU_BASE + CCU_PLL_CPU_CTRL, CPU_PLL_CFG,
			     PLL_CPU_CFG_MASK) &&
	       (ahb_apb & AHB_APB_CFG_MASK) ==
		       (AHB_APB_200_100M & AHB_APB_CFG_MASK) &&
	       /* 1X selects PLL_CPU; both 2 and 3 are legal. */
	       ((sys_read32(CCU_BASE + CCU_CPU_CLK_SRC) >> 16) & 0x2U) != 0U;
}

/* Timer-free delay: the kernel timer does not exist yet at PRE_KERNEL_1. */
static void soc_clock_delay(void)
{
	for (volatile uint32_t i = 0U; i < 100U; i++) {
	}
}

/*
 * Bring the CCU up to the required clock tree: PLL_PERIPH 600 MHz,
 * AHB 200 MHz, APB 100 MHz and the CPU frequency from the cpu0
 * clock-frequency property.
 *
 * xfel's DDR initialization already programs PLL_PERIPH 600 MHz and the
 * AHB/APB 200/100 MHz dividers, and so does the vendor bootloader. Rewriting
 * PLL_PERIPH while it is driving AHB can stop the bus clock long enough to
 * hang instruction fetch, so that part is left alone when it is already
 * correct. The CPU PLL is raised after the bus tree is stable.
 */
static void soc_clock_init(void)
{
	uint32_t cfg;

	if (soc_clocks_ready()) {
		return;
	}

	/* Keep the core on the 24 MHz oscillator while the PLLs change. */
	cfg = sys_read32(CCU_BASE + CCU_CPU_CLK_SRC);
	cfg &= ~(0x3U << 16);
	cfg |= CPU_CLK_SRC_OSC24M << 16;
	sys_write32(cfg, CCU_BASE + CCU_CPU_CLK_SRC);

	/* A CPU clock source change can take up to 8 cycles of the present
	 * clock; let it settle before deriving AHB from it.
	 */
	soc_clock_delay();

	/* Move AHB off PLL_PERIPH before touching it: CPU clock / 1,
	 * APB = AHB / 2.
	 */
	sys_write32(CPU_CLK_SRC_PLL << 12, CCU_BASE + CCU_AHB_APB_CFG);
	soc_clock_delay();

	sys_write32(0x1ffU, CCU_BASE + CCU_PLL_STABLE_TIME0);
	sys_write32(0x1ffU, CCU_BASE + CCU_PLL_STABLE_TIME1);

	/*
	 * PLL_PERIPH 600 MHz: AHB 200 MHz, APB 100 MHz. If it never locks,
	 * leave AHB on the CPU clock instead of hanging the bus on a dead PLL.
	 */
	sys_write32(PLL_PERIPH_600M, CCU_BASE + CCU_PLL_PERIPH_CTRL);
	if (soc_wait_pll_stable(CCU_BASE + CCU_PLL_PERIPH_CTRL) == 0) {
		sys_write32(AHB_APB_200_100M, CCU_BASE + CCU_AHB_APB_CFG);
		soc_clock_delay();
	}

	/* CPU PLL; only switch the core over if it locked. */
	sys_write32(CPU_PLL_CFG, CCU_BASE + CCU_PLL_CPU_CTRL);
	if (soc_wait_pll_stable(CCU_BASE + CCU_PLL_CPU_CTRL) == 0) {
		cfg = sys_read32(CCU_BASE + CCU_CPU_CLK_SRC);
		cfg &= ~(0x3U << 16);
		cfg |= CPU_CLK_SRC_PLL << 16;
		sys_write32(cfg, CCU_BASE + CCU_CPU_CLK_SRC);
	}
}

/*
 * The ARM9 port's default sys_arch_reboot() only disables the MMU/caches and
 * jumps back to z_arm_reset(); it does not reset the SoC, so the BROM never
 * runs again. Reset through the suniv watchdog instead: with an erased SPI
 * NOR this returns the board to FEL automatically.
 */
void sys_arch_reboot(int type)
{
	ARG_UNUSED(type);

	sys_write32(1U, WDOG_CFG);               /* reset mode */
	sys_write32(0U, WDOG_MODE);              /* shortest interval */
	sys_write32(1U, WDOG_MODE);              /* enable */
	sys_write32(WDOG_RESET_KEY, WDOG_CTRL);  /* reload the counter */

	for (;;) {
	}
}

static int soc_early_init(void)
{
	/* A warm hand-off may leave the watchdog armed. */
	sys_write32(0U, WDOG_MODE);

	/* Direct FEL boot skips the vendor bootloader's clock setup. */
	soc_clock_init();

	return 0;
}

SYS_INIT(soc_early_init, PRE_KERNEL_1, 0);
