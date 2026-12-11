/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv SPI controller driver (SPI0/SPI1).
 *
 * Zephyr SPI driver built on the standard spi_context buffer, chip-select,
 * locking and completion helpers, following the structure of the F101 sunxi
 * SPI driver. The suniv register sequence (FIFO byte access, manual CS level,
 * 64-byte chunks) is the one validated on the MangoPi R3 bootloader HAL.
 *
 * The controller has no transfer length shared by TX and RX, so every
 * transaction clocks max(tx_len, rx_len) bytes.  A NOP TX buffer (NULL buf,
 * non-zero len) sends zeros, as the SPI API requires; ESP-Hosted-MCU relies
 * on that all-zero frame for its idle poll.  When the TX stream is exhausted
 * but RX continues, the overrun byte comes from the standard
 * 'overrun-character' DT property, defaulting to 0xFF to preserve the
 * previous behavior.  SPI NOR ignores SDO during the read data phase, so a
 * NOP zero is safe for it as well.
 *
 * Pinctrl, clock and reset are consumed through the DT
 * pinctrl-0/clocks/resets references and the suniv pinctrl/clock/reset
 * drivers; the register/CS timing remains the bootloader-validated sequence.
 */

#define DT_DRV_COMPAT allwinner_suniv_spi

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/dt-bindings/spi/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_SPI_SUNIV_DMA
#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#endif

