/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s/F1C200s) DE1.0 + TCON0 RGB display driver.
 *
 * The display engine backend (DEBE) scans the framebuffer directly from
 * DRAM; the generic suniv DMA is only used for optional full-width buffer
 * copies.  TCON IRQ 29 supplies VSYNC, and the driver keeps two framebuffers
 * so a completed frame is swapped at vertical sync instead of tearing.
 *
 * The controller is panel-agnostic.  Panel control devices initialize
 * themselves independently; their init sequence is not part of this driver.
 */

#define DT_DRV_COMPAT allwinner_suniv_display

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/suniv_backlight.h>
#include <zephyr/drivers/display/suniv_display.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(display_suniv, CONFIG_DISPLAY_LOG_LEVEL);

#define DEBE_MODE		0x800U
#define DEBE_BACKCOLOR		0x804U
#define DEBE_DISP_SIZE		0x808U
#define DEBE_LAYER0_SIZE	0x810U
#define DEBE_LAYER0_POS		0x820U
#define DEBE_LAYER0_STRIDE	0x840U
#define DEBE_LAYER0_ADDR_LO	0x850U
#define DEBE_LAYER0_ADDR_HI	0x860U
#define DEBE_REG_CTRL		0x870U
#define DEBE_REG_LOAD_START	BIT(0)
#define DEBE_REG_LOAD_MANUAL	BIT(1)
#define DEBE_LOAD_TIMEOUT_MS	100U
#define DEBE_RECOVERY_TIMEOUT_MS 100U
#define DEBE_LAYER0_ATTR0	0x890U
#define DEBE_LAYER0_ATTR1	0x8a0U

#define DEBE_MODE_EN		BIT(0)
#define DEBE_MODE_START		BIT(1)
#define DEBE_MODE_LAYER0_EN	BIT(8)

#define TCON_GCTL		0x00U
#define TCON_GINT0		0x04U
#define TCON_FRM_CTL		0x10U
#define TCON0_CTRL		0x40U
#define TCON0_DCLK		0x44U
#define TCON0_BASIC0		0x48U
#define TCON0_BASIC1		0x4cU
#define TCON0_BASIC2		0x50U
#define TCON0_BASIC3		0x54U
#define TCON0_HV_IF		0x58U
#define TCON0_CPU_IF		0x60U
#define TCON0_IO_POL		0x88U
#define TCON0_IO_TRI		0x8cU

#define TCON_GCTL_EN		BIT(31)
#define TCON_GINT0_VBLANK_EN	BIT(31)
#define TCON_GINT0_VBLANK_PEND	BIT(15)
#define TCON0_CTRL_EN		BIT(31)
#define TCON0_DCLK_EN		(0xfU << 28)
#define TCON0_IO_POL_DE_NEG	BIT(27)
#define TCON0_IO_POL_DCLK_NEG	BIT(26)
#define TCON0_IO_POL_HSYNC_INV	BIT(25)
#define TCON0_IO_POL_VSYNC_INV	BIT(24)
#define TCON0_IO_TRI_MASK	GENMASK(27, 0)

#define SUNIV_DISPLAY_NUM_FB	2U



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
	uint8_t default_brightness;
	const struct device *dma;
	uint32_t dma_channel;
	bool has_dma;
};

struct suniv_display_data {
	uint16_t *fb[SUNIV_DISPLAY_NUM_FB];
	uint8_t front;
	uint8_t back;
	struct k_mutex lock;
	struct k_sem vsync_sem;
	struct k_sem dma_sem;
	int dma_status;
	bool started;
	bool blanked;
	bool debe_fault;
	uint8_t brightness;
	uint32_t frame_count;
	uint32_t swap_count;
	uint32_t vsync_count;
	uint32_t vsync_timeouts;
	uint32_t debe_load_timeouts;
	uint32_t frame_drops;
	uint32_t dma_copy_count;
	uint32_t dma_fallback_count;
	uint32_t underrun_count;
};

