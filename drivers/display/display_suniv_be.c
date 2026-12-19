/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv DE1.0 backend (DEBE) layers, scanout and load recovery.
 */

#if defined(CONFIG_DISPLAY_SUNIV_TEST_HOOKS)
#include <zephyr/drivers/display/suniv_display_test.h>
#endif
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>

#include "display_suniv_fe.h"
#include "display_suniv_priv.h"

LOG_MODULE_DECLARE(display_suniv, CONFIG_DISPLAY_LOG_LEVEL);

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
#define DEBE_LOAD_TIMEOUT_MS	CONFIG_DISPLAY_SUNIV_DEBE_LOAD_TIMEOUT_MS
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
#define DEBE_LAYER0_ATTR1_BGR_SWAP	BIT(2)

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
static uint32_t suniv_debe_attr0_value(const struct device *dev)
{
	const struct suniv_display_data *data = dev->data;
	bool video = data->fe_active && data->fe_layer == 0U;
	uint32_t attr0 = video ? DEBE_LAYER0_ATTR0_VDOEN : 0U;

	attr0 |= suniv_debe_alpha_bits(data->global_alpha_enabled,
				       data->global_alpha);

	return attr0;
}

static uint32_t suniv_layer_mode_en(uint8_t layer)
{
	switch (layer) {
	case 0U:
		return DEBE_MODE_LAYER0_EN;
	case 1U:
		return DEBE_MODE_LAYER1_EN;
	case 2U:
		return DEBE_MODE_LAYER2_EN;
	default:
		return DEBE_MODE_LAYER3_EN;
	}
}

