/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * Modifications Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Adapted from the F101 Zephyr sunxi watchdog driver. The suniv F1C100s /
 * F1C200s watchdog uses the sun6i-style register layout (CTRL 0x10,
 * CFG 0x14, MODE 0x18) but, unlike the F101 block, does not require a key
 * when writing MODE/CFG. Only the reload register needs the 0x0A57 key.
 *
 * The watchdog counts the internal LOSC (32.768 kHz), which the SoC keeps
 * running; the driver does not manage a separate clock gate.
 */

#define DT_DRV_COMPAT allwinner_suniv_wdt

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(wdt_suniv, CONFIG_WDT_LOG_LEVEL);

#define WDT_IRQ_EN	0x00U
#define WDT_IRQ_STA	0x04U
#define WDT_CTRL	0x10U
#define WDT_CFG		0x14U
#define WDT_MODE	0x18U

#define WDT_MODE_ENABLE		BIT(0)
#define WDT_TIMEOUT_SHIFT	4U
#define WDT_CFG_RESET_MASK	GENMASK(1, 0)
#define WDT_CFG_RESET_SOC	BIT(0)
#define WDT_CTRL_RELOAD		((0x0A57U << 1) | 1U)

struct suniv_wdt_config {
	uintptr_t base;
};

struct suniv_wdt_data {
	uint8_t timeout_code;
	bool timeout_installed;
	bool setup;
};

struct suniv_wdt_timeout {
	uint32_t ms;
	uint8_t code;
};

/*
 * The hardware interval selector is four bits. Codes 1..0xB select
 * 1..16 s. Code 0 is the 0.5 s shortest reset interval used by
 * sys_arch_reboot() and is intentionally not exposed as an installable
 * timeout.
 */
static const struct suniv_wdt_timeout suniv_wdt_timeouts[] = {
	{ 1000U,  0x1U },
	{ 2000U,  0x2U },
	{ 3000U,  0x3U },
	{ 4000U,  0x4U },
	{ 5000U,  0x5U },
	{ 6000U,  0x6U },
	{ 8000U,  0x7U },
	{ 10000U, 0x8U },
	{ 12000U, 0x9U },
	{ 14000U, 0xaU },
	{ 16000U, 0xbU },
};

static inline uint32_t suniv_wdt_read(const struct suniv_wdt_config *cfg,
				      uint32_t offset)
{
	return sys_read32(cfg->base + offset);
}

static inline void suniv_wdt_write(const struct suniv_wdt_config *cfg,
				   uint32_t offset, uint32_t value)
{
	sys_write32(value, cfg->base + offset);
}

static void suniv_wdt_stop_hw(const struct suniv_wdt_config *cfg)
{
	suniv_wdt_write(cfg, WDT_MODE, 0U);
	/* Leave no interrupt-mode state behind from an earlier boot stage. */
	suniv_wdt_write(cfg, WDT_IRQ_EN, 0U);
	suniv_wdt_write(cfg, WDT_IRQ_STA, 1U);
}

static int suniv_wdt_setup(const struct device *dev, uint8_t options)
{
	const struct suniv_wdt_config *cfg = dev->config;
	struct suniv_wdt_data *data = dev->data;
	uint32_t reg;

	if (!data->timeout_installed) {
		return -EINVAL;
	}
	if (data->setup) {
		return -EBUSY;
	}
	if (options != 0U) {
		return -ENOTSUP;
	}

	/* The counter cannot be paused in sleep or by a debugger. */
	suniv_wdt_stop_hw(cfg);

	reg = suniv_wdt_read(cfg, WDT_CFG);
	reg = (reg & ~WDT_CFG_RESET_MASK) | WDT_CFG_RESET_SOC;
	suniv_wdt_write(cfg, WDT_CFG, reg);

	reg = ((uint32_t)data->timeout_code << WDT_TIMEOUT_SHIFT) |
	      WDT_MODE_ENABLE;
	suniv_wdt_write(cfg, WDT_MODE, reg);
	suniv_wdt_write(cfg, WDT_CTRL, WDT_CTRL_RELOAD);

	data->setup = true;
	return 0;
}