static inline uint32_t suniv_debe_read(const struct device *dev, uint32_t off)
{
	const struct suniv_display_config *cfg = dev->config;

	return sys_read32(cfg->debe + off);
}

static inline void suniv_debe_write(const struct device *dev, uint32_t off,
				    uint32_t val)
{
	const struct suniv_display_config *cfg = dev->config;

	sys_write32(val, cfg->debe + off);
}

static inline void suniv_tcon_write(const struct device *dev, uint32_t off,
				    uint32_t val)
{
	const struct suniv_display_config *cfg = dev->config;

	sys_write32(val, cfg->tcon + off);
}

static inline uint32_t suniv_tcon_read(const struct device *dev, uint32_t off)
{
	const struct suniv_display_config *cfg = dev->config;

	return sys_read32(cfg->tcon + off);
}

static int suniv_display_backlight_set(const struct device *dev,
				       uint8_t brightness)
{
	const struct suniv_display_config *cfg = dev->config;

	if (cfg->backlight == NULL) {
		return 0;
	}

	return suniv_backlight_set(cfg->backlight, brightness);
}

/*
 * TCON_GINT0 bit 15 (VBI_TCON0) is write-0-to-clear, while bit 31
 * (VBIE_TCON0) is the R/W enable.  A plain whole-register write of BIT(15)
 * neither clears the status nor preserves the enable.  Read the register,
 * clear only the handled W0C bit and write the other bits back unchanged;
 * Linux sun4i_tcon_handler uses the same regmap_update_bits(..., 0) style.
 */
static void suniv_tcon_vblank_enable(const struct device *dev)
{
	uint32_t int0 = suniv_tcon_read(dev, TCON_GINT0);

	int0 &= ~TCON_GINT0_VBLANK_PEND;
	int0 |= TCON_GINT0_VBLANK_EN;
	suniv_tcon_write(dev, TCON_GINT0, int0);
}

static int suniv_tcon_set_mode(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	uint32_t h_bp = cfg->hsw + cfg->hbp;
	uint32_t v_bp = cfg->vsw + cfg->vbp;
	uint32_t h_total = cfg->width + cfg->hfp + h_bp;
	uint32_t v_total = cfg->height + cfg->vfp + v_bp;
	uint32_t video_pll;
	uint32_t div;
	uint32_t pol;
	int ret;

	ret = clock_control_get_rate(cfg->clock_dev,
				     (clock_control_subsys_t)(uintptr_t)cfg->clk_video_pll,
				     &video_pll);
	if (ret != 0) {
		LOG_ERR("video PLL rate read failed: %d", ret);
		return ret;
	}
	if (video_pll == 0U || cfg->pixel_clock == 0U) {
		return -EINVAL;
	}
	div = video_pll / cfg->pixel_clock;
	if (div == 0U) {
		div = 1U;
	}
	if (div > 127U) {
		div = 127U;
	}

	suniv_tcon_write(dev, TCON_GCTL, 0U);
	suniv_tcon_write(dev, TCON0_CTRL,
			 TCON0_CTRL_EN | (((cfg->vfp + cfg->vbp + cfg->vsw) & 0x1fU) << 4));
	suniv_tcon_write(dev, TCON0_DCLK, TCON0_DCLK_EN | div);
	suniv_tcon_write(dev, TCON0_BASIC0,
			 ((uint32_t)(cfg->width - 1U) << 16) | (cfg->height - 1U));
	suniv_tcon_write(dev, TCON0_BASIC1,
			 ((h_total - 1U) << 16) | (h_bp - 1U));
	suniv_tcon_write(dev, TCON0_BASIC2,
			 ((v_total * 2U) << 16) | (v_bp - 1U));
	suniv_tcon_write(dev, TCON0_BASIC3,
			 ((uint32_t)(cfg->hsw - 1U) << 16) | (cfg->vsw - 1U));
	suniv_tcon_write(dev, TCON0_HV_IF, 0U);
	suniv_tcon_write(dev, TCON0_CPU_IF, 0U);

	/* 16 bpp RGB565 -> RGB666 dither, as in the reference BSP. */
	for (uint32_t i = 0U; i < 6U; i++) {
		suniv_tcon_write(dev, 0x14U + 4U * i, 0x11111111U);
	}
	suniv_tcon_write(dev, 0x2cU, 0x01010000U);
	suniv_tcon_write(dev, 0x30U, 0x15151111U);
	suniv_tcon_write(dev, 0x34U, 0x57575555U);
	suniv_tcon_write(dev, 0x38U, 0x7f7f7777U);
	suniv_tcon_write(dev, TCON_FRM_CTL, BIT(31) | (5U << 4));

	pol = 0U;
	/* TCON0_IO_POL bits 25/24 are inversion controls, not positive-edge
	 * selects.  The panel timing is non-inverted, so an
	 * active-low DT property sets the corresponding inversion bit.
	 */
	if (cfg->hsync_low) {
		pol |= TCON0_IO_POL_HSYNC_INV;
	}
	if (cfg->vsync_low) {
		pol |= TCON0_IO_POL_VSYNC_INV;
	}
	if (!cfg->de_high) {
		pol |= TCON0_IO_POL_DE_NEG;
	}
	if (cfg->pixclk_falling) {
		pol |= TCON0_IO_POL_DCLK_NEG;
	}
	suniv_tcon_write(dev, TCON0_IO_POL, pol);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0U);
	suniv_tcon_vblank_enable(dev);
	return 0;
}