static uint32_t suniv_debe_mode_start_value(const struct device *dev)
{
	const struct suniv_display_data *data = dev->data;
	uint32_t mode = DEBE_MODE_EN | DEBE_MODE_START;

	if (data->layer_enabled || data->last_presented != NULL ||
	    (data->fe_active && data->fe_layer == 0U)) {
		mode |= DEBE_MODE_LAYER0_EN;
	}
	for (uint8_t i = 1U; i <= 3U; i++) {
		if (data->plane_cfg[i].enable) {
			mode |= suniv_layer_mode_en(i);
		}
	}
	/* A frontend stream on an overlay layer must stay enabled even though
	 * that layer has no SDRAM plane configuration. */
	if (data->fe_active && data->fe_layer != 0U) {
		mode |= suniv_layer_mode_en(data->fe_layer);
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

static int suniv_plane_program_locked(const struct device *dev, uint8_t plane,
				      const struct suniv_display_plane_cfg *cfg)
{
	const struct suniv_display_config *dcfg = dev->config;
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
	if ((size_t)stride > SIZE_MAX / cfg->height / bpp) {
		return -EINVAL;
	}
	ret = suniv_clean(cfg->framebuffer, (size_t)stride * cfg->height * bpp);
	if (ret != 0) {
		return ret;
	}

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
			 suniv_debe_attr0_value(dev));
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

/*
 * Program a new address without blocking.  DEBE latches the registers at a
 * frame boundary. The next fence verifies both VSYNC and load completion.
 */
static void suniv_debe_program_address_async(const struct device *dev,
					     const void *fb)
{
#if defined(CONFIG_DISPLAY_SUNIV_AUTO_LOAD)
	suniv_debe_write(dev, DEBE_REG_CTRL, 0U);
	suniv_debe_set_layer_address(dev, 0U, fb);
#else
	suniv_debe_program_address(dev, fb);
#endif
}

void suniv_debe_init(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;

	suniv_debe_set_mode(dev);
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	/* Seed scanout with the internal front frame so blanking_off() has a
	 * target before the first display_write(). */
	data->last_presented = data->fb[data->front];
	suniv_debe_program_address(dev, data->last_presented);
	data->blank_write = false;
#endif
	data->layer_enabled = false;
}

void suniv_debe_stop(const struct device *dev)
{
	suniv_debe_write(dev, DEBE_MODE, 0U);
}

static int suniv_debe_wait_load(const struct device *dev, uint32_t timeout_ms)
{
	struct suniv_display_data *data = dev->data;
	const uint32_t start = k_cycle_get_32();
	const uint32_t limit = k_ms_to_cyc_ceil32(timeout_ms);
	int ret = timeout_ms ? 0 : -ETIMEDOUT;

#if defined(CONFIG_DISPLAY_SUNIV_TEST_HOOKS)
	if (data->fail_next_load) {
		data->fail_next_load = false;
		return -ETIMEDOUT;
	}
#endif
	/* The VBLANK IRQ precedes the shadow latch. Use the IRQ as a wakeup,
	 * then poll only the short blanking tail. A stale token is harmless:
	 * only LOAD_START clearing transfers ownership of the old buffer.
	 */
	while (suniv_debe_read(dev, DEBE_REG_CTRL) & DEBE_REG_LOAD_START) {
		uint32_t now = k_cycle_get_32();
		uint32_t elapsed = now - start;

		if (elapsed >= limit) {
			ret = -ETIMEDOUT;
			break;
		}
		if (now - data->last_vsync_cycle < k_us_to_cyc_ceil32(1000U)) {
			k_busy_wait(5);
		} else {
			k_sem_take(&data->vsync_sem, K_CYC(limit - elapsed));
		}
	}
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	data->debe_load_cycles += k_cycle_get_32() - start;
#endif
	return ret;
}

static int suniv_debe_latch_mode(const struct device *dev, uint32_t mode,
				 uint32_t timeout_ms)
{
	suniv_debe_write(dev, DEBE_MODE, mode);
	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL | DEBE_REG_LOAD_START);
	return suniv_debe_wait_load(dev, timeout_ms);
}

/*
 * A timed-out manual load may still be pending in the DEBE.  Stop/reset the
 * output channel, program the last presented buffer again and re-enable it.
 * Only after this load is acknowledged may the caller reuse the buffer.
 * Without an internal framebuffer there is nothing to fall back to until a
 * producer has presented at least one frame.
 */
static int suniv_debe_recover_presented(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	void *fb;
	int ret;

	if (data->last_presented != NULL) {
		fb = (void *)data->last_presented;
	} else {
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
		fb = data->fb[data->front];
#else
		return -ENODEV;
#endif
	}

	suniv_debe_stop(dev);
	suniv_debe_program_address(dev, fb);
	suniv_debe_write(dev, DEBE_MODE, suniv_debe_mode_start_value(dev));

	ret = suniv_debe_wait_load(dev, DEBE_RECOVERY_TIMEOUT_MS);

	if (ret == 0) {
		data->last_presented = fb;
		data->layer_enabled = true;
	}

	return ret;
}

#if defined(CONFIG_DISPLAY_SUNIV_FE)
/*
 * Stage the previous layer's SDRAM attributes (or disable an overlay).
 * Keep DEFE running until DEBE can consume the replacement at frame load.
 * The layer address still refers to the last SDRAM frame.
 */
static void suniv_display_fe_detach_locked(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint8_t layer = data->fe_layer;

	data->fe_active = false;
	data->fe_layer = 0U;
	if (layer == 0U && data->last_presented == NULL) {
		data->layer_enabled = false;
		suniv_debe_write(dev, DEBE_MODE, suniv_debe_mode_start_value(dev));
	}
	if (data->blanked || data->debe_fault) {
		return;
	}

	if (layer != 0U) {
		/* Overlay layer: drop the video channel and the layer enable
		 * bit.  Its SDRAM registers were never programmed, so the
		 * layer must not be scanned after the stream stops. */
		suniv_debe_write(dev, suniv_layer_regs[layer].attr0, 0U);
		suniv_debe_write(dev, DEBE_MODE,
				 suniv_debe_mode_start_value(dev));
		return;
	}

	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev));
	suniv_debe_write(dev, DEBE_LAYER0_ATTR1,
			 cfg->debe_fbfmt |
				 (cfg->bgr_order ? DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
	suniv_debe_write(dev, DEBE_LAYER0_SIZE,
			 ((uint32_t)(cfg->height - 1U) << 16) | (cfg->width - 1U));
	suniv_debe_write(dev, DEBE_LAYER0_POS, 0U);
	suniv_debe_write(dev, DEBE_LAYER0_STRIDE,
			 (uint32_t)cfg->width * cfg->bytes_per_pixel * 8U);
}
#endif

static void suniv_display_fe_leave_locked(const struct device *dev)
{
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	const struct suniv_display_config *cfg = dev->config;
	const struct suniv_display_data *data = dev->data;

	if (data->fe_active) {
		suniv_display_fe_detach_locked(dev);
		suniv_fe_stop(cfg->defe);
	}
#else
	ARG_UNUSED(dev);
#endif
}

static void suniv_display_fail_safe(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	suniv_display_fe_leave_locked(dev);
	data->pending_fb = NULL;
	data->debe_fault = true;
	data->blanked = true;
	data->layer_enabled = false;
	suniv_debe_stop(dev);
	suniv_tcon_stop(dev);
	ret = suniv_display_backlight_set(dev, 0U);
	if (ret != 0) {
		LOG_ERR("backlight off after DEBE failure failed: %d", ret);
	}
}

/* Serialize access to the single DEBE shadow address. Idle VSYNCs do
 * not count, and a pending manual load is not proof of a latch.
 */
int suniv_display_fence_locked(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	const uint32_t timeout = CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS;
	uint32_t start = k_uptime_get_32();
	int ret = 0;

	if (data->pending_fb == NULL) {
		return 0;
	}
	while (data->vsync_count == data->pending_vsync) {
		uint32_t elapsed = k_uptime_get_32() - start;

		if (elapsed >= timeout ||
		    k_sem_take(&data->vsync_sem, K_MSEC(timeout - elapsed)) != 0) {
			data->vsync_timeouts++;
			ret = -ETIMEDOUT;
			break;
		}
	}
#if !defined(CONFIG_DISPLAY_SUNIV_AUTO_LOAD)
	if (ret == 0) {
		ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
		if (ret != 0) {
			data->debe_load_timeouts++;
		}
	}
#endif
	if (ret == 0) {
		data->last_presented = data->pending_fb;
	} else {
		data->frame_drops++;
		if (suniv_debe_recover_presented(dev) != 0) {
			suniv_display_fail_safe(dev);
		}
	}
	data->pending_fb = NULL;
	return ret;
}

/* Do not release DEFE until the replacement address and SDRAM routing
 * have been latched together. Overlay video survives layer-0 updates.
 */
int suniv_display_commit_address(const struct device *dev, const void *fb, bool async)
{
	struct suniv_display_data *data = dev->data;
	bool detach = data->fe_active && data->fe_layer == 0U;

#if defined(CONFIG_DISPLAY_SUNIV_FE)
	if (detach) {
		suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
		suniv_display_fe_detach_locked(dev);
	}
#endif
	if (!data->layer_enabled) {
		data->layer_enabled = true;
		suniv_debe_write(dev, DEBE_MODE, suniv_debe_mode_start_value(dev));
	}
	if (async && !detach) {
		unsigned int key = irq_lock();

		suniv_debe_program_address_async(dev, fb);
		data->pending_vsync = data->vsync_count;
		data->pending_fb = fb;
		irq_unlock(key);
		return 0;
	}

	suniv_debe_program_address(dev, fb);
	int ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);

	if (ret == 0) {
		data->last_presented = fb;
	} else {
		data->debe_load_timeouts++;
		data->frame_drops++;
		if (suniv_debe_recover_presented(dev) != 0) {
			suniv_display_fail_safe(dev);
		}
	}
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	if (detach) {
		const struct suniv_display_config *cfg = dev->config;

		suniv_fe_stop(cfg->defe);
	}
#endif
	return ret;
}

