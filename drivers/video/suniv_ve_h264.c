/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv VE H.264 register programming and synchronous picture submission.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/sys/sys_io.h>

#include <suniv_video_cache.h>
#include "suniv_ve_priv.h"
#include "suniv_ve_h264_priv.h"

#define AVC_LINE_MODE		0x050U
#define AVC_DBLK_ADDR		0x054U
#define AVC_INTRA_ADDR		0x058U
#define AVC_EXTERNAL_LINES	((2U << 2) | 2U)
#define AVC_SPS			0x200U
#define AVC_PPS			0x204U
#define AVC_SLICE		0x208U
#define AVC_SLICE_EXT		0x20cU
#define AVC_WEIGHT		0x210U
#define AVC_QP			0x21cU
#define AVC_TRIGGER		0x224U
#define AVC_MB_COUNT		0x22cU
#define AVC_VLD_BASE		0x230U
#define AVC_VLD_OFFSET		0x234U
#define AVC_VLD_LENGTH		0x238U
#define AVC_VLD_END		0x23cU
#define AVC_ROTATION		0x240U
#define AVC_DESTINATION		0x24cU
#define AVC_PICTURE_INFO	0x250U
#define AVC_NEIGHBORS		0x254U
#define AVC_ERROR_CASE		0x2b8U
#define AVC_SRAM_ADDR		0x2e0U
#define AVC_SRAM_DATA		0x2e4U
#define AVC_SRAM_FRAMES		0x400U
#define AVC_SRAM_LIST0		0x640U
#define AVC_SRAM_LIST1		0x664U
#define AVC_VLD_BUSY		BIT(8)
#define AVC_CMD_INIT		7U
#define AVC_CMD_SKIP		3U
#define AVC_CMD_DECODE		8U
#define AVC_FRAME_ENTRIES	18U
#define AVC_TIMEOUT_MS		1000U

enum output_mode {
	AVC_IMMEDIATE = 1,
	AVC_ORDERED,
};

BUILD_ASSERT(AVC_MAX_SLOTS <= AVC_FRAME_ENTRIES);
BUILD_ASSERT(sizeof(struct suniv_ve_h264) <= AVC_CONTEXT_BYTES);

static bool overlaps(const void *p, size_t size, const void *arena, size_t bytes)
{
	uintptr_t addr = (uintptr_t)p;
	uintptr_t base = (uintptr_t)arena;

	return !p || size > UINTPTR_MAX - addr ||
		(addr < base + bytes && base < addr + size);
}

int suniv_ve_h264_init(const struct device *dev, const struct suniv_ve_h264_config *config,
		       void *workspace, size_t bytes, struct suniv_ve_h264 **session)
{
	struct suniv_ve_h264 *ctx = workspace;
	struct avc_params p;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	if (!dev || !workspace || !IS_ALIGNED(workspace, SUNIV_VE_H264_ALIGNMENT) ||
	    (uintptr_t)workspace < CONFIG_SRAM_BASE_ADDRESS ||
	    bytes > KB(CONFIG_SRAM_SIZE) ||
	    (uintptr_t)workspace - CONFIG_SRAM_BASE_ADDRESS > KB(CONFIG_SRAM_SIZE) - bytes ||
	    overlaps(session, sizeof(*session), workspace, bytes) ||
	    overlaps(config, sizeof(*config), workspace, bytes) ||
	    overlaps(config->sps.data, config->sps.size, workspace, bytes) ||
	    overlaps(config->pps.data, config->pps.size, workspace, bytes)) {
		return -EINVAL;
	}
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	ret = suniv_avc_parse_config(config, &p);
	if (ret) {
		return ret;
	}
	if (bytes < p.info.workspace_bytes) {
		return -ENOSPC;
	}
	/* Only the context and input are CPU-written during decoding. Clean
	 * old dirty lines from the entire DMA pool once before handing it over.
	 */
	memset(workspace, 0, p.info.workspace_bytes);
	if (IS_ENABLED(CONFIG_DCACHE) &&
	    suniv_video_clean(workspace, p.info.workspace_bytes)) {
		return -EIO;
	}
	ctx->dev = dev;
	ctx->params = p;
	ctx->capacity = config->max_slice_bytes;
	ctx->input = (uint8_t *)workspace + AVC_CONTEXT_BYTES;
	ctx->picture = ctx->input + p.input_bytes;
	ctx->neighbor = ctx->picture + p.pic_bytes;
	ctx->slots = ctx->neighbor + AVC_NEIGHBOR_BYTES + 2 * p.line_bytes;
	*session = ctx;
	return 0;
}

