/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv DE1.0 frontend (DEFE) register-level interface.
 *
 * display_suniv_scale.c prepares the source and handles write-back.
 * display_suniv_be.c switches the frontend stream and layer routing
 * together. Only display_suniv_fe.c accesses the DEFE registers.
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
	/* Packed YUYV, 4 bytes per pair of pixels. */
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
	bool full_range;
};

/**
 * @brief Enable the frontend and reset its frame state.
 *
 * Call this before the first display or write-back operation and after
 * suniv_fe_stop(). The next frame setup reloads the scaler coefficients.
 *
 * @param base DEFE register base address.
 */
void suniv_fe_start(uintptr_t base);

/**
 * @brief Configure and start a frame for display through DEBE.
 *
 * Call suniv_fe_start() first and clean any source cache lines written
 * by the CPU. The frontend loads the FIR tables when the selected filter
 * changes. Wait for the register update before reusing the old source.
 *
 * @param base DEFE register base address.
 * @param frame Source planes, format, color range and scaling dimensions.
 *
 * @retval 0 Frame registers published.
 */
int suniv_fe_program_frame(uintptr_t base, const struct suniv_fe_frame *frame);

/**
 * @brief Wait for the frontend to latch the shadow registers.
 *
 * Poll briefly, then sleep between checks. The caller handles recovery
 * if the update times out.
 *
 * @param base DEFE register base address.
 * @param timeout_ms Timeout in milliseconds.
 *
 * @retval 0 The frontend cleared REG_RDY.
 * @retval -ETIMEDOUT The register update is still pending.
 */
int suniv_fe_wait_ready(uintptr_t base, uint32_t timeout_ms);

/**
 * @brief Publish new source plane addresses for the active display configuration.
 *
 * Keep the format, color range, strides, dimensions and layer routing
 * unchanged. Clean the new source cache lines before the update and
 * retain the previous source until VBLANK has occurred and
 * suniv_fe_wait_ready() has succeeded.
 *
 * @param base DEFE register base address.
 * @param frame New source addresses with unused planes set to zero.
 */
void suniv_fe_flip(uintptr_t base, const struct suniv_fe_frame *frame);

/**
 * @brief Configure and start a frame for write-back to memory.
 *
 * Call suniv_fe_start() first and clean the source and destination cache
 * ranges. The frontend scales and converts the frame as for display,
 * then writes tightly packed 0xffRRGGBB pixels at four bytes per pixel.
 * Call suniv_fe_wait_writeback() and invalidate the destination cache
 * lines before reading the output.
 *
 * @param base DEFE register base address.
 * @param frame Source planes, format, color range and scaling dimensions.
 * @param dst_addr Destination buffer address accessible to the frontend.
 *
 * @retval 0 Write-back registers published.
 */
int suniv_fe_program_writeback(uintptr_t base, const struct suniv_fe_frame *frame,
			       uint32_t dst_addr);

/**
 * @brief Wait for the write-back started by suniv_fe_program_writeback().
 *
 * Completion requires both the latched write-back event and an idle
 * write-back engine. A timeout stops the frontend.
 *
 * @param base DEFE register base address.
 * @param timeout_ms Timeout in milliseconds.
 *
 * @retval 0 Write-back completed.
 * @retval -ETIMEDOUT Write-back timed out and the frontend was stopped.
 */
int suniv_fe_wait_writeback(uintptr_t base, uint32_t timeout_ms);

/**
 * @brief Stop the frontend and release its SRAM to the CPU.
 *
 * @param base DEFE register base address.
 */
void suniv_fe_stop(uintptr_t base);

/**
 * @brief Validate the input format, dimensions and scaling ratios.
 *
 * The frontend accepts input up to 2048 x 2048 and output up to
 * 1280 x 1280, with scaling from 1/16 to 32 on each axis (manual 5.2.2).
 * YUYV requires an even input width. Linear NV12 and planar YUV420
 * require both input dimensions to be even.
 *
 * @param api_fmt Pixel format from the display API.
 * @param src_w Input width in pixels.
 * @param src_h Input height in pixels.
 * @param dst_w Output width in pixels.
 * @param dst_h Output height in pixels.
 *
 * @retval 0 The format and dimensions are supported.
 * @retval -EINVAL Invalid dimensions or scaling ratio.
 * @retval -ENOTSUP Unsupported input format.
 */
int suniv_fe_check(uint32_t api_fmt, uint16_t src_w, uint16_t src_h,
		   uint16_t dst_w, uint16_t dst_h);

/**
 * @brief Calculate the XRGB8888 staging buffer size for an RGB565 frame.
 *
 * @param w Frame width in pixels.
 * @param h Frame height in pixels.
 *
 * @return Size of the tightly packed buffer in bytes.
 */
static inline size_t suniv_fe_xrgb8888_bytes(uint16_t w, uint16_t h)
{
	return (size_t)w * (size_t)h * 4U;
}

/**
 * @brief Expand packed RGB565 pixels to XRGB8888 for frontend input.
 *
 * The frontend lacks a native RGB565 input format (manual 5.2.2).
 * Byte-swap big-endian source words before conversion.
 *
 * @param src Little-endian RGB565 source buffer.
 * @param src_stride Source row pitch in bytes.
 * @param dst Word-aligned output buffer of at least suniv_fe_xrgb8888_bytes() bytes.
 * @param w Frame width in pixels.
 * @param h Frame height in pixels.
 */
void suniv_fe_convert_rgb565(const void *src, uint32_t src_stride,
			     void *dst, uint16_t w, uint16_t h);

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_SUNIV_FE_H_ */
