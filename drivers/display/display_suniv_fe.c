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
 *   (manual 5.2.5.1), and must be set again to return RAM to the CPU.
 * - HORZPHASE/VERTPHASE (0x110/0x114/0x118 and the CH1 set) and the CH1
 *   size/factor registers (0x200..0x20c) are not described by the F1C200s
 *   manual at all, but they are present in the DE1.0 register map (see the
 *   F1C200s BSP headers) and are programmed as in the mainline Linux
 *   sun4i_frontend driver: phase 0x000 for luma, 0xfc000 for chroma on
 *   multi-plane YUV inputs.  Single-plane inputs leave the phase registers
 *   untouched (as before).
 * - The F1C200s horizontal FIR is 32 phases x 4 taps (manual 5.2.2), not
 *   the 8-tap filter used by the A23/A33-class DE.  The 0x480/0x680
 *   "second bank" addresses alias 0x400/0x600 on this SoC (verified on
 *   hardware: a write to 0x480 reads back at 0x400), so only the 4-tap
 *   table from the Allwinner BSP is loaded.  The Linux 8-tap table would
 *   overwrite the first bank with taps 4..7 and leave many phases at zero,
 *   which shows up as black lines between coloured pixels.
 *
 * The frontend has no RGB565 input format: INPUT_FMT supports packed
 * ARGB8888 (RGB888, DATA_FMT = 101), interleaved YUV422, planar and
 * UV-combined YUV420/422/411 and the MB32 tile-based variants (manual
 * 5.2.5.16).  The caller converts RGB565 to XRGB8888 first
 * (suniv_fe_convert_rgb565).  Multi-plane YUV inputs use the channel 1
 * scaler registers (0x200..0x218, absent from the F1C200s user manual but
 * present in the DE1.0 register map and programmed as in the mainline
 * Linux sun4i frontend driver).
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
#include <zephyr/kernel.h>
#include <zephyr/drivers/display/suniv_display.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "display_suniv_fe.h"
#include "display_suniv_fe_coef.h"

/* DEFE registers (F1C200s manual 5.2.4). */
#define FE_EN			0x000U
#define FE_EN_BIST_EN		BIT(31)
#define FE_EN_EN		BIT(0)
#define FE_FRM_CTRL		0x004U
#define FE_FRM_COEF_ACCESS	BIT(23)
#define FE_FRM_FRM_START	BIT(16)
#define FE_FRM_OUT_CTRL		BIT(11)
#define FE_FRM_WB_EN		BIT(2)
#define FE_FRM_REG_RDY		BIT(0)
#define FE_BYPASS		0x008U
#define FE_BYPASS_CSC		BIT(1)
#define FE_BUF_ADDR(n)		(0x020U + 4U * (n))
#define FE_TB_OFF(n)		(0x030U + 4U * (n))
#define FE_LINESTRD(n)		(0x040U + 4U * (n))
#define FE_TB_OFF_X1(x1)	((uint32_t)(x1) << 16)
#define FE_INPUT_FMT		0x04cU
#define FE_INPUT_BYTE_SEQ	BIT(16)
#define FE_INPUT_MOD_PLANAR		(0U << 8)
#define FE_INPUT_MOD_INTERLEAVED	(1U << 8)
#define FE_INPUT_MOD_UV_COMBINED	(2U << 8)
#define FE_INPUT_MOD_MB32_PLANAR	(4U << 8)
#define FE_INPUT_MOD_MB32_UV_COMBINED	(6U << 8)
#define FE_INPUT_FMT_YUV422		(1U << 4)
#define FE_INPUT_FMT_YUV420		(2U << 4)
#define FE_INPUT_FMT_RGB888		(5U << 4)
/* Pixel sequence (manual 5.2.5.16): 0 = BGRA, 1 = ARGB.  The board-verified
 * Allwinner BSP RGB layer path uses BYTE_SEQ = 1 and PS = 0. */
