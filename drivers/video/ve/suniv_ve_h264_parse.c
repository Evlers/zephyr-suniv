/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Bounded AVC RBSP reader, parameter sets, slice headers and arena layout.
 */

#include <errno.h>
#include <string.h>

#include "suniv_ve_h264_priv.h"

/* Count RBSP bits separately from the protected bytes consumed by the VLD. */
struct reader {
	const uint8_t *ptr;
	size_t left;
	uint32_t bits;
	unsigned int zeros;
	uint8_t byte, remaining;
	int error;
};

static uint32_t get(struct reader *r, unsigned int n)
{
	uint32_t v = 0;

	while (n-- && !r->error) {
		if (!r->remaining) {
			if (!r->left) {
				r->error = -EBADMSG;
				break;
			}
			if (r->zeros == 2 && *r->ptr <= 3) {
				if (*r->ptr != 3 || r->left < 2 || r->ptr[1] > 3) {
					r->error = -EBADMSG;
					break;
				}
				r->ptr++;
				r->left--;
				r->zeros = 0;
			}
			r->byte = *r->ptr++;
			r->left--;
			r->remaining = 8;
			r->zeros = r->byte ? 0 : r->zeros + 1;
		}
		v = (v << 1) | ((r->byte >> --r->remaining) & 1U);
		r->bits++;
	}
	return v;
}

static uint32_t ue(struct reader *r, uint32_t max)
{
	unsigned int zeros = 0;
	uint32_t v;

	while (!get(r, 1) && !r->error) {
		if (++zeros > 31) {
			r->error = -EBADMSG;
			return 0;
		}
	}
	v = ((1U << zeros) - 1U) + get(r, zeros);
	if (v > max) {
		r->error = -EBADMSG;
		return 0;
	}
	return v;
}

static int se(struct reader *r, int min, int max)
{
	uint32_t u = ue(r, 65535);
	int v = (u & 1U) ? (int)((u + 1) / 2) : -(int)(u / 2);

	if (v < min || v > max) {
		r->error = -EBADMSG;
		return 0;
	}
	return v;
}

static bool trailing(struct reader r)
{
	if (get(&r, 1) != 1 || r.left || r.error) {
		return false;
	}
	return get(&r, r.remaining) == 0;
}

static void skip_hrd(struct reader *r)
{
	unsigned int count = ue(r, 31) + 1;

	get(r, 8);
	for (unsigned int i = 0; i < count; i++) {
		ue(r, UINT32_MAX);
		ue(r, UINT32_MAX);
		get(r, 1);
	}
	get(r, 20);
}

static void vui(struct reader *r, struct avc_params *p)
{
	bool nal_hrd, vcl_hrd;

	if (get(r, 1) && get(r, 8) == 255) {
		get(r, 32);
	}
	if (get(r, 1)) {
		get(r, 1);
	}
	if (get(r, 1)) {
		get(r, 3);
		p->info.full_range = get(r, 1);
		if (get(r, 1)) {
			get(r, 24);
		}
	}
	if (get(r, 1)) {
		ue(r, 5);
		ue(r, 5);
	}
	if (get(r, 1)) {
		get(r, 32);
		get(r, 32);
		get(r, 1);
	}
	nal_hrd = get(r, 1);
	if (nal_hrd) {
		skip_hrd(r);
	}
	vcl_hrd = get(r, 1);
	if (vcl_hrd) {
		skip_hrd(r);
	}
	if (nal_hrd || vcl_hrd) {
		get(r, 1);
	}
	get(r, 1);
	if (get(r, 1)) {
		get(r, 1);
		for (int i = 0; i < 4; i++) {
			ue(r, 16);
		}
		p->info.reorder_depth = ue(r, AVC_MAX_REFS);
		p->max_buffering = ue(r, AVC_MAX_REFS);
		if (p->max_buffering < p->info.max_refs ||
		    p->max_buffering < p->info.reorder_depth) {
			r->error = -EBADMSG;
		}
	}
}

/* H.264 A.3 and E.2.1. Infer the DPB bound when the VUI does not
 * specify it. At level 4, 1920x1088 needs four buffered pictures, not
 * sixteen. Unknown levels retain the conservative implementation limit.
 */