LOG_MODULE_REGISTER(spi_suniv, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"

/* Register offsets from the controller base. */
#define SPI_GCR 0x04U
#define SPI_TCR 0x08U
#define SPI_ISR 0x14U
#define SPI_FCR 0x18U
#define SPI_FSR 0x1cU
#define SPI_CCR 0x24U
#define SPI_MBC 0x30U
#define SPI_MTC 0x34U
#define SPI_BCC 0x38U
#define SPI_TXD 0x200U
#define SPI_RXD 0x300U

/* Global control register. */
#define GCR_EN     BIT(0)
#define GCR_MASTER BIT(1)
#define GCR_TP_EN  BIT(7)
#define GCR_RST    BIT(31)

/* Transfer control register. */
#define TCR_CPHA        BIT(0)
#define TCR_CPOL        BIT(1)
#define TCR_SPOL        BIT(2)
#define TCR_SS_SEL_MASK (0x3U << 4)
#define TCR_SS_SEL(v)   (((v) & 0x3U) << 4)
#define TCR_SS_OWNER    BIT(6)
#define TCR_SS_LEVEL    BIT(7)
#define TCR_DHB         BIT(8)
#define TCR_DDB         BIT(9)
#define TCR_XCH         BIT(31)
#define TCR_FBS         BIT(12) /* LSB first */

/* Interrupt/status register (write-one-to-clear). */
#define ISR_RX_OVF   BIT(8)
#define ISR_RX_UDF   BIT(9)
#define ISR_TF_OVF   BIT(10)
#define ISR_TF_UDF   BIT(11)
#define ISR_ERR_MASK (ISR_RX_OVF | ISR_RX_UDF | ISR_TF_OVF | ISR_TF_UDF)

/* FIFO control / status. */
#define FCR_TF_RST     BIT(31)
#define FCR_RF_RST     BIT(15)
#define FCR_RF_DRQ_EN  BIT(8)
#define FCR_RX_TRIG(v) ((v) & 0xffU)
#define FCR_TF_DRQ_EN  BIT(24)
#define FCR_TX_TRIG(v) (((v) & 0xffU) << 16)
#define FSR_TF_CNT(v)  (((v) >> 16) & 0xffU)
#define FSR_RF_CNT(v)  ((v) & 0xffU)

#ifdef CONFIG_SPI_SUNIV_DMA
#define SPI_DMA_RX_TRIG   32U
#define SPI_DMA_TX_TRIG   32U
#define SPI_DMA_SLOT_SIZE ROUND_UP(CONFIG_SPI_SUNIV_DMA_CHUNK, 32U)
#define SPI_DMA_BLOCK_MAX ROUND_DOWN(CONFIG_SPI_SUNIV_DMA_CHUNK, 32U)
#define SPI_DMA_SLOTS     CONFIG_SPI_SUNIV_DMA_BLOCKS
#define SPI_DMA_BATCH_MAX (SPI_DMA_SLOTS * SPI_DMA_BLOCK_MAX)

BUILD_ASSERT(SPI_DMA_BLOCK_MAX >= SPI_DMA_RX_TRIG,
	     "SPI DMA chunk must hold at least one RX trigger");
BUILD_ASSERT(SPI_DMA_SLOTS > 0, "SPI DMA needs at least one bounce slot");
#endif

/* Clock rate control. */
#define CCR_DRS     BIT(12)
#define CCR_CDR1(v) (((v) & 0xfU) << 8)
#define CCR_CDR2(v) ((v) & 0xffU)

#define SPI_FIFO_DEPTH 64U
#define SPI_TIMEOUT_US 2000000U

struct spi_suniv_config {
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	struct reset_dt_spec reset;
	uintptr_t base;
	uint8_t overrun_char;
#ifdef CONFIG_SPI_SUNIV_DMA
	const struct device *dma_dev;
	uint32_t dma_channel;
	uint32_t dma_slot;
	const struct device *dma_tx_dev;
	uint32_t dma_tx_channel;
	uint8_t (*dma_bounce)[SPI_DMA_SLOT_SIZE];
	uint8_t (*dma_tx_bounce)[SPI_DMA_SLOT_SIZE];
#endif
};

struct spi_suniv_data {
	struct spi_context ctx;
	uint32_t input_hz;
#ifdef CONFIG_SPI_SUNIV_DMA
	struct k_sem dma_rx_done;
	struct k_sem dma_tx_done;
	int dma_rx_status;
	int dma_tx_status;
	bool dma_ready;
	bool dma_tx_ready;
#endif
};

static inline uint32_t suniv_rd(uintptr_t base, uint32_t off)
{
	return sys_read32(base + off);
}

static inline void suniv_wr(uintptr_t base, uint32_t off, uint32_t value)
{
	sys_write32(value, base + off);
}

static uint32_t suniv_spi_timeout_cycles(void)
{
	return (uint32_t)((uint64_t)CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC * SPI_TIMEOUT_US / 1000000U);
}

static int suniv_spi_wait_clear(uintptr_t base, uint32_t off, uint32_t mask)
{
	uint32_t start = k_cycle_get_32();
	uint32_t timeout = suniv_spi_timeout_cycles();

	while ((suniv_rd(base, off) & mask) != 0U) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static int suniv_spi_reset(uintptr_t base)
{
	suniv_wr(base, SPI_GCR, GCR_RST);

	return suniv_spi_wait_clear(base, SPI_GCR, GCR_RST);
}

static void suniv_spi_set_clock(uintptr_t base, uint32_t input_hz, uint32_t hz)
{
	uint32_t div;
	uint32_t n;

	if (hz == 0U) {
		hz = 1000000U;
	}

	div = (input_hz + hz - 1U) / hz;
	if (div < 2U) {
		div = 2U;
	}

	if ((div <= 512U) && ((div & 1U) == 0U)) {
		/* AHB / (2 * (n + 1)) */
		n = (div / 2U) - 1U;
		suniv_wr(base, SPI_CCR, CCR_DRS | CCR_CDR2(n));
	} else {
		/* AHB / 2^(n+1) */
		n = 0U;
		while (((2U << n) < div) && (n < 15U)) {
			n++;
		}
		suniv_wr(base, SPI_CCR, CCR_CDR1(n));
	}
}

static void suniv_spi_cs(uintptr_t base, bool assert, bool active_high)
{
	uint32_t tcr = suniv_rd(base, SPI_TCR);
	uint32_t level = active_high ? (assert ? 1U : 0U) : (assert ? 0U : 1U);

	if (level != 0U) {
		tcr |= TCR_SS_LEVEL;
	} else {
		tcr &= ~TCR_SS_LEVEL;
	}

	suniv_wr(base, SPI_TCR, tcr);
}

static void suniv_spi_set_dhb(uintptr_t base, bool enable)
{
	uint32_t tcr = suniv_rd(base, SPI_TCR);

	if (enable) {
		tcr |= TCR_DHB;
	} else {
		tcr &= ~TCR_DHB;
	}

	suniv_wr(base, SPI_TCR, tcr);
}

static void suniv_spi_set_tp(uintptr_t base, bool enable)
{
	uint32_t gcr = suniv_rd(base, SPI_GCR);

	if (enable) {
		gcr |= GCR_TP_EN;
	} else {
		gcr &= ~GCR_TP_EN;
	}

	suniv_wr(base, SPI_GCR, gcr);
}

static int suniv_spi_configure(const struct device *dev, const struct spi_config *config)
{
	const struct spi_suniv_config *cfg = dev->config;
	struct spi_suniv_data *data = dev->data;
	uintptr_t base = cfg->base;
	bool active_high = (config->operation & SPI_CS_ACTIVE_HIGH) != 0U;
	/* Manual chip select; SS_LEVEL is the raw pin level. */
	uint32_t tcr = TCR_SS_OWNER | TCR_SS_SEL(config->peripheral);

	if ((config->operation & SPI_TRANSFER_LSB) != 0U) {
		tcr |= TCR_FBS;
	}
	if ((config->operation & SPI_MODE_CPOL) != 0U) {
		tcr |= TCR_CPOL;
	}
	if ((config->operation & SPI_MODE_CPHA) != 0U) {
		tcr |= TCR_CPHA;
	}
	if (!active_high) {
		/* Active-low CS: SPOL=1 selects low, idle is high. */
		tcr |= TCR_SPOL | TCR_SS_LEVEL;
	}

	suniv_wr(base, SPI_GCR, 0U);
	suniv_spi_set_clock(base, data->input_hz, config->frequency);
	suniv_wr(base, SPI_GCR, GCR_RST | GCR_MASTER | GCR_EN);
	if (suniv_spi_wait_clear(base, SPI_GCR, GCR_RST) != 0) {
		return -ETIMEDOUT;
	}

	suniv_wr(base, SPI_TCR, tcr);
	suniv_wr(base, SPI_FCR, FCR_TF_RST | FCR_RF_RST);
	if (suniv_spi_wait_clear(base, SPI_FCR, FCR_TF_RST | FCR_RF_RST) != 0) {
		return -ETIMEDOUT;
	}
	suniv_wr(base, SPI_ISR, 0xffffffffU);

	return 0;
}

static void suniv_spi_write_tx(uintptr_t base, struct spi_context *ctx, size_t *written,
			       uint8_t overrun_char)
{
	uint8_t value = overrun_char;

	if (spi_context_tx_on(ctx)) {
		if (spi_context_tx_buf_on(ctx)) {
			value = *ctx->tx_buf;
		} else {
			/* NOP TX buffer: the SPI API requires zeros. */
			value = 0x00U;
		}
		spi_context_update_tx(ctx, 1, 1);
	}

	sys_write8(value, base + SPI_TXD);
	(*written)++;
}

#ifdef CONFIG_SPI_SUNIV_DMA
static void suniv_spi_tx_take(struct spi_context *ctx, uint8_t *buf, size_t len,
			      uint8_t overrun_char)
{
	for (size_t i = 0U; i < len; i++) {
		uint8_t value = overrun_char;

		if (spi_context_tx_on(ctx)) {
			if (spi_context_tx_buf_on(ctx)) {
				value = *ctx->tx_buf;
			} else {
				/* NOP TX buffer: the SPI API requires zeros. */
				value = 0x00U;
			}
			spi_context_update_tx(ctx, 1, 1);
		}

		buf[i] = value;
	}
}
#endif

static void suniv_spi_rx_consume_byte(struct spi_context *ctx, uint8_t value)
{
	if (spi_context_rx_on(ctx)) {
		if (spi_context_rx_buf_on(ctx)) {
			*ctx->rx_buf = value;
		}
		spi_context_update_rx(ctx, 1, 1);
	}
}

static void suniv_spi_rx_consume(struct spi_context *ctx, const uint8_t *buf, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		suniv_spi_rx_consume_byte(ctx, buf[i]);
	}
}

static int suniv_spi_pio_chunk(uintptr_t base, struct spi_context *ctx, size_t chunk,
			       uint32_t start, uint32_t timeout, uint8_t overrun_char)
{
	size_t written = 0U;

	suniv_wr(base, SPI_MBC, chunk);
	suniv_wr(base, SPI_MTC, chunk);
	suniv_wr(base, SPI_BCC, chunk);

	while (written < chunk) {
		suniv_spi_write_tx(base, ctx, &written, overrun_char);
	}

	suniv_wr(base, SPI_TCR, suniv_rd(base, SPI_TCR) | TCR_XCH);

	while ((suniv_rd(base, SPI_TCR) & TCR_XCH) != 0U) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			return -ETIMEDOUT;
		}
	}

	while (FSR_RF_CNT(suniv_rd(base, SPI_FSR)) < chunk) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			return -ETIMEDOUT;
		}
	}

	for (size_t i = 0U; i < chunk; i++) {
		uint8_t value = sys_read8(base + SPI_RXD);

		if (spi_context_rx_on(ctx)) {
			if (spi_context_rx_buf_on(ctx)) {
				*ctx->rx_buf = value;
			}
			spi_context_update_rx(ctx, 1, 1);
		}
	}

	if ((suniv_rd(base, SPI_ISR) & ISR_ERR_MASK) != 0U) {
		printk("spi_suniv: isr=0x%08x fsr=0x%08x\n", suniv_rd(base, SPI_ISR),
		       suniv_rd(base, SPI_FSR));
		return -EIO;
	}

	return 0;
}