#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
const void *suniv_display_get_scan_buffer(const struct device *dev)
{
	uint32_t lo;
	uint32_t hi;
	uint32_t addr;

	if (dev == NULL) {
		return NULL;
	}

	lo = suniv_debe_read(dev, DEBE_LAYER0_ADDR_LO);
	hi = suniv_debe_read(dev, DEBE_LAYER_ADDR_HI);
	addr = (lo >> 3) | ((hi & 0xfU) << 29);

	return (const void *)(uintptr_t)addr;
}
#endif /* CONFIG_DISPLAY_SUNIV_SWAP_STATS */

#if defined(CONFIG_DISPLAY_SUNIV_TEST_HOOKS)
void suniv_display_debug_fail_next_load(const struct device *dev)
{
	if (dev != NULL) {
		((struct suniv_display_data *)dev->data)->fail_next_load = true;
	}
}
#endif /* CONFIG_DISPLAY_SUNIV_TEST_HOOKS */

#if defined(CONFIG_DISPLAY_SUNIV_FE)
static bool suniv_video_can_flip(const struct suniv_display_data *data, uint8_t layer,
				 const struct suniv_fe_frame *frame, uint16_t x, uint16_t y)
{
	const struct suniv_fe_frame *prev = &data->fe_frame;

	return data->fe_active && data->fe_layer == layer && data->fe_x == x && data->fe_y == y &&
	       prev->src_w == frame->src_w && prev->src_h == frame->src_h &&
	       prev->dst_w == frame->dst_w && prev->dst_h == frame->dst_h &&
	       prev->fmt == frame->fmt && prev->full_range == frame->full_range &&
	       memcmp(prev->src_stride, frame->src_stride, sizeof(prev->src_stride)) == 0;
}

