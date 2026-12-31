/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s / F1C200s) CSI parallel camera interface.
 *
 * The F1C200s user manual chapter 6.1 describes the old sun4i/A10 CSI
 * register block, not the sun6i block used by newer SoCs:
 *   - enable 0x000, config 0x004, capture 0x008, scale 0x00c
 *   - three FIFO buffer pairs FIFO0..2 at 0x010..0x024
 *   - buffer control/status 0x028/0x02c, interrupt enable/status 0x030/0x034
 *   - horizontal/vertical/buffer length 0x040/0x044/0x048
 * The sun6i driver in Linux has a completely different channel register map
 * (0x44 channel config, 0x50/0x58/0x60 channel FIFO addresses, 0x70/0x74
 * interrupts, 0x80/0x84/0x88 sizes).  Register sequences below therefore
 * follow drivers/media/platform/sunxi/sun4i-csi and the manual, not sun6i.
 *
 * A DVP sensor already emits packed YUYV or RGB565 bytes.  The CSI's YUV422
 * processing modes write planar Y/U/V through separate FIFOs (or an
 * NV16-style Y + interleaved UV pair), which does not match the single
 * packed frame buffer used by the Zephyr video API.  The controller is
 * therefore configured for RAW pass-through: the sensor's 8-bit byte stream
 * is written to FIFO0 unchanged, and HSIZE/BUF_LEN count bytes (two per
 * pixel for YUYV and RGB565).
 *
 * Clocking: the CSI module clock is the CCU CSI clock (0x134, parent
 * OSC24M or PLL_VIDEO).  Like Linux sun4i-csi the driver asks for 80 MHz so
 * the FIFO drains a line faster than the sensor shifts it in; when PLL_VIDEO
 * is not running (no display) it falls back to 24 MHz from OSC24M.  When the
 * node lists an "xclk" clock, the driver also programs that clock output
 * (PE11 CLK_OUT on the board) for the sensor master clock before the sensor
 * driver probes over I2C.
 */

#define DT_DRV_COMPAT allwinner_suniv_csi

#include <errno.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/video.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>

#include "video_common.h"

LOG_MODULE_REGISTER(video_suniv_csi, CONFIG_VIDEO_LOG_LEVEL);

/* Register offsets (F1C200s manual 6.1.6). */
#define CSI_EN_REG			0x000U
#define CSI_EN_EN			BIT(0)
#define CSI_CFG_REG			0x004U
#define CSI_CFG_INPUT_FMT_MASK		GENMASK(22, 20)
#define CSI_CFG_OUTPUT_FMT_MASK		GENMASK(19, 16)
#define CSI_CFG_INPUT_FMT_RAW		0U
#define CSI_CFG_OUTPUT_FMT_PASS		0U
#define CSI_CFG_VREF_POL		BIT(2)
#define CSI_CFG_HREF_POL		BIT(1)
#define CSI_CFG_CLK_POL			BIT(0)
#define CSI_CAP_REG			0x008U
#define CSI_CAP_VCAP_ON			BIT(1)
#define CSI_FIFO0_BUFA_REG		0x010U
#define CSI_BUF_CTRL_REG		0x028U
#define CSI_INT_EN_REG			0x030U
#define CSI_INT_STA_REG			0x034U
#define CSI_INT_VS			BIT(7)
#define CSI_INT_HB_OF			BIT(6)
#define CSI_INT_FIFO2_OF		BIT(4)
#define CSI_INT_FIFO1_OF		BIT(3)
#define CSI_INT_FIFO0_OF		BIT(2)
#define CSI_INT_FD			BIT(1)
#define CSI_INT_CD			BIT(0)
/* Bit 5 is reserved in the F1C200s interrupt enable/status registers. */
#define CSI_INT_ALL			(GENMASK(7, 6) | GENMASK(4, 0))
#define CSI_HSIZE_REG			0x040U
#define CSI_HSIZE_HOR_LEN_MASK		GENMASK(28, 16)
#define CSI_VSIZE_REG			0x044U
#define CSI_VSIZE_VER_LEN_MASK		GENMASK(28, 16)
#define CSI_BUF_LEN_REG			0x048U
#define CSI_BUF_LEN_MASK		GENMASK(12, 0)

