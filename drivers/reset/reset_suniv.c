/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv CCU reset line driver.
 *
 * A reset id encodes the CCU base index, the register offset within that CCU
 * and the reset bit position. CCU reset bits are set when the line is
 * released and cleared when it is held, matching Linux reset-sunxi.
 */

#define DT_DRV_COMPAT allwinner_suniv_rctl

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/dt-bindings/clock/allwinner-ccu.h>
#include <zephyr/sys/sys_io.h>

struct ccu_rctl_config {
	const uint32_t *bases;
	uint32_t n_bases;
};

static int ccu_rctl_status(const struct device *dev, uint32_t id,
			   uint8_t *status)
{
	const struct ccu_rctl_config *config = dev->config;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}

	/* Bit set = released, bit cleared = held. */
	*status = !sys_test_bit(config->bases[base_idx] + ALLWINNER_CCU_ID_REG(id),
				ALLWINNER_CCU_ID_BIT(id));

	return 0;
}

static int ccu_rctl_line_assert(const struct device *dev, uint32_t id)
{
	const struct ccu_rctl_config *config = dev->config;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}

	sys_clear_bit(config->bases[base_idx] + ALLWINNER_CCU_ID_REG(id),
		      ALLWINNER_CCU_ID_BIT(id));

	return 0;
}

static int ccu_rctl_line_deassert(const struct device *dev, uint32_t id)
{
	const struct ccu_rctl_config *config = dev->config;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}

	sys_set_bit(config->bases[base_idx] + ALLWINNER_CCU_ID_REG(id),
		    ALLWINNER_CCU_ID_BIT(id));

	return 0;
}

static int ccu_rctl_line_toggle(const struct device *dev, uint32_t id)
{
	int ret;

	ret = ccu_rctl_line_assert(dev, id);
	if (ret != 0) {
		return ret;
	}

	return ccu_rctl_line_deassert(dev, id);
}

static DEVICE_API(reset, ccu_rctl_driver_api) = {
	.status = ccu_rctl_status,
	.line_assert = ccu_rctl_line_assert,
	.line_deassert = ccu_rctl_line_deassert,
	.line_toggle = ccu_rctl_line_toggle,
};

#define CCU_RCTL_INIT(n)							\
	static const uint32_t ccu_bases_##n[] =				\
		DT_PROP(DT_INST_PARENT(n), ccu_bases);			\
	static const struct ccu_rctl_config ccu_rctl_config_##n = {		\
		.bases = ccu_bases_##n,					\
		.n_bases = DT_PROP_LEN(DT_INST_PARENT(n), ccu_bases),	\
	};									\
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, &ccu_rctl_config_##n,	\
			      PRE_KERNEL_1, CONFIG_RESET_INIT_PRIORITY,		\
			      &ccu_rctl_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CCU_RCTL_INIT)