static uint8_t level_dpb_limit(uint8_t level, uint32_t picture_mbs)
{
	uint32_t max_mbs;

	switch (level) {
	case 9:
	case 10:
		max_mbs = 396;
		break;
	case 11:
		max_mbs = 900;
		break;
	case 12:
	case 13:
	case 20:
		max_mbs = 2376;
		break;
	case 21:
		max_mbs = 4752;
		break;
	case 22:
	case 30:
		max_mbs = 8100;
		break;
	case 31:
		max_mbs = 18000;
		break;
	case 32:
		max_mbs = 20480;
		break;
	case 40:
	case 41:
		max_mbs = 32768;
		break;
	case 42:
		max_mbs = 34816;
		break;
	case 50:
		max_mbs = 110400;
		break;
	default:
		return AVC_MAX_REFS;
	}
	max_mbs /= picture_mbs;
	return max_mbs < AVC_MAX_REFS ? max_mbs : AVC_MAX_REFS;
}

static int parse_sps(struct reader *r, struct avc_params *p)
{
	uint32_t right = 0, bottom = 0;
	uint8_t constraints, level;

	p->profile = get(r, 8);
	constraints = get(r, 8);
	if (constraints & 3U) {
		return -EBADMSG;
	}
	level = get(r, 8);
	if (level == 11 && (constraints & 0x10) && p->profile != 100) {
		level = 9; /* Level 1b in Baseline or Main. */
	}
	p->sps_id = ue(r, 31);
	if (p->profile == 100) {
		if (ue(r, 3) != 1 || ue(r, 6) || ue(r, 6) || get(r, 1) || get(r, 1)) {
			return r->error ? r->error : -ENOTSUP;
		}
	} else if (p->profile != 66 && p->profile != 77) {
		return r->error ? r->error : -ENOTSUP;
	}
	p->frame_bits = ue(r, 12) + 4;
	p->poc_type = ue(r, 2);
	if (!p->poc_type) {
		p->poc_bits = ue(r, 12) + 4;
	} else if (p->poc_type == 1) {
		p->zero_delta = get(r, 1);
		p->non_ref_offset = se(r, -32767, 32767);
		p->bottom_offset = se(r, -32767, 32767);
		p->cycle_len = ue(r, 255);
		for (unsigned int i = 0; i < p->cycle_len; i++) {
			p->offsets[i] = se(r, -32767, 32767);
			p->cycle_sum += p->offsets[i];
		}
	}
	p->info.max_refs = ue(r, AVC_MAX_REFS);
	if (get(r, 1)) {
		return -ENOTSUP;
	}
	p->mb_width = ue(r, 65534) + 1;
	p->mb_height = ue(r, 65534) + 1;
	if (!get(r, 1) || p->mb_width > 120 || p->mb_height > SUNIV_VE_H264_MAX_MB_ROWS) {
		return r->error ? r->error : -ENOTSUP;
	}
	p->direct8 = get(r, 1);
	if (get(r, 1)) {
		if (ue(r, 960)) {
			return -ENOTSUP;
		}
		right = ue(r, 960) * 2;
		if (ue(r, 544)) {
			return -ENOTSUP;
		}
		bottom = ue(r, 544) * 2;
	}
	if (p->poc_type == 2 || p->profile == 66 ||
	    (p->profile == 100 && (constraints & 0x10))) {
		p->max_buffering = p->info.max_refs;
	} else {
		uint8_t limit = level_dpb_limit(level, p->mb_width * p->mb_height);

		p->max_buffering = limit < p->info.max_refs ? p->info.max_refs : limit;
		p->info.reorder_depth = p->max_buffering;
	}
	if (get(r, 1)) {
		vui(r, p);
	}
	if (!trailing(*r) || right >= p->mb_width * 16U || bottom >= p->mb_height * 16U) {
		return -EBADMSG;
	}
	p->info.width = p->mb_width * 16U - right;
	p->info.height = p->mb_height * 16U - bottom;
	return 0;
}

static int parse_pps(struct reader *r, struct avc_params *p)
{
	p->pps_id = ue(r, 255);
	if (ue(r, 31) != p->sps_id) {
		return -EBADMSG;
	}
	p->cabac = get(r, 1);
	p->bottom_present = get(r, 1);
	if (ue(r, 7)) {
		return -ENOTSUP;
	}
	p->refs = ue(r, AVC_MAX_LIST - 1) + 1;
	p->refs1 = ue(r, AVC_MAX_LIST - 1) + 1;
	p->weighted = get(r, 1);
	p->bipred = get(r, 2);
	if (p->bipred == 3 || (p->bipred && p->profile == 66)) {
		return -EBADMSG;
	}
	p->init_qp = 26 + se(r, -26, 25);
	se(r, -26, 25);
	p->cb_qp = se(r, -12, 12);
	p->cr_qp = p->cb_qp;
	p->deblock = get(r, 1);
	p->constrained = get(r, 1);
	if (get(r, 1)) {
		return -ENOTSUP;
	}
	if (!trailing(*r)) {
		p->transform8 = get(r, 1);
		if (get(r, 1)) {
			return -ENOTSUP;
		}
		p->cr_qp = se(r, -12, 12);
	}
	if (!trailing(*r) || ((p->cabac || p->weighted) && p->profile == 66) ||
	    (p->transform8 && p->profile != 100)) {
		return -EBADMSG;
	}
	return 0;
}