static int suniv_wdt_disable(const struct device *dev)
{
	const struct suniv_wdt_config *cfg = dev->config;
	struct suniv_wdt_data *data = dev->data;

	if ((suniv_wdt_read(cfg, WDT_MODE) & WDT_MODE_ENABLE) == 0U) {
		return -EFAULT;
	}

	suniv_wdt_stop_hw(cfg);
	data->setup = false;
	data->timeout_installed = false;
	return 0;
}

static int suniv_wdt_install_timeout(const struct device *dev,
				     const struct wdt_timeout_cfg *timeout)
{
	struct suniv_wdt_data *data = dev->data;
	const struct suniv_wdt_timeout *selected = NULL;

	if (timeout == NULL) {
		return -EINVAL;
	}
	if (data->setup) {
		return -EBUSY;
	}
	if (data->timeout_installed) {
		return -ENOMEM;
	}
	if (timeout->window.min != 0U) {
		/* This watchdog has a timeout, not a feed window. */
		return -EINVAL;
	}
	if (timeout->window.max == 0U) {
		return -EINVAL;
	}
	if (timeout->callback != NULL) {
		return -ENOTSUP;
	}
#if defined(CONFIG_WDT_MULTISTAGE)
	if (timeout->next != NULL) {
		/* This watchdog has a single hardware stage. */
		return -ENOTSUP;
	}
#endif
	if ((timeout->flags & WDT_FLAG_RESET_MASK) != WDT_FLAG_RESET_SOC) {
		return -ENOTSUP;
	}

	/* Select the first hardware period not shorter than the requested one. */
	for (size_t i = 0; i < ARRAY_SIZE(suniv_wdt_timeouts); i++) {
		if (timeout->window.max <= suniv_wdt_timeouts[i].ms) {
			selected = &suniv_wdt_timeouts[i];
			break;
		}
	}
	if (selected == NULL) {
		return -EINVAL;
	}

	data->timeout_code = selected->code;
	data->timeout_installed = true;
	return 0;
}

static int suniv_wdt_feed(const struct device *dev, int channel_id)
{
	const struct suniv_wdt_config *cfg = dev->config;
	const struct suniv_wdt_data *data = dev->data;

	if (channel_id != 0) {
		return -EINVAL;
	}
	if (!data->setup ||
	    (suniv_wdt_read(cfg, WDT_MODE) & WDT_MODE_ENABLE) == 0U) {
		return -EINVAL;
	}

	suniv_wdt_write(cfg, WDT_CTRL, WDT_CTRL_RELOAD);
	return 0;
}

static int suniv_wdt_init(const struct device *dev)
{
	const struct suniv_wdt_config *cfg = dev->config;

	if (IS_ENABLED(CONFIG_WDT_DISABLE_AT_BOOT)) {
		suniv_wdt_stop_hw(cfg);
	}

	return 0;
}

static DEVICE_API(wdt, suniv_wdt_api) = {
	.setup = suniv_wdt_setup,
	.disable = suniv_wdt_disable,
	.install_timeout = suniv_wdt_install_timeout,
	.feed = suniv_wdt_feed,
};

#define SUNIV_WDT_INIT(inst)						\
	static const struct suniv_wdt_config suniv_wdt_cfg_##inst = {	\
		.base = DT_INST_REG_ADDR(inst),				\
	};								\
	static struct suniv_wdt_data suniv_wdt_data_##inst;		\
	DEVICE_DT_INST_DEFINE(inst, suniv_wdt_init, NULL,		\
			      &suniv_wdt_data_##inst,			\
			      &suniv_wdt_cfg_##inst, POST_KERNEL,	\
			      CONFIG_WDT_SUNIV_INIT_PRIORITY,		\
			      &suniv_wdt_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_WDT_INIT)
