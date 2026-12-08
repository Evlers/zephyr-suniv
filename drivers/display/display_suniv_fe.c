/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv DE1.0 frontend (DEFE) scaler and colour-space conversion.
 *
 * Register layout and sequencing follow the mainline Linux DE1.0 frontend
 * driver (drivers/gpu/drm/sun4i/sun4i_frontend.c) and the F1C200s User
 * Manual V1.2 chapter 5.2.  Differences confirmed in the manual:
 *
 * - FRM_CTRL has COEF_ACCESS_CTRL (bit 23) and REG_RDY_EN (bit 0), but no
 *   COEF_RDY bit (bit 1 is reserved).  This is the "A33-like" variant, so
 *   the coefficient RAM is loaded while COEF_ACCESS_CTRL is set.
 * - EN.BIST_EN (bit 31) resets to 1 and must be 0 when DEFE is used
 *   (manual 5.2.5.1), so the whole register is written as EN only.
 * - HORZPHASE/VERTPHASE (0x110/0x114/0x118 and the CH1 set) are not
 *   described by the F1C200s manual at all and are left at reset value.
 *   TODO(verify): if scaling shows a half-pixel/phase error, compare with
 *   the Linux A10 values (CH0 phase 0x000, chroma phase 0xfc000).
 * - The F1C200s horizontal FIR is 32 phases x 4 taps (manual 5.2.2), not
 *   the 8-tap filter used by the A23/A33-class DE.  The 0x480/0x680
 *   "second bank" addresses alias 0x400/0x600 on this SoC (verified on
 *   hardware: a write to 0x480 reads back at 0x400), so only the 4-tap
 *   table from the Allwinner BSP is loaded.  The Linux 8-tap table would
 *   overwrite the first bank with taps 4..7 and leave many phases at zero,
 *   which shows up as black lines between coloured pixels.
 *
 * The frontend has no RGB565 input format: INPUT_FMT supports packed
 * ARGB8888 (RGB888, DATA_FMT = 101) and YUV422 (DATA_FMT = 001) only.  The
 * caller converts RGB565 to XRGB8888 first (suniv_fe_convert_rgb565).
 *
 * Output always goes to DEBE as packed XRGB8888.  The board-verified
 * Allwinner BSP RGB layer path uses OUTPUT_FMT.DATA_FMT = 001 with
 * BYTE_SEQ = 1 (register value 0x101), matching the DEBE layer format 1001
 * (padding:8/R:8/G:8/B:8) used by suniv_display.c.  This combination was
 * confirmed on hardware: the input colour bars map to the expected DEBE
 * channels once the source byte order is correct.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/drivers/display/suniv_display.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "display_suniv_fe.h"
#include "display_suniv_fe_coef.h"

/* DEFE registers (F1C200s manual 5.2.4). */
#define FE_EN			0x000U
#define FE_EN_EN		BIT(0)
#define FE_FRM_CTRL		0x004U
#define FE_FRM_COEF_ACCESS	BIT(23)
#define FE_FRM_FRM_START	BIT(16)
#define FE_FRM_REG_RDY		BIT(0)
#define FE_BYPASS		0x008U
#define FE_BYPASS_CSC		BIT(1)
#define FE_BUF_ADDR0		0x020U
#define FE_TB_OFF0		0x030U
#define FE_LINESTRD0		0x040U
#define FE_INPUT_FMT		0x04cU
#define FE_INPUT_BYTE_SEQ	BIT(16)
#define FE_INPUT_MOD_INTERLEAVED	(1U << 8)
#define FE_INPUT_FMT_YUV422		(1U << 4)
#define FE_INPUT_FMT_RGB888		(5U << 4)
/* Pixel sequence (manual 5.2.5.16): 0 = BGRA, 1 = ARGB.  The board-verified
 * Allwinner BSP RGB layer path uses BYTE_SEQ = 1 and PS = 0. */
#define FE_INPUT_PS_BGRA		0U
/* Interleaved YUV422 pixel sequence: 1 = V0Y1U0Y0 per the manual, which is
 * the mapping Linux uses for DRM_FORMAT_YUYV (Y0 U0 Y1 V0 in memory). */
#define FE_INPUT_PS_YUYV		1U
#define FE_OUTPUT_FMT		0x05cU
#define FE_OUTPUT_BYTE_SEQ	BIT(8)
#define FE_OUTPUT_FMT_RGB8888	1U	/* interleaved RGB8888, BSP value */
#define FE_OUTPUT_FMT_XRGB8888	(FE_OUTPUT_BYTE_SEQ | FE_OUTPUT_FMT_RGB8888)
#define FE_CSC_COEF(n)		(0x070U + 4U * (n))
#define FE_INSIZE		0x100U
#define FE_OUTSIZE		0x104U
#define FE_HORZFACT		0x108U
#define FE_VERTFACT		0x10cU
#define FE_CH0_HORZCOEF0(n)	(0x400U + 4U * (n))
#define FE_CH0_VERTCOEF(n)	(0x500U + 4U * (n))
#define FE_CH1_HORZCOEF0(n)	(0x600U + 4U * (n))
#define FE_CH1_VERTCOEF(n)	(0x700U + 4U * (n))