/*
 * TX-only transfers use DHB so the controller discards the RX stream. There
 * is therefore no RX FIFO count to wait for or drain, unlike the full-duplex
 * PIO path above.
 */
#ifdef CONFIG_SPI_SUNIV_DMA
static int suniv_spi_pio_tx_chunk(uintptr_t base, struct spi_context *ctx, size_t chunk,
				  uint32_t start, uint32_t timeout, uint8_t overrun_char)
{
	size_t written = 0U;

	suniv_wr(base, SPI_MBC, chunk);
	suniv_wr(base, SPI_MTC, chunk);
	suniv_wr(base, SPI_BCC, chunk);

	while (written < chunk) {
		suniv_spi_write_tx(base, ctx, &written, overrun_char);
	}

	suniv_wr(base, SPI_TCR, suniv_rd(base, SPI_TCR) | TCR_XCH);

	while ((suniv_rd(base, SPI_TCR) & TCR_XCH) != 0U) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			return -ETIMEDOUT;
		}
	}

	if ((suniv_rd(base, SPI_ISR) & ISR_ERR_MASK) != 0U) {
		printk("spi_suniv: tx isr=0x%08x fsr=0x%08x\n", suniv_rd(base, SPI_ISR),
		       suniv_rd(base, SPI_FSR));
		return -EIO;
	}

	return 0;
}
#endif

#ifdef CONFIG_SPI_SUNIV_DMA
static void suniv_spi_dma_rx_cb(const struct device *dma, void *user_data, uint32_t channel,
				int status)
{
	struct spi_suniv_data *data = user_data;

	ARG_UNUSED(dma);
	ARG_UNUSED(channel);
	data->dma_rx_status = status;
	k_sem_give(&data->dma_rx_done);
}

static void suniv_spi_dma_tx_cb(const struct device *dma, void *user_data, uint32_t channel,
				int status)
{
	struct spi_suniv_data *data = user_data;

	ARG_UNUSED(dma);
	ARG_UNUSED(channel);
	data->dma_tx_status = status;
	k_sem_give(&data->dma_tx_done);
}

static size_t suniv_spi_dma_cache_len(const struct dma_block_config *blocks, uint32_t count)
{
	return ROUND_UP((size_t)(count - 1U) * SPI_DMA_SLOT_SIZE +
				blocks[count - 1U].block_size,
			32U);
}

/*
 * Build the DMA block list for one batch. Each bounce slot is one block; the
 * list is handed to the generic suniv DMA driver, which walks it in its
 * completion interrupt. The controller has no LLI, so this software list is
 * the equivalent of the Linux sun4i-dma contract/promise chain.
 */
static uint32_t suniv_spi_dma_build_blocks(uintptr_t base, struct dma_block_config *rx_blocks,
					   struct dma_block_config *tx_blocks,
					   const struct spi_suniv_config *cfg, size_t dma_len)
{
	size_t offset = 0U;
	uint32_t count = 0U;

	while (offset < dma_len) {
		size_t part = MIN(dma_len - offset, SPI_DMA_BLOCK_MAX);

		if (count >= SPI_DMA_SLOTS) {
			return 0U;
		}

		if (rx_blocks != NULL) {
			rx_blocks[count].source_address = (uint32_t)(base + SPI_RXD);
			rx_blocks[count].dest_address =
				(uint32_t)(uintptr_t)cfg->dma_bounce[count];
			rx_blocks[count].block_size = part;
			rx_blocks[count].source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
			rx_blocks[count].dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
			if (count != 0U) {
				rx_blocks[count - 1U].next_block = &rx_blocks[count];
			}
		}

		if (tx_blocks != NULL) {
			tx_blocks[count].source_address =
				(uint32_t)(uintptr_t)cfg->dma_tx_bounce[count];
			tx_blocks[count].dest_address = (uint32_t)(base + SPI_TXD);
			tx_blocks[count].block_size = part;
			tx_blocks[count].source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
			tx_blocks[count].dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
			if (count != 0U) {
				tx_blocks[count - 1U].next_block = &tx_blocks[count];
			}
		}

		offset += part;
		count++;
	}

	return count;
}