static uint32_t align_up(uint32_t n, uint32_t alignment)
{
	return (n + alignment - 1U) & ~(alignment - 1U);
}

static int start(struct reader *r, const struct suniv_ve_h264_nal *nal)
{
	if (!nal->data || nal->size > UINTPTR_MAX - (uintptr_t)nal->data) {
		return -EINVAL;
	}
	if (nal->size < 2 || (nal->data[0] & 0x80)) {
		return -EBADMSG;
	}
	*r = (struct reader){ .ptr = nal->data + 1, .left = nal->size - 1 };
	return 0;
}

int suniv_avc_parse_config(const struct suniv_ve_h264_config *config, struct avc_params *p)
{
	struct reader r;
	uint32_t height;
	int ret;

	if (!config || config->max_slice_bytes < 2 || config->max_slice_bytes > 0xffffffU ||
	    config->sps.size > 65535 || config->pps.size > 65535) {
		return -EINVAL;
	}
	memset(p, 0, sizeof(*p));
	ret = start(&r, &config->sps);
	if (ret) {
		return ret;
	}
	if ((config->sps.data[0] & 31) != 7 || !(config->sps.data[0] & 0x60)) {
		return -EBADMSG;
	}
	ret = parse_sps(&r, p);
	if (ret) {
		return ret;
	}
	ret = start(&r, &config->pps);
	if (ret) {
		return ret;
	}
	if ((config->pps.data[0] & 31) != 8 || !(config->pps.data[0] & 0x60)) {
		return -EBADMSG;
	}
	ret = parse_pps(&r, p);
	if (ret) {
		return ret;
	}

	/* All factors are bounded above by 120 x 68 macroblocks, 18 slots
	 * and a 24-bit input length. Keep both fields and VLD burst padding.
	 */
	height = p->mb_height * 16U;
	p->info.stride = align_up(p->mb_width * 16U, 32);
	p->y_bytes = p->info.stride * align_up(height, 32);
	p->uv_bytes = p->info.stride * align_up(height / 2, 32);
	p->field_bytes = align_up(p->mb_width * p->mb_height * 64U, 1024);
	p->slot_bytes = p->y_bytes + p->uv_bytes + 2 * p->field_bytes;
	p->pic_bytes = align_up(18 * 4096 + height * 128, 1024);
	if (p->pic_bytes < 130 * 1024) {
		p->pic_bytes = 130 * 1024;
	}
	/* Allocate separate deblock and prediction line stores. Reserve an
	 * additional 32 macroblocks for narrow pictures.
	 */
	p->line_bytes = align_up((p->mb_width + 32U) * 192U, 4096);
	p->input_bytes = align_up(config->max_slice_bytes + 128, 1024);
	/* The next decode target doubles as the first output. Only frames
	 * held across submissions need additional space beyond that target.
	 */
	if (config->output_buffers > 2U) {
		return -EINVAL;
	}
	p->output_buffers = config->output_buffers;
	p->slot_count = p->max_buffering + (p->output_buffers ? p->output_buffers : 1U);
	if (p->slot_count > AVC_MAX_SLOTS) {
		return -ENOTSUP;
	}
	p->info.workspace_bytes = AVC_CONTEXT_BYTES + p->input_bytes +
		p->pic_bytes + AVC_NEIGHBOR_BYTES + 2 * p->line_bytes +
		p->slot_count * p->slot_bytes;
	return 0;
}

int suniv_ve_h264_probe(const struct suniv_ve_h264_config *config,
			struct suniv_ve_h264_info *info)
{
	struct avc_params params;
	int ret;

	if (!info) {
		return -EINVAL;
	}
	ret = suniv_avc_parse_config(config, &params);
	if (!ret) {
		*info = params.info;
	}
	return ret;
}

