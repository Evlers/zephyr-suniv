/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv CIR receiver statistics extension.
 */

#ifndef ZEPHYR_DRIVERS_INPUT_SUNIV_CIR_H_
#define ZEPHYR_DRIVERS_INPUT_SUNIV_CIR_H_

#include <stdint.h>
#include <zephyr/device.h>

/**
 * @brief Suniv CIR receiver counters.
 *
 * All counters wrap at 2^32. They are updated from the controller ISR and
 * the system work queue; suniv_cir_get_stats() returns a snapshot that may
 * be sampled from any thread context.
 */
struct suniv_cir_stats {
	/** Raw FIFO bytes read from the controller. */
	uint32_t raw_bytes;
	/** Packet-end interrupts (RPE) observed. */
	uint32_t packets;
	/** Valid NEC/NECX/NEC32 data frames decoded. */
	uint32_t frames;
	/** Valid NEC repeat frames decoded. */
	uint32_t repeats;
	/** Malformed or truncated frames rejected by the decoder. */
	uint32_t errors;
	/** RX FIFO overrun interrupts (ROI) observed. */
	uint32_t overflows;
	/** Queue entries dropped because the driver queue was full. */
	uint32_t drops;
	/** Most recently decoded scancode (rc-core encoding). */
	uint32_t last_scancode;
};

/**
 * @brief Read CIR receiver statistics.
 *
 * Counters are maintained only when @kconfig{CONFIG_CIR_SUNIV_STATS} is
 * enabled.
 *
 * @param dev CIR device obtained from devicetree.
 * @param[out] stats Destination for the current counter values.
 *
 * @retval 0 Statistics copied.
 * @retval -EINVAL @p dev or @p stats is NULL.
 * @retval -ENOTSUP Statistics support is disabled in the build.
 */
int suniv_cir_get_stats(const struct device *dev, struct suniv_cir_stats *stats);

#endif /* ZEPHYR_DRIVERS_INPUT_SUNIV_CIR_H_ */
