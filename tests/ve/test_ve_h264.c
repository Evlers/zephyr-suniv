/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host regression tests for AVC headers and reference management.
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "suniv_ve_h264_priv.h"

/* Parameter sets and VCL header prefixes from synthetic x264 test patterns.
 * The portable parser stops before entropy data; no VE is emulated here.
 */
#define NAL(s) { .data = (const uint8_t *)(s), .size = sizeof(s) - 1U }

static const struct suniv_ve_h264_config baseline = {
	.sps = NAL("\x67\x42\xc0\x0b\xd9\x02\x4f\xe2\x22\x30\x11\x00\x00"
		   "\x03\x00\x01\x00\x00\x03\x00\x32\x0f\x14\x2a\x48"),
	.pps = NAL("\x68\xcb\x83\xcb\x20"),
	.max_slice_bytes = 4096,
};

static const struct suniv_ve_h264_config weighted = {
	.sps = NAL("\x67\x64\x00\x0b\xac\xb2\x06\x08\xd8\x08\x80\x00"
		   "\x00\x03\x00\x80\x00\x00\x19\x07\x8a\x15\x24"),
	.pps = NAL("\x68\xeb\xc3\xcb\x22\xc0"),
	.max_slice_bytes = 65536,
};

static const struct suniv_ve_h264_nal idr = NAL("\x65\x88\x84\x19\xf1\x08\x8a");
static const struct suniv_ve_h264_nal p1 = NAL("\x41\x9a\x38\x33\xf8\x22\xe7");
static const struct suniv_ve_h264_nal p2 = NAL("\x41\x9a\x54\x0e\xff\x0f\xd6");

static void config_checks(void)
{
	struct suniv_ve_h264_info info;
	struct suniv_ve_h264_config cfg = baseline;
	struct avc_params p;
	uint8_t bad[64];

	assert(suniv_ve_h264_probe(NULL, &info) == -EINVAL);
	assert(suniv_ve_h264_probe(&cfg, NULL) == -EINVAL);
	assert(suniv_ve_h264_probe(&cfg, &info) == 0);
	assert(info.width == 130 && info.height == 98 && info.stride == 160);
	assert(info.max_refs == 3 && !info.full_range);
	assert(suniv_avc_parse_config(&cfg, &p) == 0);
	assert(p.y_bytes == 160 * 128 && p.uv_bytes == 160 * 64);
	assert(p.line_bytes >= p.info.stride * 12);
	assert(info.workspace_bytes % SUNIV_VE_H264_ALIGNMENT == 0);
	assert(sizeof(struct suniv_ve_h264) <= AVC_CONTEXT_BYTES);
	assert(p.input_bytes >= cfg.max_slice_bytes + 128);
	for (size_t i = 0; i < baseline.sps.size; i++) {
		cfg.sps.size = i;
		assert(suniv_ve_h264_probe(&cfg, &info) < 0);
	}
	cfg = baseline;
	for (size_t i = 0; i < baseline.pps.size; i++) {
		cfg.pps.size = i;
		assert(suniv_ve_h264_probe(&cfg, &info) < 0);
	}
	cfg = baseline;
	memcpy(bad, cfg.sps.data, cfg.sps.size);
	cfg.sps.data = bad;
	bad[14] = 4;
	assert(suniv_ve_h264_probe(&cfg, &info) == -EBADMSG);
	bad[1] = 110;
	assert(suniv_ve_h264_probe(&cfg, &info) == -ENOTSUP);
	cfg = baseline;
	cfg.max_slice_bytes = SIZE_MAX;
	assert(suniv_ve_h264_probe(&cfg, &info) == -EINVAL);
	cfg.sps.data = NULL;
	cfg.max_slice_bytes = 4096;
	assert(suniv_ve_h264_probe(&cfg, &info) == -EINVAL);
}

