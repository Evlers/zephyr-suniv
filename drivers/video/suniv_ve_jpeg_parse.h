/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal portable JPEG header parser shared by the suniv VE driver and its
 * host tests.  This file uses only standard C headers.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_JPEG_PARSE_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_JPEG_PARSE_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/video/suniv_ve_mjpeg.h>

struct suniv_ve_jpeg_hdr {
	uint16_t width;
	uint16_t height;
	uint8_t hmax;
	uint8_t vmax;
	uint8_t subsampling;	/* enum suniv_ve_jpeg_subsampling */
	uint16_t restart_interval;
	size_t ecs_offset;
	uint8_t comp_id[3];
	const uint8_t *qtable[4];
	uint16_t qtable_len[4];
	/* DC0, DC1, AC0, AC1: 16 length counts followed by symbols. */
	const uint8_t *htable[4];
	uint16_t htable_len[4];
	uint8_t scan_ncomp;
	uint8_t scan_dc[3];
	uint8_t scan_ac[3];
	uint8_t q_sel[3];
	uint8_t h_samp[3];
	uint8_t v_samp[3];
};

/**
 * @brief Parse and validate the header of one baseline JPEG frame.
 *
 * The frame must start with SOI, end with EOI and contain baseline SOF0,
 * quantization tables, an interleaved 3-component SOS and optional DHT.
 * Missing Huffman tables are replaced by the standard Annex K tables.
 *
 * @retval 0 Success.
 * @retval -EINVAL Malformed frame or invalid argument.
 * @retval -ENOTSUP Unsupported JPEG feature or subsampling.
 */
int suniv_ve_jpeg_parse(const uint8_t *src, size_t len,
			struct suniv_ve_jpeg_hdr *hdr);

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_JPEG_PARSE_H_ */