static void suniv_debe_set_mode(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;

	for (uint32_t off = 0x800U; off < 0x1000U; off += 4U) {
		suniv_debe_write(dev, off, 0U);
	}

	suniv_debe_write(dev, DEBE_MODE, DEBE_MODE_EN);
	suniv_debe_write(dev, DEBE_BACKCOLOR, 0U);
	suniv_debe_write(dev, DEBE_DISP_SIZE,
			 ((uint32_t)(cfg->height - 1U) << 16) | (cfg->width - 1U));
	suniv_debe_write(dev, DEBE_LAYER0_SIZE,
			 ((uint32_t)(cfg->height - 1U) << 16) | (cfg->width - 1U));
	suniv_debe_write(dev, DEBE_LAYER0_POS, 0U);
	suniv_debe_write(dev, DEBE_LAYER0_STRIDE, (uint32_t)cfg->width * 16U);
	suniv_debe_write(dev, DEBE_LAYER0_ATTR0, 0U);
	suniv_debe_write(dev, DEBE_LAYER0_ATTR1, (0x05U << 8));
	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_START);
	suniv_debe_write(dev, DEBE_MODE, DEBE_MODE_EN | DEBE_MODE_START);
}

static void suniv_debe_program_address(const struct device *dev,
				       const void *fb)
{
	uint32_t addr = (uint32_t)(uintptr_t)fb;

	/*
	 * The reference BSP switches the DEBE to manual load, writes the new
	 * layer address and starts the load explicitly.
	 */
	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
	suniv_debe_write(dev, DEBE_LAYER0_ADDR_LO, addr << 3);
	suniv_debe_write(dev, DEBE_LAYER0_ADDR_HI, (addr >> 29) & 0xfU);
	suniv_debe_write(dev, DEBE_REG_CTRL,
			 DEBE_REG_LOAD_MANUAL | DEBE_REG_LOAD_START);
}

static int suniv_debe_wait_load(const struct device *dev, uint32_t timeout_ms)
{
	for (uint32_t elapsed = 0U; elapsed < timeout_ms; elapsed++) {
		if ((suniv_debe_read(dev, DEBE_REG_CTRL) &
		     DEBE_REG_LOAD_START) == 0U) {
			return 0;
		}
		k_msleep(1);
	}

	return -ETIMEDOUT;
}

