/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Portable baseline JPEG frame parser for the suniv VE JPEG decoder.
 *
 * Validates the frame structure and extracts the header fields needed by
 * the hardware decoder.  Standard JPEG Annex K Huffman tables are used for
 * any DC/AC table omitted from the bitstream, as is common for MJPEG.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "suniv_ve_jpeg_parse.h"

/* Standard JPEG Annex K Huffman tables: 16 length counts + symbols. */
/* dc_luma */
static const uint8_t default_dc_luma[28] = {
	0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b,
};

/* dc_chroma */
static const uint8_t default_dc_chroma[28] = {
	0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b,
};

/* ac_luma */
static const uint8_t default_ac_luma[178] = {
	0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04,
	0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12,
	0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32,
	0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
	0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a,
	0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
	0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55,
	0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
	0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85,
	0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98,
	0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2,
	0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
	0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
	0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
	0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

/* ac_chroma */
static const uint8_t default_ac_chroma[178] = {
	0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04,
	0x00, 0x01, 0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21,
	0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81,
	0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
	0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17,
	0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38,
	0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54,
	0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
	0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83,
	0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
	0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
	0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
	0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6,
	0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
	0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

static const uint8_t *const default_htable[4] = {
	default_dc_luma,
	default_dc_chroma,
	default_ac_luma,
	default_ac_chroma,
};

static const uint16_t default_htable_len[4] = {
	sizeof(default_dc_luma),
	sizeof(default_dc_chroma),
	sizeof(default_ac_luma),
	sizeof(default_ac_chroma),
};

static uint16_t jpeg_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static bool jpeg_huffman_bits_valid(const uint8_t *bits)
{
	uint32_t code = 0U;
	uint32_t total = 0U;

	for (uint32_t i = 0U; i < 16U; i++) {
		code += bits[i];
		/* JPEG reserves the all-ones code for marker padding. */
		if (code >= (1U << (i + 1U))) {
			return false;
		}
		total += bits[i];
		code <<= 1;
	}

	return total > 0U && total <= 256U;
}

static int jpeg_parse_sof0(const uint8_t *p, size_t len,
			   struct suniv_ve_jpeg_hdr *hdr)
{
	uint8_t nf;
	uint32_t index;

	if (len < 6U) {
		return -EINVAL;
	}
	nf = p[5];
	if (nf != 3U || len != (size_t)(6U + 3U * nf)) {
		return -ENOTSUP;
	}
	if (p[0] != 8U) {
		return -ENOTSUP;
	}
	hdr->height = jpeg_be16(p + 1);
	hdr->width = jpeg_be16(p + 3);
	if (hdr->width == 0U || hdr->height == 0U ||
	    hdr->width > SUNIV_VE_JPEG_MAX_DIM ||
	    hdr->height > SUNIV_VE_JPEG_MAX_DIM) {
		return -ENOTSUP;
	}

	hdr->hmax = 0U;
	hdr->vmax = 0U;
	for (uint32_t i = 0U; i < 3U; i++) {
		uint8_t comp_id = p[6U + 3U * i];
		uint8_t hv = p[7U + 3U * i];
		uint8_t h = hv >> 4;
		uint8_t v = hv & 0x0fU;
		uint8_t tq = p[8U + 3U * i];

		if (comp_id == 0U || h == 0U || v == 0U || h > 4U || v > 4U ||
		    tq > 3U) {
			return -EINVAL;
		}
		for (uint32_t j = 0U; j < i; j++) {
			if (hdr->comp_id[j] == comp_id) {
				return -EINVAL;
			}
		}
		hdr->comp_id[i] = comp_id;
		if (h > hdr->hmax) {
			hdr->hmax = h;
		}
		if (v > hdr->vmax) {
			hdr->vmax = v;
		}
		hdr->q_sel[i] = tq;
		hdr->h_samp[i] = h;
		hdr->v_samp[i] = v;
	}

	index = ((uint32_t)hdr->h_samp[0] << 20) |
		((uint32_t)hdr->v_samp[0] << 16) |
		((uint32_t)hdr->h_samp[1] << 12) |
		((uint32_t)hdr->v_samp[1] << 8) |
		((uint32_t)hdr->h_samp[2] << 4) |
		(uint32_t)hdr->v_samp[2];
	switch (index) {
	case 0x221111U:
		hdr->subsampling = SUNIV_VE_JPEG_SUB_420;
		break;
	case 0x211111U:
		hdr->subsampling = SUNIV_VE_JPEG_SUB_422;
		break;
	case 0x111111U:
		hdr->subsampling = SUNIV_VE_JPEG_SUB_444;
		break;
	case 0x121111U:
		hdr->subsampling = SUNIV_VE_JPEG_SUB_422T;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int jpeg_parse_dqt(const uint8_t *src, size_t start, size_t end,
			  struct suniv_ve_jpeg_hdr *hdr)
{
	size_t pos = start;

	while (pos < end) {
		uint8_t pq_tq = src[pos++];
		uint8_t pq = pq_tq >> 4;
		uint8_t tq = pq_tq & 0x0fU;
		uint16_t tlen;

		if (pq > 1U || tq > 3U) {
			return -ENOTSUP;
		}
		tlen = pq != 0U ? 128U : 64U;
		if (tlen > end - pos) {
			return -EINVAL;
		}
		/* A zero divisor is invalid even in a table redefined later. */
		for (size_t i = 0; i < tlen; i += 1U + pq) {
			if (src[pos + i] == 0U && (pq == 0U || src[pos + i + 1U] == 0U)) {
				return -EINVAL;
			}
		}
		hdr->qtable[tq] = src + pos;
		hdr->qtable_len[tq] = tlen;
		pos += tlen;
	}

	return 0;
}

static int jpeg_parse_dht(const uint8_t *src, size_t start, size_t end,
			  struct suniv_ve_jpeg_hdr *hdr)
{
	size_t pos = start;

	while (pos < end) {
		uint8_t tc_th;
		uint8_t tc;
		uint8_t th;
		uint16_t count = 0U;
		const uint8_t *counts;

		if (end - pos < 17U) {
			return -EINVAL;
		}
		tc_th = src[pos++];
		tc = tc_th >> 4;
		th = tc_th & 0x0fU;
		if (tc > 1U || th > 1U) {
			return -ENOTSUP;
		}
		counts = src + pos;
		pos += 16U;
		for (uint32_t i = 0U; i < 16U; i++) {
			count += counts[i];
		}
		if (count > 256U || count > end - pos ||
		    !jpeg_huffman_bits_valid(counts)) {
			return -EINVAL;
		}
		hdr->htable[(tc << 1) | th] = counts;
		hdr->htable_len[(tc << 1) | th] = (uint16_t)(16U + count);
		pos += count;
	}

	return 0;
}

static int jpeg_parse_sos(const uint8_t *src, size_t start, size_t end,
			  const struct suniv_ve_jpeg_hdr *hdr,
			  struct suniv_ve_jpeg_hdr *out)
{
	const uint8_t *p = src + start;
	size_t len = end - start;
	uint8_t ns;

	if (len < 1U) {
		return -EINVAL;
	}
	ns = p[0];
	if (ns != 3U) {
		return -ENOTSUP;
	}
	if (len != (size_t)(1U + 2U * ns + 3U)) {
		return -EINVAL;
	}
	if (p[1U + 2U * ns] != 0U || p[2U + 2U * ns] != 63U ||
	    p[3U + 2U * ns] != 0U) {
		return -ENOTSUP;
	}
	out->scan_ncomp = ns;
	for (uint32_t i = 0U; i < ns; i++) {
		uint8_t cs = p[1U + 2U * i];
		uint8_t td_ta = p[2U + 2U * i];

		if (cs != hdr->comp_id[i]) {
			return -ENOTSUP;
		}
		out->scan_dc[i] = td_ta >> 4;
		out->scan_ac[i] = td_ta & 0x0fU;
		if (out->scan_dc[i] > 1U || out->scan_ac[i] > 1U) {
			return -ENOTSUP;
		}
	}
	out->ecs_offset = end;
	return 0;
}

static bool jpeg_same_huffman(const struct suniv_ve_jpeg_hdr *hdr, uint8_t a, uint8_t b)
{
	return a == b || (hdr->htable_len[a] == hdr->htable_len[b] &&
			  memcmp(hdr->htable[a], hdr->htable[b], hdr->htable_len[a]) == 0);
}

/* Check the start only. Leave entropy decoding to the VE. A stuffed FF
 * represents data, but marker fill followed by EOI is still an empty scan.
 */
static bool jpeg_has_scan_data(const uint8_t *src, size_t pos, size_t len)
{
	if (pos >= len - 2U) {
		return false;
	}
	if (src[pos] != 0xffU) {
		return true;
	}
	while (pos < len - 2U && src[pos] == 0xffU) {
		pos++;
	}
	return pos < len - 2U && src[pos] == 0U;
}

int suniv_ve_jpeg_parse(const uint8_t *src, size_t len,
			struct suniv_ve_jpeg_hdr *hdr)
{
	size_t pos = 2U;
	bool saw_sof = false;
	bool saw_sos = false;

	if (src == NULL || hdr == NULL) {
		return -EINVAL;
	}
	memset(hdr, 0, sizeof(*hdr));

	if (len < 4U || src[0] != 0xffU || src[1] != 0xd8U) {
		return -EINVAL;
	}
	if (src[len - 2U] != 0xffU || src[len - 1U] != 0xd9U) {
		return -EINVAL;
	}

	while (pos < len && !saw_sos) {
		uint8_t marker;
		uint16_t seg_len;
		size_t seg_start;
		size_t seg_end;

		if (src[pos] != 0xffU) {
			return -EINVAL;
		}
		pos++;
		while (pos < len && src[pos] == 0xffU) {
			pos++;
		}
		if (pos >= len) {
			return -EINVAL;
		}
		marker = src[pos++];

		if (marker == 0xd8U || marker == 0x01U ||
		    (marker >= 0xd0U && marker <= 0xd7U)) {
			continue;
		}
		if (marker == 0xd9U) {
			return -EINVAL;
		}

		if (len - pos < 2U) {
			return -EINVAL;
		}
		seg_len = jpeg_be16(src + pos);
		if (seg_len < 2U || seg_len > len - pos) {
			return -EINVAL;
		}
		seg_start = pos + 2U;
		seg_end = pos + seg_len;

		switch (marker) {
		case 0xc0U: /* SOF0 baseline DCT */
			if (saw_sof) {
				return -EINVAL;
			}
			{
				int ret = jpeg_parse_sof0(src + seg_start,
							  seg_end - seg_start,
							  hdr);
				if (ret != 0) {
					return ret;
				}
			}
			saw_sof = true;
			break;
		case 0xc1U: /* extended sequential */
		case 0xc2U: /* progressive */
		case 0xc3U:
		case 0xc5U:
		case 0xc6U:
		case 0xc7U:
		case 0xc9U:
		case 0xcaU:
		case 0xcbU:
		case 0xcdU:
		case 0xceU:
		case 0xcfU:
			return -ENOTSUP;
		case 0xc4U: /* DHT */
			{
				int ret = jpeg_parse_dht(src, seg_start, seg_end,
							 hdr);
				if (ret != 0) {
					return ret;
				}
			}
			break;
		case 0xdbU: /* DQT */
			{
				int ret = jpeg_parse_dqt(src, seg_start, seg_end,
							 hdr);
				if (ret != 0) {
					return ret;
				}
			}
			break;
		case 0xddU: /* DRI */
			if (seg_len != 4U) {
				return -EINVAL;
			}
			hdr->restart_interval = jpeg_be16(src + seg_start);
			break;
		case 0xdaU: /* SOS */
			if (!saw_sof) {
				return -EINVAL;
			}
			{
				int ret = jpeg_parse_sos(src, seg_start, seg_end,
							 hdr, hdr);
				if (ret != 0) {
					return ret;
				}
			}
			saw_sos = true;
			break;
		default:
			break;
		}
		pos = seg_end;
	}

	if (!saw_sof || !saw_sos || !jpeg_has_scan_data(src, hdr->ecs_offset, len)) {
		return -EINVAL;
	}

	/* Baseline 8-bit precision implies 8-bit quantization tables; all
	 * three components must have a valid table and the chroma components
	 * share one matrix because the VE has two quantization inputs. */
	for (uint32_t i = 0U; i < 3U; i++) {
		uint8_t sel = hdr->q_sel[i];

		if (hdr->qtable[sel] == NULL) {
			return -EINVAL;
		}
		if (hdr->qtable_len[sel] != 64U) {
			return -ENOTSUP;
		}
	}
	if (hdr->q_sel[2] != hdr->q_sel[1] &&
	    memcmp(hdr->qtable[hdr->q_sel[2]], hdr->qtable[hdr->q_sel[1]],
		   64U) != 0) {
		return -ENOTSUP;
	}

	/* Fill missing Huffman tables with the standard defaults. */
	for (uint32_t i = 0U; i < 4U; i++) {
		if (hdr->htable[i] == NULL) {
			hdr->htable[i] = default_htable[i];
			hdr->htable_len[i] = default_htable_len[i];
		}
	}
	/* VE has one DC/AC pair for both chroma components. Compare the
	 * resolved tables (counts and symbols), not just their selectors.
	 */
	if (!jpeg_same_huffman(hdr, hdr->scan_dc[1], hdr->scan_dc[2]) ||
	    !jpeg_same_huffman(hdr, 2U + hdr->scan_ac[1], 2U + hdr->scan_ac[2])) {
		return -ENOTSUP;
	}

	return 0;
}
