/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv video engine (VE) initialization, interrupts and reset.
 * The JPEG/MJPEG and H.264 decoders share this engine and its completion semaphore.
 *
 * Register-level references:
 * - F1C200s user manual 3.2.5.4 (PLL_VE), 3.2.5.10/3.2.5.18/3.2.5.26
 *   (bus/DRAM/module gating), 3.2.5.43 (VE reset) and the memory map /
 *   interrupt table (VE at 0x01c0e000, IRQ 34).
 * - Mainline Linux drivers/soc/sunxi/sunxi_sram.c: SRAM C1 goes to the VE
 *   when system-control register 0 is written with 0x7fffffff.
 * - Mainline Linux drivers/staging/media/sunxi/cedrus and the linux-sunxi
 *   VE register guide: VE_VERSION at offset 0x0f0, version in bits 31:16.
 */

#define DT_DRV_COMPAT allwinner_suniv_ve

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/video/suniv_ve.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "suniv_ve_priv.h"

LOG_MODULE_REGISTER(suniv_ve, LOG_LEVEL_INF);

/* System-control register 0: 0x7fffffff maps SRAM C1 to the VE. */
#define VE_SRAM_C1_MAP_VE	0x7fffffffU

static void suniv_ve_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct suniv_ve_config *cfg = dev->config;
	struct suniv_ve_data *data = dev->data;
	uint32_t sr = VE_DEC_MPEG_STATUS;
	uint32_t cr = VE_DEC_MPEG_CTRL;
	uint32_t mask = VE_DEC_MPEG_CTRL_IRQ_MASK;
	uint32_t pending = VE_DEC_MPEG_STATUS_CHECK_MASK;
	uint32_t status;
	uint32_t ctrl;

	atomic_inc(&data->irq_count);
	if (IS_ENABLED(CONFIG_VIDEO_SUNIV_H264) &&
	    (sys_read32(cfg->base + VE_MODE_REG) & 7U) == VE_MODE_DEC_H264) {
		sr = VE_AVC_STATUS;
		cr = VE_AVC_CTRL;
		mask = VE_AVC_IRQ_MASK;
		pending = VE_AVC_IRQ_MASK;
	}
	status = sys_read32(cfg->base + sr) & pending;
	if (!status) {
		return;
	}
	/* A stale pending IRQ must not complete an unarmed transaction. */
	ctrl = sys_read32(cfg->base + cr);
	sys_write32(status, cfg->base + sr);
	if (!(ctrl & mask)) {
		return;
	}
	sys_write32(ctrl & ~mask, cfg->base + cr);
	data->irq_status = status;
	k_sem_give(&data->irq_sem);
}

static int suniv_ve_check_version(const struct device *dev)
{
	const struct suniv_ve_config *cfg = dev->config;
	struct suniv_ve_data *data = dev->data;

	data->version = (sys_read32(cfg->base + VE_VERSION_REG) >> VE_VERSION_SHIFT) & 0xffffU;
	if (data->version == 0U || data->version == 0xffffU) {
		LOG_ERR("Invalid VE version 0x%04x", data->version);
		return -ENODEV;
	}
	return 0;
}

int suniv_ve_get_info(const struct device *dev, struct suniv_ve_info *info)
{
	const struct suniv_ve_config *cfg;
	struct suniv_ve_data *data;
	uint32_t rate = 0U;

	if (dev == NULL || info == NULL) {
		return -EINVAL;
	}
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	cfg = dev->config;
	data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->faulted) {
		k_mutex_unlock(&data->lock);
		return -ENODEV;
	}
	if (clock_control_get_rate(cfg->clock_dev, cfg->clk_mod, &rate) != 0) {
		rate = cfg->clock_rate;
	}
	info->version = data->version;
	info->pll_rate = rate;
	info->sram_map = sys_read32(cfg->sysctrl);
	info->irq_count = (uint32_t)atomic_get(&data->irq_count);
	k_mutex_unlock(&data->lock);
	return 0;
}

int suniv_ve_reset_hw(const struct device *dev)
{
	const struct suniv_ve_config *cfg = dev->config;
	struct suniv_ve_data *data = dev->data;
	int ret;

	/* Exclude a late completion from the failed frame. Do not re-enable
	 * the IRQ or let a new decode touch registers until recovery succeeds.
	 */
	irq_disable(cfg->irq);
	data->faulted = true;
	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret == 0) {
		ret = suniv_ve_check_version(dev);
	}
	if (ret != 0) {
		LOG_ERR("VE reset failed: %d", ret);
		return ret;
	}

	data->irq_status = 0U;
	k_sem_reset(&data->irq_sem);
	data->faulted = false;
	irq_enable(cfg->irq);
	return 0;
}