static void slice_checks(void)
{
	struct suniv_ve_h264 ctx = { .capacity = baseline.max_slice_bytes };
	struct suniv_ve_h264_nal bad = idr;
	struct avc_slice s;
	uint8_t zeros[32] = { 0x65 };
	const struct suniv_ve_h264_nal b_slice = NAL("\x41\xa8\x20\x10");

	assert(suniv_avc_parse_config(&baseline, &ctx.params) == 0);
	assert(suniv_avc_parse_slice(&ctx, &p1, &s) == -ENODATA);
	assert(suniv_avc_parse_slice(&ctx, &b_slice, &s) == -ENOTSUP);
	assert(suniv_avc_parse_slice(&ctx, &idr, &s) == 0);
	assert(s.idr && s.type == 2 && !s.frame_num && !s.first_mb);
	suniv_avc_commit(&ctx, &s, suniv_avc_free_slot(&ctx.dpb));
	assert(suniv_avc_parse_slice(&ctx, &p2, &s) == -ENODATA);
	assert(suniv_avc_parse_slice(&ctx, &p1, &s) == 0);
	assert(!s.idr && !s.type && s.frame_num == 1 && s.active == 1 && s.list[0] == 0);
	suniv_avc_commit(&ctx, &s, suniv_avc_free_slot(&ctx.dpb));
	assert(suniv_avc_parse_slice(&ctx, &p2, &s) == 0);
	assert(s.active == 2 && s.list[0] == 1 && s.list[1] == 0);
	for (size_t i = 0; i < 4; i++) {
		bad.size = i;
		assert(suniv_avc_parse_slice(&ctx, &bad, &s) < 0);
	}
	bad.size = SIZE_MAX;
	assert(suniv_avc_parse_slice(&ctx, &bad, &s) == -EMSGSIZE);
	bad.data = zeros;
	bad.size = sizeof(zeros);
	assert(suniv_avc_parse_slice(&ctx, &bad, &s) == -EBADMSG);
}

static void weighted_checks(void)
{
	struct suniv_ve_h264 ctx = { .capacity = weighted.max_slice_bytes };
	struct avc_slice s;
	const struct suniv_ve_h264_nal repeated =
		NAL("\x41\x9a\x52\x78\x42\x10\xc9\x34\x80\x86\x07\xe0\x1f"
		    "\x20\x7e\x01\xf3\x20\x23\x03\xff\x10\x00\x01");

	assert(suniv_avc_parse_config(&weighted, &ctx.params) == 0);
	assert(ctx.params.cabac && ctx.params.weighted && ctx.params.transform8);
	ctx.dpb.used = 2;
	ctx.dpb.order[0] = 1;
	ctx.dpb.frame_num[1] = 1;
	ctx.dpb.prev_frame = 1;
	assert(suniv_avc_parse_slice(&ctx, &repeated, &s) == 0);
	assert(s.active == 4 && s.list[0] == 1 && s.list[1] == 1 &&
	       s.list[2] == 1 && s.list[3] == 0);
	assert(s.weights[0].luma[0] != s.weights[0].luma[1]);
	ctx.dpb.used = 1;
	assert(suniv_avc_parse_slice(&ctx, &repeated, &s) == -ENODATA);
}

static void window_checks(void)
{
	for (unsigned int refs = 0; refs <= AVC_MAX_REFS; refs++) {
		struct suniv_ve_h264 ctx = { 0 };
		struct avc_slice s = { .reference = true };

		ctx.params.info.max_refs = refs;
		for (unsigned int i = 0; i < 1024; i++) {
			uint8_t slot = suniv_avc_free_slot(&ctx.dpb);

			assert(slot <= refs);
			for (unsigned int j = 0; j < ctx.dpb.used; j++) {
				assert(ctx.dpb.order[j] != slot);
			}
			s.frame_num = i & 15;
			s.idr = i % 64 == 0;
			suniv_avc_commit(&ctx, &s, slot);
			assert(ctx.dpb.used <= refs);
			for (unsigned int j = 0; j < ctx.dpb.used; j++) {
				assert(ctx.dpb.frame_num[ctx.dpb.order[j]] == ((i - j) & 15));
			}
		}
		struct avc_dpb before = ctx.dpb;

		s.reference = false;
		suniv_avc_commit(&ctx, &s, suniv_avc_free_slot(&ctx.dpb));
		assert(!memcmp(&before, &ctx.dpb, sizeof(before)));
	}
}

/* Main profile with one delayed picture. Decode I P B B, display I B B P. */
static const struct suniv_ve_h264_config main_b = {
	.sps = NAL("\x67\x4d\x40\x0a\xe9\x84\x1b\x60\x22\x00\x00\x03"
		   "\x00\x02\x00\x00\x03\x00\x64\x1e\x24\x4a\x70"),
	.pps = NAL("\x68\xea\x83\xcb\x20"),
	.max_slice_bytes = 4096,
};

static void level_checks(void)
{
	struct suniv_ve_h264_config cfg = main_b;
	struct avc_params p;
	const struct suniv_ve_h264_nal no_vui =
		NAL("\x67\x4d\x00\x28\xf2\x00\xf0\x04\x4c\x80");

	cfg.sps = no_vui;
	assert(suniv_avc_parse_config(&cfg, &p) == 0);
	assert(p.info.width == 1920 && p.info.height == 1088);
	assert(p.max_buffering == 4 && p.info.reorder_depth == 4);
	assert(p.info.workspace_bytes < 22 * 1024 * 1024);
}

