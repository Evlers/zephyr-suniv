/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s/F1C200s) internal audio codec driver.
 *
 * The codec has independent DAC and ADC FIFOs.  Playback and capture each
 * use their own normal-DMA channel (DRQ 0x0c) with two software-owned blocks
 * so the application can refill/consume while the other block is in flight.
 * Register sequences and the PLL audio family values follow the reference
 * BSP and the F1C200s user manual.
 */

#define DT_DRV_COMPAT allwinner_suniv_codec

#include <errno.h>
#include <string.h>

#include <zephyr/audio/codec.h>
#include <zephyr/drivers/audio/suniv_codec.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(audio_suniv, CONFIG_AUDIO_CODEC_LOG_LEVEL);

#define CODEC_BASE_DEFAULT	0x01c23c00U

#define AC_DAC_DPC		0x00U
#define AC_DAC_FIFOC		0x04U
#define AC_DAC_FIFOS		0x08U
#define AC_DAC_TXDATA		0x0cU
#define AC_ADC_FIFOC		0x10U
#define AC_ADC_FIFOS		0x14U
#define AC_ADC_RXDATA		0x18U
#define DAC_MIXER_CTRL		0x20U
#define ADC_MIXER_CTRL		0x24U
#define AC_DAC_CNT		0x40U
#define AC_ADC_CNT		0x44U

#define DAC_EN			BIT(31)
#define DAC_DVOL_SHIFT		12U
#define DAC_DVOL_MASK		GENMASK(17, 12)
#define DAC_HPF_EN		BIT(18)
#define DAC_FS_SHIFT		29U
#define DAC_FS_MASK		GENMASK(31, 29)
#define DAC_FIFO_MODE_SHIFT	24U
#define DAC_FIFO_MODE_MASK	GENMASK(25, 24)
#define DAC_FIFO_MODE_REPEAT	3U
#define DAC_TX_TRIG_LEVEL	(0x0fU << 8)
#define DAC_MONO_EN		BIT(6)
#define DAC_DRQ_EN		BIT(4)
#define DAC_FIFO_FLUSH		BIT(0)

#define DAC_FIFOS_FREE_MASK	GENMASK(22, 8)
#define DAC_FIFO_WORDS		128U
#define DAC_FIFOS_TXE_INT	BIT(3)
#define DAC_FIFOS_TXU_INT	BIT(2)
#define DAC_FIFOS_TXO_INT	BIT(1)

#define ADC_FS_SHIFT		29U
#define ADC_FS_MASK		GENMASK(31, 29)
#define ADC_EN			BIT(28)
#define ADC_RX_FIFO_MODE	BIT(24)
#define ADC_FIFO_DELAY_EN	BIT(16)
#define ADC_RX_TRIG_SHIFT	8U
#define ADC_RX_TRIG_LEVEL	(0x07U << ADC_RX_TRIG_SHIFT)
#define ADC_MONO_EN		BIT(7)
#define ADC_DRQ_EN		BIT(4)
#define ADC_FIFO_FLUSH		BIT(0)

#define ADC_FIFOS_RXA_INT	BIT(3)
#define ADC_FIFOS_RXO_INT	BIT(1)

#define DAC_MIX_DAC_L_EN	BIT(31)
#define DAC_MIX_DAC_R_EN	BIT(30)
#define DAC_MIX_L_EN		BIT(28)
#define DAC_MIX_R_EN		BIT(29)
#define DAC_MIX_PH_L_MUTE	BIT(26)
#define DAC_MIX_PH_R_MUTE	BIT(27)
#define DAC_MIX_PH_POWER	BIT(15)
#define DAC_MIX_HPCOM_FC_MASK	GENMASK(23, 22)
#define DAC_MIX_HPCOM_FC_DIRECT	(3U << 22)
#define DAC_MIX_COMPTEN		BIT(21)
#define DAC_MIX_L_DAC_UNMUTE	(BIT(8) | BIT(9))
#define DAC_MIX_R_DAC_UNMUTE	(BIT(16) | BIT(17))
#define DAC_MIX_HP_VOL_MASK	GENMASK(5, 0)

#define ADC_MIX_ADC_EN		BIT(31)
#define ADC_MIX_IN_GAIN_SHIFT	16U
#define ADC_MIX_IN_GAIN_MASK	GENMASK(18, 16)
#define ADC_MIX_MIC_MUTE	BIT(13)
#define ADC_MIX_MIC_BOOST_EN	BIT(3)
#define ADC_MIX_MIC_BOOST_SHIFT	0U
#define ADC_MIX_MIC_BOOST_MASK	GENMASK(2, 0)

/* Rapid PH_POWER cycling can reset the system even with PA and DMA off. */
#define CODEC_HP_MIN_OFF_MS		20U
#define CODEC_BLOCK_MIN			256U
#define CODEC_BLOCK_MAX			CONFIG_CODEC_SUNIV_MAX_BLOCK

struct suniv_codec_config {
	uintptr_t base;
	const struct device *clock_dev;
	uint32_t clk_bus;
	uint32_t clk_pll;
	uint32_t clk_codec;
	struct reset_dt_spec reset;
	const struct device *dma_tx;
	const struct device *dma_rx;
	uint32_t dma_tx_channel;
	uint32_t dma_rx_channel;
	uint32_t dma_slot;
	struct gpio_dt_spec amp;
	bool has_amp;
	uint32_t amp_on_ms;
	uint32_t amp_off_ms;
};

struct suniv_dma_ctx {
	const struct device *dev;
	struct suniv_codec_data *codec;
	uint32_t epoch;
	bool tx;
};

struct suniv_codec_data {
	k_timepoint_t hp_ready;
	struct k_mutex tx_lock;
	struct k_mutex lock;
	struct k_work tx_work;
	struct k_work rx_work;
	struct suniv_dma_ctx tx_ctx;
	struct suniv_dma_ctx rx_ctx;
	const struct device *dev;

	audio_codec_error_callback_t error_cb;
	audio_codec_tx_done_callback_t tx_done;
	void *tx_done_user_data;
	audio_codec_rx_done_callback_t rx_done;
	void *rx_done_user_data;

