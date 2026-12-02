/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv PIO pinmux driver.
 *
 * The register layout is described by struct suniv_pio_hw_info, selected
 * through the 'allwinner,pio-hw-type' property of the pinctrl node. Only the
 * suniv (F1C100s / F1C200s) layout is currently described; the structure follows the generic
 * F101 sunxi pinctrl driver.
 */

#define DT_DRV_COMPAT allwinner_suniv_pinctrl

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/dt-bindings/pinctrl/allwinner-pinctrl.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define PINCTRL_BASE_ADDR DT_INST_REG_ADDR(0)
#define PINCTRL_HW_TYPE   DT_INST_PROP(0, allwinner_pio_hw_type)

struct suniv_pio_hw_info {
	uint32_t bank_mem_size;

	/* CFG (muxsel) register block */
	uint32_t mux_regs_offset;
	uint32_t mux_pins_per_reg;
	uint32_t mux_pins_bits;

	/* DAT (data) register block */
	uint32_t data_regs_offset;
	uint32_t data_pins_per_reg;
	uint32_t data_pins_bits;

	/* PULL register block */
	uint32_t pull_regs_offset;
	uint32_t pull_pins_per_reg;
	uint32_t pull_pins_bits;

	/* DRV (drive level) register block */
	uint32_t drv_regs_offset;
	uint32_t drv_pins_per_reg;
	uint32_t drv_pins_bits;

	/* Per-bank interrupt block */
	uint32_t irq_regs_offset;
	uint32_t irq_bank_stride;
	uint32_t irq_ctl_offset;
	uint32_t irq_status_offset;
	uint32_t irq_muxsel;
};

/* PIO banks have 32 pins each on every sunxi chip */
#define SUNIV_PIO_PINS_PER_BANK 32U

/*
 * suniv (F1C100s / F1C200s) PIO layout:
 *   - 0x24-byte banks: CFG 0x00, DAT 0x10, DRV 0x14, PULL 0x1c
 *   - CFG packs 8 pins with 4 bits; DLEVEL and PULL pack 16 pins with 2 bits
 *   - IRQ block at 0x200, 0x20 bytes per bank (3 banks on suniv)
 * Linux pinctrl-sunxi.h is the authoritative layout reference.
 */
static const struct suniv_pio_hw_info suniv_pio_hw_type_info = {
	.bank_mem_size		= 0x24,
	.mux_regs_offset	= 0x00,
	.mux_pins_per_reg	= 8,
	.mux_pins_bits		= 4,
	.data_regs_offset	= 0x10,
	.data_pins_per_reg	= 32,
	.data_pins_bits		= 1,
	.pull_regs_offset	= 0x1c,
	.pull_pins_per_reg	= 16,
	.pull_pins_bits		= 2,
	.drv_regs_offset	= 0x14,
	.drv_pins_per_reg	= 16,
	.drv_pins_bits		= 2,
	.irq_regs_offset	= 0x200,
	.irq_bank_stride	= 0x20,
	.irq_ctl_offset		= 0x10,
	.irq_status_offset	= 0x14,
	.irq_muxsel		= 0x06,
};

static const struct suniv_pio_hw_info *suniv_pio_hw_info_get(uint32_t hw_type)
{
	switch (hw_type) {
	case ALLWINNER_PIO_HW_TYPE_SUNIV:
		return &suniv_pio_hw_type_info;
	default:
		return NULL;
	}
}

static int pinctrl_suniv_set_pin(const struct suniv_pio_hw_info *hw,
				 uint32_t base, uint32_t pinmux, uint8_t pull,
				 uint8_t drive)
{
	uint32_t pin = ALLWINNER_PINMUX_PIN(pinmux);
	uint32_t muxsel = ALLWINNER_PINMUX_MUXSEL(pinmux);
	uint32_t bank = pin / SUNIV_PIO_PINS_PER_BANK;
	uint32_t num = pin % SUNIV_PIO_PINS_PER_BANK;
	uint32_t bank_base = base + bank * hw->bank_mem_size;
	uint32_t reg;

	/* PA..PF; reject anything that would touch registers outside the PIO block. */
	if (bank >= 6U) {
		return -EINVAL;
	}

	/* muxsel */
	reg = bank_base + hw->mux_regs_offset +
	      (num / hw->mux_pins_per_reg) * 4U;
	reg = (sys_read32(reg) &
	       ~(0xfU << ((num % hw->mux_pins_per_reg) * hw->mux_pins_bits))) |
	      (muxsel << ((num % hw->mux_pins_per_reg) * hw->mux_pins_bits));
	sys_write32(reg, bank_base + hw->mux_regs_offset +
		    (num / hw->mux_pins_per_reg) * 4U);

	/* pull: KEEP leaves the reset/bootloader value untouched */
	if (pull != ALLWINNER_PIO_PULL_KEEP) {
		reg = bank_base + hw->pull_regs_offset +
		      (num / hw->pull_pins_per_reg) * 4U;
		reg = (sys_read32(reg) &
		       ~(0x3U << ((num % hw->pull_pins_per_reg) * hw->pull_pins_bits))) |
		      (pull << ((num % hw->pull_pins_per_reg) * hw->pull_pins_bits));
		sys_write32(reg, bank_base + hw->pull_regs_offset +
			    (num / hw->pull_pins_per_reg) * 4U);
	}

	/* drive level */
	if (drive <= 3U) {
		uint32_t shift = (num % hw->drv_pins_per_reg) * hw->drv_pins_bits;
		uint32_t mask = (BIT(hw->drv_pins_bits) - 1U) << shift;

		reg = bank_base + hw->drv_regs_offset +
		      (num / hw->drv_pins_per_reg) * 4U;
		sys_write32((sys_read32(reg) & ~mask) | ((uint32_t)drive << shift), reg);
	}

	return 0;
}

static bool pio_clock_enabled;

static int pinctrl_suniv_enable_clock(void)
{
#if DT_INST_NODE_HAS_PROP(0, clocks) && defined(CONFIG_CLOCK_CONTROL)
	if (!pio_clock_enabled) {
		const struct device *clk = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0));
		clock_control_subsys_t clkid =
			(clock_control_subsys_t)DT_INST_PHA(0, clocks, clkid);
		int ret;

		if (!device_is_ready(clk)) {
			return -ENODEV;
		}

		ret = clock_control_on(clk, clkid);
		if (ret != 0 && ret != -EALREADY && ret != -ENOSYS) {
			return ret;
		}
	}
#endif
	pio_clock_enabled = true;

	return 0;
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt,
			   uintptr_t reg)
{
	const struct suniv_pio_hw_info *hw = suniv_pio_hw_info_get(PINCTRL_HW_TYPE);
	int ret;
	int i;

	ARG_UNUSED(reg);

	if (hw == NULL) {
		return -EINVAL;
	}

	ret = pinctrl_suniv_enable_clock();
	if (ret != 0) {
		return ret;
	}

	for (i = 0; i < pin_cnt; i++) {
		ret = pinctrl_suniv_set_pin(hw, PINCTRL_BASE_ADDR,
					    pins[i].pinmux, pins[i].pull,
					    pins[i].drive);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}