int suniv_ve_reset(const struct device *dev)
{
	struct suniv_ve_data *data;
	int ret;

	if (dev == NULL) {
		return -EINVAL;
	}
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	data = dev->data;

	/* Serialize with the decoder so a reset cannot race register
	 * programming or an in-flight decode. */
	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_ve_reset_hw(dev);
	k_mutex_unlock(&data->lock);
	return ret;
}

static int suniv_ve_init(const struct device *dev)
{
	const struct suniv_ve_config *cfg = dev->config;
	struct suniv_ve_data *data = dev->data;
	uint32_t old_map;
	int ret;

	k_mutex_init(&data->lock);
	k_sem_init(&data->irq_sem, 0, 1);

	if (!device_is_ready(cfg->clock_dev) || !device_is_ready(cfg->reset.dev)) {
		LOG_ERR("VE clock or reset controller is not ready");
		return -ENODEV;
	}

	ret = clock_control_set_rate(
		cfg->clock_dev, cfg->clk_pll,
		(clock_control_subsys_rate_t)(uintptr_t)cfg->clock_rate);
	if (ret != 0) {
		LOG_ERR("PLL_VE rate failed: %d", ret);
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clk_bus);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev, cfg->clk_ram);
	if (ret != 0) {
		goto disable_bus;
	}

	/* Hand SRAM C1 to the VE before it leaves reset. */
	old_map = sys_read32(cfg->sysctrl);
	sys_write32(VE_SRAM_C1_MAP_VE, cfg->sysctrl);
	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		LOG_ERR("VE reset failed: %d", ret);
		goto restore_sram;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clk_mod);
	if (ret != 0) {
		goto assert_reset;
	}
	ret = suniv_ve_check_version(dev);
	if (ret != 0) {
		(void)clock_control_off(cfg->clock_dev, cfg->clk_mod);
		goto assert_reset;
	}

	LOG_INF("VE version 0x%04x, PLL_VE %u Hz", data->version, cfg->clock_rate);
	return 0;

assert_reset:
	(void)reset_line_assert_dt(&cfg->reset);
restore_sram:
	sys_write32(old_map, cfg->sysctrl);
	(void)clock_control_off(cfg->clock_dev, cfg->clk_ram);
disable_bus:
	(void)clock_control_off(cfg->clock_dev, cfg->clk_bus);
	return ret;
}

#define SUNIV_VE_INIT(n)                                                                    \
	static int suniv_ve_init_##n(const struct device *dev)                              \
	{                                                                                    \
		int ret;                                                                     \
                                                                                                     \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), suniv_ve_isr,          \
			    DEVICE_DT_INST_GET(n), 0);                                       \
		ret = suniv_ve_init(dev);                                                    \
		if (ret != 0) {                                                              \
			return ret;                                                          \
		}                                                                            \
		irq_enable(DT_INST_IRQN(n));                                                 \
		return 0;                                                                    \
	}                                                                                    \
	static const struct suniv_ve_config suniv_ve_config_##n = {                          \
		.irq = DT_INST_IRQN(n),                                                      \
		.base = DT_INST_REG_ADDR_BY_NAME(n, ve),                                     \
		.sysctrl = DT_INST_REG_ADDR_BY_NAME(n, sysctrl),                             \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, ve_pll)),          \
		.clk_bus = (clock_control_subsys_t)(uintptr_t)                               \
			DT_INST_CLOCKS_CELL_BY_NAME(n, bus, clkid),                          \
		.clk_mod = (clock_control_subsys_t)(uintptr_t)                               \
			DT_INST_CLOCKS_CELL_BY_NAME(n, mod, clkid),                          \
		.clk_ram = (clock_control_subsys_t)(uintptr_t)                               \
			DT_INST_CLOCKS_CELL_BY_NAME(n, ram, clkid),                          \
		.clk_pll = (clock_control_subsys_t)(uintptr_t)                               \
			DT_INST_CLOCKS_CELL_BY_NAME(n, ve_pll, clkid),                       \
		.reset = RESET_DT_SPEC_INST_GET_BY_IDX(n, 0),                                \
		.clock_rate = DT_INST_PROP(n, clock_frequency),                              \
	};                                                                                   \
	static struct suniv_ve_data suniv_ve_data_##n;                                        \
	DEVICE_DT_INST_DEFINE(n, suniv_ve_init_##n, NULL, &suniv_ve_data_##n,                 \
			      &suniv_ve_config_##n, POST_KERNEL,                             \
			      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_VE_INIT)
