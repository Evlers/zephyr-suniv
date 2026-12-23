/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv DE1.0 display driver state and private interfaces.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_SUNIV_PRIV_H_
#define ZEPHYR_DRIVERS_DISPLAY_SUNIV_PRIV_H_

#include <errno.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/suniv_display.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <suniv_cache.h>

#if defined(CONFIG_DISPLAY_SUNIV_FE)
#include "display_suniv_fe.h"
#endif

/* DEBE format fields shared by the device initializer and plane setup. */
#define DEBE_LAYER0_ATTR1_RGB565	(0x05U << 8)
#define DEBE_LAYER0_ATTR1_XRGB8888	(0x09U << 8)
#define DEBE_LAYER0_ATTR1_ARGB8888	(0x0aU << 8)
#define DEBE_LAYER0_ATTR1_RGB888	(0x0bU << 8)

#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB) && \
	defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
#define SUNIV_DISPLAY_NUM_FB 2U
#else
#define SUNIV_DISPLAY_NUM_FB 1U
#endif

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
BUILD_ASSERT(SUNIV_DISPLAY_NUM_FB == 2U,
	     "the double-buffer swap assumes exactly two internal framebuffers");
#endif

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
/* One block per row; the controller has no stride/2D transfer mode. */
#if defined(CONFIG_DMA_SUNIV_MAX_BLOCKS)
#define SUNIV_DISPLAY_DMA_MAX_ROWS CONFIG_DMA_SUNIV_MAX_BLOCKS
#else
#define SUNIV_DISPLAY_DMA_MAX_ROWS 16U
#endif
#endif

struct suniv_display_config {
	uintptr_t debe;
	uintptr_t defe;
	uintptr_t tcon;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	uint32_t clk_bus_be;
	uint32_t clk_bus_fe;
	uint32_t clk_bus_tcon;
	uint32_t clk_bus_dram;
	uint32_t clk_be;
	uint32_t clk_fe;
	uint32_t clk_tcon;
	uint32_t clk_video_pll;
	struct reset_dt_spec reset_be;
	struct reset_dt_spec reset_fe;
	struct reset_dt_spec reset_tcon;
	const struct device *backlight;
	uint16_t width;
	uint16_t height;
	uint8_t bytes_per_pixel;
	uint16_t debe_fbfmt;
	enum display_pixel_format pixel_format;
	bool bgr_order;
	uint32_t pixel_clock;
	uint16_t hbp;
	uint16_t hfp;
	uint16_t hsw;
	uint16_t vbp;
	uint16_t vfp;
	uint16_t vsw;
	bool hsync_low;
	bool vsync_low;
	bool de_high;
	bool pixclk_falling;
	uint8_t panel_format;
	uint8_t default_brightness;
	const struct device *dma;
	uint32_t dma_channel;
	bool has_dma;
};

