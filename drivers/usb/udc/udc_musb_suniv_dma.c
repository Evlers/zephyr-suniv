/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv MUSB device bulk DMA. VEND0 selects one FIFO for the entire core.
 * The UDC mutex serializes handoff to EP0, other endpoints and teardown.
 */

#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>

#include "udc_musb_suniv.h"

/* ARM926 DMA must not share a cache line with data owned by the CPU. */
#ifdef CONFIG_DCACHE
#define DMA_ALIGNMENT     CONFIG_DCACHE_LINE_SIZE
#else
#define DMA_ALIGNMENT     sizeof(uint32_t)
#endif

#define VEND0_DMA         BIT(0)
#define VEND0_TX(idx)     (((idx) - 1U) << 2)
#define VEND0_RX(idx)     (VEND0_TX(idx) | BIT(1))
#define TX_AUTOSET        BIT(7)
#define TX_DMA_EN         BIT(4)
#define TX_DMA_MODE       BIT(2)
#define RX_DMA_EN         BIT(5)

static bool dma_eligible(const struct udc_musb_config *cfg, const struct udc_ep_config *ep,
			 uint8_t *data, size_t len)
{
	return (ep->attributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_BULK &&
	       udc_mps_ep_size(ep) == MUSB_HS_BULK_MPS && IS_ALIGNED(data, DMA_ALIGNMENT) &&
	       len <= cfg->sdram_size && (uintptr_t)data - cfg->sdram_start <= cfg->sdram_size - len &&
	       device_is_ready(cfg->dma);
}

static void tx_complete(const struct device *dev, void *arg, uint32_t channel, int status)
{
	struct udc_musb_data *priv = arg;

	/* No indexed register or buffer access in interrupt context. */
	atomic_set(&priv->dma_result, status);
	musb_notify(priv, MUSB_EVENT_DMA);
}

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA_OUT
static void rx_complete(const struct device *dev, void *arg, uint32_t channel, int status)
{
	struct udc_musb_data *priv = arg;

	atomic_set(&priv->dma_result, status);
	k_sem_give(&priv->rx_done);
}
#endif

static int configure(const struct udc_musb_config *cfg, struct udc_musb_data *priv,
		     uint8_t idx, uint8_t *data, size_t len, bool in)
{
	uintptr_t addr = (uintptr_t)data;
	uintptr_t fifo = cfg->base + MUSB_FIFO(idx);
	struct dma_block_config block = {
		.source_address = in ? addr : fifo,
		.dest_address = in ? fifo : addr,
		.source_addr_adj = in ? DMA_ADDR_ADJ_INCREMENT : DMA_ADDR_ADJ_NO_CHANGE,
		.dest_addr_adj = in ? DMA_ADDR_ADJ_NO_CHANGE : DMA_ADDR_ADJ_INCREMENT,
		.block_size = len,
	};
	struct dma_config conf = {
		.dma_slot = cfg->dma_slot,
		.channel_direction = in ? MEMORY_TO_PERIPHERAL : PERIPHERAL_TO_MEMORY,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.source_burst_length = 16,
		.dest_burst_length = 16,
		.block_count = 1,
		.head_block = &block,
		.dma_callback = tx_complete,
		.user_data = priv,
	};

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA_OUT
	if (!in) {
		conf.dma_callback = rx_complete;
	}
#endif
	return dma_config(cfg->dma, cfg->dma_channel, &conf);
}

static void tx_release(const struct udc_musb_config *cfg, struct udc_musb_data *priv)
{
	mem_addr_t base = cfg->base;

	/* DMAREQEN must be cleared before DMAREQMODE. */
	sys_write8(priv->tx_saved | TX_DMA_MODE, base + MUSB_TXCSRH);
	sys_write8(priv->tx_saved, base + MUSB_TXCSRH);
	sys_write8(0U, base + MUSB_VEND0);
	sys_write16(sys_read16(base + MUSB_TXIE) | BIT(priv->tx_dma), base + MUSB_TXIE);
	/* Drop a completion that raced with takeover by another endpoint. */
	atomic_and(&priv->pending, ~MUSB_EVENT_DMA);
	priv->tx_dma = 0U;
}

bool musb_dma_tx(const struct device *dev, struct udc_ep_config *ep, struct net_buf *buf)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t idx = USB_EP_GET_IDX(ep->addr);
	size_t len = ROUND_DOWN(buf->len, MUSB_HS_BULK_MPS);
	mem_addr_t base = cfg->base;

	if (priv->tx_dma || len < 2U * MUSB_HS_BULK_MPS ||
	    !dma_eligible(cfg, ep, buf->data, len) ||
	    configure(cfg, priv, idx, buf->data, len, true) < 0 ||
	    (IS_ENABLED(CONFIG_DCACHE) && sys_cache_data_flush_range(buf->data, len) < 0)) {
		return false;
	}

	/* A single completion wakes the worker for the whole aligned prefix.
	 * The FIFO must still drain before the request or ZLP can complete.
	 */
	atomic_clear(&priv->dma_result);
	priv->tx_dma = idx;
	priv->tx_len = len;
	priv->tx_saved = sys_read8(base + MUSB_TXCSRH);
	sys_write16(sys_read16(base + MUSB_TXIE) & ~BIT(idx), base + MUSB_TXIE);
	sys_write8(VEND0_DMA | VEND0_TX(idx), base + MUSB_VEND0);
	sys_write8(priv->tx_saved | TX_AUTOSET | TX_DMA_EN | TX_DMA_MODE, base + MUSB_TXCSRH);
	if (dma_start(cfg->dma, cfg->dma_channel) < 0) {
		tx_release(cfg, priv);
		return false;
	}
	return true;
}