/*
 * Drain one RX DMA batch. dma_len is a multiple of the RX FIFO trigger level;
 * the sub-trigger tail is handled by the caller's PIO path after this batch.
 * The TX prefix is preloaded into the FIFO and MTC/BCC.STC tell the controller
 * how many real bytes to take from it; the rest of the burst is dummy clocks.
 */
static int suniv_spi_dma_rx_batch(const struct device *dev, struct spi_context *ctx,
				  size_t dma_len, uint32_t start, uint32_t timeout)
{
	const struct spi_suniv_config *cfg = dev->config;
	struct spi_suniv_data *data = dev->data;
	uintptr_t base = cfg->base;
	size_t tx_now = MIN(dma_len, spi_context_total_tx_len(ctx));
	size_t written = 0U;
	struct dma_block_config blocks[SPI_DMA_SLOTS] = {0};
	struct dma_config dcfg = {0};
	uint32_t count;
	int ret;

	if (!data->dma_ready || dma_len == 0U) {
		return -ENOTSUP;
	}

	count = suniv_spi_dma_build_blocks(base, blocks, NULL, cfg, dma_len);
	if (count == 0U) {
		return -EINVAL;
	}

#ifdef CONFIG_SPI_SUNIV_DMA_TRACE
	static bool dma_traced;

	if (!dma_traced) {
		printk("spi_suniv: RX DMA active (%u block(s))\n", count);
		dma_traced = true;
	}
#endif

#if defined(CONFIG_CACHE_MANAGEMENT)
	sys_cache_data_flush_and_invd_range(cfg->dma_bounce,
					    suniv_spi_dma_cache_len(blocks, count));
#endif

	dcfg.dma_slot = cfg->dma_slot;
	dcfg.channel_direction = PERIPHERAL_TO_MEMORY;
	dcfg.complete_callback_en = 0U;
	dcfg.source_data_size = 1U;
	dcfg.dest_data_size = 1U;
	dcfg.source_burst_length = 1U;
	dcfg.dest_burst_length = 1U;
	dcfg.block_count = count;
	dcfg.head_block = blocks;
	dcfg.dma_callback = suniv_spi_dma_rx_cb;
	dcfg.user_data = data;

	k_sem_reset(&data->dma_rx_done);
	data->dma_rx_status = 0;
	ret = dma_config(cfg->dma_dev, cfg->dma_channel, &dcfg);
	if (ret != 0) {
		goto err;
	}
	ret = dma_start(cfg->dma_dev, cfg->dma_channel);
	if (ret != 0) {
		goto err;
	}

	suniv_wr(base, SPI_MBC, dma_len);
	suniv_wr(base, SPI_MTC, tx_now);
	suniv_wr(base, SPI_BCC, tx_now);

	while (written < tx_now) {
		suniv_spi_write_tx(base, ctx, &written, cfg->overrun_char);
	}

	suniv_wr(base, SPI_FCR, FCR_RF_DRQ_EN | FCR_RX_TRIG(SPI_DMA_RX_TRIG));
	suniv_wr(base, SPI_TCR, suniv_rd(base, SPI_TCR) | TCR_XCH);

	while ((suniv_rd(base, SPI_TCR) & TCR_XCH) != 0U) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			ret = -ETIMEDOUT;
			goto stop_dma;
		}
	}

	ret = k_sem_take(&data->dma_rx_done, K_MSEC(SPI_TIMEOUT_US / 1000U));
	if (ret != 0) {
		ret = -ETIMEDOUT;
		goto stop_dma;
	}
	if (data->dma_rx_status < 0) {
		ret = -EIO;
		goto stop_dma;
	}

	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~FCR_RF_DRQ_EN);
#if defined(CONFIG_CACHE_MANAGEMENT)
	sys_cache_data_invd_range(cfg->dma_bounce, suniv_spi_dma_cache_len(blocks, count));
#endif

	/*
	 * The RX stream may start with a NULL "dummy" buffer (spi_nor uses a
	 * {buf=NULL,len=cmd_len} prefix). Consume it segment by segment, as
	 * the PIO path does, instead of memcpy()ing straight into rx_buf.
	 */
	for (uint32_t i = 0U; i < count; i++) {
		suniv_spi_rx_consume(ctx, cfg->dma_bounce[i], blocks[i].block_size);
	}

	ret = 0;
	if ((suniv_rd(base, SPI_ISR) & ISR_ERR_MASK) != 0U) {
		printk("spi_suniv: dma isr=0x%08x fsr=0x%08x\n", suniv_rd(base, SPI_ISR),
		       suniv_rd(base, SPI_FSR));
		ret = -EIO;
	}
	suniv_wr(base, SPI_ISR, 0xffffffffU);

	return ret;

stop_dma:
	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~FCR_RF_DRQ_EN);
	(void)dma_stop(cfg->dma_dev, cfg->dma_channel);
	suniv_wr(base, SPI_ISR, 0xffffffffU);
	return ret;

err:
	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~FCR_RF_DRQ_EN);
	return ret;
}

/*
 * Feed one TX-only DMA batch from memory to the SPI TX FIFO. dma_len is a
 * multiple of the RX trigger so every submitted block is at least 32 bytes;
 * the caller sends the smaller tail through the PIO path. The 8-bit/1-beat
 * variant is unnecessary here because the TX side is the only producer and
 * the bounce slot is always 32-bit aligned.
 */