static int suniv_debe_set_address(const struct device *dev, const void *fb,
				  bool wait)
{
	suniv_debe_program_address(dev, fb);
	if (!wait) {
		return 0;
	}

	return suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
}

/*
 * A timed-out manual load may still be pending in the DEBE.  Stop/reset the
 * output channel, program the old front address again and re-enable it.  Only
 * after this load is acknowledged may the caller reuse the back buffer.
 */
static int suniv_debe_recover_front(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;

	suniv_debe_write(dev, DEBE_MODE, 0U);
	suniv_debe_program_address(dev, data->fb[data->front]);
	suniv_debe_write(dev, DEBE_MODE,
			 DEBE_MODE_EN | DEBE_MODE_START | DEBE_MODE_LAYER0_EN);

	return suniv_debe_wait_load(dev, DEBE_RECOVERY_TIMEOUT_MS);
}

static void suniv_display_fail_safe(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	data->debe_fault = true;
	data->blanked = true;
	suniv_debe_write(dev, DEBE_MODE, 0U);
	suniv_tcon_write(dev, TCON_GCTL, 0U);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0xffffffffU);
	ret = suniv_display_backlight_set(dev, 0U);
	if (ret != 0) {
		LOG_ERR("backlight off after DEBE failure failed: %d", ret);
	}
}

static void suniv_display_isr(const void *arg)
{
	const struct device *dev = arg;
	struct suniv_display_data *data = dev->data;
	uint32_t int0 = suniv_tcon_read(dev, TCON_GINT0);

	if ((int0 & TCON_GINT0_VBLANK_PEND) != 0U) {
		/* Clear only the W0C status we handled; keep VBIE and every
		 * other TCON0/TCON1 status/control bit as read. */
		suniv_tcon_write(dev, TCON_GINT0,
				 int0 & ~TCON_GINT0_VBLANK_PEND);
		data->vsync_count++;
		k_sem_give(&data->vsync_sem);
	}
}

static void suniv_dma_callback(const struct device *dma_dev, void *user_data,
			       uint32_t channel, int status)
{
	struct suniv_display_data *data = user_data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);
	data->dma_status = status;
	k_sem_give(&data->dma_sem);
}

static int suniv_display_dma_copy(const struct device *dev, void *dst,
				  const void *src, size_t len)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	struct dma_block_config block = {0};
	struct dma_config dma_cfg = {0};
	int ret;

	if (!cfg->has_dma || len < 4096U || (len & 3U) != 0U ||
	    ((uintptr_t)src & 3U) != 0U || ((uintptr_t)dst & 3U) != 0U) {
		return -ENOTSUP;
	}

	sys_cache_data_flush_range((void *)src, len);
	sys_cache_data_flush_range(dst, len);

	block.source_address = (uint32_t)(uintptr_t)src;
	block.dest_address = (uint32_t)(uintptr_t)dst;
	block.block_size = len;
	block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;

	dma_cfg.channel_direction = MEMORY_TO_MEMORY;
	dma_cfg.source_data_size = 4U;
	dma_cfg.dest_data_size = 4U;
	dma_cfg.source_burst_length = 4U;
	dma_cfg.dest_burst_length = 4U;
	dma_cfg.dma_callback = suniv_dma_callback;
	dma_cfg.user_data = data;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &block;

	k_sem_reset(&data->dma_sem);
	ret = dma_config(cfg->dma, cfg->dma_channel, &dma_cfg);
	if (ret != 0) {
		return ret;
	}
	ret = dma_start(cfg->dma, cfg->dma_channel);
	if (ret != 0) {
		return ret;
	}
	if (k_sem_take(&data->dma_sem, K_MSEC(100)) != 0) {
		(void)dma_stop(cfg->dma, cfg->dma_channel);
		return -ETIMEDOUT;
	}
	sys_cache_data_invd_range(dst, len);
	if (data->dma_status != DMA_STATUS_COMPLETE) {
		return -EIO;
	}
	data->dma_copy_count++;
	return 0;
}