	uint8_t *tx_buf[2];
	uint8_t *rx_buf[2];
	size_t block_size;
	uint8_t tx_active;
	uint8_t rx_active;
	uint8_t tx_ready;
	uint8_t rx_ready;
	bool tx_running;
	bool rx_running;
	bool rx_overrun_latched;
	bool tx_configured;
	bool rx_configured;
	bool started_output;
	bool tx_tail;
	bool tx_stop_pending;
	bool rx_stop_pending;
	int amp_error;
	uint32_t tx_irq_fifos;
	int tx_status;
	int rx_status;
	uint32_t tx_epoch;
	uint32_t rx_epoch;
	uint32_t tx_event_epoch;
	uint32_t rx_event_epoch;
	uint32_t tx_underruns;
	uint32_t tx_overruns;
	uint32_t rx_overruns;
	uint32_t tx_blocks;
	uint32_t rx_blocks;
	uint32_t tx_errors;
	uint32_t rx_errors;
	uint8_t volume;
	bool muted;
};

static inline uint32_t codec_read(const struct device *dev, uint32_t off)
{
	const struct suniv_codec_config *cfg = dev->config;

	return sys_read32(cfg->base + off);
}

static inline void codec_reg_write(const struct device *dev, uint32_t off, uint32_t val)
{
	const struct suniv_codec_config *cfg = dev->config;

	sys_write32(val, cfg->base + off);
}

static inline void codec_update(const struct device *dev, uint32_t off,
				uint32_t mask, uint32_t val)
{
	uint32_t reg = codec_read(dev, off);

	reg = (reg & ~mask) | (val & mask);
	codec_reg_write(dev, off, reg);
}

static void codec_clear_tx_status(const struct device *dev)
{
	codec_reg_write(dev, AC_DAC_FIFOS,
			DAC_FIFOS_TXE_INT | DAC_FIFOS_TXU_INT | DAC_FIFOS_TXO_INT);
}

static void codec_clear_rx_status(const struct device *dev)
{
	codec_reg_write(dev, AC_ADC_FIFOS, ADC_FIFOS_RXA_INT | ADC_FIFOS_RXO_INT);
}

/* TXU is sticky. An empty queue at the last completion is ambiguous until
 * the next write (gap) or stop (normal drain). Preserve the latch across RX
 * service and distinguish faults already present at the DMA interrupt.
 */
static void codec_collect_tx_errors(const struct device *dev, uint32_t status)
{
	struct suniv_codec_data *data = dev->data;
	uint32_t flags = status & (DAC_FIFOS_TXU_INT | DAC_FIFOS_TXO_INT);

	if (flags) {
		codec_reg_write(dev, AC_DAC_FIFOS, flags);
	}
	if (flags & DAC_FIFOS_TXU_INT) {
		data->tx_underruns++;
		data->tx_errors++;
	}
	if (flags & DAC_FIFOS_TXO_INT) {
		data->tx_overruns++;
		data->tx_errors++;
	}
}

static void codec_collect_rx_errors(const struct device *dev)
{
	struct suniv_codec_data *data = dev->data;
	uint32_t adc = codec_read(dev, AC_ADC_FIFOS);

	if (data->rx_running && (adc & ADC_FIFOS_RXO_INT) != 0U) {
		if (!data->rx_overrun_latched) {
			data->rx_overruns++;
			data->rx_errors++;
		}
		codec_reg_write(dev, AC_ADC_FIFOS, ADC_FIFOS_RXO_INT);
		/* A flag that survives its W1C write still represents the same event. */
		data->rx_overrun_latched = (codec_read(dev, AC_ADC_FIFOS) & ADC_FIFOS_RXO_INT) != 0U;
	} else {
		data->rx_overrun_latched = false;
	}
}

static uint8_t codec_fs_code(uint32_t rate)
{
	switch (rate) {
	case 8000:
	case 7350:
		return 5U;
	case 11025:
	case 12000:
		return 4U;
	case 16000:
	case 14700:
		return 3U;
	case 22050:
	case 24000:
		return 2U;
	case 32000:
	case 29400:
		return 1U;
	case 44100:
		return 0U;
	case 48000:
		return 0U;
	case 96000:
	case 88200:
		return 7U;
	case 192000:
	case 176400:
		return 6U;
	default:
		return 0xffU;
	}
}

/* Start the off interval on a real falling edge, after any external
 * amplifier shutdown delay. The current tick may already be nearly over.
 */
static void codec_headphones_off(struct suniv_codec_data *data)
{
	uint32_t mixer = codec_read(data->dev, DAC_MIXER_CTRL);

	if (mixer & DAC_MIX_PH_POWER) {
		uint32_t ticks = k_ms_to_ticks_ceil32(CODEC_HP_MIN_OFF_MS) + 1U;

		codec_reg_write(data->dev, DAC_MIXER_CTRL, mixer & ~DAC_MIX_PH_POWER);
		data->hp_ready = sys_timepoint_calc(K_TICKS(ticks));
	}
}

/* Keep TX serialized, but let RX rearm during a back-to-back restart. */
static void codec_wait_headphones(struct suniv_codec_data *data)
{
	k_timeout_t remaining = sys_timepoint_timeout(data->hp_ready);

	while (!K_TIMEOUT_EQ(remaining, K_NO_WAIT)) {
		k_mutex_unlock(&data->lock);
		k_sleep(remaining);
		k_mutex_lock(&data->lock, K_FOREVER);
		remaining = sys_timepoint_timeout(data->hp_ready);
	}
}

static void codec_dac_enable(struct suniv_codec_data *data, bool enable)
{
	const struct device *dev = data->dev;

	if (!enable && !data->started_output) {
		codec_headphones_off(data);
	}
	codec_update(dev, AC_DAC_FIFOC, DAC_DRQ_EN,
		     enable ? DAC_DRQ_EN : 0U);
	codec_update(dev, AC_DAC_DPC, DAC_EN, enable ? DAC_EN : 0U);
}

static void codec_adc_enable(struct suniv_codec_data *data, bool enable)
{
	const struct device *dev = data->dev;

	codec_update(dev, AC_ADC_FIFOC, ADC_DRQ_EN | ADC_EN,
		     enable ? (ADC_DRQ_EN | ADC_EN) : 0U);
	codec_update(dev, ADC_MIXER_CTRL, ADC_MIX_ADC_EN,
		     enable ? ADC_MIX_ADC_EN : 0U);
}