#define FE_INPUT_PS_BGRA		0U
/* Interleaved YUV422 pixel sequence: 1 = V0Y1U0Y0 per the manual, which is
 * the mapping Linux uses for DRM_FORMAT_YUYV (Y0 U0 Y1 V0 in memory). */
#define FE_INPUT_PS_YUYV		1U
/* UV-combined pixel sequence: 0 = V1U1V0U0, i.e. U0 V0 U1 V1 in memory
 * (NV12); 1 = V0 U0 V1 U1 (NV21). */
#define FE_INPUT_PS_UV			0U
#define FE_OUTPUT_FMT		0x05cU
#define FE_OUTPUT_BYTE_SEQ	BIT(8)
#define FE_OUTPUT_FMT_RGB8888	1U	/* interleaved RGB8888, BSP value */
#define FE_OUTPUT_FMT_XRGB8888	(FE_OUTPUT_BYTE_SEQ | FE_OUTPUT_FMT_RGB8888)
#define FE_WB_ADDR		0x050U
#define FE_INT_EN		0x060U
#define FE_INT_EN_WB		BIT(7)
#define FE_INT_STATUS		0x064U
#define FE_INT_STATUS_WB	BIT(7)
#define FE_STATUS		0x068U
#define FE_STATUS_WB		BIT(1)
#define FE_CSC_COEF(n)		(0x070U + 4U * (n))
#define FE_INSIZE		0x100U
#define FE_OUTSIZE		0x104U
#define FE_HORZFACT		0x108U
#define FE_VERTFACT		0x10cU
/* Channel 1 (chroma) scaler registers.  They are missing from the F1C200s
 * user manual register list but exist in the DE1.0 map (see the F1C200s
 * BSP headers) and are programmed as in Linux sun4i_frontend.c. */
#define FE_CH1_INSIZE		0x200U
#define FE_CH1_OUTSIZE		0x204U
#define FE_CH1_HORZFACT		0x208U
#define FE_CH1_VERTFACT		0x20cU
#define FE_CH0_HORZPHASE	0x110U
#define FE_CH0_VERTPHASE0	0x114U
#define FE_CH0_VERTPHASE1	0x118U
#define FE_CH1_HORZPHASE	0x210U
#define FE_CH1_VERTPHASE0	0x214U
#define FE_CH1_VERTPHASE1	0x218U
/* Phase values used by the mainline Linux driver for the A10 frontend. */
#define FE_PHASE_LUMA		0x000U
#define FE_PHASE_CHROMA		0xfc000U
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
	loaded_horz_off = UINT32_MAX;
	loaded_vert_off = UINT32_MAX;
	suniv_fe_write(base, FE_EN, FE_EN_EN);
	suniv_fe_write(base, FE_FRM_CTRL, 0U);
}

/* JPEG YCbCr -> RGB, hardware row order G/R/B. Signed Q10 factors
 * and Q4 offsets, with chroma centered on 128 and no luma pedestal.
 */
static const uint32_t suniv_fe_jpeg_yuv2rgb_coef[12] = {
	1024U, 0x1ea0U, 0x1d25U, 2166U,
	1024U, 0U,      1436U,   0x34c8U,
	1024U, 1815U,   0U,      0x31d2U,
};