#define CSI_BUF_ALIGN			32U
#define CSI_MIN_WIDTH			16U
#define CSI_MAX_WIDTH			4095U
#define CSI_MIN_HEIGHT			16U
#define CSI_MAX_HEIGHT			8191U

/* Requested like Linux sun4i-csi; falls back to OSC24M below. */
#define CSI_MODULE_CLOCK_HZ		80000000U
#define CSI_MODULE_CLOCK_FALLBACK_HZ	24000000U

#define CSI_ENDPOINT		DT_INST_ENDPOINT_BY_ID(0, 0, 0)
#define CSI_SOURCE_DEV		DEVICE_DT_GET(DT_NODE_REMOTE_DEVICE(CSI_ENDPOINT))

#if DT_INST_CLOCKS_HAS_NAME(0, xclk)
#define CSI_XCLK_CLK		(clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(0, xclk, clkid)
#define CSI_XCLK_FREQ		DT_INST_PROP_OR(0, xclk_frequency, 24000000)
#else
#define CSI_XCLK_CLK		((clock_control_subsys_t)0)
#define CSI_XCLK_FREQ		0U
#endif

struct video_suniv_csi_config {
	uintptr_t base;
	const struct device *clock_dev;
	clock_control_subsys_t bus_clk;
	clock_control_subsys_t dram_clk;
	clock_control_subsys_t mod_clk;
	clock_control_subsys_t xclk_clk;
	uint32_t xclk_freq;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	const struct device *sensor;
	uint8_t bus_width;
	bool hsync_high;
	bool vsync_high;
	bool pclk_rising;
};

struct video_suniv_csi_data {
	const struct device *dev;
	struct video_format fmt;
	struct k_fifo fifo_in;
	struct k_fifo fifo_out;
	struct video_buffer *active;
	/* Serialize sensor I/O and queue ownership in thread context. */
	struct k_mutex control;
	struct video_buffer *owned[CONFIG_VIDEO_BUFFER_POOL_NUM_MAX];
	struct k_spinlock lock;
	struct k_timer timeout;
	struct k_sem idle;
	bool sensor_streaming;
	bool stop_pending;
	bool format_failed;
};

static const struct video_format_cap csi_formats[] = {
	{
		.pixelformat = VIDEO_PIX_FMT_YUYV,
		.width_min = CSI_MIN_WIDTH,
		.width_max = CSI_MAX_WIDTH,
		.height_min = CSI_MIN_HEIGHT,
		.height_max = CSI_MAX_HEIGHT,
		.width_step = 2,
		.height_step = 1,
	},
	{
		.pixelformat = VIDEO_PIX_FMT_RGB565,
		.width_min = CSI_MIN_WIDTH,
		.width_max = CSI_MAX_WIDTH,
		.height_min = CSI_MIN_HEIGHT,
		.height_max = CSI_MAX_HEIGHT,
		.width_step = 1,
		.height_step = 1,
	},
	{0},
};

static inline uint32_t csi_read(const struct device *dev, uint32_t off)
{
	const struct video_suniv_csi_config *cfg = dev->config;

	return sys_read32(cfg->base + off);
}

static inline void csi_write(const struct device *dev, uint32_t off, uint32_t val)
{
	const struct video_suniv_csi_config *cfg = dev->config;

	sys_write32(val, cfg->base + off);
}

/*
 * Quiesce the controller.  Disabling CSI_EN resets the module immediately,
 * which prevents the next frame from overwriting a buffer whose frame-done
 * interrupt has already been delivered.
 */