static void write_slots(uintptr_t base, const struct suniv_ve_h264 *ctx,
			const struct avc_slice *s, uint8_t dst)
{
	const struct avc_params *p = &ctx->params;

	sys_write32(AVC_SRAM_FRAMES, base + AVC_SRAM_ADDR);
	/* Overwrite the complete hardware table on every context switch.
	 * Even unused entries must not retain another session's DMA pointers.
	 */
	for (unsigned int i = 0; i < AVC_FRAME_ENTRIES; i++) {
		unsigned int index = i < p->slot_count ? i : dst;
		uintptr_t y = (uintptr_t)ctx->slots + index * p->slot_bytes;
		uintptr_t uv = y + p->y_bytes;
		uintptr_t mv = uv + p->uv_bytes;
		uint16_t top = index == dst ? s->top : ctx->dpb.top[index];
		uint16_t bottom = index == dst ? s->bottom : ctx->dpb.bottom[index];

		sys_write32(top, base + AVC_SRAM_DATA);
		sys_write32(bottom, base + AVC_SRAM_DATA);
		sys_write32(0, base + AVC_SRAM_DATA);
		sys_write32(y, base + AVC_SRAM_DATA);
		sys_write32(uv, base + AVC_SRAM_DATA);
		sys_write32(mv, base + AVC_SRAM_DATA);
		sys_write32(mv + p->field_bytes, base + AVC_SRAM_DATA);
		sys_write32(0, base + AVC_SRAM_DATA);
	}
	sys_write32(dst, base + AVC_DESTINATION);
}

static void write_list(uintptr_t base, uint32_t offset, const uint8_t *list, uint8_t active)
{
	/* Byte-packed indices. Bit zero selects the bottom field. */
	sys_write32(offset, base + AVC_SRAM_ADDR);
	for (unsigned int i = 0; i < AVC_MAX_LIST; i += 4) {
		uint32_t word = 0;

		for (unsigned int j = 0; j < 4 && i + j < active; j++) {
			word |= (uint32_t)list[i + j] << (8 * j + 1);
		}
		sys_write32(word, base + AVC_SRAM_DATA);
	}
}

static void write_weights(uintptr_t base, const struct avc_slice *s)
{
	sys_write32((s->chroma_denom << 4) | s->luma_denom, base + AVC_WEIGHT);
	for (unsigned int l = 0; l < (s->type == 1 ? 2 : 1); l++) {
		uint32_t offset = l * 3 * AVC_MAX_LIST * sizeof(uint32_t);
		unsigned int n = l ? s->active1 : s->active;

		sys_write32(offset, base + AVC_SRAM_ADDR);
		for (unsigned int i = 0; i < n; i++) {
			sys_write32(s->weights[l].luma[i], base + AVC_SRAM_DATA);
		}
		sys_write32(offset + AVC_MAX_LIST * sizeof(uint32_t), base + AVC_SRAM_ADDR);
		for (unsigned int i = 0; i < 2 * n; i++) {
			sys_write32(s->weights[l].chroma[i], base + AVC_SRAM_DATA);
		}
	}
}

