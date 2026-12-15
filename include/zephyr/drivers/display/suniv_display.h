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
#include <zephyr/drivers/display.h>

/* Source pixel formats accepted by suniv_display_present_scaled(). */
#define SUNIV_DISPLAY_FMT_RGB565	0x01U
#define SUNIV_DISPLAY_FMT_YUYV		0x02U
/* Semi-planar YUV 4:2:0: plane 0 = Y, plane 1 = interleaved U,V. */
#define SUNIV_DISPLAY_FMT_NV12		0x03U
/* Planar YUV 4:2:0: plane 0 = Y, plane 1 = U, plane 2 = V. */
#define SUNIV_DISPLAY_FMT_YUV420	0x04U
/* NV12 in the video engine MB32 tile layout (32x32 luma tiles, 32x64
 * luma-coordinate chroma tiles). */
#define SUNIV_DISPLAY_FMT_NV12_TILED	0x05U
/* NV16 (4:2:2) in the video engine MB32 tile layout: 32x32 luma tiles and
 * 32x32 luma-coordinate chroma tiles (16 UV pairs per tile row). */
#define SUNIV_DISPLAY_FMT_NV16_TILED	0x06U

/* Source frame description for suniv_display_present_scaled(). */
struct suniv_display_frame {
	uint32_t fmt;		/* SUNIV_DISPLAY_FMT_* */
	const void *data[3];	/* plane 0 = packed/Y, 1 = U or UV, 2 = V */
	uint32_t stride[3];	/* bytes per line of each plane */
	uint16_t width;		/* source width in pixels */
	uint16_t height;	/* source height in pixels */
};

