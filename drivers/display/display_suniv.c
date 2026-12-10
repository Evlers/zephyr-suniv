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

#include "display_suniv_fe.h"

LOG_MODULE_REGISTER(display_suniv, CONFIG_DISPLAY_LOG_LEVEL);

#define DEBE_MODE		0x800U
#define DEBE_BACKCOLOR		0x804U
#define DEBE_DISP_SIZE		0x808U
#define DEBE_LAYER0_SIZE	0x810U
#define DEBE_LAYER0_POS		0x820U
#define DEBE_LAYER0_STRIDE	0x840U
#define DEBE_LAYER0_ADDR_LO	0x850U
#define DEBE_LAYER_ADDR_HI	0x860U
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
#define DEBE_MODE_LAYER1_EN	BIT(9)
#define DEBE_MODE_LAYER2_EN	BIT(10)
#define DEBE_MODE_LAYER3_EN	BIT(11)

/* 0x860 packs four high address bits per layer: [3:0], [11:8], [19:16], [27:24]. */
#define DEBE_LAYER_ADDR_HI_MASK(layer)	(0xfU << ((layer) * 8U))

/*
 * LAYER0 can either scan SDRAM or consume the DEFE video stream.  The
 * frontend-fed layer is opaque XRGB8888: the DE1.0 frontend output stage
 * always produces packed 32-bit RGB (manual 5.2.5.18, DATA_FMT 010) and the
 * DEBE layer format is 1001 = padding:8/R:8/G:8/B:8 (manual 5.3.5.27).
 */
#define DEBE_LAYER0_ATTR0_VDOEN	BIT(1)
#define DEBE_LAYER0_ATTR1_RGB565	(0x05U << 8)
#define DEBE_LAYER0_ATTR1_XRGB8888	(0x09U << 8)
#define DEBE_LAYER0_ATTR1_ARGB8888	(0x0aU << 8)
#define DEBE_LAYER0_ATTR1_RGB888	(0x0bU << 8)
#define DEBE_LAYER0_ATTR1_BGR_SWAP	BIT(2)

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

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
#define SUNIV_DISPLAY_NUM_FB	2U
#else
#define SUNIV_DISPLAY_NUM_FB	1U
#endif

/*
 * Single-buffer mode has no back buffer to refresh, but the pixels just
 * written still have to be cleaned from the data cache before the DEBE scans
 * them.  Tracking the written region always pays off there, so dirty flushing
 * is unconditional without a second buffer; with double buffering it is
 * governed by CONFIG_DISPLAY_SUNIV_DIRTY_SYNC.
 */
#if !defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER) || defined(CONFIG_DISPLAY_SUNIV_DIRTY_SYNC)
#define SUNIV_DISPLAY_DIRTY_FLUSH 1
#else
#define SUNIV_DISPLAY_DIRTY_FLUSH 0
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
	uint8_t *fb[SUNIV_DISPLAY_NUM_FB];
	uint8_t front;
	uint8_t back;
	uint16_t dirty_x0;
	uint16_t dirty_y0;
	uint16_t dirty_x1;
	uint16_t dirty_y1;
	bool dirty_valid;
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
	uint32_t fe_frames;
	uint32_t fe_conversions;
	uint32_t fe_errors;
	bool fe_active;
	bool dither_enabled;
	bool global_alpha_enabled;
	uint8_t global_alpha;
	bool plane_enabled[4];
	struct suniv_display_plane_cfg plane_cfg[4];
	void *fe_scratch;
	size_t fe_scratch_size;
#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
	/* Block list scratch shared by the serialized row copies. */
	struct dma_block_config dma_blocks[SUNIV_DISPLAY_DMA_MAX_ROWS];
#endif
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

/* ATTR0 global alpha: value in bits 31:24, enable in bit 0. */
static uint32_t suniv_debe_alpha_bits(bool enable, uint8_t alpha)
{
	return enable ? (((uint32_t)alpha << 24) | BIT(0)) : 0U;
}

/*
 * LAYER0 attribute control 0.  VDOEN selects the DEFE video stream instead
 * of SDRAM scanout; overlay planes share the same alpha encoding.
 */
static uint32_t suniv_debe_attr0_value(const struct device *dev, bool video)
{
	const struct suniv_display_data *data = dev->data;
	uint32_t attr0 = video ? DEBE_LAYER0_ATTR0_VDOEN : 0U;

	attr0 |= suniv_debe_alpha_bits(data->global_alpha_enabled,
				       data->global_alpha);

	return attr0;
}

static uint32_t suniv_debe_mode_start_value(const struct device *dev)
{
	const struct suniv_display_data *data = dev->data;
	uint32_t mode = DEBE_MODE_EN | DEBE_MODE_START | DEBE_MODE_LAYER0_EN;

	if (data->plane_enabled[1]) {
		mode |= DEBE_MODE_LAYER1_EN;
	}
	if (data->plane_enabled[2]) {
		mode |= DEBE_MODE_LAYER2_EN;
	}
	if (data->plane_enabled[3]) {
		mode |= DEBE_MODE_LAYER3_EN;
	}

	return mode;
}

struct suniv_layer_regs {
	uint16_t size;
	uint16_t pos;
	uint16_t stride;
	uint16_t addr_lo;
	uint16_t attr0;
	uint16_t attr1;
	uint32_t mode_en;
};