static void write_slice(uintptr_t base, const struct avc_params *p, const struct avc_slice *s)
{
	uint32_t x = s->first_mb % p->mb_width;
	uint32_t y = s->first_mb / p->mb_width;
	uint32_t refs = s->active ? s->active - 1U : 0U;
	uint32_t refs1 = s->active1 ? s->active1 - 1U : 0U;

	if ((s->type == 0 && p->weighted) || (s->type == 1 && p->bipred == 1)) {
		write_weights(base, s);
	}
	write_list(base, AVC_SRAM_LIST0, s->list, s->active);
	write_list(base, AVC_SRAM_LIST1, s->list1, s->active1);
	sys_write32(BIT(19) | BIT(18) | (p->direct8 << 16) |
		    ((p->mb_width - 1U) << 8) | (p->mb_height - 1U), base + AVC_SPS);
	sys_write32((p->cabac << 15) | (refs << 10) | (refs1 << 5) |
		    (p->weighted << 4) | (p->bipred << 2) | (p->constrained << 1) |
		    p->transform8, base + AVC_PPS);
	sys_write32((x << 24) | (y << 16) | (s->reference << 12) | (s->type << 8) |
		    (s->first_mb ? 0U : BIT(5)) | (s->spatial << 2) | s->cabac_init, base + AVC_SLICE);
	sys_write32((refs << 24) | (refs1 << 16) | BIT(12) | (s->filter << 8) |
		    ((s->alpha & 15U) << 4) | (s->beta & 15U), base + AVC_SLICE_EXT);
	sys_write32(BIT(24) | ((p->cr_qp & 63U) << 16) |
		    ((p->cb_qp & 63U) << 8) | s->qp, base + AVC_QP);
}

static int vld_command(uintptr_t base, uint32_t cmd)
{
	uint32_t start = k_cycle_get_32();

	sys_write32(cmd, base + AVC_TRIGGER);
	while (sys_read32(base + VE_AVC_STATUS) & AVC_VLD_BUSY) {
		if (k_cycle_get_32() - start > k_us_to_cyc_ceil32(2000)) {
			return -ETIMEDOUT;
		}
	}
	return (sys_read32(base + VE_AVC_STATUS) & (VE_AVC_STARVED | VE_AVC_ERROR)) ?
		-EIO : 0;
}

static int decode_slice(struct suniv_ve_h264 *ctx, const struct suniv_ve_h264_nal *nal,
			const struct avc_slice *s, uint32_t expected_mb, uint32_t started_ms)
{
	const struct suniv_ve_config *cfg = ctx->dev->config;
	struct suniv_ve_data *data = ctx->dev->data;
	uintptr_t base = cfg->base;
	uintptr_t addr = (uintptr_t)ctx->input;
	uint32_t skip = s->header_bits;
	uint32_t elapsed;
	int ret;

	memcpy(ctx->input, nal->data, nal->size);
	memset(ctx->input + nal->size, 0, 128);
	if (IS_ENABLED(CONFIG_DCACHE) &&
	    sys_cache_data_flush_range(ctx->input, ROUND_UP(nal->size + 128, 32))) {
		return -EIO;
	}

	sys_write32(0, base + VE_AVC_CTRL);
	sys_write32(VE_AVC_IRQ_MASK, base + VE_AVC_STATUS);
	/* Unlike the W1C interrupt flags, error details survive CCU reset
	 * and are cleared by writing zero before the next slice.
	 */
	sys_write32(0, base + AVC_ERROR_CASE);
	sys_write32(nal->size * 8, base + AVC_VLD_LENGTH);
	sys_write32(0, base + AVC_VLD_OFFSET);
	sys_write32(addr + nal->size, base + AVC_VLD_END);
	sys_write32(GENMASK(30, 28) | (addr & GENMASK(27, 4)) | (addr >> 28),
		    base + AVC_VLD_BASE);
	/* Starting VLD at a nonzero offset loses emulation prevention state.
	 * Consume RBSP header bits through the hardware shifter instead.
	 */
	ret = vld_command(base, AVC_CMD_INIT);
	while (!ret && skip) {
		uint32_t n = MIN(skip, 32U);

		ret = vld_command(base, AVC_CMD_SKIP | (n << 8));
		skip -= n;
	}
	if (ret) {
		return ret;
	}
	/* Bound the whole picture, including streams with many short slices. */
	elapsed = k_uptime_get_32() - started_ms;
	if (elapsed >= AVC_TIMEOUT_MS) {
		return -ETIMEDOUT;
	}
	write_slice(base, &ctx->params, s);
	data->irq_status = 0;
	k_sem_reset(&data->irq_sem);
	sys_write32(VE_AVC_IRQ_MASK, base + VE_AVC_CTRL);
	sys_write32(AVC_CMD_DECODE, base + AVC_TRIGGER);
	if (k_sem_take(&data->irq_sem, K_MSEC(AVC_TIMEOUT_MS - elapsed))) {
		return -ETIMEDOUT;
	}
	if (data->irq_status != VE_AVC_DONE || sys_read32(base + AVC_ERROR_CASE)) {
		return -EIO;
	}
	return sys_read32(base + AVC_MB_COUNT) == expected_mb ? 0 : -EBADMSG;
}