static void codec_apply_analog_defaults(const struct device *dev)
{
	const struct suniv_codec_config *cfg = dev->config;

	ARG_UNUSED(cfg);

	/* Headphone path: DAC -> mixer -> HP PA, HPCOM direct drive. */
	codec_reg_write(dev, DAC_MIXER_CTRL,
		    DAC_MIX_DAC_L_EN | DAC_MIX_DAC_R_EN |
		    DAC_MIX_L_EN | DAC_MIX_R_EN |
		    DAC_MIX_PH_L_MUTE | DAC_MIX_PH_R_MUTE |
		    DAC_MIX_HPCOM_FC_DIRECT | DAC_MIX_COMPTEN |
		    DAC_MIX_L_DAC_UNMUTE | DAC_MIX_R_DAC_UNMUTE |
		    (0x3fU & DAC_MIX_HP_VOL_MASK));
	codec_reg_write(dev, AC_DAC_DPC,
		    (((uint32_t)CONFIG_CODEC_SUNIV_DAC_DVOL << DAC_DVOL_SHIFT) &
		     DAC_DVOL_MASK) |
		    (IS_ENABLED(CONFIG_CODEC_SUNIV_DAC_HPF) ? DAC_HPF_EN : 0U));
	codec_reg_write(dev, AC_DAC_FIFOC,
		    (DAC_FIFO_MODE_REPEAT << DAC_FIFO_MODE_SHIFT) | DAC_TX_TRIG_LEVEL);
	codec_reg_write(dev, AC_DAC_FIFOS, DAC_FIFOS_TXE_INT | DAC_FIFOS_TXU_INT |
				       DAC_FIFOS_TXO_INT);

	/* ADC input gain and MIC boost; defaults match the reference BSP. */
	codec_reg_write(dev, ADC_MIXER_CTRL,
		    ADC_MIX_ADC_EN |
		    (((uint32_t)CONFIG_CODEC_SUNIV_ADC_INPUT_GAIN << ADC_MIX_IN_GAIN_SHIFT) &
		     ADC_MIX_IN_GAIN_MASK) |
		    (((uint32_t)CONFIG_CODEC_SUNIV_MIC_BOOST_GAIN << ADC_MIX_MIC_BOOST_SHIFT) &
		     ADC_MIX_MIC_BOOST_MASK) |
		    (IS_ENABLED(CONFIG_CODEC_SUNIV_MIC_BOOST) ? ADC_MIX_MIC_BOOST_EN : 0U) |
		    ADC_MIX_MIC_MUTE);
	codec_reg_write(dev, AC_ADC_FIFOC,
		    ADC_RX_TRIG_LEVEL);
	codec_reg_write(dev, AC_ADC_FIFOS, ADC_FIFOS_RXA_INT | ADC_FIFOS_RXO_INT);
	codec_reg_write(dev, AC_DAC_CNT, 0U);
	codec_reg_write(dev, AC_ADC_CNT, 0U);
}

static int codec_pll_set(const struct device *dev, uint32_t rate)
{
	const struct suniv_codec_config *cfg = dev->config;
	uint32_t target = (rate % 1000U) ? 180571429U : 196571429U;
	int ret;

	ret = clock_control_set_rate(cfg->clock_dev,
				     (clock_control_subsys_t)(uintptr_t)cfg->clk_pll,
				     (clock_control_subsys_rate_t)(uintptr_t)target);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(cfg->clock_dev,
			       (clock_control_subsys_t)(uintptr_t)cfg->clk_codec);
	return ret;
}

static void codec_dma_callback(const struct device *dma_dev, void *user_data,
			       uint32_t channel, int status)
{
	struct suniv_dma_ctx *ctx = user_data;
	struct suniv_codec_data *data = ctx->codec;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);
	if (ctx->tx) {
		data->tx_irq_fifos = codec_read(ctx->dev, AC_DAC_FIFOS);
		data->tx_status = status;
		data->tx_event_epoch = ctx->epoch;
		(void)k_work_submit(&data->tx_work);
	} else {
		data->rx_status = status;
		data->rx_event_epoch = ctx->epoch;
		(void)k_work_submit(&data->rx_work);
	}
}

static int codec_dma_config_tx(struct suniv_codec_data *data, uint8_t slot)
{
	const struct suniv_codec_config *cfg = data->dev->config;
	struct dma_block_config block = {0};
	struct dma_config dma_cfg = {0};

	data->tx_ctx.epoch = data->tx_epoch;
	block.source_address = (uint32_t)(uintptr_t)data->tx_buf[slot];
	block.dest_address = (uint32_t)(uintptr_t)(cfg->base + AC_DAC_TXDATA);
	block.block_size = data->block_size;
	block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	block.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;

	dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	dma_cfg.source_data_size = 2U;
	dma_cfg.dest_data_size = 2U;
	/* Burst lengths are in bytes: 8 B = four 16-bit beats, the only
	 * multi-beat burst the suniv NDMA/DDMA controller encodes.
	 */
	dma_cfg.source_burst_length = 8U;
	dma_cfg.dest_burst_length = 8U;
	dma_cfg.dma_slot = cfg->dma_slot;
	dma_cfg.complete_callback_en = 1U;
	dma_cfg.dma_callback = codec_dma_callback;
	dma_cfg.user_data = &data->tx_ctx;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &block;

	return dma_config(cfg->dma_tx, cfg->dma_tx_channel, &dma_cfg);
}

static int codec_dma_config_rx(struct suniv_codec_data *data, uint8_t slot)
{
	const struct suniv_codec_config *cfg = data->dev->config;
	struct dma_block_config block = {0};
	struct dma_config dma_cfg = {0};

	data->rx_ctx.epoch = data->rx_epoch;
	sys_cache_data_invd_range(data->rx_buf[slot], data->block_size);
	block.source_address = (uint32_t)(uintptr_t)(cfg->base + AC_ADC_RXDATA);
	block.dest_address = (uint32_t)(uintptr_t)data->rx_buf[slot];
	block.block_size = data->block_size;
	block.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;

	dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	dma_cfg.source_data_size = 2U;
	dma_cfg.dest_data_size = 2U;
	dma_cfg.source_burst_length = 8U;
	dma_cfg.dest_burst_length = 8U;
	dma_cfg.dma_slot = cfg->dma_slot;
	dma_cfg.complete_callback_en = 1U;
	dma_cfg.dma_callback = codec_dma_callback;
	dma_cfg.user_data = &data->rx_ctx;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &block;

	return dma_config(cfg->dma_rx, cfg->dma_rx_channel, &dma_cfg);
}