static int suniv_video_wait_vblank(struct suniv_display_data *data)
{
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		return -ETIMEDOUT;
	}
	return 0;
}

/* Switch video routing and the destination rectangle in one DEBE load.
 * The caller retains the old source until the load has completed.
 */
int suniv_debe_commit_video_locked(const struct device *dev, uint8_t layer,
				   const struct suniv_fe_frame *frame,
				   uint16_t dst_x, uint16_t dst_y)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	const uint16_t dst_w = frame->dst_w;
	const uint16_t dst_h = frame->dst_h;
	int ret;

	if (suniv_video_can_flip(data, layer, frame, dst_x, dst_y)) {
		/* Routing stays live. Fence the old source on a new VBLANK
		 * and the frontend's own register latch, not a DEBE reload.
		 */
		/* Do not erase a VBLANK arriving just after the address write. */
		k_sem_reset(&data->vsync_sem);
		suniv_fe_flip(cfg->defe, frame);
		ret = suniv_video_wait_vblank(data);
		if (ret == 0) {
			ret = suniv_fe_wait_ready(cfg->defe, CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS);
		}
		goto complete;
	}

	/* Routing, layout and filter changes still start at blanking. */
	k_sem_reset(&data->vsync_sem);
	ret = suniv_video_wait_vblank(data);
	if (ret != 0) {
		data->fe_errors++;
		return ret;
	}

	suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
	if (!data->fe_active) {
		suniv_fe_start(cfg->defe);
	} else if (data->fe_layer != layer) {
		/* Publish the old and new routing in the same DEBE load. */
		suniv_display_fe_detach_locked(dev);
	}
	suniv_fe_program_frame(cfg->defe, frame);
	data->fe_active = true;
	data->fe_layer = layer;

	if (layer == 0U) {
		/* LAYER0 consumes the frontend stream; its size/position
		 * describe the destination rectangle on the panel.  FBFMT is
		 * XRGB8888 because the frontend output stage always produces
		 * packed 32-bit RGB. */
		suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
				 suniv_debe_attr0_value(dev));
		suniv_debe_write(dev, DEBE_LAYER0_ATTR1,
				 DEBE_LAYER0_ATTR1_XRGB8888 |
					 (cfg->bgr_order ?
						  DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
		suniv_debe_write(dev, DEBE_LAYER0_SIZE,
				 ((uint32_t)(dst_h - 1U) << 16) | (dst_w - 1U));
		suniv_debe_write(dev, DEBE_LAYER0_POS,
				 ((uint32_t)dst_y << 16) | dst_x);
	} else {
		/* Overlay layer: pipe 1, priority 1, no global alpha.  The
		 * layer has no SDRAM source while VDOEN is set, so its
		 * stride and address registers stay untouched. */
		const struct suniv_layer_regs *regs =
			&suniv_layer_regs[layer];
		uint32_t attr0 = ((uint32_t)1U << 10) | BIT(15) |
				 DEBE_LAYER0_ATTR0_VDOEN;

		suniv_debe_write(dev, regs->size,
				 ((uint32_t)(dst_h - 1U) << 16) | (dst_w - 1U));
		suniv_debe_write(dev, regs->pos,
				 ((uint32_t)dst_y << 16) | dst_x);
		suniv_debe_write(dev, regs->attr0, attr0);
		suniv_debe_write(dev, regs->attr1,
				 DEBE_LAYER0_ATTR1_XRGB8888 |
					 (cfg->bgr_order ?
						  DEBE_LAYER0_ATTR1_BGR_SWAP : 0U));
	}
	ret = suniv_debe_latch_mode(dev, suniv_debe_mode_start_value(dev), DEBE_LOAD_TIMEOUT_MS);
	if (ret != 0) {
		data->debe_load_timeouts++;
	} else {
		ret = suniv_fe_wait_ready(cfg->defe, CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS);
	}
complete:
	if (ret != 0) {
		data->frame_drops++;
		data->fe_errors++;
		LOG_WRN("Scaled frame latch timeout");
		suniv_display_fe_detach_locked(dev);
		if (suniv_debe_recover_presented(dev) != 0) {
			LOG_ERR("DEBE recovery failed; display stopped");
			suniv_display_fail_safe(dev);
		}
		suniv_fe_stop(cfg->defe);
		return ret;
	}
	data->fe_frame = *frame;
	data->fe_x = dst_x;
	data->fe_y = dst_y;
	data->layer_enabled = layer == 0U || data->last_presented != NULL;
	return 0;
}
#endif /* CONFIG_DISPLAY_SUNIV_FE */