struct suniv_display_data {
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	/* front is being scanned, back is the write target. */
	uint8_t *fb[SUNIV_DISPLAY_NUM_FB];
	uint8_t front;
	uint8_t back;
#endif
	/* Only the acknowledged address is safe for rollback. */
	const void *last_presented;
	const void *pending_fb;
	uint32_t pending_vsync;
	/* DEBE LAYER0 is enabled.  False after init, blanking_on, fail-safe,
	 * and a black unblank with no frame; the next present re-enables it. */
	bool layer_enabled;
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	/* A write happened while blanked, so blanking_off must show the
	 * written internal buffer rather than the last presented one. */
	bool blank_write;
	bool force_full_clean;
	uint16_t dirty_x0;
	uint16_t dirty_y0;
	uint16_t dirty_x1;
	uint16_t dirty_y1;
	bool dirty_valid;
#endif
	struct k_mutex lock;
	struct k_sem vsync_sem;
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	struct k_sem dma_sem;
	int dma_status;
#endif
	bool started;
	bool blanked;
	bool debe_fault;
	uint8_t brightness;
	uint32_t frame_count;
	uint32_t swap_count;
	uint32_t vsync_count;
	/* Snapshot in wrapping hardware cycles. Period is zero before the second IRQ. */
	uint32_t last_vsync_cycle;
	uint32_t vsync_period_cycles;
	uint32_t vsync_timeouts;
	uint32_t debe_load_timeouts;
	uint32_t frame_drops;
	uint32_t dma_copy_count;
	uint32_t dma_fallback_count;
	uint32_t underrun_count;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	uint32_t clean_cycles;
	uint32_t clean_count;
	uint32_t vsync_wait_cycles;
	uint32_t vsync_wait_count;
	uint32_t vsync_wait_blocked_cycles;
	uint32_t vsync_wait_blocked_count;
	uint32_t submit_cycles;
	uint32_t debe_load_cycles;
#endif
	uint32_t submit_count;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	uint32_t lap_count;
#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
	uint32_t address_switch_count;
	uint32_t overwritten_count;
	uint32_t first_vsync_cycle;
	uint32_t active_cycles;
	uint32_t excluded_cycles;
	uint32_t gap_count;
	uint32_t last_submit_cycle;
	bool submit_since_vsync;
	bool have_last_submit;
#endif
#endif
#if defined(CONFIG_DISPLAY_SUNIV_TEST_HOOKS)
	bool fail_next_load;
#endif
	uint32_t fe_frames;
	uint32_t fe_conversions;
	uint32_t fe_errors;
	uint32_t fe_writebacks;
	uint32_t fe_writeback_errors;
	bool fe_active;
	/* DEBE layer currently fed by the frontend; valid while fe_active. */
	uint8_t fe_layer;
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	struct suniv_fe_frame fe_frame;
	uint16_t fe_x;
	uint16_t fe_y;
#endif
	bool dither_enabled;
	bool global_alpha_enabled;
	uint8_t global_alpha;
	struct suniv_display_plane_cfg plane_cfg[4];
	/* Never convert into or resize the source currently read by DEFE. */
	struct {
		void *buf;
		size_t size;
	} scratch[2];
	uint8_t scratch_next;
#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
	/* Block list scratch shared by the serialized row copies. */
	struct dma_block_config dma_blocks[SUNIV_DISPLAY_DMA_MAX_ROWS];
#endif
};

static inline bool suniv_range_valid(const void *addr, size_t bytes)
{
	return addr != NULL && bytes != 0U && bytes <= UINTPTR_MAX - (uintptr_t)addr;
}

static inline int suniv_clean(const void *addr, size_t bytes)
{
	if (!suniv_range_valid(addr, bytes)) {
		return -EINVAL;
	}
	if (!IS_ENABLED(CONFIG_DCACHE)) {
		return 0;
	}
	return suniv_cache_clean(addr, bytes);
}

#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB) || defined(CONFIG_DISPLAY_SUNIV_FE)
static inline int suniv_invalidate(void *addr, size_t bytes)
{
	if (!IS_ENABLED(CONFIG_DCACHE)) {
		return 0;
	}
	return sys_cache_data_invd_range(addr, bytes);
}
#endif

/* Zephyr display callbacks. */
int suniv_display_write(const struct device *dev, uint16_t x, uint16_t y,
			const struct display_buffer_descriptor *desc, const void *buf);
int suniv_display_read(const struct device *dev, uint16_t x, uint16_t y,
		       const struct display_buffer_descriptor *desc, void *buf);
int suniv_display_clear(const struct device *dev);
void *suniv_display_get_framebuffer(const struct device *dev);
int suniv_display_blanking_on(const struct device *dev);
int suniv_display_blanking_off(const struct device *dev);

/* TCON owns timing, output pins and the VSYNC interrupt. */
int suniv_tcon_set_mode(const struct device *dev);
void suniv_tcon_start(const struct device *dev);
void suniv_tcon_stop(const struct device *dev);
void suniv_tcon_isr(const void *arg);

int suniv_display_clean_rows(const void *addr, size_t stride, size_t width, size_t rows);

/* Serialize these operations with data->lock after device initialization.
 * The ISR only signals VSYNC. The DEBE fence confirms a pending scanout
 * address before a producer can change the shadow registers or reuse a buffer.
 */
int suniv_display_backlight_set(const struct device *dev, uint8_t brightness);
void suniv_debe_init(const struct device *dev);
void suniv_debe_stop(const struct device *dev);
int suniv_display_fence_locked(const struct device *dev);
int suniv_display_commit_address(const struct device *dev, const void *fb, bool async);
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
int suniv_display_sync_back(const struct device *dev);
#endif
#if defined(CONFIG_DISPLAY_SUNIV_FE)

int suniv_debe_commit_video_locked(const struct device *dev, uint8_t layer,
				   const struct suniv_fe_frame *frame,
				   uint16_t dst_x, uint16_t dst_y);
#endif

#endif /* ZEPHYR_DRIVERS_DISPLAY_SUNIV_PRIV_H_ */