static int codec_tx_start_next_locked(struct suniv_codec_data *data, bool power_headphones)
{
	const struct suniv_codec_config *cfg = data->dev->config;
	uint8_t slot;
	int ret;

	if (!data->tx_running) {
		return 0;
	}
	/* A block is already being moved by the DMA engine. */
	if (data->tx_active < 2U) {
		return 0;
	}
	for (slot = 0U; slot < 2U; slot++) {
		if ((data->tx_ready & (1U << slot)) != 0U) {
			break;
		}
	}
	if (slot >= 2U) {
		data->tx_running = false;
		data->tx_tail = true;
		codec_update(data->dev, AC_DAC_FIFOC, DAC_DRQ_EN, 0U);
		return 0;
	}

	data->tx_ready &= ~(1U << slot);
	ret = codec_dma_config_tx(data, slot);
	if (ret != 0) {
		data->tx_errors++;
		data->tx_running = false;
		return ret;
	}
	ret = dma_start(cfg->dma_tx, cfg->dma_tx_channel);
	if (ret != 0) {
		data->tx_errors++;
		data->tx_running = false;
		return ret;
	}
	data->tx_active = slot;
	if (power_headphones) {
		codec_update(data->dev, DAC_MIXER_CTRL, DAC_MIX_PH_POWER, DAC_MIX_PH_POWER);
	}
	codec_dac_enable(data, true);
	if (data->tx_tail) {
		codec_collect_tx_errors(data->dev, codec_read(data->dev, AC_DAC_FIFOS));
		data->tx_tail = false;
	}
	return 0;
}


static void codec_tx_work_handler(struct k_work *work)
{
	struct suniv_codec_data *data = CONTAINER_OF(work, struct suniv_codec_data, tx_work);
	audio_codec_error_callback_t error = NULL;
	audio_codec_tx_done_callback_t done = NULL;
	void *user = NULL;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->tx_event_epoch != data->tx_epoch || data->tx_active >= 2U) {
		k_mutex_unlock(&data->lock);
		return;
	}
	bool failed = data->tx_status != DMA_STATUS_COMPLETE;
	uint32_t status = failed || data->tx_ready ? codec_read(data->dev, AC_DAC_FIFOS) :
						  data->tx_irq_fifos;

	codec_collect_tx_errors(data->dev, status);
	data->tx_active = 2U;
	if (failed) {
		data->tx_errors++;
	} else {
		data->tx_blocks++;
		/* A queued block must not undo a concurrent stop_output(). */
		failed = codec_tx_start_next_locked(data, false) != 0;
	}
	if (failed) {
		data->tx_running = false;
		data->tx_ready = 0;
		codec_update(data->dev, AC_DAC_FIFOC, DAC_DRQ_EN, 0U);
		error = data->error_cb;
	} else {
		done = data->tx_done;
		user = data->tx_done_user_data;
	}
	k_mutex_unlock(&data->lock);

	if (error) {
		error(data->dev, SUNIV_CODEC_ERROR_TX_DMA);
	} else if (done) {
		done(data->dev, user);
	}
}

static void codec_rx_work_handler(struct k_work *work)
{
	struct suniv_codec_data *data = CONTAINER_OF(work, struct suniv_codec_data, rx_work);
	const struct suniv_codec_config *cfg = data->dev->config;
	uint8_t old_slot;
	uint8_t next_slot;
	bool call_done = false;
	uint32_t len = 0U;
	uint8_t *buf = NULL;
	int err;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->rx_event_epoch != data->rx_epoch || data->rx_active >= 2U) {
		k_mutex_unlock(&data->lock);
		return;
	}

	old_slot = data->rx_active;
	data->rx_active = 2U;
	if (data->rx_status == DMA_STATUS_COMPLETE) {
		buf = data->rx_buf[old_slot];
		len = data->block_size;
		data->rx_blocks++;
		call_done = true;
	} else {
		data->rx_errors++;
	}

	/* Keep the other block in flight while the callback consumes this one. */
	next_slot = old_slot ^ 1U;
	if (data->rx_running) {
		err = codec_dma_config_rx(data, next_slot);
		if (err == 0) {
			err = dma_start(cfg->dma_rx, cfg->dma_rx_channel);
		}
		if (err == 0) {
			data->rx_active = next_slot;
		} else {
			data->rx_errors++;
			data->rx_running = false;
			codec_update(data->dev, AC_ADC_FIFOC, ADC_DRQ_EN | ADC_EN, 0U);
		}
	}
	if (call_done) {
		sys_cache_data_invd_range(buf, len);
	}
	codec_collect_rx_errors(data->dev);
	audio_codec_rx_done_callback_t done = data->rx_done;
	void *user = data->rx_done_user_data;

	k_mutex_unlock(&data->lock);
	if (call_done && done) {
		done(data->dev, buf, len, user);
	}
}

static void codec_configure_tx(const struct device *dev, uint8_t fs, bool mono)
{
	codec_clear_tx_status(dev);
	codec_reg_write(dev, AC_DAC_FIFOC, DAC_FIFO_FLUSH);
	codec_reg_write(dev, AC_DAC_FIFOC,
		    ((uint32_t)fs << DAC_FS_SHIFT) |
		    (DAC_FIFO_MODE_REPEAT << DAC_FIFO_MODE_SHIFT) |
		    DAC_TX_TRIG_LEVEL |
		    (mono ? DAC_MONO_EN : 0U));
	codec_reg_write(dev, AC_DAC_CNT, 0U);
}