static void csi_stop_hw(const struct device *dev)
{
	csi_write(dev, CSI_CAP_REG, 0);
	csi_write(dev, CSI_INT_EN_REG, 0);
	csi_write(dev, CSI_INT_STA_REG, csi_read(dev, CSI_INT_STA_REG) & CSI_INT_ALL);
	csi_write(dev, CSI_EN_REG, 0);
}

/*
 * Program the sensor master clock (first call only) and the CSI module
 * clock.  Init uses OSC24M because PLL_VIDEO is still at its reset value
 * and is brought up to 297 MHz later by the display driver; every capture
 * start then asks for 80 MHz again (297/4 = 74.25 MHz with the display
 * running, or 24 MHz when PLL_VIDEO is off).
 */
static int csi_configure_clocks(const struct device *dev, bool init)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	uint32_t rate = init ? CSI_MODULE_CLOCK_FALLBACK_HZ : CSI_MODULE_CLOCK_HZ;
	int ret;

	if (init && cfg->xclk_freq != 0U) {
		ret = clock_control_set_rate(cfg->clock_dev, cfg->xclk_clk,
					     (clock_control_subsys_rate_t)cfg->xclk_freq);
		if (ret < 0) {
			LOG_ERR("sensor clock %u Hz not set (%d)", cfg->xclk_freq, ret);
			return ret;
		}
		ret = clock_control_on(cfg->clock_dev, cfg->xclk_clk);
		if (ret < 0) {
			LOG_ERR("sensor clock enable failed (%d)", ret);
			return ret;
		}
	}

	ret = clock_control_set_rate(cfg->clock_dev, cfg->mod_clk,
				     (clock_control_subsys_rate_t)rate);
	if (ret < 0 && !init) {
		ret = clock_control_set_rate(cfg->clock_dev, cfg->mod_clk,
					     (clock_control_subsys_rate_t)CSI_MODULE_CLOCK_FALLBACK_HZ);
	}
	if (ret < 0) {
		LOG_ERR("CSI module clock not programmed (%d)", ret);
		return ret;
	}

	return 0;
}

static int csi_check_sensor(const struct device *dev)
{
	const struct video_suniv_csi_config *cfg = dev->config;

	if (!device_is_ready(cfg->sensor)) {
		LOG_ERR("sensor device %s is not ready", cfg->sensor->name);
		return -ENODEV;
	}

	return 0;
}

/*
 * The sensor is started once and kept streaming across single-frame captures
 * until the stream is stopped or the sensor driver is re-initialized.
 */
static int csi_sensor_start(const struct device *dev)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	struct video_suniv_csi_data *data = dev->data;
	int ret;

	if (data->stop_pending) {
		return -EBUSY;
	}
	if (data->sensor_streaming) {
		return 0;
	}

	ret = video_stream_start(cfg->sensor, VIDEO_BUF_TYPE_OUTPUT);
	if (ret < 0) {
		LOG_ERR("sensor stream start failed (%d)", ret);
		return ret;
	}
	data->sensor_streaming = true;

	return 0;
}

static int csi_sensor_stop(const struct device *dev)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	struct video_suniv_csi_data *data = dev->data;

	if (!data->sensor_streaming) {
		return 0;
	}

	int ret = video_stream_stop(cfg->sensor, VIDEO_BUF_TYPE_OUTPUT);

	if (ret < 0) {
		data->stop_pending = true;
		return ret;
	}
	data->stop_pending = false;
	data->sensor_streaming = false;
	return 0;
}

static int csi_validate_format(struct video_format *fmt)
{
	size_t index;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT ||
	    video_format_caps_index(csi_formats, fmt, &index) ||
	    (fmt->pixelformat == VIDEO_PIX_FMT_YUYV && (fmt->width & 1U))) {
		return -ENOTSUP;
	}
	return video_estimate_fmt_size(fmt);
}

