/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv video engine (VE) diagnostics and JPEG decoding.
 *
 * Call these functions from thread context. State queries and resets
 * serialize with in-flight hardware decodes.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video/suniv_ve_mjpeg.h>

/* Bring-up state reported by suniv_ve_get_info(). */
struct suniv_ve_info {
	uint32_t version;	/* VE_VERSION readback (bits 31:16 of 0x0f0) */
	uint32_t pll_rate;	/* PLL_VE rate in Hz */
	uint32_t sram_map;	/* system-control SRAM C1 mapping register */
	uint32_t irq_count;	/* VE interrupts seen since boot */
};

/**
 * @brief Read the VE bring-up state.
 *
 * @param dev  VE device.
 * @param info Output structure.
 *
 * @retval 0 Success.
 * @retval -EINVAL dev or info is NULL.
 * @retval -ENODEV Initialization or the most recent hardware reset failed.
 */
int suniv_ve_get_info(const struct device *dev, struct suniv_ve_info *info);

/**
 * @brief Reset the VE block through its CCU reset line.
 *
 * The clocks and the SRAM C1 mapping stay enabled; the version register is
 * re-read afterwards, so a reset can be used to validate the bring-up.  The
 * reset is serialized with the JPEG decoder mutex; a later decode reprograms
 * the engine from a clean state.
 *
 * @param dev VE device.
 *
 * @retval 0 Success.
 * @retval -EINVAL dev is NULL.
 * @retval -ENODEV Device not ready or invalid version after reset.
 * @return Other negative error from the reset controller on failure.
 */
int suniv_ve_reset(const struct device *dev);

/**
 * @brief Decode one baseline JPEG frame with the video engine.
 *
 * The decoder output uses the video engine's MB32 tile layout: luma is
 * stored in 32x32-pixel tiles at @p dst and chroma directly after the luma
 * plane at @p dst + luma_size.  The tile-row pitch is ALIGN(width, 32);
 * the luma plane occupies stride * ALIGN(height, 32) bytes.
 *
 * The chroma layout depends on the source subsampling, because this VE
 * generation can only produce 4:2:0 output for 4:2:0 input and 4:2:2
 * output for 4:2:2 or 4:4:4 input (the 4:4:4 case is downscaled by the
 * decoder):
 * - 4:2:0 input: NV12, chroma in 32x64-pixel (luma coordinates) tiles,
 *   chroma plane stride * ALIGN(ALIGN(height, 32), 64) / 2 bytes.
 *   Report SUNIV_VE_JPEG_OUT_NV12_TILED; usable with
 *   SUNIV_DISPLAY_FMT_NV12_TILED.
 * - 4:2:2 or 4:4:4 input: NV16, chroma in 32x32-pixel tiles, chroma plane
 *   stride * ALIGN(height, 32) bytes.  Report SUNIV_VE_JPEG_OUT_NV16_TILED;
 *   usable with SUNIV_DISPLAY_FMT_NV16_TILED.
 *
 * Supported input: baseline DCT (SOF0), 8-bit precision, 3 components,
 * 4:2:0 / 4:2:2 / 4:4:4 sampling, one interleaved scan with all three
 * components.  Missing Huffman tables are filled with the standard JPEG
 * Annex K defaults (common in MJPEG streams without DHT segments).  The
 * two chroma components must use equivalent DC and AC tables after
 * applying defaults. The source and decoded image must not overlap.
 * The source must be a complete frame starting with SOI and ending with
 * EOI and 16-byte aligned; the destination must be 1024-byte aligned (the
 * MB32 32x32-pixel tile size), otherwise the tiled output is shifted.
 * Progressive, non-interleaved scans, 4:2:2T sampling, missing or malformed
 * quantization tables and unsupported sampling factors return -ENOTSUP or
 * -EINVAL.  The caller must not reuse either buffer while the call runs.
 * The driver cleans the destination cache range before the VE writes it and
 * invalidates it after completion; it also cleans the source range before
 * the VE reads it, so no caller-side cache maintenance is required.
 * A hardware decode error or timeout disables the interrupt and resets the
 * VE block. After a failed reset the driver refuses new decodes until
 * suniv_ve_reset() succeeds.
 *
 * @param dev     VE device (must be ready).
 * @param src     JPEG frame bitstream (SOI..EOI).
 * @param src_len Number of bytes in @p src.
 * @param dst     Decoder output buffer (MB32 tiled NV12 or NV16, see above).
 * @param dst_len Size of @p dst in bytes.
 * @param result  Output geometry (optional, may be NULL).
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid buffers, malformed header, empty scan or missing EOI.
 * @retval -ENODEV Device not ready or hardware reset failed.
 * @retval -EFAULT Cache maintenance failed. The output must be discarded.
 * @retval -ENOTSUP Unsupported JPEG features or subsampling.
 * @retval -ENOSPC @p dst is smaller than the decoded frame requires.
 * @retval -EIO The video engine reported a decode error.
 * @retval -ETIMEDOUT The decoder did not complete in time.
 */
int suniv_ve_jpeg_decode(const struct device *dev,
			 const void *src, size_t src_len,
			 void *dst, size_t dst_len,
			 struct suniv_ve_jpeg_result *result);

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H_ */
