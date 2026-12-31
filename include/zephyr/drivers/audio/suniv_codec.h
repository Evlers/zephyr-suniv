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
#include <zephyr/sys/util.h>

/** TX transfer or rearm failure reported through the codec error callback. */
#define SUNIV_CODEC_ERROR_TX_DMA BIT(16)

struct suniv_codec_stats {
	/** Successfully completed DMA blocks, excluding transfer failures. */
	uint32_t tx_blocks;
	uint32_t rx_blocks;
	/** Hardware underruns during transfer or on resume after a gap, excluding final drain. */
	uint32_t tx_underruns;
	uint32_t tx_overruns;
	uint32_t rx_overruns;
	uint32_t tx_errors;
	uint32_t rx_errors;
	bool tx_running;
	bool rx_running;
};

/**
 * @brief Read cumulative codec transfer counters and stream state.
 *
 * Call from thread context. The driver takes the codec mutex while copying the counters.
 *
 * @param dev Suniv audio codec device.
 * @param[out] stats Destination for the snapshot.
 *
 * @retval 0 The snapshot was copied.
 * @retval -EINVAL Either dev or stats is NULL.
 */
int suniv_codec_get_stats(const struct device *dev, struct suniv_codec_stats *stats);

#endif /* ZEPHYR_DRIVERS_AUDIO_SUNIV_CODEC_H_ */
