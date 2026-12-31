/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Private H.264 stream descriptors and reference management.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H264_PRIV_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H264_PRIV_H_

#include <stdbool.h>
#include <zephyr/drivers/video/suniv_ve_h264.h>

#define AVC_MAX_REFS 16U
#define AVC_MAX_SLOTS (AVC_MAX_REFS + 2U)
#define AVC_MAX_LIST 32U
#define AVC_MAX_MMCO 32U
#define AVC_CONTEXT_BYTES 4096U
#define AVC_NEIGHBOR_BYTES 32768U

struct avc_params {
	struct suniv_ve_h264_info info;
	uint32_t pic_bytes, line_bytes, input_bytes;
	uint32_t y_bytes, uv_bytes, field_bytes, slot_bytes;
	uint16_t mb_width, mb_height;
	uint8_t profile, sps_id, pps_id, frame_bits, poc_bits;
	uint8_t poc_type, cycle_len;
	bool zero_delta, bottom_present;
	uint8_t slot_count, output_buffers;
	int16_t offsets[255];
	int16_t non_ref_offset, bottom_offset;
	int32_t cycle_sum;
	uint8_t refs, refs1, bipred, init_qp, max_buffering;
	int8_t cb_qp, cr_qp;
	bool direct8, cabac, weighted, deblock, constrained, transform8;
};

struct avc_weights {
	uint32_t luma[AVC_MAX_LIST], chroma[AVC_MAX_LIST * 2];
};

struct avc_mmco {
	uint16_t target;
	uint8_t op, index;
};

struct avc_marking {
	bool discard_prior, idr_long, adaptive;
	uint8_t count;
	struct avc_mmco ops[AVC_MAX_MMCO];
};

struct avc_slice {
	uint32_t header_bits;
	int32_t poc, top, bottom;
	uint32_t absolute_frame;
	uint16_t first_mb, frame_num, idr_id;
	uint8_t type, qp, cabac_init, filter, active, active1;
	int8_t alpha, beta;
	bool idr, reference, spatial;
	uint8_t list[AVC_MAX_LIST], list1[AVC_MAX_LIST];
	uint8_t luma_denom, chroma_denom;
	struct avc_weights weights[2];
	struct avc_marking marking;
};

struct avc_dpb {
	uint16_t frame_num[AVC_MAX_SLOTS];
	int32_t poc[AVC_MAX_SLOTS];
	int32_t top[AVC_MAX_SLOTS], bottom[AVC_MAX_SLOTS];
	uint32_t prev_absolute;
	/* Zero for short-term pictures, LongTermFrameIdx + 1 otherwise. */
	uint8_t long_id[AVC_MAX_SLOTS];
	uint8_t order[AVC_MAX_REFS];
	uint8_t used, long_limit;
	uint16_t prev_frame;
	int32_t prev_poc;
	uint32_t queued;
	uint32_t retained;
};

struct avc_output {
	uint8_t order[AVC_MAX_REFS + 1U];
	uint8_t count, boundary;
	bool emitted;
	int32_t last_poc;
};

struct suniv_ve_h264 {
	const struct device *dev;
	struct avc_params params;
	struct avc_dpb dpb;
	struct avc_output output;
	struct suniv_ve_h264_frame frames[AVC_MAX_SLOTS];
	uint8_t held_count;
	uint32_t next_decode_index;
	uint8_t mode;
	struct avc_slice slices[2];
	size_t capacity;
	uint8_t *input, *picture, *neighbor, *slots;
};

/**
 * @brief Validate parameter sets and derive bounded DMA allocations.
 *
 * @param config Parameter sets and input bound.
 * @param[out] p Parsed stream configuration.
 *
 * @return Status as for suniv_ve_h264_probe().
 */
int suniv_avc_parse_config(const struct suniv_ve_h264_config *config, struct avc_params *p);

/**
 * @brief Parse a slice header and map its prediction references to SRAM slots.
 *
 * @param ctx Active decoder with the preceding picture's reference state.
 * @param nal Raw VCL NAL including the header byte.
 * @param[out] slice Validated parameters on success.
 *
 * @retval 0 Ready for hardware decoding.
 * @retval -EINVAL Invalid input pointer.
 * @retval -EMSGSIZE Input exceeds session capacity.
 * @retval -ENODATA Missing or discontinuous references.
 * @retval -EOVERFLOW Frame or picture order counter exceeds its range.
 * @retval -EBADMSG Invalid syntax.
 * @retval -ENOTSUP Unsupported syntax.
 */
int suniv_avc_parse_slice(const struct suniv_ve_h264 *ctx, const struct suniv_ve_h264_nal *nal,
			  struct avc_slice *slice);

/**
 * @brief Choose a destination outside the reference and presentation queues.
 *
 * @param dpb Current reference state.
 *
 * @return Index of a free picture slot.
 */
uint8_t suniv_avc_free_slot(const struct avc_dpb *dpb);

/**
 * @brief Apply reference picture marking to a fully decoded picture.
 *
 * @param[in,out] ctx Session to update.
 * @param s First slice header of the completed picture.
 * @param slot Output slot returned by suniv_avc_free_slot().
 *
 * @retval 0 The new reference state was committed.
 * @retval -EBADMSG Invalid reference marking.
 * @retval -ENODATA A referenced picture was not found.
 */
int suniv_avc_commit(struct suniv_ve_h264 *ctx, const struct avc_slice *s, uint8_t slot);

/**
 * @brief Build default short-term and long-term prediction lists.
 *
 * @param dpb Committed reference state.
 * @param[in,out] s Header with picture order count and slice type.
 */
void suniv_avc_lists(const struct avc_dpb *dpb, struct avc_slice *s);

/**
 * @brief Queue a decoded picture or drain delayed output.
 *
 * @param[in,out] ctx Decoder that owns the queued slots.
 * @param s Decoded header, or NULL to drain.
 * @param slot Decoded surface index, ignored when draining.
 * @param[in,out] frame Decoded input and borrowed presentation output.
 *
 * @retval 0 Picture accepted or returned.
 * @retval -ENODATA No delayed pictures remain.
 * @retval -EBADMSG Inconsistent presentation order or buffer limits.
 */
int suniv_avc_output(struct suniv_ve_h264 *ctx, const struct avc_slice *s, uint8_t slot,
		     struct suniv_ve_h264_frame *frame);

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H264_PRIV_H_ */