static void suniv_fe_program_setup(uintptr_t base,
					const struct suniv_fe_frame *frame)
{
	uint32_t horz_off = suniv_fe_coef_offset(frame->src_w, frame->dst_w);
	uint32_t vert_off = suniv_fe_coef_offset(frame->src_h, frame->dst_h);
	uint32_t input_fmt;
	bool yuv = true;
	bool tiled = false;
	uint32_t planes = 1U;
	uint32_t chroma_vsub = 2U;

	if (horz_off != loaded_horz_off || vert_off != loaded_vert_off) {
		suniv_fe_load_coef(base, horz_off, vert_off);
		loaded_horz_off = horz_off;
		loaded_vert_off = vert_off;
	}

	switch (frame->fmt) {
	case SUNIV_FE_INPUT_YUYV:
		input_fmt = FE_INPUT_MOD_INTERLEAVED | FE_INPUT_FMT_YUV422 |
			    FE_INPUT_PS_YUYV;
		break;
	case SUNIV_FE_INPUT_NV12:
		input_fmt = FE_INPUT_MOD_UV_COMBINED | FE_INPUT_FMT_YUV420 |
			    FE_INPUT_PS_UV;
		planes = 2U;
		break;
	case SUNIV_FE_INPUT_YUV420:
		input_fmt = FE_INPUT_MOD_PLANAR | FE_INPUT_FMT_YUV420 |
			    FE_INPUT_PS_UV;
		planes = 3U;
		break;
	case SUNIV_FE_INPUT_NV12_TILED:
		input_fmt = FE_INPUT_MOD_MB32_UV_COMBINED |
			    FE_INPUT_FMT_YUV420 | FE_INPUT_PS_UV;
		planes = 2U;
		tiled = true;
		break;
	case SUNIV_FE_INPUT_NV16_TILED:
		input_fmt = FE_INPUT_MOD_MB32_UV_COMBINED |
			    FE_INPUT_FMT_YUV422 | FE_INPUT_PS_UV;
		planes = 2U;
		tiled = true;
		chroma_vsub = 1U;
		break;
	default:
		input_fmt = FE_INPUT_BYTE_SEQ | FE_INPUT_MOD_INTERLEAVED |
			    FE_INPUT_FMT_RGB888 | FE_INPUT_PS_BGRA;
		yuv = false;
		break;
	}

	if (yuv) {
		const uint32_t *coef = frame->full_range ? suniv_fe_jpeg_yuv2rgb_coef :
							    suniv_fe_bt601_yuv2rgb_coef;

		suniv_fe_write(base, FE_BYPASS, 0U);
		for (uint32_t i = 0U; i < 12U; i++) {
			suniv_fe_write(base, FE_CSC_COEF(i), coef[i]);
		}
	} else {
		/* RGB in, RGB out: the CSC engine must be bypassed (manual
		 * 5.2.5.3: bypass only when input and output are both RGB). */
		suniv_fe_write(base, FE_BYPASS, FE_BYPASS_CSC);
	}

	for (uint32_t i = 0U; i < 3U; i++) {
		uint32_t addr = 0U;
		uint32_t stride = 0U;
		uint32_t tb_off = 0U;

		if (i < planes) {
			addr = frame->src_addr[i];
			if (tiled) {
				/* Linux sun4i_frontend.c: distance from the
				 * start of the end line of one tile to the
				 * start of the first line of the tile below,
				 * for a 32-byte-wide tile grid. */
				stride = (frame->src_stride[i] - 31U) * 32U;
				tb_off = FE_TB_OFF_X1((frame->src_w - 1U) & 31U);
			} else {
				stride = frame->src_stride[i];
			}
		}
		suniv_fe_write(base, FE_BUF_ADDR(i), addr);
		suniv_fe_write(base, FE_TB_OFF(i), tb_off);
		suniv_fe_write(base, FE_LINESTRD(i), stride);
	}

	if (planes > 1U) {
		uint16_t chroma_w = (uint16_t)DIV_ROUND_UP(frame->src_w, 2U);
		uint16_t chroma_h =
			(uint16_t)DIV_ROUND_UP(frame->src_h, chroma_vsub);

		suniv_fe_write(base, FE_CH1_INSIZE,
			       suniv_fe_size(chroma_w, chroma_h));
		suniv_fe_write(base, FE_CH1_OUTSIZE,
			       suniv_fe_size(frame->dst_w, frame->dst_h));
		suniv_fe_write(base, FE_CH1_HORZFACT,
			       suniv_fe_factor(chroma_w, frame->dst_w));
		suniv_fe_write(base, FE_CH1_VERTFACT,
			       suniv_fe_factor(chroma_h, frame->dst_h));
		suniv_fe_write(base, FE_CH0_HORZPHASE, FE_PHASE_LUMA);
		suniv_fe_write(base, FE_CH0_VERTPHASE0, FE_PHASE_LUMA);
		suniv_fe_write(base, FE_CH0_VERTPHASE1, FE_PHASE_LUMA);
		suniv_fe_write(base, FE_CH1_HORZPHASE, FE_PHASE_CHROMA);
		suniv_fe_write(base, FE_CH1_VERTPHASE0, FE_PHASE_CHROMA);
		suniv_fe_write(base, FE_CH1_VERTPHASE1, FE_PHASE_CHROMA);
	}

	suniv_fe_write(base, FE_INPUT_FMT, input_fmt);
	suniv_fe_write(base, FE_OUTPUT_FMT, FE_OUTPUT_FMT_XRGB8888);
	suniv_fe_write(base, FE_INSIZE, suniv_fe_size(frame->src_w, frame->src_h));
	suniv_fe_write(base, FE_OUTSIZE, suniv_fe_size(frame->dst_w, frame->dst_h));
	suniv_fe_write(base, FE_HORZFACT, suniv_fe_factor(frame->src_w, frame->dst_w));
	suniv_fe_write(base, FE_VERTFACT, suniv_fe_factor(frame->src_h, frame->dst_h));

}

