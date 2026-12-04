/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv display driver-specific diagnostics for acceptance tests.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_
#define ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>

struct suniv_display_stats {
	uint32_t frame_count;
	uint32_t swap_count;
	uint32_t vsync_count;
	uint32_t vsync_timeouts;
	uint32_t debe_load_timeouts;
	uint32_t frame_drops;
	uint32_t dma_copy_count;
	uint32_t dma_fallback_count;
	uint8_t front;
	uint8_t back;
	uint8_t brightness;
	bool blanked;
};

int suniv_display_get_stats(const struct device *dev, struct suniv_display_stats *stats);

#endif /* ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_ */