/* PicNumPred wraps at MaxFrameNum. Keep modifications local to this slice. */
static int reference_list(struct reader *r, const struct suniv_ve_h264 *ctx,
			  uint16_t frame_num, uint8_t *list, unsigned int active)
{
	const struct avc_dpb *dpb = &ctx->dpb;
	uint32_t mask = (1U << ctx->params.frame_bits) - 1;
	uint32_t pred = frame_num;
	unsigned int pos = 0;

	if (!get(r, 1)) {
		return r->error ? r->error : (active > dpb->used ? -ENODATA : 0);
	}
	for (;;) {
		uint32_t op = ue(r, 3);
		uint8_t id = 0;
		unsigned int i;

		if (r->error || op == 3) {
			break;
		}
		if (pos == active) {
			return -EBADMSG;
		}
		if (op == 2) {
			id = ue(r, AVC_MAX_REFS - 1) + 1;
		} else {
			uint32_t diff = ue(r, mask) + 1;

			pred = (op ? pred + diff : pred - diff) & mask;
		}
		for (i = 0; i < dpb->used; i++) {
			uint8_t ref = dpb->order[i];

			if (dpb->long_id[ref] == id && (id || dpb->frame_num[ref] == pred)) {
				break;
			}
		}
		if (i == dpb->used) {
			return -ENODATA;
		}
		uint8_t slot = dpb->order[i];

		/* Preserve duplicates in the already selected weighted prefix. */
		i = pos;
		while (i + 1U < active && list[i] != slot) {
			i++;
		}
		memmove(list + pos + 1, list + pos, i - pos);
		list[pos++] = slot;
	}
	if (r->error) {
		return r->error;
	}
	return memchr(list, UINT8_MAX, active) ? -ENODATA : 0;
}

static uint32_t weight(struct reader *r)
{
	int scale = se(r, -128, 127);
	int offset = se(r, -128, 127);

	return ((offset & 511U) << 16) | (scale & 511U);
}

static void prediction_weights(struct reader *r, struct avc_slice *s)
{
	s->luma_denom = ue(r, 7);
	s->chroma_denom = ue(r, 7);
	for (unsigned int l = 0; l < (s->type == 1 ? 2 : 1); l++) {
		struct avc_weights *w = &s->weights[l];
		unsigned int active = l ? s->active1 : s->active;

		for (unsigned int i = 0; i < active; i++) {
			w->luma[i] = get(r, 1) ? weight(r) : 1U << s->luma_denom;
			bool explicit_uv = get(r, 1);

			for (unsigned int j = 0; j < 2; j++) {
				w->chroma[2 * i + j] = explicit_uv ? weight(r) :
					1U << s->chroma_denom;
			}
		}
	}
}

static int read_marking(struct reader *r, const struct avc_params *p, struct avc_slice *s)
{
	struct avc_marking *mark = &s->marking;
	uint32_t mask = (1U << p->frame_bits) - 1;

	if (s->idr) {
		mark->discard_prior = get(r, 1);
		mark->idr_long = get(r, 1);
		return r->error;
	}
	mark->adaptive = get(r, 1);
	if (!mark->adaptive) {
		return r->error;
	}
	for (;;) {
		unsigned int op = ue(r, 6);

		if (!op || r->error) {
			return r->error;
		}
		if (mark->count == AVC_MAX_MMCO ||
		    (mark->count && mark->ops[mark->count - 1].op == 5)) {
			return -EBADMSG;
		}
		struct avc_mmco *m = &mark->ops[mark->count++];

		m->op = op;
		if (op == 1 || op == 3) {
			m->target = (s->frame_num - (ue(r, mask) + 1U)) & mask;
		}
		if (op == 2 || op == 3 || op == 6) {
			m->index = ue(r, AVC_MAX_REFS - 1);
		} else if (op == 4) {
			m->index = ue(r, p->info.max_refs);
		}
	}
}

/* Derive full POC from the previous reference, not the last displayed B.
 * Use wide intermediates so a long stream cannot wrap a signed counter.
 */
static int picture_order(struct reader *r, const struct suniv_ve_h264 *ctx,
			 struct avc_slice *s)
{
	const struct avc_params *p = &ctx->params;
	const struct avc_dpb *d = &ctx->dpb;
	int64_t top, bottom;