static int csi_get_fmt(const struct device *dev, struct video_format *fmt)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	struct video_suniv_csi_data *data = dev->data;
	int ret = 0;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -EINVAL;
	}
	k_mutex_lock(&data->control, K_FOREVER);
	if (data->format_failed) {
		ret = -EIO;
	} else if (!data->fmt.size) {
		ret = csi_check_sensor(dev);
		if (!ret) {
			ret = video_get_format(cfg->sensor, fmt);
			fmt->type = VIDEO_BUF_TYPE_OUTPUT;
		}
		if (!ret) {
			ret = csi_validate_format(fmt);
		}
		if (!ret) {
			data->fmt = *fmt;
		}
	} else {
		*fmt = data->fmt;
	}
	k_mutex_unlock(&data->control);
	return ret;
}

static int csi_set_fmt_locked(const struct device *dev, struct video_format *fmt)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	struct video_suniv_csi_data *data = dev->data;
	struct video_caps caps = {.type = VIDEO_BUF_TYPE_OUTPUT};
	size_t index;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(data->owned); ++i) {
		if (data->owned[i]) {
			return -EBUSY;
		}
	}
	ret = csi_check_sensor(dev);
	if (ret) {
		return ret;
	}

	/* Some sensors cache a request even when programming it fails.
	 * Reject unsupported modes before changing the sensor state.
	 */
	ret = csi_validate_format(fmt);
	if (ret) {
		return ret;
	}
	ret = video_get_caps(cfg->sensor, &caps);
	if (!ret && video_format_caps_index(caps.format_caps, fmt, &index)) {
		return -ENOTSUP;
	}
	if (ret && ret != -ENOSYS) {
		return ret;
	}
	ret = csi_sensor_stop(dev);
	if (ret) {
		return ret;
	}
	data->format_failed = true;
	data->fmt.size = 0;
	ret = video_set_format(cfg->sensor, fmt);
	if (!ret) {
		ret = csi_validate_format(fmt);
	}
	if (!ret) {
		data->fmt = *fmt;
		data->format_failed = false;
	}
	return ret;
}

static int csi_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct video_suniv_csi_data *data = dev->data;

	if (fmt->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -EINVAL;
	}
	k_mutex_lock(&data->control, K_FOREVER);
	int ret = csi_set_fmt_locked(dev, fmt);

	k_mutex_unlock(&data->control);
	return ret;
}

static int csi_get_caps(const struct device *dev, struct video_caps *caps)
{
	ARG_UNUSED(dev);

	if (caps->type != VIDEO_BUF_TYPE_OUTPUT) {
		return -EINVAL;
	}
	caps->format_caps = csi_formats;
	caps->min_vbuf_count = 1;
	caps->buf_align = CSI_BUF_ALIGN;
	return 0;
}

static int csi_claim(struct video_suniv_csi_data *data, struct video_buffer *vbuf)
{
	uintptr_t addr = (uintptr_t)vbuf->buffer;
	size_t span = ROUND_UP(data->fmt.size, CSI_BUF_ALIGN);

	if (!span || !addr || !IS_ALIGNED(addr, CSI_BUF_ALIGN) ||
	    vbuf->type != VIDEO_BUF_TYPE_OUTPUT || vbuf->index >= ARRAY_SIZE(data->owned) ||
	    addr > UINTPTR_MAX - span) {
		return -EINVAL;
	}
	if (vbuf->size < span) {
		return -ENOMEM;
	}
	/* A second import can alias an active or completed buffer. Never
	 * invalidate a cache line still owned by another capture.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(data->owned); ++i) {
		const struct video_buffer *other = data->owned[i];

		if (other) {
			uintptr_t base = (uintptr_t)other->buffer;

			if (i == vbuf->index || (addr < base + span && base < addr + span)) {
				return -EBUSY;
			}
		}
	}
	data->owned[vbuf->index] = vbuf;
	vbuf->bytesused = 0;
	vbuf->line_offset = 0;
	vbuf->timestamp = 0;
	k_fifo_put(&data->fifo_in, vbuf);
	return 0;
}

static int csi_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct video_suniv_csi_data *data = dev->data;

	k_mutex_lock(&data->control, K_FOREVER);
	int ret = csi_claim(data, vbuf);

	k_mutex_unlock(&data->control);
	return ret;
}

static int csi_invalidate(struct video_buffer *buf, size_t size)
{
	if (!IS_ENABLED(CONFIG_DCACHE)) {
		return 0;
	}
	return sys_cache_data_invd_range(buf->buffer, ROUND_UP(size, CSI_BUF_ALIGN));
}

static int csi_dequeue(const struct device *dev, struct video_buffer **vbuf,
		       k_timeout_t timeout)
{
	struct video_suniv_csi_data *data = dev->data;
	struct video_buffer *buf = k_fifo_get(&data->fifo_out, timeout);

	if (!buf) {
		return -EAGAIN;
	}
	/* Keep ownership through cache maintenance. A failed frame must
	 * still be returned exactly once, just like a canceled frame.
	 */
	if (buf->bytesused && csi_invalidate(buf, buf->bytesused)) {
		buf->bytesused = 0;
	}
	k_mutex_lock(&data->control, K_FOREVER);
	data->owned[buf->index] = NULL;
	k_mutex_unlock(&data->control);
	*vbuf = buf;
	return 0;
}