static void reorder_checks(void)
{
	static const struct suniv_ve_h264_nal pictures[] = {
		NAL("\x65\x88\x84\x00\xaf\xd4\xfe\xb5\xc6\x49"),
		NAL("\x41\x9a\x26\xc8\xaf\xb7\xd6\x56\xf5\xf4"),
		NAL("\x01\x9e\x42\xf2\x16\xff\xf8\xcf\xd6\x8d"),
		NAL("\x01\x9e\x44\xf2\x16\xff\xf1\x08\xd5\x25"),
	};
	const int poc[] = { 0, 6, 2, 4 };
	const uint32_t indices[] = { 0, 2, 3, 1 };
	struct suniv_ve_h264 ctx = { .capacity = main_b.max_slice_bytes };
	struct suniv_ve_h264_frame f;
	struct avc_slice s;
	uint8_t pixels[3];

	assert(suniv_avc_parse_config(&main_b, &ctx.params) == 0);
	assert(ctx.params.info.reorder_depth == 1 && ctx.params.max_buffering == 2);
	for (int i = 0; i < 4; i++) {
		uint8_t slot = suniv_avc_free_slot(&ctx.dpb);

		assert(slot < sizeof(pixels) && !(ctx.dpb.queued & (1U << slot)));
		assert(suniv_avc_parse_slice(&ctx, &pictures[i], &s) == 0);
		assert(s.poc == poc[i]);
		if (i >= 2) {
			assert(s.type == 1 && !s.reference && s.active == 1 && s.active1 == 1);
			assert(s.list[0] == 0 && s.list1[0] == 1);
		}
		assert(suniv_avc_commit(&ctx, &s, slot) == 0);
		f = (struct suniv_ve_h264_frame){
			.y = pixels + slot,
			.poc = s.poc,
			.decode_index = i,
		};
		assert(suniv_avc_output(&ctx, &s, slot, &f) == 0);
		if (!i) {
			assert(!f.y);
		} else {
			assert(f.y && f.poc == (i - 1) * 2);
			assert(f.decode_index == indices[i - 1]);
		}
	}
	assert(suniv_avc_output(&ctx, NULL, 0, &f) == 0);
	assert(f.y == pixels + 1 && f.poc == 6 && ctx.dpb.queued == 0);
	assert(f.decode_index == indices[3]);
	assert(suniv_avc_output(&ctx, NULL, 0, &f) == -ENODATA);
}

static void boundary_checks(void)
{
	uint8_t pixels[3];

	for (unsigned int discard = 0; discard < 2; discard++) {
		struct suniv_ve_h264 ctx = { 0 };
		struct avc_slice s = { 0 };
		struct suniv_ve_h264_frame f = { .poc = 8, .y = pixels };

		ctx.params.info.reorder_depth = 1;
		assert(suniv_avc_output(&ctx, &s, 0, &f) == 0 && !f.y);
		assert(suniv_avc_free_slot(&ctx.dpb) == 1);
		s.idr = true;
		s.marking.discard_prior = discard;
		f = (struct suniv_ve_h264_frame){ .poc = 0, .y = pixels + 1 };
		assert(suniv_avc_output(&ctx, &s, 1, &f) == 0);
		assert(discard ? !f.y : f.y == pixels);
		assert(f.discarded == discard);
		assert(ctx.dpb.queued == 2);
		assert(suniv_avc_output(&ctx, NULL, 0, &f) == 0 && f.y == pixels + 1);
		assert(!f.discarded);
		s.idr = false;
		assert(suniv_avc_output(&ctx, &s, 2, &f) == -EBADMSG);
	}
}

static void discard_checks(void)
{
	struct suniv_ve_h264 ctx = {0};
	struct avc_slice s = {0};
	struct suniv_ve_h264_frame f;
	uint8_t pixels[4];

	ctx.params.info.reorder_depth = 2;
	ctx.params.output_buffers = 2;
	ctx.params.slot_count = 4;
	for (unsigned int i = 0; i < 3; i++) {
		f = (struct suniv_ve_h264_frame){.y = pixels + i, .poc = i, .decode_index = i};
		assert(!suniv_avc_output(&ctx, &s, i, &f));
		assert(!f.discarded);
	}
	assert(f.y == pixels && ctx.held_count == 1);
	struct suniv_ve_h264_frame held = f;

	s.idr = true;
	s.marking.discard_prior = true;
	for (unsigned int i = 3; i < 67; i++) {
		uint8_t slot = suniv_avc_free_slot(&ctx.dpb);

		assert(slot > 0 && slot < 4);
		f = (struct suniv_ve_h264_frame){.y = pixels + slot, .decode_index = i};
		assert(!suniv_avc_output(&ctx, &s, slot, &f));
		assert(!f.y && f.discarded == (i == 3 ? 2 : 1));
		assert(ctx.output.count == 1 && ctx.dpb.retained == 1);
	}
	assert(!suniv_avc_output(&ctx, NULL, 0, &f));
	assert(f.y && f.decode_index == 66 && !f.discarded);
	assert(!suniv_ve_h264_release(&ctx, &f));
	assert(!suniv_ve_h264_release(&ctx, &held));
	assert(suniv_avc_output(&ctx, NULL, 0, &f) == -ENODATA);
	assert(!ctx.dpb.queued && !ctx.dpb.retained && !ctx.held_count);
}

