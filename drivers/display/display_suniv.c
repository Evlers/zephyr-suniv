/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s/F1C200s) DE1.0 + TCON0 RGB display driver.
 *
 * The display engine backend (DEBE) scans the framebuffer directly from
 * DRAM or consumes the DEFE video stream. TCON0 supplies VSYNC. The
 * framebuffer code handles internal writes and external submissions.
 * External producers fence reuse through suniv_display_wait_presented().
 *
 * The controller is panel-agnostic.  Panel control devices initialize
 * themselves independently; their init sequence is not part of this driver.
 */

#define DT_DRV_COMPAT allwinner_suniv_display

#include <string.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/display/suniv_backlight.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/logging/log.h>

#include "display_suniv_priv.h"

LOG_MODULE_REGISTER(display_suniv, CONFIG_DISPLAY_LOG_LEVEL);

int suniv_display_backlight_set(const struct device *dev, uint8_t brightness)
{
	const struct suniv_display_config *cfg = dev->config;

	if (cfg->backlight == NULL) {
		return 0;
	}

	return suniv_backlight_set(cfg->backlight, brightness);
}

static int suniv_display_set_brightness(const struct device *dev,
					const uint8_t brightness)
{
	struct suniv_display_data *data = dev->data;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);
	data->brightness = brightness;
	if (!data->blanked) {
		ret = suniv_display_backlight_set(dev, brightness);
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int suniv_display_set_contrast(const struct device *dev,
				      const uint8_t contrast)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(contrast);
	return -ENOTSUP;
}

static void suniv_display_get_capabilities(const struct device *dev,
					   struct display_capabilities *caps)
{
	const struct suniv_display_config *cfg = dev->config;

	memset(caps, 0, sizeof(*caps));
	caps->x_resolution = cfg->width;
	caps->y_resolution = cfg->height;
	caps->supported_pixel_formats = cfg->pixel_format;
	caps->current_pixel_format = cfg->pixel_format;
	caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	caps->screen_info = SCREEN_INFO_DOUBLE_BUFFER;
#else
	caps->screen_info = 0U;
#endif
}

static int suniv_display_set_pixel_format(const struct device *dev,
					  const enum display_pixel_format format)
{
	const struct suniv_display_config *cfg = dev->config;

	return format == cfg->pixel_format ? 0 : -ENOTSUP;
}

static int suniv_display_set_orientation(const struct device *dev,
					 const enum display_orientation orientation)
{
	ARG_UNUSED(dev);
	return orientation == DISPLAY_ORIENTATION_NORMAL ? 0 : -ENOTSUP;
}

int suniv_display_get_stats(const struct device *dev, struct suniv_display_stats *stats)
{
	struct suniv_display_data *data;

	if (dev == NULL || stats == NULL) {
		return -EINVAL;
	}
	data = dev->data;
	stats->frame_count = data->frame_count;
	stats->swap_count = data->swap_count;
	unsigned int key = irq_lock();

	stats->vsync_count = data->vsync_count;
	stats->last_vsync_cycle = data->last_vsync_cycle;
	stats->vsync_period_cycles = data->vsync_period_cycles;
	irq_unlock(key);
	stats->vsync_timeouts = data->vsync_timeouts;
	stats->debe_load_timeouts = data->debe_load_timeouts;
	stats->frame_drops = data->frame_drops;
	stats->dma_copy_count = data->dma_copy_count;
	stats->dma_fallback_count = data->dma_fallback_count;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	stats->clean_cycles = data->clean_cycles;
	stats->clean_count = data->clean_count;
	stats->vsync_wait_cycles = data->vsync_wait_cycles;
	stats->vsync_wait_count = data->vsync_wait_count;
	stats->vsync_wait_blocked_cycles = data->vsync_wait_blocked_cycles;
	stats->vsync_wait_blocked_count = data->vsync_wait_blocked_count;
	stats->submit_cycles = data->submit_cycles;
	stats->submit_count = data->submit_count;
	stats->debe_load_cycles = data->debe_load_cycles;
	stats->lap_count = data->lap_count;
#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
	stats->address_switch_count = data->address_switch_count;
	stats->overwritten_count = data->overwritten_count;
	stats->first_vsync_cycle = data->first_vsync_cycle;
	stats->active_cycles = data->active_cycles;
	stats->excluded_cycles = data->excluded_cycles;
	stats->gap_count = data->gap_count;
#endif
#endif
	stats->fe_frames = data->fe_frames;
	stats->fe_conversions = data->fe_conversions;
	stats->fe_errors = data->fe_errors;
	stats->fe_writebacks = data->fe_writebacks;
	stats->fe_writeback_errors = data->fe_writeback_errors;
	stats->brightness = data->brightness;
	stats->blanked = data->blanked;
	return 0;
}

static DEVICE_API(display, suniv_display_api) = {
	.blanking_on = suniv_display_blanking_on,
	.blanking_off = suniv_display_blanking_off,
	.write = suniv_display_write,
	.read = suniv_display_read,
	.clear = suniv_display_clear,
	.get_framebuffer = suniv_display_get_framebuffer,
	.set_brightness = suniv_display_set_brightness,
	.set_contrast = suniv_display_set_contrast,
	.get_capabilities = suniv_display_get_capabilities,
	.set_pixel_format = suniv_display_set_pixel_format,
	.set_orientation = suniv_display_set_orientation,
};