static int suniv_spi_tx_dma_batch(const struct device *dev, struct spi_context *ctx,
				  size_t dma_len, uint32_t start, uint32_t timeout)
{
	const struct spi_suniv_config *cfg = dev->config;
	struct spi_suniv_data *data = dev->data;
	uintptr_t base = cfg->base;
	struct dma_block_config blocks[SPI_DMA_SLOTS] = {0};
	struct dma_config dcfg = {0};
	uint32_t count;
	int ret;

	if (!data->dma_tx_ready || dma_len == 0U) {
		return -ENOTSUP;
	}

	count = suniv_spi_dma_build_blocks(base, NULL, blocks, cfg, dma_len);
	if (count == 0U) {
		return -EINVAL;
	}

	for (uint32_t i = 0U; i < count; i++) {
		suniv_spi_tx_take(ctx, cfg->dma_tx_bounce[i], blocks[i].block_size,
				  cfg->overrun_char);
	}

#ifdef CONFIG_SPI_SUNIV_DMA_TRACE
	static bool tx_dma_traced;

	if (!tx_dma_traced) {
		printk("spi_suniv: TX DMA active (%u block(s))\n", count);
		tx_dma_traced = true;
	}
#endif

#if defined(CONFIG_CACHE_MANAGEMENT)
	sys_cache_data_flush_and_invd_range(cfg->dma_tx_bounce,
					    suniv_spi_dma_cache_len(blocks, count));
#endif

	dcfg.dma_slot = cfg->dma_slot;
	dcfg.channel_direction = MEMORY_TO_PERIPHERAL;
	dcfg.complete_callback_en = 0U;
	dcfg.source_data_size = 4U;
	dcfg.dest_data_size = 4U;
	dcfg.source_burst_length = 16U;
	dcfg.dest_burst_length = 16U;
	dcfg.block_count = count;
	dcfg.head_block = blocks;
	dcfg.dma_callback = suniv_spi_dma_tx_cb;
	dcfg.user_data = data;

	k_sem_reset(&data->dma_tx_done);
	data->dma_tx_status = 0;
	ret = dma_config(cfg->dma_tx_dev, cfg->dma_tx_channel, &dcfg);
	if (ret != 0) {
		goto err;
	}
	ret = dma_start(cfg->dma_tx_dev, cfg->dma_tx_channel);
	if (ret != 0) {
		goto err;
	}

	suniv_wr(base, SPI_MBC, dma_len);
	suniv_wr(base, SPI_MTC, dma_len);
	suniv_wr(base, SPI_BCC, dma_len);
	suniv_wr(base, SPI_FCR, FCR_TF_DRQ_EN | FCR_TX_TRIG(SPI_DMA_TX_TRIG));
	suniv_wr(base, SPI_TCR, suniv_rd(base, SPI_TCR) | TCR_XCH);

	while ((suniv_rd(base, SPI_TCR) & TCR_XCH) != 0U) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			ret = -ETIMEDOUT;
			goto stop_dma;
		}
	}

	ret = k_sem_take(&data->dma_tx_done, K_MSEC(SPI_TIMEOUT_US / 1000U));
	if (ret != 0) {
		ret = -ETIMEDOUT;
		goto stop_dma;
	}
	if (data->dma_tx_status < 0) {
		ret = -EIO;
		goto stop_dma;
	}

	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~FCR_TF_DRQ_EN);

	if ((suniv_rd(base, SPI_ISR) & ISR_ERR_MASK) != 0U) {
		printk("spi_suniv: tx dma isr=0x%08x fsr=0x%08x\n", suniv_rd(base, SPI_ISR),
		       suniv_rd(base, SPI_FSR));
		return -EIO;
	}

	return 0;

stop_dma:
	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~FCR_TF_DRQ_EN);
	(void)dma_stop(cfg->dma_tx_dev, cfg->dma_tx_channel);
	suniv_wr(base, SPI_ISR, 0xffffffffU);
	return ret;

err:
	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~FCR_TF_DRQ_EN);
	return ret;
}

/*
 * Simultaneous RX and TX DMA for one full-duplex batch. dma_len is a multiple
 * of the RX trigger; the caller sends the remaining tail through the PIO path.
 * Both directions use 8-bit/1-beat DMA so their block lists have identical
 * sizes and no TX padding is required.
 */
