/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv TCON0 panel timings, frame modulation and VSYNC interrupt.
 */

#include <zephyr/drivers/clock_control.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>

#include "display_suniv_priv.h"

LOG_MODULE_DECLARE(display_suniv, CONFIG_DISPLAY_LOG_LEVEL);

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

int suniv_tcon_set_mode(const struct device *dev)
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

void suniv_tcon_start(const struct device *dev)
{
	suniv_tcon_write(dev, TCON0_IO_TRI, 0U);
	suniv_tcon_write(dev, TCON_GCTL, TCON_GCTL_EN);
	suniv_tcon_vblank_enable(dev);
}

void suniv_tcon_stop(const struct device *dev)
{
	suniv_tcon_write(dev, TCON_GCTL, 0U);
	suniv_tcon_write(dev, TCON0_IO_TRI, 0xffffffffU);
}

void suniv_tcon_isr(const void *arg)
{
	const struct device *dev = arg;
	struct suniv_display_data *data = dev->data;
	uint32_t int0 = suniv_tcon_read(dev, TCON_GINT0);

	if ((int0 & TCON_GINT0_VBLANK_PEND) != 0U) {
		/* Clear only the W0C status we handled; keep VBIE and every
		 * other TCON0/TCON1 status/control bit as read. */
		suniv_tcon_write(dev, TCON_GINT0,
				 int0 & ~TCON_GINT0_VBLANK_PEND);
		uint32_t now = k_cycle_get_32();

		if (data->vsync_count) {
			data->vsync_period_cycles = now - data->last_vsync_cycle;
		}
		data->last_vsync_cycle = now;
		data->vsync_count++;
#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
		{
			if (data->vsync_count == 1U) {
				data->first_vsync_cycle = now;
			}
			if (data->submit_since_vsync) {
				data->address_switch_count++;
				data->submit_since_vsync = false;
			}
		}
#endif
		k_sem_give(&data->vsync_sem);
	}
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