static void suniv_fe_publish(uintptr_t base)
{
	uint32_t frm;

	/* Publish the new register set for the next frame, then start it.
	 * Both writes are read-modify-write so FRM_START is never cleared. */
	frm = suniv_fe_read(base, FE_FRM_CTRL);
	frm &= ~FE_FRM_COEF_ACCESS;
	frm |= FE_FRM_REG_RDY;
	suniv_fe_write(base, FE_FRM_CTRL, frm);

	frm = suniv_fe_read(base, FE_FRM_CTRL);
	frm |= FE_FRM_FRM_START;
	suniv_fe_write(base, FE_FRM_CTRL, frm);
}

int suniv_fe_wait_ready(uintptr_t base, uint32_t timeout_ms)
{
	uint32_t start = k_cycle_get_32();
	int64_t deadline = k_uptime_get() + timeout_ms;

	/* VBLANK precedes the shadow latch by part of a blanking interval.
	 * A scheduler tick can exceed that entire interval. Poll briefly
	 * with interrupts enabled, then sleep on a stalled or slower panel.
	 */
	while ((suniv_fe_read(base, FE_FRM_CTRL) & FE_FRM_REG_RDY) != 0U) {
		if (k_cycle_get_32() - start < k_us_to_cyc_ceil32(1000U)) {
			k_busy_wait(5);
		} else if (k_uptime_get() < deadline) {
			k_sleep(K_TICKS(1));
		} else {
			return -ETIMEDOUT;
		}
	}
	return 0;
}

void suniv_fe_flip(uintptr_t base, const struct suniv_fe_frame *frame)
{
	/* Unused planes are zeroed when preparing the frame. Publish all
	 * addresses in one shadow update without touching active filters.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(frame->src_addr); i++) {
		suniv_fe_write(base, FE_BUF_ADDR(i), frame->src_addr[i]);
	}
	suniv_fe_publish(base);
}

int suniv_fe_program_frame(uintptr_t base, const struct suniv_fe_frame *frame)
{
	suniv_fe_program_setup(base, frame);
	suniv_fe_publish(base);
	return 0;
}

int suniv_fe_program_writeback(uintptr_t base, const struct suniv_fe_frame *frame,
			       uint32_t dst_addr)
{
	uint32_t frm;

	suniv_fe_program_setup(base, frame);

	/* Take the write-back path: disable the image output, point the
	 * write-back address at the caller's buffer and enable the
	 * write-back end interrupt/status.  WB_EN is self-cleared when the
	 * frame starts; the completion is reported through FE_INT_STATUS. */
	suniv_fe_write(base, FE_WB_ADDR, dst_addr);
	suniv_fe_write(base, FE_INT_EN, FE_INT_EN_WB);
	suniv_fe_write(base, FE_INT_STATUS, FE_INT_STATUS_WB);

	frm = suniv_fe_read(base, FE_FRM_CTRL);
	frm &= ~FE_FRM_COEF_ACCESS;
	frm |= FE_FRM_REG_RDY | FE_FRM_OUT_CTRL | FE_FRM_WB_EN;
	suniv_fe_write(base, FE_FRM_CTRL, frm);

	frm = suniv_fe_read(base, FE_FRM_CTRL);
	frm |= FE_FRM_FRM_START;
	suniv_fe_write(base, FE_FRM_CTRL, frm);

	return 0;
}