static void csi_program(const struct device *dev, const struct video_buffer *vbuf)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	struct video_suniv_csi_data *data = dev->data;
	uint32_t cfg_reg;
	uint32_t line_bytes = data->fmt.pitch;

	cfg_reg = FIELD_PREP(CSI_CFG_INPUT_FMT_MASK, CSI_CFG_INPUT_FMT_RAW) |
		  FIELD_PREP(CSI_CFG_OUTPUT_FMT_MASK, CSI_CFG_OUTPUT_FMT_PASS);

	/*
	 * The manual calls these VREF/HREF polarity, and the sun4i driver maps
	 * V4L2 "sync active low" to the hardware's "positive reference"
	 * because the controller samples the active-video reference rather
	 * than the sync pulse.
	 */
	if (!cfg->vsync_high) {
		cfg_reg |= CSI_CFG_VREF_POL;
	}
	if (!cfg->hsync_high) {
		cfg_reg |= CSI_CFG_HREF_POL;
	}
	if (cfg->pclk_rising) {
		cfg_reg |= CSI_CFG_CLK_POL;
	}

	/* Enable the module (leaving reset) before programming it. */
	csi_write(dev, CSI_EN_REG, CSI_EN_EN);
	csi_write(dev, CSI_CFG_REG, cfg_reg);
	csi_write(dev, CSI_HSIZE_REG,
		  FIELD_PREP(CSI_HSIZE_HOR_LEN_MASK, line_bytes));
	csi_write(dev, CSI_VSIZE_REG,
		  FIELD_PREP(CSI_VSIZE_VER_LEN_MASK, data->fmt.height));
	csi_write(dev, CSI_BUF_LEN_REG, line_bytes & CSI_BUF_LEN_MASK);
	csi_write(dev, CSI_FIFO0_BUFA_REG, (uint32_t)(uintptr_t)vbuf->buffer);
	/* Single buffer: FIFO0 buffer A is always selected. */
	csi_write(dev, CSI_BUF_CTRL_REG, 0);
	csi_write(dev, CSI_INT_STA_REG, CSI_INT_ALL);
}

/* Only one owner can retire a frame. No I2C, cache maintenance or
 * blocking work runs under the IRQ lock. Stop the bus master before
 * publishing the buffer, even if timeout and frame-done coincide.
 */
static void csi_retire_locked(struct video_suniv_csi_data *data, bool valid)
{
	struct video_buffer *buf = data->active;

	if (!buf) {
		return;
	}
	csi_stop_hw(data->dev);
	k_timer_stop(&data->timeout);
	data->active = NULL;
	if (valid) {
		buf->bytesused = data->fmt.size;
		buf->timestamp = k_uptime_get_32();
	}
	k_fifo_put(&data->fifo_out, buf);
	k_sem_give(&data->idle);
}