static int suniv_display_init(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	clock_control_subsys_t clk_sys;
	int ret;

	k_mutex_init(&data->lock);
	k_sem_init(&data->vsync_sem, 0, 1);
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	k_sem_init(&data->dma_sem, 0, 1);
#endif
	data->brightness = cfg->default_brightness;

	clk_sys = (clock_control_subsys_t)(uintptr_t)cfg->clk_video_pll;
	ret = clock_control_set_rate(cfg->clock_dev, clk_sys, (clock_control_subsys_rate_t)297000000U);
	if (ret != 0) {
		LOG_ERR("video PLL rate failed: %d", ret);
		return ret;
	}
	clk_sys = (clock_control_subsys_t)(uintptr_t)cfg->clk_be;
	ret = clock_control_set_rate(cfg->clock_dev, clk_sys, (clock_control_subsys_rate_t)297000000U);
	if (ret != 0) {
		LOG_ERR("DEBE clock rate failed: %d", ret);
		return ret;
	}
	clk_sys = (clock_control_subsys_t)(uintptr_t)cfg->clk_fe;
	ret = clock_control_set_rate(cfg->clock_dev, clk_sys, (clock_control_subsys_rate_t)297000000U);
	if (ret != 0) {
		LOG_ERR("DEFE clock rate failed: %d", ret);
		return ret;
	}
	clk_sys = (clock_control_subsys_t)(uintptr_t)cfg->clk_tcon;
	ret = clock_control_set_rate(cfg->clock_dev, clk_sys, (clock_control_subsys_rate_t)297000000U);
	if (ret != 0) {
		LOG_ERR("TCON clock rate failed: %d", ret);
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_bus_be);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_bus_fe);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_bus_tcon);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_bus_dram);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_be);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_fe);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_tcon);
	if (ret != 0) {
		return ret;
	}

	ret = reset_line_toggle_dt(&cfg->reset_be);
	if (ret != 0) {
		return ret;
	}
	ret = reset_line_toggle_dt(&cfg->reset_fe);
	if (ret != 0) {
		return ret;
	}
	ret = reset_line_toggle_dt(&cfg->reset_tcon);
	if (ret != 0) {
		return ret;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}

	ret = suniv_display_backlight_set(dev, 0U);
	if (ret != 0) {
		LOG_ERR("backlight off at init failed: %d", ret);
		return ret;
	}

#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	for (uint8_t i = 0U; i < SUNIV_DISPLAY_NUM_FB; i++) {
		memset(data->fb[i], 0,
		       (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel);
		ret = suniv_clean(data->fb[i], (size_t)cfg->width * cfg->height *
						       cfg->bytes_per_pixel);
		if (ret != 0) {
			return ret;
		}
	}
	data->front = 0U;
	data->back = SUNIV_DISPLAY_NUM_FB > 1U ? 1U : 0U;
#endif

	suniv_debe_init(dev);
	ret = suniv_tcon_set_mode(dev);
	if (ret != 0) {
		LOG_ERR("TCON mode setup failed: %d", ret);
		return ret;
	}

	/* Zephyr display drivers are blanked after init.  Program the panel
	 * timings but keep TCON/DEBE stopped and the backlight off. */
	suniv_tcon_stop(dev);
	suniv_debe_stop(dev);

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority),
		    suniv_tcon_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));

	data->started = true;
	data->blanked = true;
	data->debe_fault = false;
	return 0;
}

/* The binding orders rgb565, rgb888 and argb8888 by bytes per pixel. */
#define SUNIV_FB_BPP(inst)	(2U + DT_INST_ENUM_IDX_OR(inst, framebuffer_format, 0))
#define SUNIV_FB_FORMAT(inst) \
	((SUNIV_FB_BPP(inst) == 4U) ? PIXEL_FORMAT_ARGB_8888 : \
	 (SUNIV_FB_BPP(inst) == 3U) ? PIXEL_FORMAT_RGB_888 : PIXEL_FORMAT_RGB_565)
/* DEBE LAY0 attribute control 1, FBF[11:8], suniv TRM 5.3.5.27. */
#define SUNIV_DEBE_FB_FORMAT(inst) \
	((SUNIV_FB_BPP(inst) == 4U) ? DEBE_LAYER0_ATTR1_ARGB8888 : \
	 (SUNIV_FB_BPP(inst) == 3U) ? DEBE_LAYER0_ATTR1_RGB888 : DEBE_LAYER0_ATTR1_RGB565)