#define FE_INPUT_MAX		2048U
#define FE_OUTPUT_MAX		1280U
#define FE_SCALE_DOWN_MAX	16U
#define FE_SCALE_UP_MAX		32U

static inline uint32_t suniv_fe_read(uintptr_t base, uint32_t off)
{
	return sys_read32(base + off);
}

static inline void suniv_fe_write(uintptr_t base, uint32_t off, uint32_t val)
{
	sys_write32(val, base + off);
}

static uint32_t suniv_fe_size(uint16_t w, uint16_t h)
{
	return (((uint32_t)h - 1U) << 16) | ((uint32_t)w - 1U);
}

static uint32_t suniv_fe_factor(uint16_t src, uint16_t dst)
{
	/* 8.16 fixed point: integer part in 23:16, fraction in 15:0
	 * (manual 5.2.5.36/37).  The ratio is bounded by suniv_fe_check(). */
	return ((uint32_t)src << 16) / dst;
}

static uint32_t loaded_horz_off = UINT32_MAX;
static uint32_t loaded_vert_off = UINT32_MAX;

/*
 * Allwinner BSP coefficient block selection (DE_SCAL_Set_Scaling_Coef):
 * sc = (src << 3) / dst, then split into integer and fractional parts.
 * Block 1 is the 1:1/upscale table; larger integer ratios select smoother
 * tables.  The smooth level is 0 here.  The table has 16 blocks.
 */
static uint32_t suniv_fe_coef_offset(uint16_t src, uint16_t dst)
{
	uint32_t sc = ((uint32_t)src << 3) / dst;
	uint32_t int_part = sc >> 3;
	uint32_t frac = sc & 7U;

	switch (int_part) {
	case 0U:
		return 1U;
	case 1U:
		return 1U + frac;
	case 2U:
		return 1U + 8U + (frac >> 1);
	case 3U:
		return 1U + 8U + 4U;
	case 4U:
		return 1U + 8U + 4U + 1U;
	default:
		return 1U + 8U + 4U + 1U + 1U;
	}
}

/*
 * Load the 4-tap FIR tables for one frame.  The coefficient RAM is behind a
 * CPU-access mux; FRM_START and REG_RDY are preserved so a running frontend
 * does not stop.  0x480/0x680 are deliberately not written: they alias
 * 0x400/0x600 on F1C200s.
 */
static void suniv_fe_load_coef(uintptr_t base, uint32_t horz_off,
			       uint32_t vert_off)
{
	uint32_t frm = suniv_fe_read(base, FE_FRM_CTRL);

	suniv_fe_write(base, FE_FRM_CTRL, frm | FE_FRM_COEF_ACCESS);
	for (uint32_t i = 0U; i < SUNIV_FE_FIR_PHASES; i++) {
		uint32_t horz = suniv_fe_fir_coef[horz_off][i];
		uint32_t vert = suniv_fe_fir_coef[vert_off][i];

		suniv_fe_write(base, FE_CH0_HORZCOEF0(i), horz);
		suniv_fe_write(base, FE_CH1_HORZCOEF0(i), horz);
		suniv_fe_write(base, FE_CH0_VERTCOEF(i), vert);
		suniv_fe_write(base, FE_CH1_VERTCOEF(i), vert);
	}
	suniv_fe_write(base, FE_FRM_CTRL, frm & ~FE_FRM_COEF_ACCESS);
}

void suniv_fe_start(uintptr_t base)
{
	/* EN.BIST_EN resets to 1 (CPU owns the frontend RAM); the manual says
	 * it must be 0 while DEFE is in use.  Writing the whole register also
	 * clears any leftover FRM_START from an earlier session.  The scaler
	 * coefficients are selected per frame by suniv_fe_program_frame(). */
	loaded_horz_off = UINT32_MAX;
	loaded_vert_off = UINT32_MAX;
	suniv_fe_write(base, FE_EN, FE_EN_EN);
	suniv_fe_write(base, FE_FRM_CTRL, 0U);
}