static bool same_picture(const struct avc_slice *a, const struct avc_slice *b)
{
	return a->frame_num == b->frame_num && a->top == b->top && a->bottom == b->bottom &&
		a->idr == b->idr && a->idr_id == b->idr_id && a->reference == b->reference &&
		!memcmp(&a->marking, &b->marking, sizeof(a->marking));
}

static int run_picture(struct suniv_ve_h264 *ctx, const struct suniv_ve_h264_nal *slices,
		       size_t count, struct suniv_ve_h264_frame *frame)
{
	const struct suniv_ve_config *cfg = ctx->dev->config;
	const struct avc_params *p = &ctx->params;
	struct avc_slice *current = &ctx->slices[0];
	uintptr_t base = cfg->base;
	uint8_t slot = suniv_avc_free_slot(&ctx->dpb);
	uint8_t first_type;
	uint8_t *y;
	uint32_t start;
	uint32_t started_ms = k_uptime_get_32();
	int ret;

	if (slot >= p->slot_count) {
		return -EBADMSG;
	}
	y = ctx->slots + slot * p->slot_bytes;
	ret = suniv_avc_parse_slice(ctx, slices, current);
	if (ret || current->first_mb) {
		return ret ? ret : -EBADMSG;
	}
	first_type = current->type;
	start = k_cycle_get_32();
	sys_write32(VE_MODE_REC_WR_MODE_2MB | VE_MODE_DDR_MODE_BW_128 | VE_MODE_DEC_H264,
		    base + VE_MODE_REG);
	sys_write32(VE_PRIMARY_OUT_FMT_TILED_32_NV12, base + VE_PRIMARY_OUT_FMT);
	sys_write32(VE_SECONDARY_OUT_FMT_TILED_32_NV12, base + VE_CHROMA_BUF_LEN);
	sys_write32(0, base + AVC_ROTATION);
	/* Suniv VE 0x1663 loses line history in internal mode, starting
	 * at luma row 12. Both stores must be in DDR before the first slice.
	 */
	sys_write32((uintptr_t)ctx->neighbor + AVC_NEIGHBOR_BYTES, base + AVC_DBLK_ADDR);
	sys_write32((uintptr_t)ctx->neighbor + AVC_NEIGHBOR_BYTES + p->line_bytes,
		    base + AVC_INTRA_ADDR);
	sys_write32(AVC_EXTERNAL_LINES, base + AVC_LINE_MODE);
	/* The counter accumulates across slices and pictures, even after reset. */
	sys_write32(0, base + AVC_MB_COUNT);
	sys_write32((uintptr_t)ctx->picture, base + AVC_PICTURE_INFO);
	sys_write32((uintptr_t)ctx->neighbor, base + AVC_NEIGHBORS);
	write_slots(base, ctx, current, slot);
	for (size_t i = 0; i < count; i++) {
		struct avc_slice *next = &ctx->slices[(i + 1) & 1U];
		uint32_t end = p->mb_width * p->mb_height;

		if (i + 1 < count) {
			ret = suniv_avc_parse_slice(ctx, &slices[i + 1], next);
			if (ret || !same_picture(current, next) ||
			    next->first_mb <= current->first_mb) {
				ret = ret ? ret : -EBADMSG;
				goto recover;
			}
			end = next->first_mb;
		}
		ret = decode_slice(ctx, &slices[i], current, end, started_ms);
		if (ret) {
			goto recover;
		}
		if (i + 1 < count) {
			current = next;
		}
	}
	/* Leave no external line stores selected for the shared JPEG engine. */
	sys_write32(0, base + AVC_LINE_MODE);
	if (IS_ENABLED(CONFIG_DCACHE) &&
	    suniv_video_acquire(y, p->y_bytes + p->uv_bytes)) {
		return -EIO;
	}
	ret = suniv_avc_commit(ctx, current, slot);
	if (ret) {
		return ret;
	}
	*frame = (struct suniv_ve_h264_frame){
		.y = y,
		.uv = y + p->y_bytes,
		.decode_us = k_cyc_to_us_floor32(k_cycle_get_32() - start),
		.decode_index = ctx->next_decode_index,
		.frame_num = current->frame_num,
		.idr = current->idr,
		.slice_type = first_type,
		.poc = current->poc,
	};
	return ctx->mode == AVC_ORDERED ? suniv_avc_output(ctx, current, slot, frame) : 0;

recover:
	sys_write32(0, base + VE_AVC_CTRL);
	sys_write32(VE_AVC_IRQ_MASK, base + VE_AVC_STATUS);
	return suniv_ve_reset_hw(ctx->dev) ? -ENODEV : ret;
}