static void codec_configure_rx(const struct device *dev, uint8_t fs, bool mono)
{
	codec_clear_rx_status(dev);
	codec_reg_write(dev, AC_ADC_FIFOC, ADC_FIFO_FLUSH);
	/* RX_FIFO_MODE=1 places the 16-bit sample in RXDATA[15:0] with sign
	 * extension in [31:16].  Mode 0 would place it in [31:16], so the
	 * 16-bit NDMA read would fetch only zeroes.
	 */
	/* Request DMA at eight samples, leaving headroom in the 16-word stereo FIFO. */
	codec_reg_write(dev, AC_ADC_FIFOC,
		    ((uint32_t)fs << ADC_FS_SHIFT) |
		    ADC_RX_FIFO_MODE |
		    ADC_FIFO_DELAY_EN |
		    ADC_RX_TRIG_LEVEL |
		    (mono ? ADC_MONO_EN : 0U));
	codec_reg_write(dev, AC_ADC_CNT, 0U);
}

/* TX control takes tx_lock before the shared state lock. DMA completion
 * and RX-only operations need only the latter, even while the amplifier
 * settles or the last samples leave the DAC.
 */
static void codec_lock_stream(struct suniv_codec_data *data, audio_dai_dir_t dir)
{
	if (dir & AUDIO_DAI_DIR_TX) {
		k_mutex_lock(&data->tx_lock, K_FOREVER);
	}
	k_mutex_lock(&data->lock, K_FOREVER);
}

static void codec_unlock_stream(struct suniv_codec_data *data, audio_dai_dir_t dir)
{
	k_mutex_unlock(&data->lock);
	if (dir & AUDIO_DAI_DIR_TX) {
		k_mutex_unlock(&data->tx_lock);
	}
}

static int codec_configure(const struct device *dev, struct audio_codec_cfg *cfg)
{
	struct suniv_codec_data *data = dev->data;
	struct pcm_config pcm;
	size_t block_size;
	int ret = 0;

	if (cfg == NULL) {
		return -EINVAL;
	}
	if (cfg->dai_type != AUDIO_DAI_TYPE_PCM && cfg->dai_type != AUDIO_DAI_TYPE_I2S &&
	    cfg->dai_type != AUDIO_DAI_TYPE_INVALID) {
		return -ENOTSUP;
	}
	if (cfg->dai_route != AUDIO_ROUTE_PLAYBACK &&
	    cfg->dai_route != AUDIO_ROUTE_CAPTURE &&
	    cfg->dai_route != AUDIO_ROUTE_PLAYBACK_CAPTURE) {
		return -EINVAL;
	}

	if (cfg->dai_type == AUDIO_DAI_TYPE_I2S) {
		pcm.dir = AUDIO_DAI_DIR_TXRX;
		pcm.pcm_width = (audio_pcm_width_t)cfg->dai_cfg.i2s.word_size;
		pcm.channels = cfg->dai_cfg.i2s.channels;
		pcm.block_size = cfg->dai_cfg.i2s.block_size;
		pcm.samplerate = (audio_pcm_rate_t)cfg->dai_cfg.i2s.frame_clk_freq;
	} else {
		pcm = cfg->dai_cfg.pcm;
	}
	block_size = pcm.block_size ? pcm.block_size : CONFIG_CODEC_SUNIV_BLOCK_SIZE;
	codec_lock_stream(data, AUDIO_DAI_DIR_TXRX);
	if (data->tx_running || data->rx_running || data->tx_tail ||
	    data->tx_stop_pending || data->rx_stop_pending) {
		ret = -EBUSY;
		goto out;
	}
	data->tx_configured = false;
	data->rx_configured = false;
	uint8_t fs = codec_fs_code(pcm.samplerate);

	if (pcm.pcm_width != AUDIO_PCM_WIDTH_16_BITS ||
	    (pcm.channels != 1U && pcm.channels != 2U)) {
		ret = -ENOTSUP;
		goto out;
	}
	if (fs == 0xffU || block_size % 4U || block_size < CODEC_BLOCK_MIN ||
	    block_size > CODEC_BLOCK_MAX) {
		ret = -EINVAL;
		goto out;
	}
	ret = codec_pll_set(dev, pcm.samplerate);
	if (ret != 0) {
		goto out;
	}
	data->block_size = block_size;
	if (cfg->dai_route != AUDIO_ROUTE_CAPTURE) {
		codec_configure_tx(dev, fs, pcm.channels == 1U);
		data->tx_configured = true;
	}
	if (cfg->dai_route != AUDIO_ROUTE_PLAYBACK) {
		codec_configure_rx(dev, fs, pcm.channels == 1U);
		data->rx_configured = true;
	}
out:
	codec_unlock_stream(data, AUDIO_DAI_DIR_TXRX);
	return ret;
}

/* Only the TX owner changes started_output. Keep the mixer powered while
 * the GPIO settles, including when a DMA completion advances the queue.
 */
static void codec_start_output(const struct device *dev)
{
	const struct suniv_codec_config *cfg = dev->config;
	struct suniv_codec_data *data = dev->data;

	codec_lock_stream(data, AUDIO_DAI_DIR_TX);
	if (!data->started_output) {
		codec_wait_headphones(data);
		codec_update(dev, DAC_MIXER_CTRL, DAC_MIX_PH_POWER, DAC_MIX_PH_POWER);
		data->started_output = true;
		if (cfg->has_amp) {
			int ret;

			k_mutex_unlock(&data->lock);
			ret = gpio_pin_set_dt(&cfg->amp, 1);
			if (!ret && cfg->amp_on_ms) {
				k_msleep(cfg->amp_on_ms);
			}
			k_mutex_lock(&data->lock, K_FOREVER);
			data->amp_error = ret;
		}
	}
	codec_unlock_stream(data, AUDIO_DAI_DIR_TX);
}

static void codec_stop_output(const struct device *dev)
{
	const struct suniv_codec_config *cfg = dev->config;
	struct suniv_codec_data *data = dev->data;

	codec_lock_stream(data, AUDIO_DAI_DIR_TX);
	if (cfg->has_amp && data->started_output) {
		k_mutex_unlock(&data->lock);
		if (gpio_pin_set_dt(&cfg->amp, 0) != 0) {
			LOG_ERR("Failed to disable amplifier");
		}
		if (cfg->amp_off_ms) {
			k_msleep(cfg->amp_off_ms);
		}
		k_mutex_lock(&data->lock, K_FOREVER);
	}
	codec_headphones_off(data);
	data->started_output = false;
	codec_unlock_stream(data, AUDIO_DAI_DIR_TX);
}

