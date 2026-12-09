/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv PWM backlight API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DISPLAY_SUNIV_BACKLIGHT_H_
#define ZEPHYR_INCLUDE_DRIVERS_DISPLAY_SUNIV_BACKLIGHT_H_

#include <zephyr/device.h>

/**
 * @brief suniv PWM backlight API
 *
 * Backlight is board-level hardware.  The RGB display controller only
 * delegates display_set_brightness() and blanking to this device when the
 * display node references it through the "backlight" phandle.
 */
struct suniv_backlight_driver_api {
	int (*set)(const struct device *dev, uint8_t brightness);
};

/**
 * @brief Set backlight brightness
 *
 * @param dev Backlight device
 * @param brightness 0 (off) to 255 (maximum)
 *
 * @retval 0 Brightness applied
 * @retval -ENODEV Backlight device is not ready
 */
static inline int suniv_backlight_set(const struct device *dev,
				      uint8_t brightness)
{
	const struct suniv_backlight_driver_api *api =
		(const struct suniv_backlight_driver_api *)dev->api;

	if (api == NULL || api->set == NULL) {
		return -ENOTSUP;
	}

	return api->set(dev, brightness);
}

#endif /* ZEPHYR_INCLUDE_DRIVERS_DISPLAY_SUNIV_BACKLIGHT_H_ */