static void marking_checks(void)
{
	struct suniv_ve_h264 ctx = { 0 };
	struct avc_slice s = { .reference = true, .idr = true };
	struct avc_dpb before;

	ctx.params.info.max_refs = 2;
	assert(suniv_avc_commit(&ctx, &s, 0) == 0);
	s.idr = false;
	s.frame_num = 1;
	s.marking.adaptive = true;
	s.marking.count = 2;
	s.marking.ops[0] = (struct avc_mmco){ .op = 4, .index = 1 };
	s.marking.ops[1] = (struct avc_mmco){ .op = 3, .target = 0 };
	assert(suniv_avc_commit(&ctx, &s, 1) == 0);
	assert(ctx.dpb.used == 2 && ctx.dpb.long_id[0] == 1 && ctx.dpb.order[1] == 0);
	before = ctx.dpb;
	s.frame_num = 2;
	s.marking.ops[0] = (struct avc_mmco){ .op = 2 };
	s.marking.ops[1] = (struct avc_mmco){ .op = 6, .index = 1 };
	assert(suniv_avc_commit(&ctx, &s, 2) == -EBADMSG);
	assert(!memcmp(&before, &ctx.dpb, sizeof(before)));
	s.marking.ops[1].index = 0;
	assert(suniv_avc_commit(&ctx, &s, 2) == 0 && ctx.dpb.long_id[2] == 1);
	s.marking.count = 1;
	s.marking.ops[0] = (struct avc_mmco){ .op = 5 };
	s.top = s.poc = 42;
	s.bottom = 43;
	assert(suniv_avc_commit(&ctx, &s, 0) == 0);
	assert(ctx.dpb.used == 1 && !ctx.dpb.long_limit && !ctx.dpb.prev_frame);
	assert(ctx.dpb.top[0] == 0 && ctx.dpb.bottom[0] == 1);
}

static void ownership_checks(void)
{
	struct suniv_ve_h264_config cfg = main_b;
	struct suniv_ve_h264 ctx = {0};
	struct avc_slice s = {0};
	struct suniv_ve_h264_frame frames[2];
	uint8_t pixels[2];

	cfg.output_buffers = 3;
	assert(suniv_avc_parse_config(&cfg, &ctx.params) == -EINVAL);
	cfg.output_buffers = 1;
	assert(!suniv_avc_parse_config(&cfg, &ctx.params));
	assert(ctx.params.slot_count == ctx.params.max_buffering + 1);
	cfg.output_buffers = 2;
	assert(!suniv_avc_parse_config(&cfg, &ctx.params));
	assert(ctx.params.slot_count == ctx.params.max_buffering + 2);
	ctx.params.info.reorder_depth = 0;
	for (unsigned int i = 0; i < 2; i++) {
		frames[i] = (struct suniv_ve_h264_frame){
			.y = pixels + i, .decode_index = i, .poc = i,
		};
		assert(suniv_avc_free_slot(&ctx.dpb) == i);
		assert(!suniv_avc_output(&ctx, &s, i, &frames[i]));
	}
	assert(ctx.held_count == 2 && suniv_avc_free_slot(&ctx.dpb) == 2);
	struct suniv_ve_h264_frame stale = frames[1];

	stale.decode_index++;
	assert(suniv_ve_h264_release(&ctx, &stale) == -EINVAL);
	assert(!suniv_ve_h264_release(&ctx, &frames[1]));
	assert(suniv_ve_h264_release(&ctx, &frames[1]) == -EINVAL);
	assert(suniv_avc_free_slot(&ctx.dpb) == 1);
	ctx.dpb.order[0] = 0;
	ctx.dpb.used = 1;
	assert(!suniv_ve_h264_release(&ctx, &frames[0]));
	assert(suniv_avc_free_slot(&ctx.dpb) == 1);
	assert(!ctx.held_count && !ctx.dpb.retained);
}

int main(void)
{
	ownership_checks();
	config_checks();
	slice_checks();
	weighted_checks();
	window_checks();
	level_checks();
	reorder_checks();
	boundary_checks();
	discard_checks();
	marking_checks();
	puts("PASS: H.264 parameter sets, headers, B reordering, weighted references and DPB");
	return 0;
}