static void csi_isr(const struct device *dev)
{
	struct video_suniv_csi_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t status = csi_read(dev, CSI_INT_STA_REG) & CSI_INT_ALL;
	uint32_t errors = status & (CSI_INT_HB_OF | CSI_INT_FIFO0_OF |
				    CSI_INT_FIFO1_OF | CSI_INT_FIFO2_OF);

	csi_write(dev, CSI_INT_STA_REG, status);
	if (errors || (status & CSI_INT_FD)) {
		csi_retire_locked(data, !errors);
	}
	k_spin_unlock(&data->lock, key);
	if (errors) {
		LOG_ERR("CSI overflow (0x%x)", errors);
	}
}

/* A one-shot kernel timer avoids queued work from an earlier frame
 * running after a stop/restart. The timer and CSI IRQ share the same
 * completion path on this single-core controller.
 */
static void csi_timeout(struct k_timer *timer)
{
	struct video_suniv_csi_data *data =
		CONTAINER_OF(timer, struct video_suniv_csi_data, timeout);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	bool expired = data->active && k_timer_remaining_ticks(timer) == 0;

	if (expired) {
		csi_retire_locked(data, false);
	}
	k_spin_unlock(&data->lock, key);
	if (expired) {
		LOG_ERR("CSI frame timeout");
	}
}

static int csi_start(const struct device *dev)
{
	struct video_suniv_csi_data *data = dev->data;
	struct video_buffer *buf;
	int ret;

	if (!data->fmt.size) {
		return -EINVAL;
	}
	if (k_sem_take(&data->idle, K_NO_WAIT)) {
		return -EBUSY;
	}
	buf = k_fifo_get(&data->fifo_in, K_NO_WAIT);
	if (!buf) {
		k_sem_give(&data->idle);
		return -EAGAIN;
	}

	ret = csi_invalidate(buf, data->fmt.size);
	if (!ret) {
		csi_stop_hw(dev);
		ret = csi_configure_clocks(dev, false);
	}
	if (!ret) {
		csi_program(dev, buf);
		ret = csi_sensor_start(dev);
	}
	if (ret) {
		csi_stop_hw(dev);
		k_fifo_put(&data->fifo_out, buf);
		k_sem_give(&data->idle);
		return ret;
	}

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->active = buf;
	csi_write(dev, CSI_INT_STA_REG, CSI_INT_ALL);
	csi_write(dev, CSI_INT_EN_REG, CSI_INT_FD | CSI_INT_FIFO0_OF | CSI_INT_HB_OF);
	csi_write(dev, CSI_CAP_REG, CSI_CAP_VCAP_ON);
	k_timer_start(&data->timeout, K_MSEC(CONFIG_VIDEO_SUNIV_CSI_TIMEOUT_MS), K_NO_WAIT);
	k_spin_unlock(&data->lock, key);
	return 0;
}

static void csi_drain(struct video_suniv_csi_data *data, bool cancel)
{
	struct video_buffer *buf;

	if (cancel) {
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		csi_retire_locked(data, false);
		k_spin_unlock(&data->lock, key);
	} else {
		/* The IRQ or one-shot timeout releases the current frame. */
		k_sem_take(&data->idle, K_FOREVER);
		k_sem_give(&data->idle);
	}
	while ((buf = k_fifo_get(&data->fifo_in, K_NO_WAIT)) != NULL) {
		k_fifo_put(&data->fifo_out, buf);
	}
}

static int csi_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	struct video_suniv_csi_data *data = dev->data;
	int ret;

	if (type != VIDEO_BUF_TYPE_OUTPUT) {
		return -EINVAL;
	}
	k_mutex_lock(&data->control, K_FOREVER);
	if (enable) {
		ret = csi_start(dev);
	} else {
		csi_drain(data, true);
		ret = csi_sensor_stop(dev);
	}
	k_mutex_unlock(&data->control);
	return ret;
}