struct suniv_display_stats {
	uint32_t frame_count;
	/* Present submissions (historic name kept for the stats output). */
	uint32_t swap_count;
	uint32_t vsync_count;
	uint32_t vsync_timeouts;
	uint32_t debe_load_timeouts;
	uint32_t frame_drops;
	uint32_t dma_copy_count;
	uint32_t dma_fallback_count;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	uint32_t clean_cycles;
	uint32_t clean_count;
	/* Time in suniv_display_wait_presented(), all calls. */
	uint32_t vsync_wait_cycles;
	/* Calls that had to wait for the fence, and their time. */
	uint32_t vsync_wait_count;
	uint32_t vsync_wait_blocked_cycles;
	uint32_t vsync_wait_blocked_count;
	/* Time programming the DEBE address and LOAD_START. */
	uint32_t submit_cycles;
	uint32_t submit_count;
	uint32_t debe_load_cycles;
	uint32_t lap_count;
#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
	/* VSYNCs that followed a submission since the previous VSYNC. */
	uint32_t address_switch_count;
	/* Submissions replaced before a VSYNC. */
	uint32_t overwritten_count;
	uint32_t first_vsync_cycle;
	uint32_t last_vsync_cycle;
	/* Sum of submission intervals < 50 ms (scene setup excluded). */
	uint32_t active_cycles;
	uint32_t excluded_cycles;
	uint32_t gap_count;
#endif
#endif
	uint32_t fe_frames;
	uint32_t fe_conversions;
	uint32_t fe_errors;
	uint32_t fe_writebacks;
	uint32_t fe_writeback_errors;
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
 * @brief Set the DEBE LAYER0 global (layer-wide) alpha.
 *
 * This controls LAYER0, the primary layer owned by the display API.  The
 * coefficient is written through DEBE_LAY0_ATT_CTRL_RGE0 (ATTR0[31:24] value,
 * ATTR0[0] enable).  It is independent of the per-pixel alpha of an ARGB8888
 * framebuffer: both can be active at the same time.  With only LAYER0 enabled
 * the layer is blended against the DEBE backcolor; a second layer would be
 * the blending destination instead.  Overlay planes use the
 * alpha_enable/global_alpha fields of suniv_display_plane_configure().
 *
 * The write takes effect at the next DEBE register load and is honoured on
 * both the 1:1 SDRAM path and the DEFE video path.
 *
 * @param dev    Display device.
 * @param enable true to enable the coefficient, false for opaque scanout.
 * @param alpha  0..255; 255 is fully opaque, 0 shows only the backcolor.
 *
 * @retval 0 Success.
 * @retval -EINVAL dev is NULL.
 * @retval -EAGAIN Display is not started.
 * @retval -ETIMEDOUT DEBE register load did not complete.
 */
int suniv_display_set_global_alpha(const struct device *dev, bool enable,
				   uint8_t alpha);

/**
 * @brief Read the configured global alpha state.
 *
 * @param dev   Display device.
 * @param alpha Optional output for the last configured coefficient.
 *
 * @return true when the global alpha coefficient is enabled.
 */
bool suniv_display_get_global_alpha(const struct device *dev, uint8_t *alpha);

/**
 * @brief Configuration of one DEBE plane (LAYER1..LAYER3).
 *
 * LAYER0 is the primary display device and is not configured through this
 * API; its global alpha is controlled by suniv_display_set_global_alpha().
 * A plane scans an externally allocated framebuffer without copying or
 * scaling: width/height select both the source size and the on-screen size.
 * ARGB8888 uses its per-pixel alpha; global_alpha adds the layer-wide
 * coefficient.  Planes use DEBE pipe 1 while LAYER0 uses pipe 0, so a plane
 * with a higher priority value is blended on top of the primary layer.
 */
struct suniv_display_plane_cfg {
	/**
	 * Framebuffer address; must be 8-byte aligned, provide at least
	 * stride_px * height * bytes-per-pixel bytes and stay valid while the
	 * plane is enabled.
	 */
	const void *framebuffer;
	/** Top-left position on the panel, pixels. */
	uint16_t x;
	uint16_t y;
	/** Source and destination size, pixels. */
	uint16_t width;
	uint16_t height;
	/** Source line stride in pixels; 0 means width. */
	uint16_t stride_px;
	/** PIXEL_FORMAT_RGB_565, RGB_888, ARGB_8888 or XRGB_8888. */
	enum display_pixel_format format;
	/** Layer-wide alpha value, 0..255. */
	uint8_t global_alpha;
	/** Enable the layer-wide alpha coefficient. */
	bool alpha_enable;
	/** DEBE priority, 0..3; LAYER0 uses 0, use 1..3 to overlay it. */
	uint8_t priority;
	/** Enable the plane; false disables it (other fields ignored). */
	bool enable;
};

/**
 * @brief Configure or disable a DEBE plane.
 *
 * The write is committed at the next DEBE register load.  If the display is
 * blanked, the configuration is stored and programmed by blanking_off().
 * The framebuffer must be 8-byte aligned; the DEBE address is programmed in
 * bits and the low three byte-address bits are not preserved.  The driver
 * flushes the caller's framebuffer from the CPU data cache; the caller must
 * flush again after modifying the buffer in place.
 *
 * @param dev   Display device.
 * @param plane Plane index, 1..3.
 * @param cfg   Plane configuration.
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid device/plane/config or panel bounds.
 * @retval -ENOTSUP Unsupported pixel format.
 * @retval -EAGAIN Display is not started.
 * @retval -ETIMEDOUT DEBE register load did not complete.
 */
int suniv_display_plane_configure(const struct device *dev, uint8_t plane,
				  const struct suniv_display_plane_cfg *cfg);

/** Dirty rectangle for suniv_display_present_fb(), in panel pixels. */
struct suniv_display_rect {
	uint16_t x;
	uint16_t y;
	uint16_t w;
	uint16_t h;
};

/**
 * @brief Declare how many framebuffers the producer rotates.
 *
 * The driver does not allocate or otherwise track the framebuffers; the
 * count only selects the suniv_display_wait_presented() fence policy.  With
 * two buffers it waits for one VSYNC after the last present; with three or
 * more it allows count-1 frames in flight.  Call before the first present.
 *
 * @param dev   Display device.
 * @param count Number of buffers the producer rotates (at least 2).
 *
 * @retval 0 Success.
 * @retval -EINVAL dev is NULL or count is below 2.
 * @retval -EBUSY A frame was already presented.
 */
int suniv_display_set_present_buffers(const struct device *dev, uint8_t count);

/**
 * @brief Present a producer-owned framebuffer without waiting for VSYNC.
 *
 * Cleans the dirty area from the CPU data cache, programs the DEBE address
 * and starts a manual load.  The driver does not own or validate the buffer;
 * it must cover the panel and stay alive while it can still be scanned.  The
 * call does not wait: the producer must call suniv_display_wait_presented()
 * from the flush-wait callback before reusing the buffer.
 *
 * @param dev   Display device.
 * @param fb    Framebuffer to present.
 * @param dirty Area written since the previous present, or NULL when the
 *              whole framebuffer was updated.  NULL means the whole frame is
 *              cleaned; the rectangle never scales or repositions the buffer.
 *
 * @retval 0 Success.
 * @retval -EINVAL dev/fb is invalid or dirty exceeds the panel.
 * @retval -EAGAIN Display is blanked or not started.
 * @retval -EIO Display engine fault.
 */
int suniv_display_present_fb(const struct device *dev, const void *fb,
			     const struct suniv_display_rect *dirty);

/**
 * @brief Fence the last presented frame before reusing its buffer.
 *
 * With two framebuffers it waits until one VSYNC passed since the last
 * present.  With three or more it allows count-1 frames in flight.  The wait
 * time is accounted in the driver timing stats.
 *
 * @retval 0 The fence passed.
 * @retval -EINVAL dev is NULL.
 * @retval -EAGAIN Display is blanked or not started.
 * @retval -ETIMEDOUT No VSYNC before the configured timeout.
 */
int suniv_display_wait_presented(const struct device *dev);

/**
 * @brief Return the last buffer handed to the DEBE.
 *
 * NULL before the first present.  Blanking off restores this buffer and a
 * load-timeout recovery reprograms it.  With no internal framebuffer
 * (CONFIG_DISPLAY_SUNIV_INTERNAL_FB=n) there is no fallback before the first
 * present.
 */
const void *suniv_display_last_presented(const struct device *dev);

#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
/**
 * @brief Read back the DEBE LAYER0 address register (diagnostics).
 *
 * Returns the address currently programmed in the layer-0 registers, which
 * is the scanout buffer after a load has been acknowledged.
 */
const void *suniv_display_get_scan_buffer(const struct device *dev);
#endif /* CONFIG_DISPLAY_SUNIV_SWAP_STATS */

#if defined(CONFIG_DISPLAY_SUNIV_TEST_HOOKS)
/**
 * @brief Force the next blocking DEBE load to time out (test only).
 *
 * The following suniv_display_write()/clear()/blanking_off() load is given a
 * zero timeout, exercising the recovery path.  The recovery load itself uses
 * the normal timeout.
 */
void suniv_display_debug_fail_next_load(const struct device *dev);
#endif /* CONFIG_DISPLAY_SUNIV_TEST_HOOKS */

/**
 * @brief Present and scale an externally allocated frame through the DEFE.
 *
 * The DE1.0 frontend reads the source frame described by @p src, scales it
 * into the destination rectangle on the panel (@p dst_x, @p dst_y, @p dst_w
 * and @p dst_h) and converts its format, then streams it into the DEBE
 * layer selected by @p layer.  There is no copy of the scaled result.  The
 * display must already be unblanked.
 *
 * Layer 0 is the primary layer: the stream replaces LAYER0's SDRAM source,
 * so present_fb()/write()/clear() stop the frontend before they touch
 * LAYER0.  Layers 1..3 are overlay layers: LAYER0 keeps scanning its
 * framebuffer and the stream is composited above it (pipe 1, priority 1,
 * opaque XRGB8888).  While the stream feeds an overlay layer, presenting
 * LAYER0 frames does not stop it.  A layer that is consuming the stream
 * cannot be configured with suniv_display_plane_configure() (-EBUSY).
 *
 * The frontend feeds one layer at a time; selecting another layer stops the
 * previous stream.  After the function returns the caller must not modify
 * the source buffer until another call moves the frontend to a different
 * buffer or suniv_display_scaled_stop() is called.
 *
 * Do not use this function for a same-size partial refresh: it scales and
 * converts a source frame, it does not submit a dirty rectangle of an
 * existing panel-sized framebuffer.  Use suniv_display_present_fb() with a
 * dirty rectangle for that.
 *
 * Source formats and plane layout:
 * - SUNIV_DISPLAY_FMT_RGB565: packed rows in plane 0, stride >= width * 2.
 *   The words use the CPU's native byte order, matching the DEBE 1:1 scanout
 *   path.  The DE1.0 frontend has no RGB565 input stage (F1C200s manual
 *   5.2.2), so the driver expands the frame to XRGB8888 in an internal
 *   buffer first.  That costs one CPU pass per frame and needs
 *   CONFIG_HEAP_MEM_POOL_SIZE large enough for width * height * 4 bytes;
 *   -ENOMEM is returned otherwise.
 * - SUNIV_DISPLAY_FMT_YUYV: packed rows in plane 0, stride >= width * 2,
 *   even width.  The frontend performs BT.601 YUV-to-RGB in hardware.
 * - SUNIV_DISPLAY_FMT_NV12: semi-planar 4:2:0.  Plane 0 is Y (stride >=
 *   width, height rows), plane 1 is interleaved U,V (stride >= width,
 *   height / 2 rows).  Width and height must be even.
 * - SUNIV_DISPLAY_FMT_YUV420: planar 4:2:0.  Plane 0 is Y (stride >= width,
 *   height rows), plane 1 is U and plane 2 is V (stride >= width / 2,
 *   height / 2 rows each).  Width and height must be even.
 * - SUNIV_DISPLAY_FMT_NV12_TILED: NV12 in the video engine MB32 tile
 *   layout: luma in 32x32-pixel tiles, chroma in 32x64-pixel tiles
 *   (measured in luma coordinates), tiles stored row by row and the pixels
 *   linear inside each tile.  Plane 0 is luma and plane 1 is chroma;
 *   stride[0] and stride[1] are the tile-row pitch in bytes, at least
 *   ALIGN(width, 32) and a multiple of 32.  The luma plane occupies
 *   stride[0] * ALIGN(height, 32) bytes and the chroma plane
 *   stride[1] * ALIGN(ALIGN(height, 32), 64) / 2 bytes.
 * - SUNIV_DISPLAY_FMT_NV16_TILED: semi-planar 4:2:2 in the same MB32 tile
 *   layout: luma in 32x32-pixel tiles, chroma in 32x32-pixel tiles
 *   (measured in luma coordinates).  Plane 0 is luma, plane 1 is chroma;
 *   both planes occupy stride * ALIGN(height, 32) bytes.
 *
 * The driver cleans the source planes from the data cache before the
 * frontend reads them, so a CPU-written frame needs no cache maintenance
 * from the caller.
 *
 * For layer 0, when the source is RGB565, matches the panel and the
 * destination is the whole panel, the zero-copy DEBE scanout is used and
 * the frontend stays off.
 *
 * @param dev   Display device.
 * @param layer DEBE layer, 0..3.
 * @param src   Source frame descriptor.
 * @param dst_x Layer X position on the panel.
 * @param dst_y Layer Y position on the panel.
 * @param dst_w Scaled width in pixels (source width output).
 * @param dst_h Scaled height in pixels (source height output).
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid layer, dimensions, position, stride or scaling
 *                ratio.
 * @retval -EBUSY The overlay layer has an SDRAM plane configured.
 * @retval -ENOTSUP Unsupported format or CONFIG_DISPLAY_SUNIV_FE disabled.
 * @retval -ENOMEM No heap for the RGB565 staging buffer.
 * @retval -EAGAIN Display is blanked.
 * @retval -EIO Display engine fault.
 * @retval -ETIMEDOUT No VSYNC or DEBE load timeout.
 */
int suniv_display_present_scaled(const struct device *dev, uint8_t layer,
				 const struct suniv_display_frame *src,
				 uint16_t dst_x, uint16_t dst_y,
				 uint16_t dst_w, uint16_t dst_h);

/**
 * @brief Render and scale a frame into a caller-owned buffer (DEFE write-back).
 *
 * Uses the DE1.0 frontend scaler and colour-space converter to render the
 * source frame described by @p src into @p dst without displaying it.  The
 * scaled result is packed 32-bit ARGB8888 (word 0xAARRGGBB, A = 0xff;
 * little-endian memory bytes B,G,R,A), four bytes per pixel, row-major and
 * tightly packed: row stride is @p dst_w * 4 bytes.  The
 * destination buffer must be 32-byte aligned and at least
 * ROUND_UP(dst_w * dst_h * 4, 32) + 32 bytes.  The frontend may write a
 * burst past the last pixel into that 32-byte tail padding; the padding
 * contents are unspecified, other bytes outside the buffer are never touched.
 *
 * Write-back and direct display share the same frontend.  If a scaled stream
 * is currently feeding a DEBE layer (suniv_display_present_scaled() without
 * a following suniv_display_scaled_stop()), this call returns -EBUSY and
 * leaves the running display stream untouched.  Write-back itself does not
 * modify DEBE or TCON state, so the panel keeps scanning its current
 * framebuffer while it runs.  The frontend is stopped again before the call
 * returns.
 *
 * The driver cleans the source planes and the destination buffer from the
 * data cache as needed; after the call returns, the CPU sees the written
 * pixels.
 *
 * @param dev     Display device.
 * @param src     Source frame descriptor (same formats as
 *                suniv_display_present_scaled()).
 * @param dst_w   Scaled output width in pixels (1..1280).
 * @param dst_h   Scaled output height in pixels (1..1280).
 * @param dst     Destination buffer, 32-byte aligned.
 * @param dst_len Destination buffer size in bytes; at least
 *                ROUND_UP(dst_w * dst_h * 4, 32) + 32.
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid device/frame/dimensions/buffer alignment or size.
 * @retval -EBUSY A direct-display frontend stream is active.
 * @retval -ENOTSUP Unsupported input format or CONFIG_DISPLAY_SUNIV_FE
 *                 disabled.
 * @retval -ENOMEM No heap for the RGB565 staging buffer.
 * @retval -EIO Display engine fault.
 * @retval -ETIMEDOUT Write-back did not complete; frontend was stopped.
 */
int suniv_display_writeback_scaled(const struct device *dev,
				   const struct suniv_display_frame *src,
				   uint16_t dst_w, uint16_t dst_h,
				   void *dst, size_t dst_len);

/**
 * @brief Stop the frontend stream and restore its layer.
 *
 * Stops the DEFE, clears VDOEN on the layer that was consuming the stream
 * and restores LAYER0 to 1:1 scanout when the stream fed LAYER0.  No-op when
 * no stream is active.
 *
 * @param dev Display device.
 *
 * @retval 0 Success.
 * @retval -EINVAL dev is NULL.
 * @retval -ETIMEDOUT The DEBE load did not complete.
 */
int suniv_display_scaled_stop(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_H_ */
