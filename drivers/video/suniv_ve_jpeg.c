/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv video engine JPEG decoder front end.
 *
 * The VE's JPEG decoder shares the MPEG-2 engine (VE_MODE_DEC_MPEG).  The
 * driver parses the JPEG marker segments in software (frame/scan headers,
 * quantization tables, Huffman tables, restart interval), loads the
 * quantization matrices and Huffman tables into the VE, and runs the
 * hardware variable-length decoder over the entropy-coded segment.  The
 * output is in the MB32 tile layout: NV12 (32x32 luma tiles, 32x64 luma
 * coordinate chroma tiles) for 4:2:0 input, NV16 (32x32 luma tiles, 32x32
 * chroma tiles) for 4:2:2 or 4:4:4 input, directly consumable by the suniv
 * display frontend.
 *
 * Register layout and sequencing are based on the F1C200s BSP headers, the
 * linux-sunxi VE register guide, and the mainline Linux sun4i/cedrus MPEG
 * engine definitions (VE_DEC_MPEG_* block at 0x100).
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video/suniv_ve.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "suniv_ve_jpeg_parse.h"
#include <suniv_video_cache.h>
#include "suniv_ve_priv.h"

LOG_MODULE_DECLARE(suniv_ve, LOG_LEVEL_INF);

#define VE_DECODE_TIMEOUT_MS	1000U

/*
 * MB32 tiled output uses 32x32-pixel (1024-byte) tiles and the destination
 * base must be aligned to one tile: with a 32-byte-aligned base the written
 * picture is shifted/corrupted, while 1024-byte-aligned bases decode
 * correctly.
 */
#define VE_JPEG_DST_ALIGN	1024U

static inline void suniv_ve_write(const struct suniv_ve_config *cfg,
				  uint32_t reg, uint32_t val)
{
	sys_write32(val, cfg->base + reg);
}

static inline uint32_t suniv_ve_read(const struct suniv_ve_config *cfg,
				     uint32_t reg)
{
	return sys_read32(cfg->base + reg);
}

static void jpeg_write_quant(const struct suniv_ve_config *cfg,
			     uint32_t flags, const uint8_t *table)
{
	for (uint32_t i = 0U; i < 64U; i++) {
		uint32_t reg = VE_DEC_MPEG_IQMINPUT_WEIGHT(i, table[i]) | flags;

		suniv_ve_write(cfg, VE_DEC_MPEG_IQMINPUT, reg);
	}
}

static void jpeg_write_huff_header(const struct suniv_ve_config *cfg,
				   const uint8_t *table)
{
	uint16_t start_codes[16];
	uint8_t offsets[16];
	uint32_t code = 0U;
	uint32_t count = 0U;

	for (uint32_t i = 0U; i < 16U; i++) {
		offsets[i] = (uint8_t)count;
		start_codes[i] = (uint16_t)code;
		count += table[i];
		code += table[i];
		code <<= 1;
	}
	/* Trailing zero-length code entries are marked invalid. */
	for (int i = 15; i >= 0; i--) {
		if (table[i] != 0U) {
			break;
		}
		start_codes[i] = 0xffffU;
	}

	for (uint32_t i = 0U; i < 8U; i++) {
		uint32_t word = (uint32_t)start_codes[2U * i] |
				((uint32_t)start_codes[2U * i + 1U] << 16);

		suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, word);
	}
	for (uint32_t i = 0U; i < 4U; i++) {
		uint32_t word = (uint32_t)offsets[4U * i] |
				((uint32_t)offsets[4U * i + 1U] << 8) |
				((uint32_t)offsets[4U * i + 2U] << 16) |
				((uint32_t)offsets[4U * i + 3U] << 24);

		suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, word);
	}
	for (uint32_t i = 0U; i < 4U; i++) {
		suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, 0U);
	}
}