static const struct suniv_layer_regs suniv_layer_regs[4] = {
	[0] = { DEBE_LAYER0_SIZE, DEBE_LAYER0_POS, DEBE_LAYER0_STRIDE,
		 DEBE_LAYER0_ADDR_LO, DEBE_LAYER0_ATTR0, DEBE_LAYER0_ATTR1,
		 DEBE_MODE_LAYER0_EN },
	[1] = { 0x814U, 0x824U, 0x844U, 0x854U, 0x894U, 0x8a4U, DEBE_MODE_LAYER1_EN },
	[2] = { 0x818U, 0x828U, 0x848U, 0x858U, 0x898U, 0x8a8U, DEBE_MODE_LAYER2_EN },
	[3] = { 0x81cU, 0x82cU, 0x84cU, 0x85cU, 0x89cU, 0x8acU, DEBE_MODE_LAYER3_EN },
};

static int suniv_plane_format(enum display_pixel_format format,
			      uint32_t *fbfmt, uint8_t *bpp)
{
	switch (format) {
	case PIXEL_FORMAT_RGB_565:
		*fbfmt = DEBE_LAYER0_ATTR1_RGB565;
		*bpp = 2U;
		return 0;
	case PIXEL_FORMAT_RGB_888:
		*fbfmt = DEBE_LAYER0_ATTR1_RGB888;
		*bpp = 3U;
		return 0;
	case PIXEL_FORMAT_ARGB_8888:
		*fbfmt = DEBE_LAYER0_ATTR1_ARGB8888;
		*bpp = 4U;
		return 0;
	case PIXEL_FORMAT_XRGB_8888:
		*fbfmt = DEBE_LAYER0_ATTR1_XRGB8888;
		*bpp = 4U;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static void suniv_debe_set_layer_address(const struct device *dev, uint8_t layer,
					 const void *fb)
{
	uint32_t addr = (uint32_t)(uintptr_t)fb;
	uint32_t mask = DEBE_LAYER_ADDR_HI_MASK(layer);
	uint32_t hi;

	suniv_debe_write(dev, suniv_layer_regs[layer].addr_lo, addr << 3);
	hi = suniv_debe_read(dev, DEBE_LAYER_ADDR_HI);
	hi = (hi & ~mask) | (((addr >> 29) & 0xfU) << (layer * 8U));
	suniv_debe_write(dev, DEBE_LAYER_ADDR_HI, hi);
}

static int suniv_plane_program_locked(const struct device *dev, uint8_t plane)
{
	const struct suniv_display_config *dcfg = dev->config;
	const struct suniv_display_data *data = dev->data;
	const struct suniv_display_plane_cfg *cfg = &data->plane_cfg[plane];
	const struct suniv_layer_regs *regs = &suniv_layer_regs[plane];
	uint32_t fbfmt;
	uint32_t attr0;
	uint16_t stride;
	uint8_t bpp;
	int ret;

	ret = suniv_plane_format(cfg->format, &fbfmt, &bpp);
	if (ret != 0) {
		return ret;
	}

	stride = cfg->stride_px != 0U ? cfg->stride_px : cfg->width;
	sys_cache_data_flush_range((void *)cfg->framebuffer,
				   (size_t)stride * cfg->height * bpp);

	suniv_debe_write(dev, regs->size,
			 ((uint32_t)(cfg->height - 1U) << 16) |
				 (cfg->width - 1U));
	suniv_debe_write(dev, regs->pos,
			 ((uint32_t)cfg->y << 16) | cfg->x);
	suniv_debe_write(dev, regs->stride,
			 (uint32_t)stride * bpp * 8U);

	attr0 = suniv_debe_alpha_bits(cfg->alpha_enable, cfg->global_alpha) |
		((uint32_t)(cfg->priority & 0x3U) << 10) | BIT(15);
	suniv_debe_write(dev, regs->attr0, attr0);
	suniv_debe_write(dev, regs->attr1,
			 fbfmt |
				 (dcfg->bgr_order ? DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
	suniv_debe_set_layer_address(dev, plane, cfg->framebuffer);

	return 0;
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

/*
 * FRM_CTL value for the configured panel bus.  bit31 enables the dither
 * (FRM) stage; bits 6/4 select the R/B 5-bit output mode used by RGB565
 * panels.  RGB666 needs only the enable bit and RGB888 bypasses the stage.
 */
static uint32_t suniv_tcon_frm_ctl_value(const struct suniv_display_config *cfg)
{
	switch (cfg->panel_format) {
	case 2U:	/* rgb888 */
		return 0U;
	case 1U:	/* rgb666 */
		return BIT(31);
	default:	/* rgb565 */
		return BIT(31) | BIT(6) | BIT(4);
	}
}

/*
 * Default dither state at mode setup.  When the framebuffer and the panel
 * are both RGB565 the source already has the panel's precision: dithering
 * cannot add depth and only introduces a slight colour shift/noise, so
 * leave the FRM stage off.  Other combinations keep the reference BSP
 * sequence.  suniv_display_set_dither() can still force the panel-format
 * value for A/B comparisons.
 */
static uint32_t suniv_tcon_default_frm_ctl(const struct suniv_display_config *cfg)
{
	if (cfg->panel_format == 0U && cfg->bytes_per_pixel == 2U) {
		return 0U;
	}

	return suniv_tcon_frm_ctl_value(cfg);
}

static int suniv_tcon_set_mode(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint32_t h_bp = cfg->hsw + cfg->hbp;
	uint32_t v_bp = cfg->vsw + cfg->vbp;
	uint32_t h_total = cfg->width + cfg->hfp + h_bp;
	uint32_t v_total = cfg->height + cfg->vfp + v_bp;
	uint32_t video_pll;
	uint32_t div;
	uint32_t pol;
	uint32_t frm;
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

	/* FRM (dither) seed/table values from the reference BSP.  The TCON
	 * converts the DEBE 8-bit channels to the panel bus: rgb565 sets the
	 * R/B 5-bit mode (G stays 6-bit), rgb666 only enables dithering, and
	 * rgb888 disables it entirely. */
	for (uint32_t i = 0U; i < 6U; i++) {
		suniv_tcon_write(dev, 0x14U + 4U * i, 0x11111111U);
	}
	suniv_tcon_write(dev, 0x2cU, 0x01010000U);
	suniv_tcon_write(dev, 0x30U, 0x15151111U);
	suniv_tcon_write(dev, 0x34U, 0x57575555U);
	suniv_tcon_write(dev, 0x38U, 0x7f7f7777U);
	frm = suniv_tcon_default_frm_ctl(cfg);
	suniv_tcon_write(dev, TCON_FRM_CTL, frm);
	data->dither_enabled = (frm != 0U);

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
	suniv_debe_write(dev, DEBE_LAYER0_STRIDE,
			 (uint32_t)cfg->width * cfg->bytes_per_pixel * 8U);
	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev, false));
	suniv_debe_write(dev, DEBE_LAYER0_ATTR1,
			 cfg->debe_fbfmt |
				 (cfg->bgr_order ? DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_START);
	suniv_debe_write(dev, DEBE_MODE, DEBE_MODE_EN | DEBE_MODE_START);
}

static void suniv_debe_program_address(const struct device *dev,
				       const void *fb)
{
	/*
	 * The reference BSP switches the DEBE to manual load, writes the new
	 * layer address and starts the load explicitly.
	 */
	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
	suniv_debe_set_layer_address(dev, 0U, fb);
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
	suniv_debe_write(dev, DEBE_MODE, suniv_debe_mode_start_value(dev));

	return suniv_debe_wait_load(dev, DEBE_RECOVERY_TIMEOUT_MS);
}

/*
 * Leave the frontend path and restore the configured 1:1 SDRAM scanout.
 * The layer address register is deliberately left alone: it still holds the
 * frame that was scanned before the frontend took over, and every caller
 * (display_write/clear/present) programs a new address right after this, so
 * the manual load that follows publishes the restored attributes together
 * with the new buffer.  This is the reverse of the switch performed in
 * suniv_display_present_rect().
 */
static void suniv_display_fe_leave_locked(const struct device *dev)
{
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;

	if (!data->fe_active) {
		return;
	}
	suniv_fe_stop(cfg->defe);
	data->fe_active = false;
	if (data->blanked || data->debe_fault) {
		return;
	}

	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev, false));
	suniv_debe_write(dev, DEBE_LAYER0_ATTR1,
			 cfg->debe_fbfmt |
				 (cfg->bgr_order ? DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
	suniv_debe_write(dev, DEBE_LAYER0_SIZE,
			 ((uint32_t)(cfg->height - 1U) << 16) | (cfg->width - 1U));
	suniv_debe_write(dev, DEBE_LAYER0_POS, 0U);
	suniv_debe_write(dev, DEBE_LAYER0_STRIDE,
			 (uint32_t)cfg->width * cfg->bytes_per_pixel * 8U);
#else
	ARG_UNUSED(dev);
#endif
}

static void suniv_display_fail_safe(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	suniv_display_fe_leave_locked(dev);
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

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
/*
 * Copy a rectangle between buffers whose rows have different pitches.  The
 * suniv DMA controller only moves linear runs, so every row becomes one block
 * of a software block list; the DMA driver walks the chain from the
 * completion interrupt.  Double buffering copies the off-screen back buffer;
 * single-buffer mode copies the scanned frame directly.
 */
static int suniv_display_dma_copy_rows(const struct device *dev, void *dst,
				       size_t dst_stride, const void *src,
				       size_t src_stride, size_t row_bytes,
				       size_t rows)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	struct dma_block_config *blocks = data->dma_blocks;
	uint32_t max_blocks = SUNIV_DISPLAY_DMA_MAX_ROWS;
	size_t row = 0U;
	int ret;

	if (!cfg->has_dma || rows == 0U || row_bytes < 16U ||
	    (row_bytes & 3U) != 0U || (src_stride & 3U) != 0U ||
	    (dst_stride & 3U) != 0U || ((uintptr_t)src & 3U) != 0U ||
	    ((uintptr_t)dst & 3U) != 0U) {
		return -ENOTSUP;
	}

	if (dma_get_attribute(cfg->dma, DMA_ATTR_MAX_BLOCK_COUNT, &max_blocks) != 0 ||
	    max_blocks == 0U) {
		max_blocks = SUNIV_DISPLAY_DMA_MAX_ROWS;
	}
	max_blocks = MIN(max_blocks, (uint32_t)SUNIV_DISPLAY_DMA_MAX_ROWS);

	while (row < rows) {
		size_t count = MIN((size_t)max_blocks, rows - row);
		struct dma_config dma_cfg = {0};

		memset(blocks, 0, sizeof(blocks[0]) * count);
		for (size_t i = 0U; i < count; i++) {
			uint8_t *dst_row = (uint8_t *)dst + (row + i) * dst_stride;
			const uint8_t *src_row =
				(const uint8_t *)src + (row + i) * src_stride;

			sys_cache_data_flush_range((void *)src_row, row_bytes);
			sys_cache_data_flush_range(dst_row, row_bytes);
			blocks[i].source_address = (uint32_t)(uintptr_t)src_row;
			blocks[i].dest_address = (uint32_t)(uintptr_t)dst_row;
			blocks[i].block_size = (uint32_t)row_bytes;
			blocks[i].source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
			blocks[i].dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
			blocks[i].next_block =
				(i + 1U < count) ? &blocks[i + 1U] : NULL;
		}

		dma_cfg.channel_direction = MEMORY_TO_MEMORY;
		dma_cfg.source_data_size = 4U;
		dma_cfg.dest_data_size = 4U;
		dma_cfg.source_burst_length = 4U;
		dma_cfg.dest_burst_length = 4U;
		dma_cfg.dma_callback = suniv_dma_callback;
		dma_cfg.user_data = data;
		dma_cfg.block_count = count;
		dma_cfg.head_block = &blocks[0];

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
		if (data->dma_status != DMA_STATUS_COMPLETE) {
			return -EIO;
		}
		data->dma_copy_count++;

		for (size_t i = 0U; i < count; i++) {
			sys_cache_data_invd_range((uint8_t *)dst +
							  (row + i) * dst_stride,
						  row_bytes);
		}
		row += count;
	}

	return 0;
}
#endif /* CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY */

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER) && defined(CONFIG_DISPLAY_SUNIV_DIRTY_SYNC)
static void suniv_display_sync_dirty(const struct device *dev);
#endif

/*
 * Refresh the back buffer from the front buffer after a swap.  With dirty
 * synchronization only the pixels written in the last frame differ, so only
 * those are copied; otherwise the whole frame is copied.  Single-buffer mode
 * has no second buffer, so there is nothing to refresh.
 */
static void suniv_display_sync_back(const struct device *dev)
{
#if !defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	ARG_UNUSED(dev);
#elif defined(CONFIG_DISPLAY_SUNIV_DIRTY_SYNC)
	suniv_display_sync_dirty(dev);
#else
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	size_t bytes = (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel;
	int ret;

	ret = suniv_display_dma_copy(dev, data->fb[data->back], data->fb[data->front], bytes);
	if (ret != 0) {
		data->dma_fallback_count++;
		memcpy(data->fb[data->back], data->fb[data->front], bytes);
		sys_cache_data_flush_range(data->fb[data->back], bytes);
	}
#endif
}

#if SUNIV_DISPLAY_DIRTY_FLUSH
/* Track the union of the areas written since the last commit. */
static void suniv_display_dirty_add(struct suniv_display_data *data,
				    uint16_t x, uint16_t y, uint16_t width,
				    uint16_t height)
{
	uint16_t x1 = x + width;
	uint16_t y1 = y + height;

	if (!data->dirty_valid) {
		data->dirty_x0 = x;
		data->dirty_y0 = y;
		data->dirty_x1 = x1;
		data->dirty_y1 = y1;
		data->dirty_valid = true;
		return;
	}

	data->dirty_x0 = MIN(data->dirty_x0, x);
	data->dirty_y0 = MIN(data->dirty_y0, y);
	data->dirty_x1 = MAX(data->dirty_x1, x1);
	data->dirty_y1 = MAX(data->dirty_y1, y1);
}

static void suniv_display_flush_dirty(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	size_t row_bytes;
	size_t offset;

	if (!data->dirty_valid) {
		sys_cache_data_flush_range(data->fb[data->back],
					   (size_t)cfg->width * cfg->height *
						   cfg->bytes_per_pixel);
		return;
	}

	row_bytes = (size_t)(data->dirty_x1 - data->dirty_x0) *
		    cfg->bytes_per_pixel;
	if (data->dirty_x0 == 0U && data->dirty_x1 == cfg->width) {
		offset = (size_t)data->dirty_y0 * cfg->width * cfg->bytes_per_pixel;
		sys_cache_data_flush_range(data->fb[data->back] + offset,
					   row_bytes *
						   (data->dirty_y1 - data->dirty_y0));
		return;
	}

	for (uint16_t row = data->dirty_y0; row < data->dirty_y1; row++) {
		offset = ((size_t)row * cfg->width + data->dirty_x0) *
			 cfg->bytes_per_pixel;
		sys_cache_data_flush_range(data->fb[data->back] + offset,
					   row_bytes);
	}
}
#endif /* SUNIV_DISPLAY_DIRTY_FLUSH */

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER) && defined(CONFIG_DISPLAY_SUNIV_DIRTY_SYNC)
/*
 * Copy only the pixels changed in this frame from the new front buffer to the
 * back buffer.  The untouched area is already identical in both buffers.
 */
static void suniv_display_sync_dirty(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint16_t height;
	size_t row_bytes;
	size_t offset;
	uint8_t *src;
	uint8_t *dst;
	int ret;

	if (!data->dirty_valid) {
		return;
	}

	height = data->dirty_y1 - data->dirty_y0;
	row_bytes = (size_t)(data->dirty_x1 - data->dirty_x0) *
		    cfg->bytes_per_pixel;
	offset = ((size_t)data->dirty_y0 * cfg->width + data->dirty_x0) *
		 cfg->bytes_per_pixel;
	src = data->fb[data->front] + offset;
	dst = data->fb[data->back] + offset;

	if (data->dirty_x0 == 0U && data->dirty_x1 == cfg->width &&
	    row_bytes * height >= 4096U) {
		ret = suniv_display_dma_copy(dev, dst, src, row_bytes * height);
		if (ret == 0) {
			return;
		}
	}

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
	/* Partial-width rows are not contiguous because of the framebuffer
	 * pitch; hand them to the DMA as one block per row. */
	if ((data->dirty_x0 != 0U || data->dirty_x1 != cfg->width) &&
	    row_bytes * height >= 4096U) {
		ret = suniv_display_dma_copy_rows(
			dev, dst, (size_t)cfg->width * cfg->bytes_per_pixel, src,
			(size_t)cfg->width * cfg->bytes_per_pixel, row_bytes,
			height);
		if (ret == 0) {
			return;
		}
	}
#endif /* CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY */

	for (uint16_t row = 0U; row < height; row++) {
		memcpy(dst + (size_t)row * cfg->width * cfg->bytes_per_pixel,
		       src + (size_t)row * cfg->width * cfg->bytes_per_pixel,
		       row_bytes);
	}

	/* The next commit only flushes its own dirty area, so make the copied
	 * pixels visible to DEBE now. */
	if (data->dirty_x0 == 0U && data->dirty_x1 == cfg->width) {
		sys_cache_data_flush_range(dst, row_bytes * height);
	} else {
		for (uint16_t row = 0U; row < height; row++) {
			sys_cache_data_flush_range(
				dst + (size_t)row * cfg->width * cfg->bytes_per_pixel,
				row_bytes);
		}
	}
}
#endif /* CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER && CONFIG_DISPLAY_SUNIV_DIRTY_SYNC */

/* Make the pixels written into the back buffer visible to the DEBE. */
static void suniv_display_flush_written(const struct device *dev)
{
#if SUNIV_DISPLAY_DIRTY_FLUSH
	suniv_display_flush_dirty(dev);
#else
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;

	sys_cache_data_flush_range(data->fb[data->back],
				   (size_t)cfg->width * cfg->height *
					   cfg->bytes_per_pixel);
#endif
}

static int suniv_display_write(const struct device *dev, const uint16_t x,
			       const uint16_t y,
			       const struct display_buffer_descriptor *desc,
			       const void *buf)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint8_t *dst_base;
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
	if (desc->buf_size <
	    (size_t)desc->pitch * desc->height * cfg->bytes_per_pixel) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	suniv_display_fe_leave_locked(dev);
	dst_base = data->fb[data->back] +
		   ((size_t)y * cfg->width + x) * cfg->bytes_per_pixel;
	row_bytes = (size_t)desc->width * cfg->bytes_per_pixel;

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
		size_t bytes = row_bytes * desc->height;
		bool copied = false;

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
		/* Off-screen (double buffer) the DMA copy stays invisible until
		 * the swap.  In single-buffer mode it lands in the scanned frame
		 * while it is transferring, but it is still faster than the
		 * per-row CPU copy; the user chose that trade-off together with
		 * single-buffer tearing. */
		if (bytes >= 4096U) {
			ret = suniv_display_dma_copy_rows(
				dev, dst_base,
				(size_t)cfg->width * cfg->bytes_per_pixel, src,
				(size_t)desc->pitch * cfg->bytes_per_pixel,
				row_bytes, desc->height);
			if (ret == 0) {
				copied = true;
			} else {
				data->dma_fallback_count++;
				ret = 0;
			}
		}
#else
		ARG_UNUSED(bytes);
#endif
		if (!copied) {
			for (uint16_t row = 0U; row < desc->height; row++) {
				memcpy(dst_base +
					       (size_t)row * cfg->width *
						       cfg->bytes_per_pixel,
				       src + (size_t)row * desc->pitch *
						     cfg->bytes_per_pixel,
				       row_bytes);
			}
		}
	}

#if SUNIV_DISPLAY_DIRTY_FLUSH
	if (ret == 0) {
		suniv_display_dirty_add(data, x, y, desc->width, desc->height);
	}
#endif

	if (ret != 0 || desc->frame_incomplete) {
		goto out;
	}

	suniv_display_flush_written(dev);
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

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	k_sem_reset(&data->vsync_sem);
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		data->frame_drops++;
		LOG_WRN("VSYNC timeout; frame dropped, indices retained");
		/* Discard the failed back buffer so the next partial
		 * update starts from the frame still being scanned. */
		suniv_display_sync_back(dev);
		data->dirty_valid = false;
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
		suniv_display_sync_back(dev);
		data->dirty_valid = false;
		ret = -ETIMEDOUT;
		goto out;
	}

	data->front = data->back;
	data->back = 1U - data->back;
	data->frame_count++;
	data->swap_count++;
	/* Only the dirty pixels differ between the old and new front. */
	suniv_display_sync_back(dev);
	data->dirty_valid = false;
#else
	/* Single buffer: DEBE already scans the buffer that was just written.
	 * Program the address anyway so scanout returns to the internal
	 * framebuffer after an external present(), then let the DEBE pick up
	 * the new pixels on its next pass.  No VSYNC wait, so a write may land
	 * while the frame is being scanned (tearing). */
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
	data->frame_count++;
	data->dirty_valid = false;
#endif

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
	    desc->buf_size <
		    (size_t)desc->pitch * desc->height * cfg->bytes_per_pixel) {
		return -EINVAL;
	}

	const uint8_t *fb = data->blanked ? data->fb[data->back] :
					     data->fb[data->front];

	for (uint16_t row = 0U; row < desc->height; row++) {
		memcpy(dst + (size_t)row * desc->pitch * cfg->bytes_per_pixel,
		       fb + ((size_t)(y + row) * cfg->width + x) *
				    cfg->bytes_per_pixel,
		       (size_t)desc->width * cfg->bytes_per_pixel);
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
	suniv_display_fe_leave_locked(dev);
	memset(data->fb[data->back], 0,
	       (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel);
	sys_cache_data_flush_range(data->fb[data->back],
				   (size_t)cfg->width * cfg->height *
					   cfg->bytes_per_pixel);
#if SUNIV_DISPLAY_DIRTY_FLUSH
	/* The whole frame changed: refresh the back buffer fully as well. */
	suniv_display_dirty_add(data, 0U, 0U, cfg->width, cfg->height);
#endif

	if (data->blanked) {
		data->frame_count++;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	k_sem_reset(&data->vsync_sem);
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		data->frame_drops++;
		LOG_WRN("VSYNC timeout during clear; clear dropped");
		suniv_display_sync_back(dev);
		data->dirty_valid = false;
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
		suniv_display_sync_back(dev);
		data->dirty_valid = false;
		ret = -ETIMEDOUT;
		goto out;
	}

	data->front = data->back;
	data->back = 1U - data->back;
	data->frame_count++;
	data->swap_count++;
	suniv_display_sync_back(dev);
	data->dirty_valid = false;
#else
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
	data->frame_count++;
	data->dirty_valid = false;
#endif
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

static void *suniv_display_get_framebuffer(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;

	return data->fb[data->back];
}

/*
 * Zero-copy scanout of a producer-owned buffer (for example a CSI capture
 * buffer).  The swap uses the same VSYNC handshake and manual DEBE load as
 * display_write(), but it does not touch the internal framebuffers.  Once
 * this function returns, DEBE is scanning fb, so the caller must not write
 * that buffer again until a later present has moved scanout to another one.
 */
int suniv_display_present(const struct device *dev, const void *fb)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data;
	int ret = 0;

	if (dev == NULL || fb == NULL) {
		return -EINVAL;
	}

	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	suniv_display_fe_leave_locked(dev);
	if (data->blanked) {
		ret = -EAGAIN;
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
		ret = -ETIMEDOUT;
		goto out;
	}

	/* DEBE reads the external frame through the memory bus, so a buffer
	 * written by the CPU must be cleaned from the data cache first.  This
	 * is a plain clean: producers that wrote DRAM directly (for example
	 * the CSI) are unaffected. */
	sys_cache_data_flush_range((void *)fb,
				   (size_t)cfg->width * cfg->height *
					   cfg->bytes_per_pixel);

	ret = suniv_debe_set_address(dev, fb, true);
	if (ret != 0) {
		data->debe_load_timeouts++;
		data->frame_drops++;
		LOG_WRN("DEBE load timeout; external frame not committed");
		if (suniv_debe_recover_front(dev) != 0) {
			LOG_ERR("DEBE recovery failed; display stopped");
			suniv_display_fail_safe(dev);
		}
		ret = -ETIMEDOUT;
		goto out;
	}

	data->frame_count++;
	data->swap_count++;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

/*
 * Scaled presentation through the DE1.0 frontend.
 *
 * The frontend reads the source from SDRAM, scales it and streams packed
 * XRGB8888 into DEBE LAYER0 through the layer's video channel
 * (LAY_ATT_CTRL_REG0 bit 1, manual 5.3.5.23).  It replaces LAYER0's SDRAM
 * source rather than stacking on another layer: the manual allows only one
 * layer in video-channel mode, and Linux' sun4i_backend_update_layer_frontend()
 * programs the same bit on the plane's own layer and skips its buffer
 * address/line-width registers.  LAYER0 keeps its pipe/priority, so the 1:1
 * path and the scaled path are two sources for the same layer and switch
 * cleanly through the manual DEBE load.
 */
int suniv_display_present_rect(const struct device *dev, const void *fb,
			       uint32_t fmt, uint16_t src_w, uint16_t src_h,
			       uint16_t dst_x, uint16_t dst_y,
			       uint16_t dst_w, uint16_t dst_h)
{
	const struct suniv_display_config *cfg;
	struct suniv_display_data *data;
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	struct suniv_fe_frame frame = {0};
	int ret;
#endif

	if (dev == NULL || fb == NULL) {
		return -EINVAL;
	}
	cfg = dev->config;
	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}

	if (dst_w == 0U || dst_h == 0U ||
	    (uint32_t)dst_x + dst_w > cfg->width ||
	    (uint32_t)dst_y + dst_h > cfg->height) {
		return -EINVAL;
	}

	if (fmt != SUNIV_DISPLAY_FMT_RGB565 && fmt != SUNIV_DISPLAY_FMT_YUYV) {
		return -ENOTSUP;
	}

	/* Same size, same place, same format: keep the original zero-copy
	 * DEBE scanout and leave the frontend off. */
	if (fmt == SUNIV_DISPLAY_FMT_RGB565 &&
	    cfg->bytes_per_pixel == 2U &&
	    src_w == cfg->width && src_h == cfg->height &&
	    dst_x == 0U && dst_y == 0U &&
	    dst_w == cfg->width && dst_h == cfg->height) {
		return suniv_display_present(dev, fb);
	}

#if !defined(CONFIG_DISPLAY_SUNIV_FE)
	return -ENOTSUP;
#else
	ret = suniv_fe_check(fmt, src_w, src_h, dst_w, dst_h);
	if (ret != 0) {
		return ret;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->blanked) {
		ret = -EAGAIN;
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
		data->fe_errors++;
		ret = -ETIMEDOUT;
		goto out;
	}

	if (fmt == SUNIV_DISPLAY_FMT_YUYV) {
		/* The frontend reads the packed source through the memory bus,
		 * not through the CPU cache, so clean any dirty lines first. */
		sys_cache_data_flush_range((void *)fb, (size_t)src_w * src_h * 2U);
		frame.src_addr = (uint32_t)(uintptr_t)fb;
		frame.src_stride = (uint32_t)src_w * 2U;
		frame.fmt = SUNIV_FE_INPUT_YUYV;
	} else {
		size_t bytes = suniv_fe_xrgb8888_bytes(src_w, src_h);

		if (bytes > data->fe_scratch_size) {
			void *scratch = k_aligned_alloc(32U, bytes);

			if (scratch == NULL) {
				LOG_ERR("DEFE staging buffer allocation failed (%u bytes)",
					(uint32_t)bytes);
				data->fe_errors++;
				ret = -ENOMEM;
				goto out;
			}
			if (data->fe_scratch != NULL) {
				k_free(data->fe_scratch);
			}
			data->fe_scratch = scratch;
			data->fe_scratch_size = bytes;
		}

		suniv_fe_convert_rgb565(fb, data->fe_scratch, src_w, src_h);
		sys_cache_data_flush_range(data->fe_scratch, bytes);
		frame.src_addr = (uint32_t)(uintptr_t)data->fe_scratch;
		frame.src_stride = (uint32_t)src_w * 4U;
		frame.fmt = SUNIV_FE_INPUT_XRGB8888;
		data->fe_conversions++;
	}
	frame.src_w = src_w;
	frame.src_h = src_h;
	frame.dst_w = dst_w;
	frame.dst_h = dst_h;

	if (!data->fe_active) {
		suniv_fe_start(cfg->defe);
		data->fe_active = true;
	}
	suniv_fe_program_frame(cfg->defe, &frame);

	/* LAYER0 consumes the frontend stream; its size/position describe the
	 * destination rectangle on the panel.  FBFMT is XRGB8888 because the
	 * frontend output stage always produces packed 32-bit RGB. */
	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev, true));
	suniv_debe_write(dev, DEBE_LAYER0_ATTR1,
			 DEBE_LAYER0_ATTR1_XRGB8888 |
				 (cfg->bgr_order ? DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
	suniv_debe_write(dev, DEBE_LAYER0_SIZE,
			 ((uint32_t)(dst_h - 1U) << 16) | (dst_w - 1U));
	suniv_debe_write(dev, DEBE_LAYER0_POS,
			 ((uint32_t)dst_y << 16) | dst_x);
	suniv_debe_write(dev, DEBE_REG_CTRL,
			 DEBE_REG_LOAD_MANUAL | DEBE_REG_LOAD_START);
	ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
	if (ret != 0) {
		data->debe_load_timeouts++;
		data->frame_drops++;
		data->fe_errors++;
		LOG_WRN("DEBE load timeout; scaled frame not committed");
		suniv_display_fe_leave_locked(dev);
		if (suniv_debe_recover_front(dev) != 0) {
			LOG_ERR("DEBE recovery failed; display stopped");
			suniv_display_fail_safe(dev);
		}
		ret = -ETIMEDOUT;
		goto out;
	}

	data->fe_frames++;
	data->frame_count++;
	data->swap_count++;
out:
	k_mutex_unlock(&data->lock);
	return ret;
#endif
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
	caps->screen_info = 0U;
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

static int suniv_display_blanking_on(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	/* Restore LAYER0 to SDRAM scanout before the output is stopped so a
	 * later blanking_off() re-enables the 1:1 path, not a stalled FE
	 * video channel. */
	suniv_display_fe_leave_locked(dev);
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
	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev, false));
	for (uint8_t plane = 1U; plane <= 3U; plane++) {
		if (data->plane_enabled[plane]) {
			(void)suniv_plane_program_locked(dev, plane);
		}
	}
	suniv_debe_set_address(dev, data->fb[data->back], false);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0U);
	suniv_tcon_write(dev, TCON_GCTL, TCON_GCTL_EN);
	suniv_tcon_vblank_enable(dev);
	suniv_debe_write(dev, DEBE_MODE, suniv_debe_mode_start_value(dev));
	ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
	if (ret != 0) {
		data->debe_load_timeouts++;
		LOG_WRN("DEBE load timeout while unblanking; display kept blanked");
		suniv_display_fail_safe(dev);
		k_mutex_unlock(&data->lock);
		return -ETIMEDOUT;
	}

	data->front = data->back;