	if (!s->idr && d->prev_absolute == UINT32_MAX) {
		return -EOVERFLOW;
	}
	s->absolute_frame = s->idr ? 0 : d->prev_absolute + 1;
	if (p->poc_type == 0) {
		int32_t prev = s->idr ? 0 : d->prev_poc;
		int32_t span = 1 << p->poc_bits;
		int32_t low = get(r, p->poc_bits);
		int32_t delta = low - (int32_t)((uint32_t)prev & (span - 1U));

		if (delta <= -span / 2) {
			delta += span;
		} else if (delta > span / 2) {
			delta -= span;
		}
		top = (int64_t)prev + delta;
		bottom = top + (p->bottom_present ? se(r, -32767, 32767) : 0);
	} else if (p->poc_type == 1) {
		uint32_t n = s->absolute_frame - !s->reference;

		top = 0;
		if (p->cycle_len) {
			unsigned int remainder = n % p->cycle_len;

			top = (int64_t)(n / p->cycle_len) * p->cycle_sum;
			for (unsigned int i = 0; i < remainder; i++) {
				top += p->offsets[i];
			}
		}
		if (!s->reference) {
			top += p->non_ref_offset;
		}
		if (!p->zero_delta) {
			top += se(r, -32767, 32767);
		}
		bottom = top + p->bottom_offset;
		if (!p->zero_delta && p->bottom_present) {
			bottom += se(r, -32767, 32767);
		}
	} else {
		top = (int64_t)s->absolute_frame * 2 - !s->reference;
		bottom = top;
	}
	if (top > INT32_MAX || top < INT32_MIN || bottom > INT32_MAX || bottom < INT32_MIN) {
		return -EOVERFLOW;
	}
	s->top = top;
	s->bottom = bottom;
	s->poc = top < bottom ? top : bottom;
	return r->error;
}

static int prediction(struct reader *r, const struct suniv_ve_h264 *ctx, struct avc_slice *s)
{
	const struct avc_params *p = &ctx->params;
	bool b = s->type == 1;
	int ret;

	s->spatial = b && get(r, 1);
	if (get(r, 1)) {
		s->active = ue(r, AVC_MAX_LIST - 1) + 1;
		s->active1 = b ? ue(r, AVC_MAX_LIST - 1) + 1 : 0;
	} else {
		s->active = p->refs;
		s->active1 = b ? p->refs1 : 0;
	}
	suniv_avc_lists(&ctx->dpb, s);
	ret = reference_list(r, ctx, s->frame_num, s->list, s->active);
	if (!ret && b) {
		ret = reference_list(r, ctx, s->frame_num, s->list1, s->active1);
	}
	if (ret) {
		return ret;
	}
	if (b ? p->bipred == 1 : p->weighted) {
		prediction_weights(r, s);
	}
	return r->error;
}

int suniv_avc_parse_slice(const struct suniv_ve_h264 *ctx, const struct suniv_ve_h264_nal *nal,
			  struct avc_slice *s)
{
	const struct avc_params *p = &ctx->params;
	const struct avc_dpb *dpb = &ctx->dpb;
	struct reader r;
	int ret;

	if (nal->size > ctx->capacity) {
		return -EMSGSIZE;
	}
	ret = start(&r, nal);
	if (ret) {
		return ret;
	}
	memset(s, 0, sizeof(*s));
	s->idr = (nal->data[0] & 31) == 5;
	s->reference = (nal->data[0] & 0x60) != 0;
	if (!s->idr && (nal->data[0] & 31) != 1) {
		return -ENOTSUP;
	}
	s->first_mb = ue(&r, p->mb_width * p->mb_height - 1);
	s->type = ue(&r, 9) % 5;
	if (s->type > 2 || (s->type == 1 && p->profile == 66)) {
		return -ENOTSUP;
	}
	if (ue(&r, 255) != p->pps_id || r.error) {
		return -EBADMSG;
	}
	s->frame_num = get(&r, p->frame_bits);
	if (s->idr) {
		if (!s->reference || s->type != 2 || s->frame_num) {
			return -EBADMSG;
		}
		s->idr_id = ue(&r, 65535);
	} else if (!dpb->used ||
		   ((dpb->prev_frame + 1U) & ((1U << p->frame_bits) - 1)) !=
		   s->frame_num) {
		return -ENODATA;
	}
	ret = picture_order(&r, ctx, s);
	if (!ret && s->type != 2) {
		ret = prediction(&r, ctx, s);
	}
	if (!ret && s->reference) {
		ret = read_marking(&r, p, s);
	}
	if (ret) {
		return ret;
	}
	if (p->cabac && s->type != 2) {
		s->cabac_init = ue(&r, 2);
	}
	s->qp = p->init_qp + se(&r, -p->init_qp, 51 - p->init_qp);
	if (p->deblock) {
		s->filter = ue(&r, 2);
		if (s->filter != 1) {
			s->alpha = se(&r, -6, 6);
			s->beta = se(&r, -6, 6);
		}
	}
	if (r.error || (!r.remaining && !r.left) || trailing(r)) {
		return -EBADMSG;
	}
	s->header_bits = r.bits + 8;
	return 0;
}