int suniv_display_scaled_stop(const struct device *dev)
{
	struct suniv_display_data *data;
	int ret = 0;

	if (dev == NULL) {
		return -EINVAL;
	}
	data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		k_mutex_unlock(&data->lock);
		return ret;
	}
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	if (data->fe_active) {
		const struct suniv_display_config *cfg = dev->config;

		/* Stopping DEFE while the active layer still consumes video
		 * can repeat pixels beyond the destination rectangle. */
		suniv_display_fe_detach_locked(dev);
		if (!data->blanked && !data->debe_fault) {
			suniv_debe_write(dev, DEBE_REG_CTRL,
					 DEBE_REG_LOAD_MANUAL |
						 DEBE_REG_LOAD_START);
			ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
			if (ret != 0) {
				data->debe_load_timeouts++;
				if (suniv_debe_recover_presented(dev) != 0) {
					suniv_display_fail_safe(dev);
				}
			}
		}
		suniv_fe_stop(cfg->defe);
	}
#endif
	k_mutex_unlock(&data->lock);

	return ret;
}

int suniv_display_blanking_on(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	/* Once stopped, no pending address is in flight. Preserve the most
	 * recently submitted frame for the next unblank.
	 */
	if (data->pending_fb != NULL) {
		data->last_presented = data->pending_fb;
		data->pending_fb = NULL;
	}
	/* Restore LAYER0 to SDRAM scanout before the output is stopped so a
	 * later blanking_off() re-enables the 1:1 path, not a stalled FE
	 * video channel. */
	suniv_display_fe_leave_locked(dev);
	ret = suniv_display_backlight_set(dev, 0U);
	suniv_tcon_stop(dev);
	suniv_debe_stop(dev);
	data->blanked = true;
	data->layer_enabled = false;
	/* Output was stopped deterministically; a later blanking_off() retries
	 * scanout from the latest buffer. */
	data->debe_fault = false;
	k_mutex_unlock(&data->lock);
	return ret;
}