static int suniv_spi_duplex_dma_batch(const struct device *dev, struct spi_context *ctx,
				      size_t dma_len, uint32_t start, uint32_t timeout)
{
	const struct spi_suniv_config *cfg = dev->config;
	struct spi_suniv_data *data = dev->data;
	uintptr_t base = cfg->base;
	struct dma_block_config rx_blocks[SPI_DMA_SLOTS] = {0};
	struct dma_block_config tx_blocks[SPI_DMA_SLOTS] = {0};
	struct dma_config rx_dcfg = {0};
	struct dma_config tx_dcfg = {0};
	uint32_t count;
	int ret;

	if (!data->dma_ready || !data->dma_tx_ready || dma_len == 0U) {
		return -ENOTSUP;
	}

	count = suniv_spi_dma_build_blocks(base, rx_blocks, tx_blocks, cfg, dma_len);
	if (count == 0U) {
		return -EINVAL;
	}

	for (uint32_t i = 0U; i < count; i++) {
		suniv_spi_tx_take(ctx, cfg->dma_tx_bounce[i], tx_blocks[i].block_size,
				  cfg->overrun_char);
	}

#ifdef CONFIG_SPI_SUNIV_DMA_TRACE
	static bool duplex_traced;

	if (!duplex_traced) {
		printk("spi_suniv: full-duplex DMA active (%u block(s))\n", count);
		duplex_traced = true;
	}
#endif

#if defined(CONFIG_CACHE_MANAGEMENT)
	sys_cache_data_flush_and_invd_range(cfg->dma_tx_bounce,
					    suniv_spi_dma_cache_len(tx_blocks, count));
	sys_cache_data_flush_and_invd_range(cfg->dma_bounce,
					    suniv_spi_dma_cache_len(rx_blocks, count));
#endif

	rx_dcfg.dma_slot = cfg->dma_slot;
	rx_dcfg.channel_direction = PERIPHERAL_TO_MEMORY;
	rx_dcfg.complete_callback_en = 0U;
	rx_dcfg.source_data_size = 1U;
	rx_dcfg.dest_data_size = 1U;
	rx_dcfg.source_burst_length = 1U;
	rx_dcfg.dest_burst_length = 1U;
	rx_dcfg.block_count = count;
	rx_dcfg.head_block = rx_blocks;
	rx_dcfg.dma_callback = suniv_spi_dma_rx_cb;
	rx_dcfg.user_data = data;

	tx_dcfg.dma_slot = cfg->dma_slot;
	tx_dcfg.channel_direction = MEMORY_TO_PERIPHERAL;
	tx_dcfg.complete_callback_en = 0U;
	tx_dcfg.source_data_size = 1U;
	tx_dcfg.dest_data_size = 1U;
	tx_dcfg.source_burst_length = 1U;
	tx_dcfg.dest_burst_length = 1U;
	tx_dcfg.block_count = count;
	tx_dcfg.head_block = tx_blocks;
	tx_dcfg.dma_callback = suniv_spi_dma_tx_cb;
	tx_dcfg.user_data = data;

	k_sem_reset(&data->dma_rx_done);
	k_sem_reset(&data->dma_tx_done);
	data->dma_rx_status = 0;
	data->dma_tx_status = 0;

	ret = dma_config(cfg->dma_dev, cfg->dma_channel, &rx_dcfg);
	if (ret != 0) {
		goto err;
	}
	ret = dma_config(cfg->dma_tx_dev, cfg->dma_tx_channel, &tx_dcfg);
	if (ret != 0) {
		goto err;
	}
	ret = dma_start(cfg->dma_dev, cfg->dma_channel);
	if (ret != 0) {
		goto err;
	}
	ret = dma_start(cfg->dma_tx_dev, cfg->dma_tx_channel);
	if (ret != 0) {
		(void)dma_stop(cfg->dma_dev, cfg->dma_channel);
		goto err;
	}

	suniv_wr(base, SPI_MBC, dma_len);
	suniv_wr(base, SPI_MTC, dma_len);
	suniv_wr(base, SPI_BCC, dma_len);
	suniv_wr(base, SPI_FCR,
		 FCR_RF_DRQ_EN | FCR_RX_TRIG(SPI_DMA_RX_TRIG) | FCR_TF_DRQ_EN |
			 FCR_TX_TRIG(SPI_DMA_TX_TRIG));
	suniv_wr(base, SPI_TCR, suniv_rd(base, SPI_TCR) | TCR_XCH);

	while ((suniv_rd(base, SPI_TCR) & TCR_XCH) != 0U) {
		if ((uint32_t)(k_cycle_get_32() - start) > timeout) {
			ret = -ETIMEDOUT;
			goto stop_dma;
		}
	}

	ret = k_sem_take(&data->dma_rx_done, K_MSEC(SPI_TIMEOUT_US / 1000U));
	if (ret != 0) {
		ret = -ETIMEDOUT;
		goto stop_dma;
	}
	ret = k_sem_take(&data->dma_tx_done, K_MSEC(SPI_TIMEOUT_US / 1000U));
	if (ret != 0) {
		ret = -ETIMEDOUT;
		goto stop_dma;
	}
	if (data->dma_rx_status < 0 || data->dma_tx_status < 0) {
		ret = -EIO;
		goto stop_dma;
	}

	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~(FCR_RF_DRQ_EN | FCR_TF_DRQ_EN));
#if defined(CONFIG_CACHE_MANAGEMENT)
	sys_cache_data_invd_range(cfg->dma_bounce, suniv_spi_dma_cache_len(rx_blocks, count));
#endif

	for (uint32_t i = 0U; i < count; i++) {
		suniv_spi_rx_consume(ctx, cfg->dma_bounce[i], rx_blocks[i].block_size);
	}

	ret = 0;
	if ((suniv_rd(base, SPI_ISR) & ISR_ERR_MASK) != 0U) {
		printk("spi_suniv: duplex dma isr=0x%08x fsr=0x%08x\n", suniv_rd(base, SPI_ISR),
		       suniv_rd(base, SPI_FSR));
		ret = -EIO;
	}
	suniv_wr(base, SPI_ISR, 0xffffffffU);

	return ret;

stop_dma:
	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~(FCR_RF_DRQ_EN | FCR_TF_DRQ_EN));
	(void)dma_stop(cfg->dma_dev, cfg->dma_channel);
	(void)dma_stop(cfg->dma_tx_dev, cfg->dma_tx_channel);
	suniv_wr(base, SPI_ISR, 0xffffffffU);
	return ret;

err:
	suniv_wr(base, SPI_FCR, suniv_rd(base, SPI_FCR) & ~(FCR_RF_DRQ_EN | FCR_TF_DRQ_EN));
	return ret;
}
#endif /* CONFIG_SPI_SUNIV_DMA */