static int decode(struct suniv_ve_h264 *session, const struct suniv_ve_h264_nal *slices,
		  size_t count, struct suniv_ve_h264_frame *frame, uint8_t mode)
{
	struct suniv_ve_data *data;
	size_t bytes;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	if (!session || (session->mode && session->mode != mode) ||
	    count > session->params.mb_width * session->params.mb_height) {
		return -EINVAL;
	}
	bytes = session->params.info.workspace_bytes;
	if (overlaps(frame, sizeof(*frame), session, bytes)) {
		return -EINVAL;
	}
	if (mode == AVC_ORDERED && session->params.output_buffers &&
	    session->held_count >= session->params.output_buffers) {
		return -EAGAIN;
	}
	if (!count && !slices && mode == AVC_ORDERED) {
		return suniv_avc_output(session, NULL, 0, frame);
	}
	if (!count || overlaps(slices, count * sizeof(*slices), session, bytes)) {
		return -EINVAL;
	}
	for (size_t i = 0; i < count; i++) {
		if (overlaps(slices[i].data, slices[i].size, session, bytes)) {
			return -EINVAL;
		}
	}
	data = session->dev->data;
	k_mutex_lock(&data->lock, K_FOREVER);
	session->mode = mode;
	ret = data->faulted ? -ENODEV : run_picture(session, slices, count, frame);
	if (ret) {
		/* Discard reference and reorder state, preserving application leases. */
		uint32_t retained = session->dpb.retained;

		memset(&session->dpb, 0, sizeof(session->dpb));
		session->dpb.retained = retained;
		memset(&session->output, 0, sizeof(session->output));
	} else {
		session->next_decode_index++;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

int suniv_ve_h264_decode(struct suniv_ve_h264 *session,
			 const struct suniv_ve_h264_nal *slices, size_t count,
			 struct suniv_ve_h264_frame *frame)
{
	return decode(session, slices, count, frame, AVC_IMMEDIATE);
}

int suniv_ve_h264_decode_ordered(struct suniv_ve_h264 *session,
				 const struct suniv_ve_h264_nal *slices, size_t count,
				 struct suniv_ve_h264_frame *frame)
{
	return decode(session, slices, count, frame, AVC_ORDERED);
}