static int jpeg_write_huffman(const struct suniv_ve_config *cfg,
			      const struct suniv_ve_jpeg_hdr *hdr)
{
	const uint8_t *tables[4];
	uint32_t n = 0U;

	for (uint32_t i = 0U; i < 2U; i++) {
		tables[n++] = hdr->htable[hdr->scan_dc[i]];
		tables[n++] = hdr->htable[2U + hdr->scan_ac[i]];
	}

	suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_OFFSET, 0U);

	for (uint32_t i = 0U; i < 4U; i++) {
		jpeg_write_huff_header(cfg, tables[i]);
	}
	for (uint32_t i = 0U; i < 192U; i++) {
		suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, 0U);
	}

	for (uint32_t i = 0U; i < 4U; i++) {
		const uint8_t *table = tables[i];
		const uint8_t *payload = table + 16U;
		uint32_t payload_len = 0U;
		uint32_t words;

		for (uint32_t k = 0U; k < 16U; k++) {
			payload_len += table[k];
		}
		if (payload_len > 256U) {
			return -ENOTSUP;
		}
		words = DIV_ROUND_UP(payload_len, 4U);

		for (uint32_t k = 0U; k < payload_len / 4U; k++) {
			uint32_t val = (uint32_t)payload[4U * k] |
				       ((uint32_t)payload[4U * k + 1U] << 8) |
				       ((uint32_t)payload[4U * k + 2U] << 16) |
				       ((uint32_t)payload[4U * k + 3U] << 24);

			suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, val);
		}
		if ((payload_len & 3U) != 0U) {
			uint32_t val = 0U;
			uint32_t base = payload_len & ~3U;

			for (uint32_t k = 0U; k < (payload_len & 3U); k++) {
				val |= (uint32_t)payload[base + k] << (8U * k);
			}
			suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, val);
		}
		for (uint32_t k = words; k < 64U; k++) {
			suniv_ve_write(cfg, VE_DEC_MPEG_SRAM_RW_DATA, 0U);
		}
	}

	return 0;
}

int suniv_ve_jpeg_decode(const struct device *dev,
			 const void *src, size_t src_len,
			 void *dst, size_t dst_len,
			 struct suniv_ve_jpeg_result *result)
{
	const struct suniv_ve_config *cfg;
	struct suniv_ve_data *data;
	struct suniv_ve_jpeg_hdr hdr;
	uint32_t stride;
	uint32_t h32;
	uint32_t chroma_rows;
	size_t luma_size;
	size_t chroma_size;
	size_t need;
	uint32_t w_blocks;
	uint32_t h_blocks;
	uint32_t reg;
	uint32_t ctrl;
	uint32_t cycles;
	uint32_t chroma_fmt;
	uintptr_t src_addr;
	uintptr_t dst_addr;
	bool out422;
	uint8_t output;
	int ret;

	if (dev == NULL || src == NULL || dst == NULL || src_len < 4U) {
		return -EINVAL;
	}
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	if (src_len > UINT32_MAX / 8U || src_len > UINTPTR_MAX - (uintptr_t)src) {
		return -EINVAL;
	}
	if (((uintptr_t)src & 0x0fU) != 0U ||
	    ((uintptr_t)dst & (VE_JPEG_DST_ALIGN - 1U)) != 0U) {
		return -EINVAL;
	}

	ret = suniv_ve_jpeg_parse(src, src_len, &hdr);
	if (ret != 0) {
		return ret;
	}
	switch (hdr.subsampling) {
	case SUNIV_VE_JPEG_SUB_420:
		chroma_fmt = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_420;
		break;
	case SUNIV_VE_JPEG_SUB_422:
		chroma_fmt = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422;
		break;
	case SUNIV_VE_JPEG_SUB_444:
		chroma_fmt = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_444;
		break;
	default:
		return -ENOTSUP;
	}

	/* This VE generation decodes 4:2:0 input to 4:2:0 and 4:2:2/4:4:4
	 * input to 4:2:2 (the 4:4:4 case is chroma-downscaled by the
	 * decoder), so the chroma plane layout follows the source
	 * subsampling. */
	out422 = hdr.subsampling != SUNIV_VE_JPEG_SUB_420;
	output = out422 ? SUNIV_VE_JPEG_OUT_NV16_TILED :
			  SUNIV_VE_JPEG_OUT_NV12_TILED;