int suniv_fe_program_frame(uintptr_t base, const struct suniv_fe_frame *frame)
{
	uint32_t horz_off = suniv_fe_coef_offset(frame->src_w, frame->dst_w);
	uint32_t vert_off = suniv_fe_coef_offset(frame->src_h, frame->dst_h);
	uint32_t input_fmt;
	uint32_t frm;

	if (horz_off != loaded_horz_off || vert_off != loaded_vert_off) {
		suniv_fe_load_coef(base, horz_off, vert_off);
		loaded_horz_off = horz_off;
		loaded_vert_off = vert_off;
	}

	if (frame->fmt == SUNIV_FE_INPUT_YUYV) {
		input_fmt = FE_INPUT_MOD_INTERLEAVED | FE_INPUT_FMT_YUV422 |
			    FE_INPUT_PS_YUYV;
		suniv_fe_write(base, FE_BYPASS, 0U);
		for (uint32_t i = 0U; i < 12U; i++) {
			suniv_fe_write(base, FE_CSC_COEF(i),
				       suniv_fe_bt601_yuv2rgb_coef[i]);
		}
	} else {
		input_fmt = FE_INPUT_BYTE_SEQ | FE_INPUT_MOD_INTERLEAVED |
			    FE_INPUT_FMT_RGB888 | FE_INPUT_PS_BGRA;
		/* RGB in, RGB out: the CSC engine must be bypassed (manual
		 * 5.2.5.3: bypass only when input and output are both RGB). */
		suniv_fe_write(base, FE_BYPASS, FE_BYPASS_CSC);
	}

	suniv_fe_write(base, FE_BUF_ADDR0, frame->src_addr);
	suniv_fe_write(base, FE_TB_OFF0, 0U);
	suniv_fe_write(base, FE_LINESTRD0, frame->src_stride);
	suniv_fe_write(base, FE_INPUT_FMT, input_fmt);
	suniv_fe_write(base, FE_OUTPUT_FMT, FE_OUTPUT_FMT_XRGB8888);
	suniv_fe_write(base, FE_INSIZE, suniv_fe_size(frame->src_w, frame->src_h));
	suniv_fe_write(base, FE_OUTSIZE, suniv_fe_size(frame->dst_w, frame->dst_h));
	suniv_fe_write(base, FE_HORZFACT, suniv_fe_factor(frame->src_w, frame->dst_w));
	suniv_fe_write(base, FE_VERTFACT, suniv_fe_factor(frame->src_h, frame->dst_h));

	/* Publish the new register set for the next frame, then start it.
	 * Both writes are read-modify-write so FRM_START is never cleared. */
	frm = suniv_fe_read(base, FE_FRM_CTRL);
	frm &= ~FE_FRM_COEF_ACCESS;
	frm |= FE_FRM_REG_RDY;
	suniv_fe_write(base, FE_FRM_CTRL, frm);

	frm = suniv_fe_read(base, FE_FRM_CTRL);
	frm |= FE_FRM_FRM_START;
	suniv_fe_write(base, FE_FRM_CTRL, frm);

	return 0;
}

void suniv_fe_stop(uintptr_t base)
{
	/* FRM_START = 0 resets the state machine and data paths; EN = 0 also
	 * gates the frontend clock (manual 5.2.5.1/5.2.5.2). */
	suniv_fe_write(base, FE_FRM_CTRL, 0U);
	suniv_fe_write(base, FE_EN, 0U);
}

int suniv_fe_check(uint32_t api_fmt, uint16_t src_w, uint16_t src_h,
		   uint16_t dst_w, uint16_t dst_h)
{
	if (src_w == 0U || src_h == 0U || dst_w == 0U || dst_h == 0U) {
		return -EINVAL;
	}
	if (src_w > FE_INPUT_MAX || src_h > FE_INPUT_MAX ||
	    dst_w > FE_OUTPUT_MAX || dst_h > FE_OUTPUT_MAX) {
		return -EINVAL;
	}
	/* 1/16x to 32x per direction (manual 5.2.2). */
	if ((uint32_t)src_w > (uint32_t)dst_w * FE_SCALE_DOWN_MAX ||
	    (uint32_t)dst_w > (uint32_t)src_w * FE_SCALE_UP_MAX ||
	    (uint32_t)src_h > (uint32_t)dst_h * FE_SCALE_DOWN_MAX ||
	    (uint32_t)dst_h > (uint32_t)src_h * FE_SCALE_UP_MAX) {
		return -EINVAL;
	}
	if (api_fmt == SUNIV_DISPLAY_FMT_YUYV) {
		/* Packed 4:2:2 pairs two pixels per chroma sample. */
		if ((src_w & 1U) != 0U) {
			return -EINVAL;
		}
		return 0;
	}
	if (api_fmt != SUNIV_DISPLAY_FMT_RGB565) {
		return -ENOTSUP;
	}
	return 0;
}

void suniv_fe_convert_rgb565(const void *src, void *dst, uint16_t w, uint16_t h)
{
	const uint16_t *in = src;
	uint32_t *out = dst;
	size_t count = (size_t)w * h;

	/* RGB565 words use the CPU's native byte order, matching the DEBE 1:1
	 * scanout path.  XRGB8888 is stored as a little-endian 0x00RRGGBB
	 * word, i.e. B,G,R,0x00 bytes.  A producer that delivers the high
	 * byte first (for example a big-endian camera stream) must byte-swap
	 * before calling this function. */
	for (size_t i = 0U; i < count; i++) {
		uint32_t pixel = in[i];
		uint32_t r = (pixel >> 11) & 0x1fU;
		uint32_t g = (pixel >> 5) & 0x3fU;
		uint32_t b = pixel & 0x1fU;

		r = (r << 3) | (r >> 2);
		g = (g << 2) | (g >> 4);
		b = (b << 3) | (b >> 2);
		out[i] = (r << 16) | (g << 8) | b;
	}
}