static int spi_suniv_transceive(const struct device *dev, const struct spi_config *config,
				const struct spi_buf_set *tx_bufs,
				const struct spi_buf_set *rx_bufs)
{
	const struct spi_suniv_config *cfg = dev->config;
	struct spi_suniv_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uintptr_t base = cfg->base;
	size_t tx_total;
	size_t rx_total;
	size_t clocks;
	size_t done = 0U;
	uint32_t start;
	uint32_t timeout;
	bool gpio_cs;
	bool active_high;
#ifdef CONFIG_SPI_SUNIV_DMA
	bool dma_eligible;
	bool tx_dma_eligible;
	bool duplex_dma;
	bool tx_only;
#endif
	int ret = 0;

	if (SPI_OP_MODE_GET(config->operation) != SPI_OP_MODE_CONTROLLER ||
	    (config->operation & SPI_MODE_LOOP) != 0U ||
	    (config->operation & SPI_HOLD_ON_CS) != 0U ||
	    (config->operation & (SPI_HALF_DUPLEX | SPI_FRAME_FORMAT_TI)) != 0U ||
	    (config->operation & (SPI_LINES_DUAL | SPI_LINES_QUAD | SPI_LINES_OCTAL)) != 0U) {
		return -ENOTSUP;
	}
	if (SPI_WORD_SIZE_GET(config->operation) != 8U) {
		return -ENOTSUP;
	}

	gpio_cs = spi_cs_is_gpio(config);
	active_high = (config->operation & SPI_CS_ACTIVE_HIGH) != 0U;

	spi_context_lock(ctx, false, NULL, NULL, config);
	ctx->config = config;

	ret = suniv_spi_configure(dev, config);
	if (ret != 0) {
		spi_context_release(ctx, ret);
		return ret;
	}

	spi_context_buffers_setup(ctx, tx_bufs, rx_bufs, 1);
	tx_total = spi_context_total_tx_len(ctx);
	rx_total = spi_context_total_rx_len(ctx);
	clocks = MAX(tx_total, rx_total);

	if (clocks == 0U) {
		spi_context_release(ctx, 0);
		return 0;
	}
	if (clocks > 0xffffffU) {
		spi_context_release(ctx, -EINVAL);
		return -EINVAL;
	}

	/* Pause TX only while an RX stream can fill the RX FIFO. */
	suniv_spi_set_tp(base, spi_context_rx_on(ctx));

	LOG_DBG("tx=%zu rx=%zu clocks=%zu freq=%u op=0x%08x", tx_total, rx_total, clocks,
		config->frequency, config->operation);

#ifdef CONFIG_SPI_SUNIV_DMA
	/*
	 * RX DMA preloads the real TX bytes into the 64-byte FIFO before XCH.
	 * Only offload transfers whose whole TX prefix fits there; equal-length
	 * large full-duplex transfers use the combined RX+TX DMA path below.
	 */
	dma_eligible = data->dma_ready && spi_context_rx_on(ctx) &&
		       rx_total >= CONFIG_SPI_SUNIV_DMA_MIN_LEN && tx_total <= SPI_FIFO_DEPTH &&
		       tx_total <= rx_total;

	/*
	 * TX-only transfers can use DHB to discard the RX stream and DMA the
	 * whole TX side from memory.
	 */
	tx_only = !spi_context_rx_on(ctx);
	tx_dma_eligible = data->dma_tx_ready && tx_only && tx_total >= CONFIG_SPI_SUNIV_DMA_MIN_LEN;
	if (tx_only) {
		suniv_spi_set_dhb(base, true);
	}

	/* Equal-length full duplex larger than the FIFO uses both DMA channels. */
	duplex_dma = data->dma_ready && data->dma_tx_ready && rx_total == tx_total &&
		     tx_total > SPI_FIFO_DEPTH;

#ifdef CONFIG_SPI_SUNIV_DMA_TRACE
	if (rx_total >= CONFIG_SPI_SUNIV_DMA_MIN_LEN) {
		static bool xfer_traced;

		if (!xfer_traced) {
			printk("spi_suniv: xfer tx=%zu rx=%zu ready=%d/%d eligible=%d/%d/%d\n",
			       tx_total, rx_total, data->dma_ready, data->dma_tx_ready,
			       dma_eligible, tx_dma_eligible, duplex_dma);
			xfer_traced = true;
		}
	}
#endif
#endif

	if (gpio_cs) {
		spi_context_cs_control(ctx, true);
	} else {
		suniv_spi_cs(base, true, active_high);
	}

	timeout = suniv_spi_timeout_cycles();

	while (done < clocks) {
		size_t chunk = MIN(clocks - done, SPI_FIFO_DEPTH);
		bool use_duplex_dma = false;
		bool use_rx_dma = false;
		bool use_tx_dma = false;

		/* Bound each batch, not the whole (possibly multi-second) transfer. */
		start = k_cycle_get_32();

#ifdef CONFIG_SPI_SUNIV_DMA
		if (duplex_dma) {
			size_t dma_len = ROUND_DOWN(MIN(clocks - done, SPI_DMA_BATCH_MAX),
						     SPI_DMA_RX_TRIG);

			if (dma_len >= SPI_DMA_RX_TRIG) {
				chunk = dma_len;
				use_duplex_dma = true;
			}
		} else if (tx_only && tx_dma_eligible) {
			size_t dma_len = ROUND_DOWN(MIN(clocks - done, SPI_DMA_BATCH_MAX),
						     SPI_DMA_RX_TRIG);

			if (dma_len >= CONFIG_SPI_SUNIV_DMA_MIN_LEN) {
				chunk = dma_len;
				use_tx_dma = true;
			}
		} else if (dma_eligible) {
			size_t rem = MIN(clocks - done, spi_context_total_rx_len(ctx));
			size_t dma_len = ROUND_DOWN(MIN(rem, SPI_DMA_BATCH_MAX),
						     SPI_DMA_RX_TRIG);

			if (dma_len >= CONFIG_SPI_SUNIV_DMA_MIN_LEN) {
				chunk = dma_len;
				use_rx_dma = true;
			}
		}
#endif

		if (use_duplex_dma) {
#ifdef CONFIG_SPI_SUNIV_DMA
			ret = suniv_spi_duplex_dma_batch(dev, ctx, chunk, start, timeout);
#else
			ret = -ENOTSUP;
#endif
		} else if (use_tx_dma) {
#ifdef CONFIG_SPI_SUNIV_DMA
			ret = suniv_spi_tx_dma_batch(dev, ctx, chunk, start, timeout);
#else
			ret = -ENOTSUP;
#endif
		} else if (use_rx_dma) {
#ifdef CONFIG_SPI_SUNIV_DMA
			ret = suniv_spi_dma_rx_batch(dev, ctx, chunk, start, timeout);
#else
			ret = -ENOTSUP;
#endif
		} else {
			chunk = MIN(clocks - done, SPI_FIFO_DEPTH);
#ifdef CONFIG_SPI_SUNIV_DMA
			if (tx_only) {
				ret = suniv_spi_pio_tx_chunk(base, ctx, chunk, start, timeout,
							     cfg->overrun_char);
			} else {
				ret = suniv_spi_pio_chunk(base, ctx, chunk, start, timeout,
							  cfg->overrun_char);
			}
#else
			ret = suniv_spi_pio_chunk(base, ctx, chunk, start, timeout,
						  cfg->overrun_char);
#endif
		}

		if (ret != 0) {
			goto out;
		}
		done += chunk;
	}

out:
	/*
	 * TCR fields cannot be written while XCH is set. If a transfer timed
	 * out mid-burst, reset the controller before releasing CS.
	 */
	if ((suniv_rd(base, SPI_TCR) & TCR_XCH) != 0U) {
		(void)suniv_spi_reset(base);
	}

#ifdef CONFIG_SPI_SUNIV_DMA
	if (tx_only) {
		suniv_spi_set_dhb(base, false);
	}
#endif

	if (gpio_cs) {
		spi_context_cs_control(ctx, false);
	} else {
		suniv_spi_cs(base, false, active_high);
	}
	suniv_wr(base, SPI_ISR, 0xffffffffU);

	spi_context_complete(ctx, dev, ret);
	ret = spi_context_wait_for_completion(ctx);
	spi_context_release(ctx, ret);

	if (ret != 0) {
		printk("spi_suniv: transfer failed %d\n", ret);
		LOG_ERR("transfer failed: %d", ret);
	}

	return ret;
}