#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	data->back = 1U - data->back;
	data->swap_count++;
#endif
	data->blanked = false;
	data->debe_fault = false;
	/* With double buffering the old front becomes the refresh baseline. */
	suniv_display_sync_back(dev);
	data->dirty_valid = false;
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
	stats->fe_frames = data->fe_frames;
	stats->fe_conversions = data->fe_conversions;
	stats->fe_errors = data->fe_errors;
	stats->front = data->front;
	stats->back = data->back;
	stats->brightness = data->brightness;
	stats->blanked = data->blanked;
	return 0;
}

int suniv_display_set_dither(const struct device *dev, bool enable)
{
	const struct suniv_display_config *cfg;
	struct suniv_display_data *data;

	if (dev == NULL) {
		return -EINVAL;
	}
	cfg = dev->config;
	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	suniv_tcon_write(dev, TCON_FRM_CTL,
			 enable ? suniv_tcon_frm_ctl_value(cfg) : 0U);
	data->dither_enabled = enable;
	k_mutex_unlock(&data->lock);
	return 0;
}

bool suniv_display_get_dither(const struct device *dev)
{
	if (dev == NULL) {
		return false;
	}

	return ((const struct suniv_display_data *)dev->data)->dither_enabled;
}

int suniv_display_set_global_alpha(const struct device *dev, bool enable,
				   uint8_t alpha)
{
	struct suniv_display_data *data;
	int ret;

	if (dev == NULL) {
		return -EINVAL;
	}
	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->global_alpha = alpha;
	data->global_alpha_enabled = enable;

	if (data->blanked) {
		/* The DEBE is stopped; blanking_off() programs ATTR0 from this
		 * state before enabling scanout. */
		k_mutex_unlock(&data->lock);
		return 0;
	}

	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev, data->fe_active));
	suniv_debe_write(dev, DEBE_REG_CTRL,
			 DEBE_REG_LOAD_MANUAL | DEBE_REG_LOAD_START);
	ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
	if (ret != 0) {
		data->debe_load_timeouts++;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

bool suniv_display_get_global_alpha(const struct device *dev, uint8_t *alpha)
{
	const struct suniv_display_data *data;

	if (dev == NULL) {
		return false;
	}
	data = dev->data;
	if (alpha != NULL) {
		*alpha = data->global_alpha;
	}

	return data->global_alpha_enabled;
}

int suniv_display_plane_configure(const struct device *dev, uint8_t plane,
				  const struct suniv_display_plane_cfg *cfg)
{
	const struct suniv_display_config *dcfg;
	struct suniv_display_data *data;
	uint16_t stride;
	uint32_t fbfmt;
	uint8_t bpp;
	int ret;

	if (dev == NULL || cfg == NULL || plane < 1U || plane > 3U) {
		return -EINVAL;
	}

	dcfg = dev->config;
	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}

	if (cfg->enable) {
		if (cfg->framebuffer == NULL || cfg->width == 0U ||
		    cfg->height == 0U || cfg->priority > 3U ||
		    ((uintptr_t)cfg->framebuffer & 0x7U) != 0U) {
			return -EINVAL;
		}

		stride = cfg->stride_px != 0U ? cfg->stride_px : cfg->width;
		if (stride < cfg->width ||
		    (uint32_t)cfg->x + cfg->width > dcfg->width ||
		    (uint32_t)cfg->y + cfg->height > dcfg->height) {
			return -EINVAL;
		}

		ret = suniv_plane_format(cfg->format, &fbfmt, &bpp);
		if (ret != 0) {
			return ret;
		}
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	data->plane_cfg[plane] = *cfg;
	data->plane_enabled[plane] = cfg->enable;

	if (data->blanked) {
		/* blanking_off() programs the enabled planes before scanout. */
		k_mutex_unlock(&data->lock);
		return 0;
	}

	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
	ret = cfg->enable ? suniv_plane_program_locked(dev, plane) : 0;
	if (ret == 0) {
		suniv_debe_write(dev, DEBE_MODE,
				 suniv_debe_mode_start_value(dev));
		suniv_debe_write(dev, DEBE_REG_CTRL,
				 DEBE_REG_LOAD_MANUAL | DEBE_REG_LOAD_START);
		ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
	}
	if (ret != 0) {
		data->debe_load_timeouts++;
	}
	k_mutex_unlock(&data->lock);

	return ret;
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

	memset(data->fb[0], 0,
	       (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel);
#if SUNIV_DISPLAY_NUM_FB > 1
	memset(data->fb[1], 0,
	       (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel);
#endif
	sys_cache_data_flush_range(data->fb[0],
				   (size_t)cfg->width * cfg->height *
					   cfg->bytes_per_pixel);
#if SUNIV_DISPLAY_NUM_FB > 1
	sys_cache_data_flush_range(data->fb[1],
				   (size_t)cfg->width * cfg->height *
					   cfg->bytes_per_pixel);
#endif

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
	data->back = SUNIV_DISPLAY_NUM_FB - 1U;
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
	static uint8_t suniv_fb0_##inst[DT_INST_PROP(inst, width) *		\
					DT_INST_PROP(inst, height) *		\
					SUNIV_FB_BPP(inst)] __aligned(32);	\
	COND_CODE_1(IS_ENABLED(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER),		\
		    (static uint8_t suniv_fb1_##inst[DT_INST_PROP(inst, width) *	\
						    DT_INST_PROP(inst, height) *	\
						    SUNIV_FB_BPP(inst)] __aligned(32);), \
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
		.fb = { suniv_fb0_##inst,					\
			COND_CODE_1(IS_ENABLED(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER), \
				    (suniv_fb1_##inst,), ()) },			\
	};									\
	DEVICE_DT_INST_DEFINE(inst, suniv_display_init, NULL,			\
			      &suniv_display_data_##inst,			\
			      &suniv_display_cfg_##inst, POST_KERNEL,		\
			      CONFIG_DISPLAY_SUNIV_INIT_PRIORITY,		\
			      &suniv_display_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_DISPLAY_INIT)