static int codec_start(const struct device *dev, audio_dai_dir_t dir)
{
	struct suniv_codec_data *data = dev->data;
	const struct suniv_codec_config *cfg = dev->config;
	bool old_tx_running;
	bool old_rx_running;
	uint8_t old_tx_active;
	uint8_t old_tx_ready;
	uint8_t old_rx_active;
	uint8_t old_rx_ready;
	bool started_tx = false;
	int ret = 0;

	if (dir == 0U || (dir & ~AUDIO_DAI_DIR_TXRX) != 0U) {
		return -EINVAL;
	}

	codec_lock_stream(data, dir);
	if ((dir & AUDIO_DAI_DIR_TX) && data->tx_configured && !data->started_output) {
		codec_wait_headphones(data);
	}

	if (data->tx_stop_pending || data->rx_stop_pending) {
		ret = -EBUSY;
		goto out;
	}
	if ((dir & AUDIO_DAI_DIR_TX) && data->amp_error) {
		ret = data->amp_error;
		goto out;
	}

	/* Snapshot under the lock: an asynchronous DMA completion may have
	 * changed the running/active state between validation and this point. */
	old_tx_running = data->tx_running;
	old_rx_running = data->rx_running;
	old_tx_active = data->tx_active;
	old_tx_ready = data->tx_ready;
	old_rx_active = data->rx_active;
	old_rx_ready = data->rx_ready;

	/* Validate every requested direction before touching software state. */
	if ((dir & AUDIO_DAI_DIR_TX) != 0U && !data->tx_configured) {
		ret = -EINVAL;
		goto out;
	}
	if ((dir & AUDIO_DAI_DIR_RX) != 0U && !data->rx_configured) {
		ret = -EINVAL;
		goto out;
	}

	/* A repeated start of a direction that is already running is a no-op.
	 * In particular, do not discard tx_active/tx_ready while a DMA block
	 * is in flight.
	 */
	if ((dir & AUDIO_DAI_DIR_TX) != 0U && !data->tx_running) {
		data->tx_epoch++;
		data->tx_running = true;
		data->tx_active = 2U;
		data->tx_ready = 0U;
		started_tx = true;
	}

	if ((dir & AUDIO_DAI_DIR_RX) != 0U && !data->rx_running) {
		data->rx_epoch++;
		data->rx_running = true;
		data->rx_active = 2U;
		data->rx_ready = 0U;

		ret = codec_dma_config_rx(data, 0U);
		if (ret == 0) {
			ret = dma_start(cfg->dma_rx, cfg->dma_rx_channel);
		}
		if (ret != 0) {
			/* Undo only what this call changed.  Stop any partially
			 * programmed RX DMA and leave a previously running RX
			 * direction untouched. */
			data->rx_stop_pending = dma_stop(cfg->dma_rx, cfg->dma_rx_channel) != 0;
			if (!old_rx_running) {
				codec_update(dev, AC_ADC_FIFOC, ADC_DRQ_EN | ADC_EN, 0U);
				codec_update(dev, AC_ADC_FIFOC, ADC_FIFO_FLUSH,
					     ADC_FIFO_FLUSH);
				codec_adc_enable(data, false);
				codec_clear_rx_status(dev);
			}
			data->rx_running = old_rx_running;
			data->rx_active = old_rx_active;
			data->rx_ready = old_rx_ready;

			if (started_tx) {
				data->tx_running = old_tx_running;
				data->tx_active = old_tx_active;
				data->tx_ready = old_tx_ready;
				codec_update(dev, AC_DAC_FIFOC, DAC_FIFO_FLUSH,
					     DAC_FIFO_FLUSH);
				codec_dac_enable(data, false);
				codec_clear_tx_status(dev);
			}
			ret = -EIO;
			goto out;
		}

		data->rx_active = 0U;
		data->rx_overrun_latched = (codec_read(dev, AC_ADC_FIFOS) & ADC_FIFOS_RXO_INT) != 0U;
		codec_adc_enable(data, true);
	}

out:
	codec_unlock_stream(data, dir);
	return ret;
}

/* TX_EMPTY means at least one free word. Only TXE_CNT == 128 proves
 * that all samples left the FIFO. Even at 7350 Hz mono this takes <18 ms.
 */
static int codec_drain_tx(const struct device *dev)
{
	int64_t deadline = k_uptime_get() + 40;

	while (FIELD_GET(DAC_FIFOS_FREE_MASK, codec_read(dev, AC_DAC_FIFOS)) !=
	       DAC_FIFO_WORDS) {
		if (k_uptime_get() >= deadline) {
			return -ETIMEDOUT;
		}
		k_usleep(100);
	}
	return 0;
}

static int codec_stop(const struct device *dev, audio_dai_dir_t dir)
{
	struct suniv_codec_data *data = dev->data;
	const struct suniv_codec_config *cfg = dev->config;
	int ret = 0;

	if (dir == 0U || (dir & ~AUDIO_DAI_DIR_TXRX) != 0U) {
		return -EINVAL;
	}
	codec_lock_stream(data, dir);
	if (dir & AUDIO_DAI_DIR_TX) {
		data->tx_epoch++;
		codec_update(dev, AC_DAC_FIFOC, DAC_DRQ_EN, 0U);
		if (data->tx_active < 2U || data->tx_stop_pending) {
			ret = dma_stop(cfg->dma_tx, cfg->dma_tx_channel);
			data->tx_stop_pending = ret != 0;
		} else if (data->tx_tail) {
			/* No TX DMA is active. tx_lock prevents a new write or
			 * reconfiguration while RX continues to rearm.
			 */
			k_mutex_unlock(&data->lock);
			ret = codec_drain_tx(dev);
			k_mutex_lock(&data->lock, K_FOREVER);
		}
		if (ret) {
			data->tx_errors++;
		}
		uint32_t status = codec_read(dev, AC_DAC_FIFOS);

		/* At stop the terminal TXU is expected. TXO is always a fault. */
		codec_collect_tx_errors(dev, data->tx_tail ? status & ~DAC_FIFOS_TXU_INT : status);
		data->tx_tail = false;
		data->tx_active = 2U;
		data->tx_running = false;
		data->tx_ready = 0U;
		codec_dac_enable(data, false);
		codec_update(dev, AC_DAC_FIFOC, DAC_FIFO_FLUSH, DAC_FIFO_FLUSH);
		codec_clear_tx_status(dev);
	}
	if (dir & AUDIO_DAI_DIR_RX) {
		codec_collect_rx_errors(dev);
		data->rx_epoch++;
		codec_update(dev, AC_ADC_FIFOC, ADC_DRQ_EN | ADC_EN, 0U);
		if (data->rx_active < 2U || data->rx_stop_pending) {
			int err = dma_stop(cfg->dma_rx, cfg->dma_rx_channel);

			data->rx_stop_pending = err != 0;
			if (err) {
				data->rx_errors++;
				if (!ret) {
					ret = err;
				}
			}
		}
		data->rx_active = 2U;
		data->rx_running = false;
		codec_update(dev, AC_ADC_FIFOC, ADC_FIFO_FLUSH, ADC_FIFO_FLUSH);
		codec_adc_enable(data, false);
		codec_clear_rx_status(dev);
	}
	codec_unlock_stream(data, dir);
	return ret;
}