void musb_dma_stop_tx(const struct device *dev, bool cancel)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t idx = priv->tx_dma;
	struct dma_status status = {0};
	mem_addr_t base = cfg->base;
	int ret;

	musb_select_ep(base, idx);
	/* Stop issuing requests before sampling the remaining count. The
	 * host may stop issuing IN tokens indefinitely, including midway
	 * through a buffer. Never wait for the host while owning VEND0.
	 */
	sys_write8(priv->tx_saved | TX_AUTOSET | TX_DMA_MODE, base + MUSB_TXCSRH);
	ret = dma_get_status(cfg->dma, cfg->dma_channel, &status);
	if (ret < 0 || status.busy) {
		dma_stop(cfg->dma, cfg->dma_channel);
	}
	tx_release(cfg, priv);
	if (cancel) {
		return;
	}

	struct udc_ep_config *ep = musb_ep_cfg(dev, USB_EP_DIR_IN | idx);
	struct net_buf *buf = udc_buf_peek(ep);
	size_t done = priv->tx_len - status.pending_length;

	if (ret < 0 || atomic_get(&priv->dma_result) < 0 || done > priv->tx_len ||
	    !IS_ALIGNED(done, sizeof(uint32_t))) {
		musb_flush_banks(base + MUSB_TXCSRL, MUSB_TXCSRL1_FLUSH,
				 priv->dpb_mask[0] & BIT(idx));
		udc_ep_set_busy(ep, false);
		(void)udc_submit_ep_event(dev, udc_buf_get(ep), -EIO);
		udc_ep_cancel_queued(dev, ep);
		return;
	}

	net_buf_pull(buf, done);
	/* A gate change inside a packet can leave a word-aligned prefix in
	 * the current bank. Finish only its suffix before returning to PIO.
	 */
	size_t partial = done % MUSB_HS_BULK_MPS;

	if (partial) {
		size_t tail = MUSB_HS_BULK_MPS - partial;

		musb_write_packet(base, idx, buf->data, tail);
		net_buf_pull(buf, tail);
		sys_write8(MUSB_TXCSRL1_TXRDY, base + MUSB_TXCSRL);
	}
	musb_notify(priv, MUSB_EVENT_TX(idx));
}

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA_OUT
/* Mode 0 only. RXRDY guarantees this packet is resident. AUTOCLEAR with
 * multi-packet DMA did not reliably preserve packet boundaries.
 * Return 0 for PIO only before the DMA engine can have read the FIFO.
 */
int musb_dma_rx(const struct device *dev, struct udc_ep_config *ep, uint8_t *dst, size_t count)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t idx = USB_EP_GET_IDX(ep->addr);
	mem_addr_t base = cfg->base;
	uint8_t saved;
	int ret;

	if (count != MUSB_HS_BULK_MPS || !dma_eligible(cfg, ep, dst, count) ||
	    configure(cfg, priv, idx, dst, count, false) < 0 ||
	    (IS_ENABLED(CONFIG_DCACHE) && sys_cache_data_flush_and_invd_range(dst, count) < 0)) {
		return 0;
	}

	k_sem_reset(&priv->rx_done);
	saved = sys_read8(base + MUSB_RXCSRH);
	sys_write8(VEND0_DMA | VEND0_RX(idx), base + MUSB_VEND0);
	sys_write8(saved | RX_DMA_EN, base + MUSB_RXCSRH);
	ret = dma_start(cfg->dma, cfg->dma_channel);
	if (ret == 0) {
		ret = k_sem_take(&priv->rx_done, K_TICKS(1));
		if (ret < 0) {
			dma_stop(cfg->dma, cfg->dma_channel);
			ret = -ETIMEDOUT;
		} else {
			ret = atomic_get(&priv->dma_result) < 0 ? -EIO : 1;
		}
	} else {
		ret = 0;
	}
	sys_write8(saved, base + MUSB_RXCSRH);
	sys_write8(0U, base + MUSB_VEND0);
	if (IS_ENABLED(CONFIG_DCACHE) && sys_cache_data_invd_range(dst, count) < 0) {
		return -EIO;
	}
	return ret;
}
#endif
