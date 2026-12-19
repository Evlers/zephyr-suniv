/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Bounded H.264 access unit splitting for the video decoder.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_AU_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_AU_H_

#include <stdbool.h>
#include <zephyr/drivers/video/suniv_ve_h264.h>

struct suniv_ve_au {
	struct suniv_ve_h264_nal sps, pps;
	struct suniv_ve_h264_nal slices[SUNIV_VE_H264_MAX_MB_ROWS];
	size_t count;
	bool idr;
};

/**
 * @brief Split one complete access unit without copying NAL data.
 *
 * @param data Compressed input including framing.
 * @param bytes Valid input length.
 * @param avcc Use four-byte big-endian lengths instead of Annex B.
 * @param[out] au Views valid for the lifetime of the input.
 *
 * @retval 0 One picture or parameter-only unit parsed.
 * @retval -EBADMSG Invalid framing or multiple pictures.
 * @retval -ENOTSUP Unsupported NAL type or multiple parameter sets.
 * @retval -E2BIG Slice count exceeds the adapter limit.
 * @retval -EINVAL Invalid arguments.
 */
int suniv_ve_split_au(const uint8_t *data, size_t bytes, bool avcc, struct suniv_ve_au *au);

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_AU_H_ */