int suniv_display_blanking_off(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;
	void *target;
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
	suniv_debe_stop(dev);
	suniv_debe_write(dev, DEBE_LAYER0_ATTR0,
			 suniv_debe_attr0_value(dev));
	for (uint8_t plane = 1U; plane <= 3U; plane++) {
		if (data->plane_cfg[plane].enable) {
			ret = suniv_plane_program_locked(dev, plane, &data->plane_cfg[plane]);
			if (ret != 0) {
				k_mutex_unlock(&data->lock);
				return ret;
			}
		}
	}
	/*
	 * Restore the last presented frame.  If writes happened while blanked
	 * and the driver owns an internal framebuffer, show that instead.
	 * Without one and with nothing presented yet there is no frame to
	 * restore: unblank black with LAYER0 disabled and let the first
	 * present enable the layer.
	 */
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	if (data->blank_write) {
		target = data->fb[data->back];
	} else {
		target = (void *)data->last_presented;
	}
#else
	target = (void *)data->last_presented;
#endif

	if (target != NULL) {
		suniv_debe_program_address(dev, target);
		suniv_tcon_start(dev);
		suniv_debe_write(dev, DEBE_MODE,
				 suniv_debe_mode_start_value(dev));
		ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
		if (ret != 0) {
			data->debe_load_timeouts++;
			LOG_WRN("DEBE load timeout while unblanking; display kept blanked");
			suniv_display_fail_safe(dev);
			k_mutex_unlock(&data->lock);
			return -ETIMEDOUT;
		}
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
		if (data->blank_write) {
			data->front = data->back;
#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
			data->back = (data->back + 1U) % SUNIV_DISPLAY_NUM_FB;
			data->swap_count++;
#endif
			ret = suniv_display_sync_back(dev);
			if (ret != 0) {
				data->last_presented = target;
				data->blank_write = false;
				suniv_display_fail_safe(dev);
				k_mutex_unlock(&data->lock);
				return ret;
			}
			data->dirty_valid = false;
		}
#endif
		data->last_presented = target;
		data->layer_enabled = true;
	} else {
		suniv_tcon_start(dev);
		data->layer_enabled = false;
		suniv_debe_write(dev, DEBE_MODE, suniv_debe_mode_start_value(dev));
	}
	data->blanked = false;
	data->debe_fault = false;
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
	data->blank_write = false;
	data->dirty_valid = false;
#endif
	ret = suniv_display_backlight_set(dev, data->brightness);
	k_mutex_unlock(&data->lock);
	return ret;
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
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		k_mutex_unlock(&data->lock);
		return ret;
	}
	uint8_t old_alpha = data->global_alpha;
	bool old_enabled = data->global_alpha_enabled;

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
			 suniv_debe_attr0_value(dev));
	suniv_debe_write(dev, DEBE_REG_CTRL,
			 DEBE_REG_LOAD_MANUAL | DEBE_REG_LOAD_START);
	ret = suniv_debe_wait_load(dev, DEBE_LOAD_TIMEOUT_MS);
	if (ret != 0) {
		data->debe_load_timeouts++;
		data->global_alpha = old_alpha;
		data->global_alpha_enabled = old_enabled;
		suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
		suniv_debe_write(dev, DEBE_LAYER0_ATTR0, suniv_debe_attr0_value(dev));
		if (suniv_debe_latch_mode(dev, suniv_debe_mode_start_value(dev),
					   DEBE_RECOVERY_TIMEOUT_MS) != 0) {
			suniv_display_fail_safe(dev);
		}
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
		if ((size_t)stride > SIZE_MAX / cfg->height / bpp ||
		    !suniv_range_valid(cfg->framebuffer, (size_t)stride * cfg->height * bpp)) {
			return -EINVAL;
		}
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		k_mutex_unlock(&data->lock);
		return ret;
	}
	if (data->fe_active && plane == data->fe_layer) {
		/* The layer is consuming the frontend video stream. */
		k_mutex_unlock(&data->lock);
		return -EBUSY;
	}
	if (!data->blanked) {
		uint32_t mode = suniv_debe_mode_start_value(dev);
		uint32_t mask = suniv_layer_mode_en(plane);
		const struct suniv_display_plane_cfg *old = &data->plane_cfg[plane];

		suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
		if (cfg->enable) {
			ret = suniv_plane_program_locked(dev, plane, cfg);
			if (ret != 0) {
				goto out;
			}
		}

		ret = suniv_debe_latch_mode(dev, cfg->enable ? mode | mask : mode & ~mask,
					    DEBE_LOAD_TIMEOUT_MS);
		if (ret != 0) {
			/* Restore the acknowledged address or stop output before
			 * returning ownership of the rejected buffer.
			 */
			data->debe_load_timeouts++;
			suniv_debe_write(dev, DEBE_REG_CTRL, DEBE_REG_LOAD_MANUAL);
			if ((old->enable && suniv_plane_program_locked(dev, plane, old) != 0) ||
			    suniv_debe_latch_mode(dev, mode, DEBE_RECOVERY_TIMEOUT_MS) != 0) {
				suniv_display_fail_safe(dev);
			}
			goto out;
		}
	}

	/* A blanked display defers programming until the next unblank. */
	data->plane_cfg[plane] = *cfg;
out:
	k_mutex_unlock(&data->lock);

	return ret;
}