static void suniv_display_sync_back(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	size_t bytes = (size_t)cfg->width * cfg->height * 2U;
	int ret;

	ret = suniv_display_dma_copy(dev, data->fb[data->back], data->fb[data->front], bytes);
	if (ret != 0) {
		data->dma_fallback_count++;
		memcpy(data->fb[data->back], data->fb[data->front], bytes);
		sys_cache_data_flush_range(data->fb[data->back], bytes);
	}
}

static int suniv_display_write(const struct device *dev, const uint16_t x,
			       const uint16_t y,
			       const struct display_buffer_descriptor *desc,
			       const void *buf)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint16_t *dst_base;
	const uint8_t *src = buf;
	size_t row_bytes;
	int ret = 0;

	if (!data->started || desc == NULL || buf == NULL) {
		return -EAGAIN;
	}
	if (desc->width == 0U || desc->height == 0U ||
	    x >= cfg->width || y >= cfg->height ||
	    (uint32_t)x + desc->width > cfg->width ||
	    (uint32_t)y + desc->height > cfg->height) {
		return -EINVAL;
	}
	if (desc->pitch < desc->width) {
		return -EINVAL;
	}
	if (desc->buf_size < (size_t)desc->pitch * desc->height * 2U) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	dst_base = data->fb[data->back] + (uint32_t)y * cfg->width + x;
	row_bytes = (size_t)desc->width * 2U;

	if (x == 0U && desc->width == cfg->width &&
	    desc->pitch == cfg->width && desc->height > 0U) {
		size_t bytes = row_bytes * desc->height;

		ret = suniv_display_dma_copy(dev, dst_base, src, bytes);
		if (ret != 0) {
			data->dma_fallback_count++;
			memcpy(dst_base, src, bytes);
			ret = 0;
		}
	} else {
		for (uint16_t row = 0U; row < desc->height; row++) {
			memcpy(dst_base + (uint32_t)row * cfg->width,
			       src + (size_t)row * desc->pitch * 2U, row_bytes);
		}
	}

	if (ret != 0 || desc->frame_incomplete) {
		goto out;
	}

	sys_cache_data_flush_range(data->fb[data->back],
				   (size_t)cfg->width * cfg->height * 2U);
	if (data->blanked) {
		/* Framebuffer content is retained off-screen; blanking_off()
		 * will make this buffer the scanned frame. */
		data->frame_count++;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}

	k_sem_reset(&data->vsync_sem);
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		data->frame_drops++;
		LOG_WRN("VSYNC timeout; frame dropped, indices retained");
		/* Discard the failed back buffer so the next partial
		 * update starts from the frame still being scanned. */
		suniv_display_sync_back(dev);
		ret = -ETIMEDOUT;
		goto out;
	}

	ret = suniv_debe_set_address(dev, data->fb[data->back], true);
	if (ret != 0) {
		data->debe_load_timeouts++;
		data->frame_drops++;
		LOG_WRN("DEBE load timeout; frame not committed");
		if (suniv_debe_recover_front(dev) != 0) {
			LOG_ERR("DEBE recovery failed; display stopped");
			suniv_display_fail_safe(dev);
		}
		ret = -ETIMEDOUT;
		goto out;
	}

	data->front = data->back;
	data->back = 1U - data->back;
	data->frame_count++;
	data->swap_count++;
	/* LVGL partial refresh only redraws dirty areas, so the old
	 * front buffer must become an exact copy of the new front. */
	suniv_display_sync_back(dev);

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static int suniv_display_read(const struct device *dev, const uint16_t x,
			      const uint16_t y,
			      const struct display_buffer_descriptor *desc,
			      void *buf)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint8_t *dst = buf;

	if (!data->started || desc == NULL || buf == NULL) {
		return -EAGAIN;
	}
	if (desc->width == 0U || desc->height == 0U ||
	    x >= cfg->width || y >= cfg->height ||
	    (uint32_t)x + desc->width > cfg->width ||
	    (uint32_t)y + desc->height > cfg->height ||
	    desc->pitch < desc->width ||
	    desc->buf_size < (size_t)desc->pitch * desc->height * 2U) {
		return -EINVAL;
	}

	const uint16_t *fb = data->blanked ? data->fb[data->back] :
					     data->fb[data->front];

	for (uint16_t row = 0U; row < desc->height; row++) {
		memcpy(dst + (size_t)row * desc->pitch * 2U,
		       fb + (uint32_t)(y + row) * cfg->width + x,
		       (size_t)desc->width * 2U);
	}
	return 0;
}