static int spi_suniv_release(const struct device *dev, const struct spi_config *config)
{
	struct spi_suniv_data *data = dev->data;

	ARG_UNUSED(config);
	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(spi, spi_suniv_api) = {
	.transceive = spi_suniv_transceive,
	.release = spi_suniv_release,
};

static int spi_suniv_init(const struct device *dev)
{
	const struct spi_suniv_config *cfg = dev->config;
	struct spi_suniv_data *data = dev->data;
	int ret;

	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret != 0) {
		return ret;
	}

	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret != 0 && ret != -EALREADY) {
		return ret;
	}

	ret = clock_control_get_rate(cfg->clock_dev, cfg->clock_subsys, &data->input_hz);
	if (ret != 0) {
		return ret;
	}

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}

#ifdef CONFIG_SPI_SUNIV_DMA
	k_sem_init(&data->dma_rx_done, 0, 1);
	k_sem_init(&data->dma_tx_done, 0, 1);
	data->dma_rx_status = 0;
	data->dma_tx_status = 0;
	data->dma_ready = cfg->dma_dev != NULL && device_is_ready(cfg->dma_dev);
	data->dma_tx_ready = cfg->dma_tx_dev != NULL && device_is_ready(cfg->dma_tx_dev);
#ifdef CONFIG_SPI_SUNIV_DMA_TRACE
	printk("spi_suniv: dma_ready rx=%d tx=%d rxch=%u txch=%u slot=%u\n", data->dma_ready,
	       data->dma_tx_ready, cfg->dma_channel, cfg->dma_tx_channel, cfg->dma_slot);
#endif
#endif

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

#ifdef CONFIG_SPI_SUNIV_DMA
#define SPI_SUNIV_DMA_SLOT_CFG(n)                                                                  \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, dma_slot),					\
		(.dma_slot = DT_INST_PROP(n, dma_slot),), ())

#define SPI_SUNIV_DMA_RX_CFG(n)                                                                    \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(n, rx),					\
		(COND_CODE_1(DT_INST_NODE_HAS_PROP(n, dma_slot),			\
			(.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, rx)), \
			 .dma_channel = DT_INST_DMAS_CELL_BY_NAME(n, rx, channel),), ())), ())

#define SPI_SUNIV_DMA_TX_CFG(n)                                                                    \
	COND_CODE_1(DT_INST_DMAS_HAS_NAME(n, tx),					\
		(COND_CODE_1(DT_INST_NODE_HAS_PROP(n, dma_slot),			\
			(.dma_tx_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, tx)), \
			 .dma_tx_channel = DT_INST_DMAS_CELL_BY_NAME(n, tx, channel),), ())), ())

#define SPI_SUNIV_DMA_CFG(n)                                                                       \
	SPI_SUNIV_DMA_SLOT_CFG(n) SPI_SUNIV_DMA_RX_CFG(n) SPI_SUNIV_DMA_TX_CFG(n)

/*
 * Keep the bounce slots uninitialized so they live in .bss instead of being
 * emitted as 32 KiB of zeros in the loadable image.
 */
#define SPI_SUNIV_DMA_BUFFERS(n)                                                                   \
	static __aligned(32) uint8_t                                                               \
		spi_suniv_dma_bounce_##n[SPI_DMA_SLOTS][SPI_DMA_SLOT_SIZE];                        \
	static __aligned(32) uint8_t                                                               \
		spi_suniv_dma_tx_bounce_##n[SPI_DMA_SLOTS][SPI_DMA_SLOT_SIZE];

#define SPI_SUNIV_DMA_BUFFER_CFG(n)                                                                \
	.dma_bounce = spi_suniv_dma_bounce_##n,                                                    \
	.dma_tx_bounce = spi_suniv_dma_tx_bounce_##n,
#else
#define SPI_SUNIV_DMA_CFG(n)
#define SPI_SUNIV_DMA_BUFFERS(n)
#define SPI_SUNIV_DMA_BUFFER_CFG(n)
#endif

#define SPI_SUNIV_INIT(n)                                                                          \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	SPI_SUNIV_DMA_BUFFERS(n)                                                                   \
	static const struct spi_suniv_config spi_suniv_config_##n = {                              \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_PHA(n, clocks, clkid),             \
		.reset = RESET_DT_SPEC_INST_GET(n),                                                \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.overrun_char = (uint8_t)DT_INST_PROP_OR(n, overrun_character, 0xFF),              \
		SPI_SUNIV_DMA_CFG(n) SPI_SUNIV_DMA_BUFFER_CFG(n)};                                 \
	static struct spi_suniv_data spi_suniv_data_##n = {                                        \
		SPI_CONTEXT_INIT_LOCK(spi_suniv_data_##n, ctx),                                    \
		SPI_CONTEXT_INIT_SYNC(spi_suniv_data_##n, ctx),                                    \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)};                             \
	DEVICE_DT_INST_DEFINE(n, spi_suniv_init, NULL, &spi_suniv_data_##n, &spi_suniv_config_##n, \
			      POST_KERNEL, CONFIG_SPI_INIT_PRIORITY, &spi_suniv_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_SUNIV_INIT)
