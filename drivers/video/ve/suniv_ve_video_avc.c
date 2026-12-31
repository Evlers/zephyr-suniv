/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * H.264 picture submission, timestamp reordering and MB32 output ownership.
 */

#include <errno.h>
#include <string.h>
#include "suniv_ve_video_priv.h"

static int update_set(uint8_t *dst, size_t *size, size_t cap, struct suniv_ve_h264_nal nal,
		      bool active)
{
	if (!nal.size) {
		return 0;
	}
	if (nal.size > cap) {
		return -E2BIG;
	}
	if (active) {
		return *size == nal.size && !memcmp(dst, nal.data, *size) ? 0 : -ENOTSUP;
	}
	memcpy(dst, nal.data, nal.size);
	*size = nal.size;
	return 0;
}

static int prepare(struct ve_m2m *d, const struct suniv_ve_au *au)
{
	struct ve_avc *a = &d->avc;
	int rc = update_set(a->sps, &a->sps_size, sizeof(a->sps), au->sps, a->decoder != NULL);
	if (rc) {
		return rc;
	}
	rc = update_set(a->pps, &a->pps_size, sizeof(a->pps), au->pps, a->decoder != NULL);
	if (rc || !au->count || a->decoder) {
		return rc;
	}
	if (!a->sps_size || !a->pps_size) {
		return -ENODATA;
	}

	struct suniv_ve_h264_config cfg = {
		.sps = {a->sps, a->sps_size},
		.pps = {a->pps, a->pps_size},
		.max_slice_bytes = d->in.fmt.size,
		.output_buffers = d->out.fmt.pixelformat == SUNIV_VIDEO_PIX_FMT_MB32_REF
					  ? CONFIG_VIDEO_SUNIV_M2M_SURFACES
					  : 0,
	};
	rc = suniv_ve_h264_probe(&cfg, &a->info);
	if (rc) {
		return rc;
	}
	if (a->info.width != d->in.fmt.width || a->info.height != d->in.fmt.height) {
		return -EINVAL;
	}
	return suniv_ve_h264_init(d->ve, &cfg, d->arena,
				  CONFIG_VIDEO_SUNIV_M2M_ARENA_MIB * 1024U * 1024U, &a->decoder);
}

/* Coded size may exceed visible size by entire tile columns after cropping. */
static void copy_plane(uint8_t *dst, const uint8_t *src, size_t pitch, size_t stride, size_t height)
{
	for (size_t row = 0; row < height; row += 32) {
		memcpy(dst + row * pitch, src + row * stride, 32U * pitch);
	}
}

static void emit(struct ve_m2m *d, struct ve_slot *out, const struct suniv_ve_h264_frame *f)
{
	struct ve_avc *a = &d->avc;
	const struct video_format *fmt = &d->out.fmt;
	uint8_t *dst = out->buf->buffer;
	if (fmt->pixelformat == SUNIV_VIDEO_PIX_FMT_MB32_REF) {
		struct suniv_video_surface surface = {f->y, f->uv, a->info.stride};
		memcpy(dst, &surface, sizeof(surface));
		out->frame = *f;
		a->held++;
	} else {
		copy_plane(dst, f->y, fmt->pitch, a->info.stride, fmt->height);
		dst += fmt->pitch * ROUND_UP(fmt->height, 32);
		copy_plane(dst, f->uv, fmt->pitch, a->info.stride, fmt->height / 2);
	}
	out->buf->bytesused = fmt->size;
	out->result.full_range = a->info.full_range;
	out->result.decode_index = f->decode_index;
}

static int submit(struct ve_m2m *d, struct ve_slot *in, struct suniv_ve_h264_frame *frame)
{
	struct ve_avc *a = &d->avc;
	struct suniv_ve_au au;
	int rc = suniv_ve_split_au(in->buf->buffer, in->buf->bytesused,
				   d->in.fmt.pixelformat == VIDEO_PIX_FMT_H264_NO_SC, &au);
	if (rc) {
		return rc;
	}
	rc = prepare(d, &au);
	if (rc || !au.count) {
		return rc;
	}
	for (size_t i = 0; i < ARRAY_SIZE(a->stamps); i++) {
		if (a->stamps[i].used) {
			continue;
		}
		rc = suniv_ve_h264_decode_ordered(a->decoder, au.slices, au.count, frame);
		if (rc) {
			return rc;
		}
		if (frame->discarded) {
			if (frame->discarded != a->delayed) {
				return -EIO;
			}
			memset(a->stamps, 0, sizeof(a->stamps));
			a->delayed = 0;
			in->result.discarded = frame->discarded;
		}
		a->stamps[i] = (struct ve_stamp){a->submitted++, in->buf->timestamp, true};
		a->delayed++;
		return 0;
	}
	return -EOVERFLOW;
}

int ve_avc_process(struct ve_m2m *d, struct ve_slot *in, struct ve_slot *out)
{
	struct ve_avc *a = &d->avc;
	struct suniv_ve_h264_frame frame = {0};
	int rc;
	if (a->failed) {
		return -EPIPE;
	}
	if (in) {
		rc = submit(d, in, &frame);
	} else {
		rc = suniv_ve_h264_decode_ordered(a->decoder, NULL, 0, &frame);
	}
	if (!rc && frame.y) {
		for (size_t i = 0; i < ARRAY_SIZE(a->stamps); i++) {
			struct ve_stamp *stamp = &a->stamps[i];
			if (stamp->used && stamp->index == frame.decode_index) {
				out->buf->timestamp = stamp->timestamp;
				stamp->used = false;
				a->delayed--;
				emit(d, out, &frame);
				return 0;
			}
		}
		rc = -EIO;
	}
	if (rc || (!in && !frame.y)) {
		/* Lost references cannot safely be reused until stop/restart. */
		a->failed = true;
		a->delayed = 0;
		return rc ? rc : -EIO;
	}
	return 0;
}