static int suniv_display_clear(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	int ret = 0;

	if (!data->started) {
		return -EAGAIN;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	memset(data->fb[data->back], 0, (size_t)cfg->width * cfg->height * 2U);
	sys_cache_data_flush_range(data->fb[data->back],
				   (size_t)cfg->width * cfg->height * 2U);

	if (data->blanked) {
		data->frame_count++;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}

	k_sem_reset(&data->vsync_sem);
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		data->frame_drops++;
		LOG_WRN("VSYNC timeout during clear; clear dropped");
		suniv_display_sync_back(dev);
		ret = -ETIMEDOUT;
		goto out;
	}

	ret = suniv_debe_set_address(dev, data->fb[data->back], true);
	if (ret != 0) {
		data->debe_load_timeouts++;
		data->frame_drops++;
		LOG_WRN("DEBE load timeout during clear; clear not committed");
		if (suniv_debe_recover_front(dev) != 0) {
			LOG_ERR("DEBE recovery failed; display stopped");
			suniv_display_fail_safe(dev);
		}
		ret = -ETIMEDOUT;
		goto out;
	}

	data->front = data->back;
	data->back = 1U - data->back;
	data->frame_count++;
	data->swap_count++;
	suniv_display_sync_back(dev);
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static void *suniv_display_get_framebuffer(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;

	return data->fb[data->back];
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
	caps->supported_pixel_formats = PIXEL_FORMAT_RGB_565;
	caps->current_pixel_format = PIXEL_FORMAT_RGB_565;
	caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
	caps->screen_info = 0U;
}

static int suniv_display_set_pixel_format(const struct device *dev,
					  const enum display_pixel_format format)
{
	ARG_UNUSED(dev);
	return format == PIXEL_FORMAT_RGB_565 ? 0 : -ENOTSUP;
}

static int suniv_display_set_orientation(const struct device *dev,
					 const enum display_orientation orientation)
{
	ARG_UNUSED(dev);
	return orientation == DISPLAY_ORIENTATION_NORMAL ? 0 : -ENOTSUP;
}

static int suniv_display_blanking_on(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_display_backlight_set(dev, 0U);
	suniv_tcon_write(dev, TCON_GCTL, 0U);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0xffffffffU);
	suniv_debe_write(dev, DEBE_MODE, 0U);
	data->blanked = true;
	/* Output was stopped deterministically; a later blanking_off() retries
	 * scanout from the latest buffer. */
	data->debe_fault = false;
	k_mutex_unlock(&data->lock);
	return ret;
}