int suniv_fe_wait_writeback(uintptr_t base, uint32_t timeout_ms)
{
	int64_t deadline = k_uptime_get() + (int64_t)timeout_ms;

	/* An idle engine can also mean the transfer never started. WB_END
	 * is sticky until acknowledged and was cleared before this frame.
	 */
	while ((suniv_fe_read(base, FE_INT_STATUS) & FE_INT_STATUS_WB) == 0U ||
	       (suniv_fe_read(base, FE_STATUS) & FE_STATUS_WB) != 0U) {
		if (k_uptime_get() >= deadline) {
			suniv_fe_write(base, FE_INT_EN, 0U);
			suniv_fe_stop(base);
			return -ETIMEDOUT;
		}
		k_busy_wait(100);
	}
	suniv_fe_write(base, FE_INT_EN, 0U);
	suniv_fe_write(base, FE_INT_STATUS, FE_INT_STATUS_WB);
	return 0;
}

void suniv_fe_stop(uintptr_t base)
{
	/* Stop the data path before giving SRAM back to the CPU. Writing
	 * zero to FE_EN alone gates the clock but leaves RAM with DEFE.
	 */
	suniv_fe_write(base, FE_FRM_CTRL, 0U);
	suniv_fe_write(base, FE_EN, FE_EN_BIST_EN);
	(void)suniv_fe_read(base, FE_EN);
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
	switch (api_fmt) {
	case SUNIV_DISPLAY_FMT_YUYV:
		/* Packed 4:2:2 pairs two pixels per chroma sample. */
		if ((src_w & 1U) != 0U) {
			return -EINVAL;
		}
		return 0;
	case SUNIV_DISPLAY_FMT_NV12:
	case SUNIV_DISPLAY_FMT_YUV420:
		/* 4:2:0 subsamples both directions. */
		if ((src_w & 1U) != 0U || (src_h & 1U) != 0U) {
			return -EINVAL;
		}
		return 0;
	case SUNIV_DISPLAY_FMT_RGB565:
	case SUNIV_DISPLAY_FMT_NV12_TILED:
	case SUNIV_DISPLAY_FMT_NV16_TILED:
		return 0;
	default:
		return -ENOTSUP;
	}
}

void suniv_fe_convert_rgb565(const void *src, uint32_t src_stride,
			     void *dst, uint16_t w, uint16_t h)
{
	uint32_t *out = dst;

	/* RGB565 words use the CPU's native byte order, matching the DEBE 1:1
	 * scanout path.  XRGB8888 is stored as a little-endian 0x00RRGGBB
	 * word, i.e. B,G,R,0x00 bytes.  A producer that delivers the high
	 * byte first (for example a big-endian camera stream) must byte-swap
	 * before calling this function.  Byte loads keep an arbitrary pitch
	 * from causing unaligned halfword accesses. */
	for (uint32_t y = 0U; y < h; y++) {
		const uint8_t *row = (const uint8_t *)src + (size_t)y * src_stride;
		uint32_t *out_row = out + (size_t)y * w;

		for (uint32_t x = 0U; x < w; x++) {
			uint32_t pixel = (uint32_t)row[2U * x] |
					 ((uint32_t)row[2U * x + 1U] << 8);
			uint32_t r = (pixel >> 11) & 0x1fU;
			uint32_t g = (pixel >> 5) & 0x3fU;
			uint32_t b = pixel & 0x1fU;

			r = (r << 3) | (r >> 2);
			g = (g << 2) | (g >> 4);
			b = (b << 3) | (b >> 2);
			out_row[x] = (r << 16) | (g << 8) | b;
		}
	}
}
