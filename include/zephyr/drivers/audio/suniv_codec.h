/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv audio codec driver-specific diagnostics.  The standard Zephyr audio
 * codec API has no counters, so acceptance tests use this read-only view.
 */

#ifndef ZEPHYR_DRIVERS_AUDIO_SUNIV_CODEC_H_
#define ZEPHYR_DRIVERS_AUDIO_SUNIV_CODEC_H_

#include <stdint.h>
#include <zephyr/device.h>

struct suniv_codec_stats {
	uint32_t tx_blocks;
	uint32_t rx_blocks;
	uint32_t tx_underruns;
	uint32_t tx_overruns;
	uint32_t rx_overruns;
	uint32_t tx_errors;
	uint32_t rx_errors;
	bool tx_running;
	bool rx_running;
};

int suniv_codec_get_stats(const struct device *dev, struct suniv_codec_stats *stats);

#endif /* ZEPHYR_DRIVERS_AUDIO_SUNIV_CODEC_H_ */