#define SUNIV_DISPLAY_INIT(inst)						\
	PINCTRL_DT_INST_DEFINE(inst);						\
	COND_CODE_1(IS_ENABLED(CONFIG_DISPLAY_SUNIV_INTERNAL_FB),		\
		    (static uint8_t suniv_fb0_##inst[DT_INST_PROP(inst, width) *	\
						    DT_INST_PROP(inst, height) *	\
						    SUNIV_FB_BPP(inst)] __aligned(32);	\
		     COND_CODE_1(IS_ENABLED(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER), \
				 (static uint8_t suniv_fb1_##inst[		\
					  DT_INST_PROP(inst, width) *		\
					  DT_INST_PROP(inst, height) *		\
					  SUNIV_FB_BPP(inst)] __aligned(32);),	\
				 ())),						\
		    ())								\
	static const struct suniv_display_config suniv_display_cfg_##inst = {	\
		.debe = DT_INST_REG_ADDR_BY_NAME(inst, debe),			\
		.defe = DT_INST_REG_ADDR_BY_NAME(inst, defe),			\
		.tcon = DT_INST_REG_ADDR_BY_NAME(inst, tcon),			\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),			\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(inst, video_pll)), \
		.clk_bus_be = DT_INST_CLOCKS_CELL_BY_NAME(inst, bus_be, clkid),	\
		.clk_bus_fe = DT_INST_CLOCKS_CELL_BY_NAME(inst, bus_fe, clkid),	\
		.clk_bus_tcon = DT_INST_CLOCKS_CELL_BY_NAME(inst, bus_tcon, clkid), \
		.clk_bus_dram = DT_INST_CLOCKS_CELL_BY_NAME(inst, bus_dram, clkid), \
		.clk_be = DT_INST_CLOCKS_CELL_BY_NAME(inst, be, clkid),		\
		.clk_fe = DT_INST_CLOCKS_CELL_BY_NAME(inst, fe, clkid),		\
		.clk_tcon = DT_INST_CLOCKS_CELL_BY_NAME(inst, tcon, clkid),	\
		.clk_video_pll = DT_INST_CLOCKS_CELL_BY_NAME(inst, video_pll, clkid), \
		.reset_be = RESET_DT_SPEC_INST_GET_BY_IDX(inst, 0),		\
		.reset_fe = RESET_DT_SPEC_INST_GET_BY_IDX(inst, 1),		\
		.reset_tcon = RESET_DT_SPEC_INST_GET_BY_IDX(inst, 2),		\
		COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, backlight),		\
			    (.backlight = DEVICE_DT_GET(DT_INST_PHANDLE(inst, backlight)),), \
			    ())							\
		.width = DT_INST_PROP(inst, width),				\
		.height = DT_INST_PROP(inst, height),				\
		.bytes_per_pixel = SUNIV_FB_BPP(inst),				\
		.debe_fbfmt = SUNIV_DEBE_FB_FORMAT(inst),			\
		.pixel_format = SUNIV_FB_FORMAT(inst),				\
		.bgr_order = (DT_INST_ENUM_IDX_OR(inst, rgb_order, 0) == 1),	\
		.pixel_clock = DT_INST_PROP(inst, pixel_clock),			\
		.hbp = DT_INST_PROP(inst, hsync_back_porch),			\
		.hfp = DT_INST_PROP(inst, hsync_front_porch),			\
		.hsw = DT_INST_PROP(inst, hsync_pulse_width),			\
		.vbp = DT_INST_PROP(inst, vsync_back_porch),			\
		.vfp = DT_INST_PROP(inst, vsync_front_porch),			\
		.vsw = DT_INST_PROP(inst, vsync_pulse_width),			\
		.hsync_low = DT_INST_PROP(inst, hsync_active_low),		\
		.vsync_low = DT_INST_PROP(inst, vsync_active_low),		\
		.de_high = DT_INST_PROP(inst, de_active_high),			\
		.pixclk_falling = DT_INST_PROP(inst, pixelclk_active_falling),	\
		.panel_format = DT_INST_ENUM_IDX_OR(inst, panel_format, 0),	\
		.default_brightness = DT_INST_PROP(inst, default_brightness),	\
		.has_dma = DT_INST_DMAS_HAS_NAME(inst, copy),			\
		.dma = COND_CODE_1(DT_INST_DMAS_HAS_NAME(inst, copy),		\
			(DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, copy))), (NULL)), \
		.dma_channel = COND_CODE_1(DT_INST_DMAS_HAS_NAME(inst, copy),	\
			(DT_INST_DMAS_CELL_BY_NAME(inst, copy, channel)), (0)),	\
	};									\
	static struct suniv_display_data suniv_display_data_##inst = {		\
		COND_CODE_1(IS_ENABLED(CONFIG_DISPLAY_SUNIV_INTERNAL_FB),	\
			    (.fb = { suniv_fb0_##inst,				\
				     COND_CODE_1(				\
					     IS_ENABLED(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER), \
					     (suniv_fb1_##inst,), ()) },),	\
			    ())							\
	};									\
	DEVICE_DT_INST_DEFINE(inst, suniv_display_init, NULL,			\
			      &suniv_display_data_##inst,			\
			      &suniv_display_cfg_##inst, POST_KERNEL,		\
			      CONFIG_DISPLAY_SUNIV_INIT_PRIORITY,		\
			      &suniv_display_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_DISPLAY_INIT)
