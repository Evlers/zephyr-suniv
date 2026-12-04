/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Board-level PWM backlight driver.
 *
 * The RGB display controller owns scanout, not the backlight rail.  This
 * device maps a 0..255 brightness level onto the PWM pulse width and is
 * referenced by the display node through its "backlight" phandle.
 */

#define DT_DRV_COMPAT allwinner_suniv_pwm_backlight

#include <zephyr/device.h>
#include <zephyr/drivers/display/suniv_backlight.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(backlight_suniv_pwm, CONFIG_DISPLAY_LOG_LEVEL);

struct suniv_backlight_config {
	struct pwm_dt_spec pwm;
};

static int suniv_backlight_apply(const struct device *dev, uint8_t brightness)
{
	const struct suniv_backlight_config *cfg = dev->config;
	uint64_t pulse;

	if (!pwm_is_ready_dt(&cfg->pwm)) {
		return -ENODEV;
	}

	pulse = ((uint64_t)cfg->pwm.period * brightness) / 255U;
	if (brightness != 0U && pulse == 0U) {
		pulse = 1U;
	}

	return pwm_set_dt(&cfg->pwm, cfg->pwm.period, pulse);
}

static const struct suniv_backlight_driver_api suniv_backlight_api = {
	.set = suniv_backlight_apply,
};

#define SUNIV_BACKLIGHT_DEFINE(inst)					\
	static const struct suniv_backlight_config suniv_backlight_cfg_##inst = { \
		.pwm = PWM_DT_SPEC_INST_GET(inst),			\
	};								\
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, NULL,			\
			      &suniv_backlight_cfg_##inst, POST_KERNEL,	\
			      CONFIG_DISPLAY_SUNIV_BACKLIGHT_INIT_PRIORITY, \
			      &suniv_backlight_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_BACKLIGHT_DEFINE)