	stride = ROUND_UP((uint32_t)hdr.width, 32U);
	h32 = ROUND_UP((uint32_t)hdr.height, 32U);
	chroma_rows = out422 ? h32 : ROUND_UP(h32, 64U) / 2U;
	luma_size = (size_t)stride * h32;
	chroma_size = (size_t)stride * chroma_rows;
	need = luma_size + chroma_size;
	if (dst_len < need) {
		return -ENOSPC;
	}

	src_addr = (uintptr_t)src;
	dst_addr = (uintptr_t)dst;
	if (need > UINTPTR_MAX - dst_addr ||
	    (src_addr < dst_addr + need && dst_addr < src_addr + src_len)) {
		return -EINVAL;
	}

	w_blocks = DIV_ROUND_UP((uint32_t)hdr.width, 8U * hdr.hmax);
	h_blocks = DIV_ROUND_UP((uint32_t)hdr.height, 8U * hdr.vmax);
	if (w_blocks == 0U || h_blocks == 0U ||
	    w_blocks > 0x7ffU || h_blocks > 0x7ffU) {
		return -EINVAL;
	}

	cfg = dev->config;
	data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->faulted) {
		ret = -ENODEV;
		goto out;
	}

	/* Complete both cache cleans before programming the engine. A
	 * cache failure affects every frame, not just this bitstream.
	 */
	if (IS_ENABLED(CONFIG_DCACHE) &&
	    (suniv_video_clean(dst, need) != 0 ||
	     sys_cache_data_flush_range((void *)src, src_len) != 0)) {
		ret = -EFAULT;
		goto out;
	}

	/* Write the stream end address before touching any other engine
	 * register.  If VLD_END_ADDR still holds the previous picture's value
	 * when the new picture is configured, the VLD side can keep stale
	 * state and the decode terminates early (seen on a 4:4:4 picture after
	 * a 4:2:2 picture at some buffer addresses). */
	suniv_ve_write(cfg, VE_DEC_MPEG_VLD_END_ADDR,
		       (uint32_t)(src_addr + src_len));

	/* MPEG/JPEG decoder engine, 2 MiB write window, 128-bit DDR bus. */
	reg = VE_MODE_REC_WR_MODE_2MB | VE_MODE_DDR_MODE_BW_128 |
	      VE_MODE_DEC_MPEG;
	suniv_ve_write(cfg, VE_MODE_REG, reg);

	/* MB32 tiled semi-planar output.  The chroma tile geometry follows
	 * the decoded chroma format (32x64 luma coordinates for NV12,
	 * 32x32 for NV16). */
	suniv_ve_write(cfg, VE_PRIMARY_OUT_FMT,
		       VE_PRIMARY_OUT_FMT_TILED_32_NV12);
	suniv_ve_write(cfg, VE_CHROMA_BUF_LEN,
		       VE_SECONDARY_OUT_FMT_TILED_32_NV12);

	/* Select the JPEG sub-engine and program the header parameters. */
	suniv_ve_write(cfg, VE_DEC_MPEG_TRIGGER,
		       VE_DEC_MPEG_TRIGGER_JPEG | chroma_fmt);
	suniv_ve_write(cfg, VE_DEC_MPEG_JPEG_RES_INT, hdr.restart_interval);
	suniv_ve_write(cfg, VE_DEC_MPEG_JPEG_SIZE,
		       VE_DEC_MPEG_JPEG_SIZE_WIDTH(w_blocks) |
			       VE_DEC_MPEG_JPEG_SIZE_HEIGHT(h_blocks));

	/* Intra matrix from component 0, non-intra from component 1. */
	jpeg_write_quant(cfg, VE_DEC_MPEG_IQMINPUT_FLAG_INTRA,
			 hdr.qtable[hdr.q_sel[0]]);
	jpeg_write_quant(cfg, VE_DEC_MPEG_IQMINPUT_FLAG_NON_INTRA,
			 hdr.qtable[hdr.q_sel[1]]);

	ret = jpeg_write_huffman(cfg, &hdr);
	if (ret != 0) {
		goto out;
	}

	/* Destination planes and no rotation/scaling. */
	suniv_ve_write(cfg, VE_DEC_MPEG_ROT_LUMA, (uint32_t)dst_addr);
	suniv_ve_write(cfg, VE_DEC_MPEG_ROT_CHROMA,
		       (uint32_t)(dst_addr + luma_size));
	suniv_ve_write(cfg, VE_DEC_MPEG_SD_ROT_DBLK_CTL, 0U);

	/* The engine reads the bitstream through the memory bus. */
	suniv_ve_write(cfg, VE_DEC_MPEG_VLD_OFFSET,
		       (uint32_t)(8U * hdr.ecs_offset));
	suniv_ve_write(cfg, VE_DEC_MPEG_VLD_LEN, (uint32_t)(8U * src_len));
	reg = VE_DEC_MPEG_VLD_ADDR_BASE(src_addr) |
	      VE_DEC_MPEG_VLD_ADDR_VALID_PIC_DATA |
	      VE_DEC_MPEG_VLD_ADDR_LAST_PIC_DATA |
	      VE_DEC_MPEG_VLD_ADDR_FIRST_PIC_DATA;
	suniv_ve_write(cfg, VE_DEC_MPEG_VLD_ADDR, reg);

	/* Clear any stale status, arm the completion interrupt. */
	suniv_ve_write(cfg, VE_DEC_MPEG_STATUS,
		       VE_DEC_MPEG_STATUS_CHECK_MASK);
	data->irq_status = 0U;
	k_sem_reset(&data->irq_sem);

	/* JPEG_FORCE_420 (4:2:2/4:4:4 input downscaled to 4:2:0 output) is a
	 * newer-SoC feature; on this VE generation non-4:2:0 input produces
	 * 4:2:2 output, reported as SUNIV_VE_JPEG_OUT_NV16_TILED. */
	ctrl = VE_DEC_MPEG_CTRL_IRQ_MASK;
	suniv_ve_write(cfg, VE_DEC_MPEG_CTRL, ctrl);

	cycles = k_cycle_get_32();
	suniv_ve_write(cfg, VE_DEC_MPEG_TRIGGER,
		       VE_DEC_MPEG_TRIGGER_HW_JPEG_VLD |
			       VE_DEC_MPEG_TRIGGER_JPEG | chroma_fmt);

	ret = k_sem_take(&data->irq_sem, K_MSEC(VE_DECODE_TIMEOUT_MS));
	cycles = k_cycle_get_32() - cycles;
	if (ret != 0) {
		LOG_ERR("VE JPEG decode timeout");
		ret = -ETIMEDOUT;
	} else if ((data->irq_status & VE_DEC_MPEG_STATUS_CHECK_ERROR) != 0U ||
		   (data->irq_status & VE_DEC_MPEG_STATUS_SUCCESS) == 0U) {
		LOG_ERR("VE JPEG decode error, status=0x%08x", data->irq_status);
		ret = -EIO;
	}

	if (ret != 0) {
		ctrl = suniv_ve_read(cfg, VE_DEC_MPEG_CTRL);
		suniv_ve_write(cfg, VE_DEC_MPEG_CTRL,
			       ctrl & ~VE_DEC_MPEG_CTRL_IRQ_MASK);
		suniv_ve_write(cfg, VE_DEC_MPEG_STATUS, VE_DEC_MPEG_STATUS_CHECK_MASK);
		if (suniv_ve_reset_hw(dev) != 0) {
			/* Distinguish a latched engine fault from a bad frame. */
			ret = -ENODEV;
		}
		goto out;
	}

	if (IS_ENABLED(CONFIG_DCACHE) &&
	    suniv_video_acquire(dst, need) != 0) {
		ret = -EFAULT;
		goto out;
	}

	if (result != NULL) {
		uint32_t hz = sys_clock_hw_cycles_per_sec();

		result->width = hdr.width;
		result->height = hdr.height;
		result->subsampling = hdr.subsampling;
		result->output = output;
		result->stride = stride;
		result->luma_size = (uint32_t)luma_size;
		result->chroma_size = (uint32_t)chroma_size;
		result->decode_us = hz != 0U ?
			(uint32_t)((uint64_t)cycles * 1000000ULL / hz) : 0U;
	}
	ret = 0;

out:
	k_mutex_unlock(&data->lock);
	return ret;
}