static int codec_stream_write(const struct device *dev, uint8_t *buf, size_t size)
{
	struct suniv_codec_data *data = dev->data;
	uint8_t slot;
	int ret;

	/* A direct write can start playback without either start call.
	 * Reject it before taking ownership if power is still settling.
	 */
	if (k_mutex_lock(&data->tx_lock, K_NO_WAIT) != 0) {
		return -EAGAIN;
	}
	k_mutex_lock(&data->lock, K_FOREVER);
	if (!buf || !data->tx_configured || size != data->block_size) {
		ret = -EINVAL;
		goto out;
	}
	if (data->tx_stop_pending || data->amp_error) {
		ret = data->tx_stop_pending ? -EBUSY : data->amp_error;
		goto out;
	}
	if (!data->started_output && !sys_timepoint_expired(data->hp_ready)) {
		ret = -EAGAIN;
		goto out;
	}
	for (slot = 0U; slot < 2U; slot++) {
		if (slot != data->tx_active &&
		    (data->tx_ready & (1U << slot)) == 0U) {
			break;
		}
	}
	if (slot >= 2U) {
		ret = -EAGAIN;
		goto out;
	}
	memcpy(data->tx_buf[slot], buf, size);
	/* Publish only DMA-visible data. Clean the new slot while the other
	 * one is playing, outside the FIFO refill window after completion.
	 */
	if (IS_ENABLED(CONFIG_DCACHE)) {
		ret = sys_cache_data_flush_range(data->tx_buf[slot], size);
		if (ret < 0) {
			goto out;
		}
	}
	data->tx_ready |= 1U << slot;
	if (!data->tx_running) {
		data->tx_epoch++;
		data->tx_running = true;
		data->tx_active = 2U;
	}
	ret = codec_tx_start_next_locked(data, !data->started_output);
out:
	codec_unlock_stream(data, AUDIO_DAI_DIR_TX);
	return ret;
}

