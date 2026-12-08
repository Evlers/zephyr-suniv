/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv display driver-specific diagnostics for acceptance tests.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_
#define ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>

/* Source pixel formats accepted by suniv_display_present_rect(). */
#define SUNIV_DISPLAY_FMT_RGB565	0x01U
#define SUNIV_DISPLAY_FMT_YUYV		0x02U

struct suniv_display_stats {
	uint32_t frame_count;
	uint32_t swap_count;
	uint32_t vsync_count;
	uint32_t vsync_timeouts;
	uint32_t debe_load_timeouts;
	uint32_t frame_drops;
	uint32_t dma_copy_count;
	uint32_t dma_fallback_count;
	uint32_t fe_frames;
	uint32_t fe_conversions;
	uint32_t fe_errors;
	uint8_t front;
	uint8_t back;
	uint8_t brightness;
	bool blanked;
};

int suniv_display_get_stats(const struct device *dev, struct suniv_display_stats *stats);

/**
 * @brief Enable or disable the TCON FRM (dither) stage at runtime.
 *
 * Enabling applies the FRM_CTL value for the panel-format devicetree
 * property; disabling writes TCON_FRM_CTL = 0.  At init the stage is left
 * off when both the framebuffer and the panel are RGB565 (the source has
 * no extra precision, so dithering only adds a slight colour shift); it is
 * enabled otherwise.  Enabling still forces the panel-format value, so an
 * A/B comparison remains possible on every board.
 *
 * @param dev    Display device.
 * @param enable true to enable dithering, false to disable it.
 *
 * @retval 0 Success.
 * @retval -EINVAL dev is NULL.
 * @retval -EAGAIN Display is not started.
 */
int suniv_display_set_dither(const struct device *dev, bool enable);

/** @brief Return whether the TCON dither stage is currently enabled. */
bool suniv_display_get_dither(const struct device *dev);

/**
 * @brief Present an externally allocated RGB565 frame at the next VSYNC.
 *
 * The buffer must match the panel resolution and pitch and contain RGB565
 * data, for example a captured CSI frame.  The DEBE scans it directly; no
 * copy is made.  The driver cleans the buffer from the CPU data cache before
 * switching scanout.  The caller must keep the buffer alive while it can
 * still be scanned.
 *
 * This bypasses the driver's internal front/back framebuffers: they are not
 * updated, so a later partial display_write() or display_read() has a stale
 * baseline until a full-frame write (or clear) is issued.  The display must
 * already be unblanked with display_blanking_off().
 *
 * @param dev Display device.
 * @param fb  32-byte aligned frame buffer, width * height * 2 bytes.
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid argument.
 * @retval -EAGAIN Display is blanked.
 * @retval -EIO Display engine fault.
 * @retval -ETIMEDOUT No VSYNC or DEBE load timeout.
 */
int suniv_display_present(const struct device *dev, const void *fb);

/**
 * @brief Present and scale an externally allocated frame through the DEFE.
 *
 * The DE1.0 frontend scales the source into the destination rectangle and
 * feeds DEBE LAYER0 through its video channel, replacing the layer's SDRAM
 * source.  There is no copy of the scaled result: the frontend streams the
 * pixels into the backend.  The display must already be unblanked.
 *
 * Source formats:
 * - SUNIV_DISPLAY_FMT_RGB565: packed rows, pitch = src_w * 2.  The words
 *   use the CPU's native byte order, matching the DEBE 1:1 scanout path.
 *   The DE1.0 frontend has no RGB565 input stage (F1C200s manual 5.2.2), so
 *   the driver expands the frame to XRGB8888 in an internal buffer first.
 *   That costs one CPU pass per frame and needs CONFIG_HEAP_MEM_POOL_SIZE
 *   large enough for src_w * src_h * 4 bytes; -ENOMEM is returned otherwise.
 * - SUNIV_DISPLAY_FMT_YUYV: packed rows, pitch = src_w * 2, even width.
 *   The frontend performs BT.601 YUV-to-RGB in hardware.  The driver cleans
 *   the source range from the CPU cache before the frontend reads it.  This
 *   path has not been exercised on hardware yet.
 *
 * When the source matches the panel and the destination is the whole
 * panel, the call is identical to suniv_display_present(): the original
 * zero-copy DEBE scanout is used and the frontend stays off.
 *
 * While the DEFE is active, the driver's internal framebuffers are not
 * being scanned.  Any other display API call (write, clear, present,
 * blanking) first stops the frontend and restores LAYER0 to 1:1 RGB565
 * scanout.  After this function returns, the caller must not modify the
 * source buffer until a later call has moved the frontend to another one.
 *
 * @param dev   Display device.
 * @param fb    32-byte aligned packed source frame.
 * @param fmt   SUNIV_DISPLAY_FMT_RGB565 or SUNIV_DISPLAY_FMT_YUYV.
 * @param src_w Source width in pixels.
 * @param src_h Source height in pixels.
 * @param dst_x Layer X position on the panel.
 * @param dst_y Layer Y position on the panel.
 * @param dst_w Scaled width in pixels (source width output).
 * @param dst_h Scaled height in pixels (source height output).
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid dimensions, position or scaling ratio.
 * @retval -ENOTSUP Unsupported format or CONFIG_DISPLAY_SUNIV_FE disabled.
 * @retval -ENOMEM No heap for the RGB565 staging buffer.
 * @retval -EAGAIN Display is blanked.
 * @retval -EIO Display engine fault.
 * @retval -ETIMEDOUT No VSYNC or DEBE load timeout.
 */
int suniv_display_present_rect(const struct device *dev, const void *fb,
			       uint32_t fmt, uint16_t src_w, uint16_t src_h,
			       uint16_t dst_x, uint16_t dst_y,
			       uint16_t dst_w, uint16_t dst_h);

#endif /* ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_ */
