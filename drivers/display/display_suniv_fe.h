/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv DE1.0 frontend (DEFE) register-level interface.
 *
 * This is a private interface between display_suniv.c (which owns the DEBE
 * layer, the VSYNC handshake and the display API) and display_suniv_fe.c
 * (which owns the DEFE registers).  It is not part of the public API.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_DISPLAY_SUNIV_FE_H_
#define ZEPHYR_DRIVERS_DISPLAY_DISPLAY_SUNIV_FE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Hardware input formats accepted by the DE1.0 frontend input stage. */
enum suniv_fe_input {
	/* Packed 32-bit B,G,R,unused bytes; word 0x00RRGGBB (DRM XRGB8888). */
	SUNIV_FE_INPUT_XRGB8888 = 0,
	/* Packed YUYV, 2 bytes per pixel, 16 bytes per 4 pixels. */
	SUNIV_FE_INPUT_YUYV = 1,
	/* Semi-planar YUV420: plane 0 = Y, plane 1 = interleaved U,V. */
	SUNIV_FE_INPUT_NV12 = 2,
	/* Planar YUV420: plane 0 = Y, plane 1 = U, plane 2 = V. */
	SUNIV_FE_INPUT_YUV420 = 3,
	/* Semi-planar YUV420 in the MB32 32x32/32x64 tile layout. */
	SUNIV_FE_INPUT_NV12_TILED = 4,
	/* Semi-planar YUV422 in the MB32 tile layout: luma in 32x32-pixel
	 * tiles, chroma in 32x32-pixel tiles (measured in luma coordinates). */
	SUNIV_FE_INPUT_NV16_TILED = 5,
};

struct suniv_fe_frame {
	uint32_t src_addr[3];
	uint32_t src_stride[3];	/* bytes per line; tiled: aligned pitch */
	uint16_t src_w;
	uint16_t src_h;
	uint16_t dst_w;
	uint16_t dst_h;
	enum suniv_fe_input fmt;
};

/**
 * @brief Enable the frontend and reset its frame state.
 *
 * Must be called once before the first suniv_fe_program_frame() and after
 * every suniv_fe_stop().  The scaler coefficient RAM is selected and loaded
 * by suniv_fe_program_frame() when the source/destination ratio changes.
 *
 * @param base DEFE register base (devicetree "defe" region).
 */
void suniv_fe_start(uintptr_t base);

/**
 * @brief Program one frame and start its processing.
 *
 * All size/stride/format/address registers are double buffered; REG_RDY_EN
 * publishes them and FRM_START starts the new frame.  The caller must have
 * called suniv_fe_start() first.  If the ratio differs from the previous
 * frame, the 4-tap FIR tables are selected from the Allwinner BSP table and
 * loaded while COEF_ACCESS_CTRL is set.  The caller must have flushed the
 * source buffer from the data cache if the CPU wrote it.
 *
 * @retval 0 Always (register writes cannot fail).
 */
int suniv_fe_program_frame(uintptr_t base, const struct suniv_fe_frame *frame);

/**
 * @brief Program one frame for DEFE write-back and start it.
 *
 * Same input/scale/CSC programming as suniv_fe_program_frame(), but disables
 * the output to the image path (FRM_CTRL.OUT_CTRL = 1), enables write-back
 * (FRM_CTRL.WB_EN = 1) and stores the scaled/CSC result at @p dst_addr.
 * The output format is the same packed 32-bit layout the direct path feeds
 * to the DEBE: word 0xAARRGGBB with A = 0xff (little-endian bytes B,G,R,A),
 * tightly packed (stride = dst_w * 4).  The frontend
 * must be enabled with suniv_fe_start() first.  The caller must have cleaned
 * the source and destination cache ranges.
 *
 * @retval 0 Always (register writes cannot fail).
 */
int suniv_fe_program_writeback(uintptr_t base, const struct suniv_fe_frame *frame,
			       uint32_t dst_addr);

/**
 * @brief Wait for the write-back started by suniv_fe_program_writeback().
 *
 * Polls the write-back status/interrupt status and returns when the frame
 * has completed.  On timeout the frontend is reset and disabled.
 *
 * @param timeout_ms Timeout in milliseconds.
 * @retval 0 Write-back completed.
 * @retval -ETIMEDOUT Write-back did not complete and the frontend was stopped.
 */
int suniv_fe_wait_writeback(uintptr_t base, uint32_t timeout_ms);

/**
 * @brief Reset and disable the frontend (FRM_START = 0, EN = 0).
 */
void suniv_fe_stop(uintptr_t base);

/**
 * @brief Validate API dimensions and format against DE1.0 limits.
 *
 * Limits from the F1C200s user manual 5.2.2: input up to 2048x2048, output
 * up to 1280x1280, scaling ratio 1/16x to 32x.  YUYV needs an even width;
 * NV12 and YUV420 need even width and height.
 *
 * @retval 0 Valid.
 * @retval -EINVAL Invalid dimensions or scaling ratio.
 * @retval -ENOTSUP Unsupported format.
 */
int suniv_fe_check(uint32_t api_fmt, uint16_t src_w, uint16_t src_h,
		   uint16_t dst_w, uint16_t dst_h);

/**
 * @brief Size of the XRGB8888 staging buffer for an RGB565 source frame.
 */
static inline size_t suniv_fe_xrgb8888_bytes(uint16_t w, uint16_t h)
{
	return (size_t)w * (size_t)h * 4U;
}

/**
 * @brief Convert packed RGB565 to XRGB8888 for the frontend input stage.
 *
 * The DE1.0 frontend has no RGB565 input format (manual 5.2.2 and
 * INPUT_FMT.DATA_FMT), so RGB565 sources are expanded on the CPU.  The
 * source words use the CPU's native byte order, matching the DEBE 1:1
 * scanout path; a big-endian producer must byte-swap first.  @p src_stride
 * is the source pitch in bytes; the destination is tightly packed.
 */
void suniv_fe_convert_rgb565(const void *src, uint32_t src_stride,
			     void *dst, uint16_t w, uint16_t h);

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_SUNIV_FE_H_ */