static int codec_set_property_locked(const struct device *dev, audio_property_t property,
				     audio_channel_t channel, audio_property_value_t val)
{
	struct suniv_codec_data *data = dev->data;
	uint32_t vol;

	if (channel != AUDIO_CHANNEL_ALL && channel != AUDIO_CHANNEL_FRONT_LEFT &&
	    channel != AUDIO_CHANNEL_FRONT_RIGHT &&
	    channel != AUDIO_CHANNEL_HEADPHONE_LEFT &&
	    channel != AUDIO_CHANNEL_HEADPHONE_RIGHT) {
		return -ENOTSUP;
	}

	switch (property) {
	case AUDIO_PROPERTY_OUTPUT_VOLUME:
		if (val.vol < 0 || val.vol > 100) {
			return -EINVAL;
		}
		data->volume = (uint8_t)val.vol;
		vol = ((uint32_t)data->volume * 63U) / 100U;
		codec_update(dev, DAC_MIXER_CTRL, DAC_MIX_HP_VOL_MASK, vol);
		return 0;
	case AUDIO_PROPERTY_OUTPUT_MUTE:
		data->muted = val.mute;
		codec_update(dev, DAC_MIXER_CTRL,
			     DAC_MIX_PH_L_MUTE | DAC_MIX_PH_R_MUTE,
			     val.mute ? 0U : (DAC_MIX_PH_L_MUTE | DAC_MIX_PH_R_MUTE));
		return 0;
	case AUDIO_PROPERTY_INPUT_VOLUME:
		if (val.vol < 0 || val.vol > 7) {
			return -EINVAL;
		}
		codec_update(dev, ADC_MIXER_CTRL, ADC_MIX_IN_GAIN_MASK,
			     (uint32_t)val.vol << ADC_MIX_IN_GAIN_SHIFT);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int codec_set_property(const struct device *dev, audio_property_t property,
			      audio_channel_t channel, audio_property_value_t val)
{
	struct suniv_codec_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = codec_set_property_locked(dev, property, channel, val);
	k_mutex_unlock(&data->lock);
	return ret;
}

static int codec_apply_properties(const struct device *dev)
{
	struct suniv_codec_data *data = dev->data;
	uint32_t vol;

	k_mutex_lock(&data->lock, K_FOREVER);
	vol = ((uint32_t)data->volume * 63U) / 100U;
	codec_update(dev, DAC_MIXER_CTRL, DAC_MIX_HP_VOL_MASK, vol);
	codec_update(dev, DAC_MIXER_CTRL,
		     DAC_MIX_PH_L_MUTE | DAC_MIX_PH_R_MUTE,
		     data->muted ? 0U : (DAC_MIX_PH_L_MUTE | DAC_MIX_PH_R_MUTE));
	k_mutex_unlock(&data->lock);
	return 0;
}

static int codec_clear_errors(const struct device *dev)
{
	struct suniv_codec_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	codec_clear_tx_status(dev);
	codec_clear_rx_status(dev);
	k_mutex_unlock(&data->lock);
	return 0;
}

static int codec_register_error_callback(const struct device *dev, audio_codec_error_callback_t cb)
{
	struct suniv_codec_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	data->error_cb = cb;
	k_mutex_unlock(&data->lock);
	return 0;
}

static int codec_register_done_callback(const struct device *dev,
					audio_codec_tx_done_callback_t tx_cb,
					void *tx_user,
					audio_codec_rx_done_callback_t rx_cb,
					void *rx_user)
{
	struct suniv_codec_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	data->tx_done = tx_cb;
	data->tx_done_user_data = tx_user;
	data->rx_done = rx_cb;
	data->rx_done_user_data = rx_user;
	k_mutex_unlock(&data->lock);
	return 0;
}

int suniv_codec_get_stats(const struct device *dev, struct suniv_codec_stats *stats)
{
	struct suniv_codec_data *data;

	if (dev == NULL || stats == NULL) {
		return -EINVAL;
	}
	data = dev->data;
	k_mutex_lock(&data->lock, K_FOREVER);
	stats->tx_blocks = data->tx_blocks;
	stats->rx_blocks = data->rx_blocks;
	stats->tx_underruns = data->tx_underruns;
	stats->tx_overruns = data->tx_overruns;
	stats->rx_overruns = data->rx_overruns;
	stats->tx_errors = data->tx_errors;
	stats->rx_errors = data->rx_errors;
	stats->tx_running = data->tx_running;
	stats->rx_running = data->rx_running;
	k_mutex_unlock(&data->lock);
	return 0;
}

static DEVICE_API(audio_codec, codec_api) = {
	.configure = codec_configure,
	.start_output = codec_start_output,
	.stop_output = codec_stop_output,
	.set_property = codec_set_property,
	.apply_properties = codec_apply_properties,
	.clear_errors = codec_clear_errors,
	.start = codec_start,
	.stop = codec_stop,
	.write = codec_stream_write,
	.register_error_callback = codec_register_error_callback,
	.register_done_callback = codec_register_done_callback,
};

static int codec_init(const struct device *dev)
{
	const struct suniv_codec_config *cfg = dev->config;
	struct suniv_codec_data *data = dev->data;
	int ret;

	data->dev = dev;
	data->hp_ready = sys_timepoint_calc(K_NO_WAIT);
	k_mutex_init(&data->tx_lock);
	k_mutex_init(&data->lock);
	k_work_init(&data->tx_work, codec_tx_work_handler);
	k_work_init(&data->rx_work, codec_rx_work_handler);
	data->tx_ctx.dev = dev;
	data->tx_ctx.codec = data;
	data->tx_ctx.tx = true;
	data->rx_ctx.dev = dev;
	data->rx_ctx.codec = data;
	data->rx_ctx.tx = false;
	data->tx_active = 2U;
	data->rx_active = 2U;
	data->volume = CONFIG_CODEC_SUNIV_DEFAULT_VOLUME;

	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}
	ret = clock_control_on(cfg->clock_dev,
			      (clock_control_subsys_t)(uintptr_t)cfg->clk_bus);
	if (ret != 0) {
		return ret;
	}
	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}

	if (cfg->has_amp) {
		if (!gpio_is_ready_dt(&cfg->amp)) {
			return -ENODEV;
		}
		ret = gpio_pin_configure_dt(&cfg->amp, GPIO_OUTPUT_INACTIVE);
		if (ret != 0) {
			LOG_ERR("amplifier GPIO configure failed: %d", ret);
			return ret;
		}
	}

	codec_apply_analog_defaults(dev);
	/* Keep the register state consistent with the cached default volume
	 * instead of leaving the HP gain at the analog-default maximum. */
	codec_apply_properties(dev);
	codec_clear_errors(dev);

	return 0;
}

#define SUNIV_CODEC_INIT(inst)							\
	static uint8_t suniv_tx_buf0_##inst[CONFIG_CODEC_SUNIV_MAX_BLOCK]	\
		__aligned(32);							\
	static uint8_t suniv_tx_buf1_##inst[CONFIG_CODEC_SUNIV_MAX_BLOCK]	\
		__aligned(32);							\
	static uint8_t suniv_rx_buf0_##inst[CONFIG_CODEC_SUNIV_MAX_BLOCK]	\
		__aligned(32);							\
	static uint8_t suniv_rx_buf1_##inst[CONFIG_CODEC_SUNIV_MAX_BLOCK]	\
		__aligned(32);							\
	static const struct suniv_codec_config suniv_codec_cfg_##inst = {	\
		.base = DT_INST_REG_ADDR(inst),					\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(inst, pll)), \
		.clk_bus = DT_INST_CLOCKS_CELL_BY_NAME(inst, bus, clkid),	\
		.clk_pll = DT_INST_CLOCKS_CELL_BY_NAME(inst, pll, clkid),	\
		.clk_codec = DT_INST_CLOCKS_CELL_BY_NAME(inst, codec, clkid),	\
		.reset = RESET_DT_SPEC_INST_GET(inst),				\
		.dma_tx = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, tx)),	\
		.dma_rx = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, rx)),	\
		.dma_tx_channel = DT_INST_DMAS_CELL_BY_NAME(inst, tx, channel),	\
		.dma_rx_channel = DT_INST_DMAS_CELL_BY_NAME(inst, rx, channel),	\
		.dma_slot = 0x0cU,						\
		.amp = GPIO_DT_SPEC_INST_GET_OR(inst, amp_gpios, {0}),		\
		.has_amp = DT_INST_NODE_HAS_PROP(inst, amp_gpios),		\
		.amp_on_ms = DT_INST_PROP(inst, amp_on_delay_ms),		\
		.amp_off_ms = DT_INST_PROP(inst, amp_off_delay_ms),		\
	};									\
	static struct suniv_codec_data suniv_codec_data_##inst = {		\
		.tx_buf = { suniv_tx_buf0_##inst, suniv_tx_buf1_##inst },	\
		.rx_buf = { suniv_rx_buf0_##inst, suniv_rx_buf1_##inst },	\
	};									\
	DEVICE_DT_INST_DEFINE(inst, codec_init, NULL,				\
			      &suniv_codec_data_##inst,				\
			      &suniv_codec_cfg_##inst, POST_KERNEL,		\
			      CONFIG_AUDIO_CODEC_INIT_PRIORITY,			\
			      &codec_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_CODEC_INIT)