static int suniv_display_blanking_off(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (!data->blanked) {
		ret = suniv_display_backlight_set(dev, data->brightness);
		k_mutex_unlock(&data->lock);
		return ret;
	}

	/* Make the latest written buffer the scanout buffer.  The DEBE load
	 * completion is the frame-ready indication; only then may the
	 * backlight be enabled. */
	suniv_debe_write(dev, DEBE_MODE, 0U);
	suniv_debe_set_address(dev, data->fb[data->back], false);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0U);
	suniv_tcon_write(dev, TCON_GCTL, TCON_GCTL_EN);
	suniv_tcon_vblank_enable(dev);
	suniv_debe_write(dev, DEBE_MODE,
			 DEBE_MODE_EN | DEBE_MODE_START | DEBE_MODE_LAYER0_EN);
	ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
	if (ret != 0) {
		data->debe_load_timeouts++;
		LOG_WRN("DEBE load timeout while unblanking; display kept blanked");
		suniv_display_fail_safe(dev);
		k_mutex_unlock(&data->lock);
		return -ETIMEDOUT;
	}

	data->front = data->back;
	data->back = 1U - data->back;
	data->swap_count++;
	data->blanked = false;
	data->debe_fault = false;
	/* The old front becomes the partial-refresh baseline. */
	suniv_display_sync_back(dev);
	ret = suniv_display_backlight_set(dev, data->brightness);
	k_mutex_unlock(&data->lock);
	return ret;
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
	stats->vsync_count = data->vsync_count;
	stats->vsync_timeouts = data->vsync_timeouts;
	stats->debe_load_timeouts = data->debe_load_timeouts;
	stats->frame_drops = data->frame_drops;
	stats->dma_copy_count = data->dma_copy_count;
	stats->dma_fallback_count = data->dma_fallback_count;
	stats->front = data->front;
	stats->back = data->back;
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
	k_sem_init(&data->dma_sem, 0, 1);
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

	memset(data->fb[0], 0, (size_t)cfg->width * cfg->height * 2U);
	memset(data->fb[1], 0, (size_t)cfg->width * cfg->height * 2U);
	sys_cache_data_flush_range(data->fb[0], (size_t)cfg->width * cfg->height * 2U);
	sys_cache_data_flush_range(data->fb[1], (size_t)cfg->width * cfg->height * 2U);

	suniv_debe_set_mode(dev);
	suniv_debe_set_address(dev, data->fb[0], false);
	ret = suniv_tcon_set_mode(dev);
	if (ret != 0) {
		LOG_ERR("TCON mode setup failed: %d", ret);
		return ret;
	}

	/* Zephyr display drivers are blanked after init.  Program the panel
	 * timings but keep TCON/DEBE stopped and the backlight off. */
	suniv_tcon_write(dev, TCON_GCTL, 0U);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0xffffffffU);
	suniv_debe_write(dev, DEBE_MODE, 0U);

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority),
		    suniv_display_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));

	data->front = 0U;
	data->back = 1U;
	data->started = true;
	data->blanked = true;
	data->debe_fault = false;
	return 0;
}

#define SUNIV_DISPLAY_INIT(inst)						\
	PINCTRL_DT_INST_DEFINE(inst);						\
	static uint16_t suniv_fb0_##inst[DT_INST_PROP(inst, width) *		\
					 DT_INST_PROP(inst, height)]		\
		__aligned(32);							\
	static uint16_t suniv_fb1_##inst[DT_INST_PROP(inst, width) *		\
					 DT_INST_PROP(inst, height)]		\
		__aligned(32);							\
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
		.default_brightness = DT_INST_PROP(inst, default_brightness),	\
		.has_dma = DT_INST_DMAS_HAS_NAME(inst, copy),			\
		.dma = COND_CODE_1(DT_INST_DMAS_HAS_NAME(inst, copy),		\
			(DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, copy))), (NULL)), \
		.dma_channel = COND_CODE_1(DT_INST_DMAS_HAS_NAME(inst, copy),	\
			(DT_INST_DMAS_CELL_BY_NAME(inst, copy, channel)), (0)),	\
	};									\
	static struct suniv_display_data suniv_display_data_##inst = {		\
		.fb = { suniv_fb0_##inst, suniv_fb1_##inst },			\
	};									\
	DEVICE_DT_INST_DEFINE(inst, suniv_display_init, NULL,			\
			      &suniv_display_data_##inst,			\
			      &suniv_display_cfg_##inst, POST_KERNEL,		\
			      CONFIG_DISPLAY_SUNIV_INIT_PRIORITY,		\
			      &suniv_display_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_DISPLAY_INIT)