static int csi_flush(const struct device *dev, bool cancel)
{
	struct video_suniv_csi_data *data = dev->data;

	k_mutex_lock(&data->control, K_FOREVER);
	csi_drain(data, cancel);
	k_mutex_unlock(&data->control);
	return 0;
}

static int csi_init(const struct device *dev)
{
	const struct video_suniv_csi_config *cfg = dev->config;
	struct video_suniv_csi_data *data = dev->data;
	uint32_t mod_hz = 0U;
	int ret;

	data->dev = dev;

	if (cfg->bus_width != 8U) {
		LOG_ERR("only an 8-bit DVP bus is supported (got %u)",
			cfg->bus_width);
		return -ENOTSUP;
	}

	/*
	 * The sensor driver probes later (CONFIG_VIDEO_INIT_PRIORITY, after
	 * the I2C bus), so do not require it to be ready here.  It is only
	 * accessed from set_format()/set_stream() after the application has
	 * started.
	 */
	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock controller is not ready");
		return -ENODEV;
	}

	/*
	 * Start the sensor clock before muxing the pin so the sensor sees a
	 * stable clock as soon as the DVP port is connected.  The sensor
	 * driver's init then waits for the clock before reading the chip ID.
	 */
	ret = csi_configure_clocks(dev, true);
	if (ret < 0) {
		return ret;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("pinctrl setup failed (%d)", ret);
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->bus_clk);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->dram_clk);
	if (ret < 0) {
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->mod_clk);
	if (ret < 0) {
		return ret;
	}

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}

	k_fifo_init(&data->fifo_in);
	k_fifo_init(&data->fifo_out);
	k_mutex_init(&data->control);
	k_sem_init(&data->idle, 1, 1);
	k_timer_init(&data->timeout, csi_timeout, NULL);

	csi_stop_hw(dev);

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), csi_isr,
		    DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));

	(void)clock_control_get_rate(cfg->clock_dev, cfg->mod_clk, &mod_hz);
	LOG_INF("ready: sensor %s, CSI clock %u Hz, sensor clock %u Hz",
		cfg->sensor->name, mod_hz, cfg->xclk_freq);

	return 0;
}

static DEVICE_API(video, csi_driver_api) = {
	.set_format = csi_set_fmt,
	.get_format = csi_get_fmt,
	.set_stream = csi_set_stream,
	.get_caps = csi_get_caps,
	.enqueue = csi_enqueue,
	.dequeue = csi_dequeue,
	.flush = csi_flush,
};

PINCTRL_DT_INST_DEFINE(0);

static const struct video_suniv_csi_config csi_config_0 = {
	.base = DT_INST_REG_ADDR(0),
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, bus)),
	.bus_clk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(0, bus, clkid),
	.dram_clk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(0, dram, clkid),
	.mod_clk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(0, mod, clkid),
	.xclk_clk = CSI_XCLK_CLK,
	.xclk_freq = CSI_XCLK_FREQ,
	.reset = RESET_DT_SPEC_INST_GET(0),
	.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0),
	.sensor = CSI_SOURCE_DEV,
	.bus_width = DT_PROP_OR(CSI_ENDPOINT, bus_width, 8),
	.hsync_high = DT_PROP_OR(CSI_ENDPOINT, hsync_active, 1) != 0,
	.vsync_high = DT_PROP_OR(CSI_ENDPOINT, vsync_active, 1) != 0,
	.pclk_rising = DT_PROP_OR(CSI_ENDPOINT, pclk_sample, 1) == 1,
};

static struct video_suniv_csi_data csi_data_0;

DEVICE_DT_INST_DEFINE(0, csi_init, NULL, &csi_data_0, &csi_config_0,
		      POST_KERNEL, CONFIG_VIDEO_SUNIV_CSI_INIT_PRIORITY,
		      &csi_driver_api);

VIDEO_DEVICE_DEFINE(video_suniv_csi, DEVICE_DT_INST_GET(0), CSI_SOURCE_DEV);
