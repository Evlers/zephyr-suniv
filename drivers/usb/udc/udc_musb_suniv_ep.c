/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv MUSB device endpoint lifecycle, FIFO allocation and packet I/O.
 */

#include "udc_musb_suniv.h"

LOG_MODULE_DECLARE(udc_musb_suniv, CONFIG_UDC_MUSB_SUNIV_LOG_LEVEL);

static uint8_t musb_fifo_size_code(uint16_t size)
{
	uint8_t code = 0U;
	uint16_t unit = MUSB_FIFO_ALIGN;

	while (unit < size) {
		unit <<= 1;
		code++;
	}

	return MIN(code, 0x0fU);
}

static uint16_t musb_fifo_round_up(uint16_t mps)
{
	uint16_t size = MUSB_FIFO_ALIGN;

	while (size < mps && size < MUSB_FIFO_MAX_MPS) {
		size <<= 1;
	}

	return MAX(size, MUSB_FIFO_MIN_SIZE);
}

void musb_fifo_reset(struct udc_musb_data *priv)
{
	memset(priv->fifo_size, 0, sizeof(priv->fifo_size));
	memset(priv->dpb_mask, 0, sizeof(priv->dpb_mask));
}

/* First fit over the six non-control halves. Disabled endpoints return
 * their space immediately. Never relocate a live FIFO during SET_INTERFACE.
 */
static int musb_fifo_claim(struct udc_musb_data *priv, uint8_t dir, uint8_t idx,
			   uint16_t size)
{
	uint16_t start = MUSB_EP0_MPS;

	while (start + size <= CONFIG_UDC_MUSB_SUNIV_FIFO_RAM_SIZE) {
		uint16_t next = start;

		for (size_t d = 0U; d < ARRAY_SIZE(priv->fifo_alloc); d++) {
			for (size_t i = 1U; i < MUSB_NUM_EPS; i++) {
				uint16_t base = priv->fifo_alloc[d][i];
				uint16_t len = priv->fifo_size[d][i];

				if (len != 0U && base < start + size && start < base + len) {
					next = MAX(next, base + len);
				}
			}
		}
		if (next == start) {
			priv->fifo_alloc[dir][idx] = start;
			priv->fifo_size[dir][idx] = size;
			return 0;
		}
		start = next;
	}
	return -ENOMEM;
}

void musb_ep0_fifo_config(mem_addr_t base)
{
	uint8_t code = musb_fifo_size_code(MUSB_EP0_MPS);

	musb_select_ep(base, 0);
	sys_write8(code, base + MUSB_TXFIFOSZ);
	sys_write16(0, base + MUSB_TXFIFOADD);
	sys_write8(code, base + MUSB_RXFIFOSZ);
	sys_write16(0, base + MUSB_RXFIFOADD);
}

/* Cancelling a transfer is not CLEAR_FEATURE(ENDPOINT_HALT).
 * Preserve halt and the data toggle, and never re-arm a cancelled TX.
 */
static void musb_ep_flush(const struct device *dev, uint8_t ep)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t idx = USB_EP_GET_IDX(ep);
	bool in = USB_EP_DIR_IS_IN(ep);
	mem_addr_t reg = cfg->base + (in ? MUSB_TXCSRL : MUSB_RXCSRL);
	uint8_t stall = in ? MUSB_TXCSRL1_STALL : MUSB_RXCSRL1_STALL;
	uint8_t flush = in ? MUSB_TXCSRL1_FLUSH : MUSB_RXCSRL1_FLUSH;

	musb_select_ep(cfg->base, idx);
	if (idx == 0U) {
		sys_write8(MUSB_CSRL0_RXRDYC, cfg->base + MUSB_TXCSRL);
		return;
	}

	musb_flush_banks(reg, (sys_read8(reg) & stall) | flush,
			 priv->dpb_mask[in ? 0U : 1U] & BIT(idx));
}

static void musb_ep_tx_start(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	struct net_buf *buf = udc_buf_peek(ep_cfg);
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	struct udc_musb_data *priv = udc_get_private(dev);
	bool double_buffered = priv->dpb_mask[0] & BIT(idx);

	if (buf == NULL) {
		return;
	}

	musb_dma_yield(dev, false);
	musb_select_ep(cfg->base, idx);
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
	if (musb_dma_tx(dev, ep_cfg, buf)) {
		udc_ep_set_busy(ep_cfg, true);
		return;
	}
#endif
	/* Fill at most two banks from this request. Do not mix requests
	 * or queue the terminating ZLP before the payload has drained.
	 */
	for (unsigned int bank = 0U; bank < 2U; bank++) {
		size_t len = MIN(buf->len, udc_mps_ep_size(ep_cfg));

		if (len != 0U) {
			musb_write_packet(cfg->base, idx, buf->data, len);
			net_buf_pull(buf, len);
		}
		sys_write8(MUSB_TXCSRL1_TXRDY, cfg->base + MUSB_TXCSRL);
		if (!double_buffered || buf->len == 0U || bank != 0U ||
		    (sys_read8(cfg->base + MUSB_TXCSRL) & MUSB_TXCSRL1_TXRDY)) {
			break;
		}
	}
	udc_ep_set_busy(ep_cfg, true);
}

void musb_ep_tx_done(const struct device *dev, uint8_t idx)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_ep_config *ep_cfg = musb_ep_cfg(dev, USB_EP_DIR_IN | idx);
	struct net_buf *buf;

	if (ep_cfg == NULL || !ep_cfg->stat.enabled || ep_cfg->stat.halted ||
	    !udc_ep_is_busy(ep_cfg) || musb_dma_owner(dev, ep_cfg->addr)) {
		return;
	}

	musb_select_ep(cfg->base, idx);
	uint8_t csr = sys_read8(cfg->base + MUSB_TXCSRL);

	/* TXRDY can clear when just one bank has become available.
	 * Completion and the terminating ZLP must wait for both banks.
	 */
	if (csr & MUSB_TXCSRL1_TXRDY) {
		return;
	}
	buf = udc_buf_peek(ep_cfg);
	if (buf == NULL || (buf->len == 0U && (csr & MUSB_TXCSRL1_FIFONE))) {
		return;
	}
	udc_ep_set_busy(ep_cfg, false);
	if (csr & MUSB_TXCSRL1_UNDRN) {
		sys_write8(csr & ~MUSB_TXCSRL1_UNDRN, cfg->base + MUSB_TXCSRL);
	}

	if (buf->len > 0U) {
		musb_ep_tx_start(dev, ep_cfg);
		return;
	}

	if (udc_ep_buf_has_zlp(buf)) {
		udc_ep_buf_clear_zlp(buf);
		musb_select_ep(cfg->base, idx);
		sys_write8(MUSB_TXCSRL1_TXRDY, cfg->base + MUSB_TXCSRL);
		udc_ep_set_busy(ep_cfg, true);
		return;
	}

	buf = udc_buf_get(ep_cfg);
	(void)udc_submit_ep_event(dev, buf, 0);

	if (udc_buf_peek(ep_cfg) != NULL) {
		musb_ep_tx_start(dev, ep_cfg);
	}
}

void musb_ep_rx(const struct device *dev, uint8_t idx)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_ep_config *ep_cfg = musb_ep_cfg(dev, idx);
	struct udc_musb_data *priv = udc_get_private(dev);
	struct net_buf *buf;
	uint16_t count;
	size_t room;
	uint8_t csr;
	int ret = 0;

	musb_dma_yield(dev, false);
	musb_select_ep(cfg->base, idx);
	csr = sys_read8(cfg->base + MUSB_RXCSRL);
	if ((csr & MUSB_RXCSRL1_RXRDY) == 0U) {
		return;
	}

	if (ep_cfg == NULL || !ep_cfg->stat.enabled || ep_cfg->stat.halted) {
		return;
	}

	buf = udc_buf_peek(ep_cfg);
	if (buf == NULL) {
		/* Leave RXRDY set; the endpoint NAKs until a buffer is
		 * queued by the USB stack.
		 */
		return;
	}

	count = sys_read16(cfg->base + MUSB_RXCOUNT);
	room = net_buf_tailroom(buf);
	if (count > room || count > udc_mps_ep_size(ep_cfg) ||
	    (csr & MUSB_RXCSRL1_OVER) != 0U) {
		/* Do not acknowledge a truncated packet as a successful OUT. */
		musb_flush_banks(cfg->base + MUSB_RXCSRL, MUSB_RXCSRL1_FLUSH,
				 priv->dpb_mask[1] & BIT(idx));
		buf = udc_buf_get(ep_cfg);
		(void)udc_submit_ep_event(dev, buf, -EOVERFLOW);
		return;
	}

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA_OUT
	ret = musb_dma_rx(dev, ep_cfg, net_buf_tail(buf), count);

	if (ret < 0) {
		musb_ep_flush(dev, idx);
		(void)udc_submit_ep_event(dev, udc_buf_get(ep_cfg), ret);
		udc_ep_cancel_queued(dev, ep_cfg);
		return;
	}
#endif
	if (ret == 0) {
		musb_read_packet(cfg->base, idx, net_buf_tail(buf), count);
	}
	net_buf_add(buf, count);
	sys_write8(csr & ~MUSB_RXCSRL1_RXRDY, cfg->base + MUSB_RXCSRL);

	/* Both banks can be ready on one interrupt. Recheck after the
	 * first ACK and let the worker service the second packet. If the
	 * queue is empty, the next enqueue will pick up RXRDY.
	 */
	if ((priv->dpb_mask[1] & BIT(idx)) &&
	    (sys_read8(cfg->base + MUSB_RXCSRL) & MUSB_RXCSRL1_RXRDY)) {
		musb_notify(priv, MUSB_EVENT_RX(idx));
	}

	if (count < udc_mps_ep_size(ep_cfg) || net_buf_tailroom(buf) == 0U) {
		buf = udc_buf_get(ep_cfg);
		(void)udc_submit_ep_event(dev, buf, 0);
	}
}

/* The CSR holds the ready state until serviced. The worker rechecks
 * buffered packets, so duplicate kicks need no queue entries.
 * A bus reset invalidates older endpoint notifications.
 */
void musb_notify(struct udc_musb_data *priv, atomic_val_t events)
{
	atomic_or(&priv->pending, events);
	k_sem_give(&priv->wake);
}

int udc_musb_ep_enqueue(const struct device *dev,
			struct udc_ep_config *ep_cfg, struct net_buf *buf)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);

	udc_buf_put(ep_cfg, buf);

	if (idx == 0U) {
		musb_dma_yield(dev, false);
		if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
			if (bi->status) {
				if (!priv->ep0_status_pending) {
					musb_ep0_status_in_start(dev);
				}
			} else if (!priv->ep0_in_busy &&
				   !priv->ep0_data_pending) {
				musb_ep0_start_tx(dev, buf);
			}
		} else if (bi->data) {
			priv->ep0_state = MUSB_EP0_OUT_DATA;

			musb_select_ep(cfg->base, 0);
			if ((sys_read8(cfg->base + MUSB_TXCSRL) &
			     MUSB_CSRL0_RXRDY) != 0U) {
				musb_notify(priv, MUSB_EVENT_TX(0));
			}
		}

		return 0;
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		if (!ep_cfg->stat.halted && !udc_ep_is_busy(ep_cfg)) {
			musb_ep_tx_start(dev, ep_cfg);
		}
	} else {
		musb_select_ep(cfg->base, idx);
		if ((sys_read8(cfg->base + MUSB_RXCSRL) &
		     MUSB_RXCSRL1_RXRDY) != 0U) {
			musb_notify(priv, MUSB_EVENT_RX(idx));
		}
	}

	return 0;
}

int udc_musb_ep_dequeue(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	struct udc_musb_data *priv = udc_get_private(dev);

	if (musb_dma_owner(dev, ep_cfg->addr)) {
		musb_dma_yield(dev, true);
	}

	if (ep_cfg->stat.enabled) {
		musb_ep_flush(dev, ep_cfg->addr);
	}
	udc_ep_set_busy(ep_cfg, false);

	if (USB_EP_GET_IDX(ep_cfg->addr) == 0U) {
		musb_ep0_reset(priv);
	}

	udc_ep_cancel_queued(dev, ep_cfg);

	return 0;
}

int udc_musb_ep_set_halt(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	uint8_t csr;

	if (musb_dma_owner(dev, ep_cfg->addr)) {
		musb_dma_yield(dev, false);
	}

	musb_select_ep(cfg->base, idx);

	if (idx == 0U) {
		struct udc_musb_data *priv = udc_get_private(dev);

		sys_write8(MUSB_CSRL0_SENDSTALL | MUSB_CSRL0_RXRDYC,
			   cfg->base + MUSB_TXCSRL);
		musb_ep0_reset(priv);
		return 0;
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		csr = sys_read8(cfg->base + MUSB_TXCSRL);
		sys_write8(csr | MUSB_TXCSRL1_STALL, cfg->base + MUSB_TXCSRL);
	} else {
		csr = sys_read8(cfg->base + MUSB_RXCSRL);
		sys_write8(csr | MUSB_RXCSRL1_STALL, cfg->base + MUSB_RXCSRL);
	}

	ep_cfg->stat.halted = true;

	return 0;
}

int udc_musb_ep_clear_halt(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	uint8_t csr;

	musb_select_ep(cfg->base, idx);

	if (idx == 0U) {
		csr = sys_read8(cfg->base + MUSB_TXCSRL);
		sys_write8(csr & ~MUSB_CSRL0_STALLED, cfg->base + MUSB_TXCSRL);
		return 0;
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		csr = sys_read8(cfg->base + MUSB_TXCSRL);
		sys_write8((csr & ~(MUSB_TXCSRL1_STALL | MUSB_TXCSRL1_STALLED)) |
			   MUSB_TXCSRL1_CLRDT, cfg->base + MUSB_TXCSRL);

		/* A buffer queued while the endpoint was halted was not
		 * started; resume it now.
		 */
		if (!udc_ep_is_busy(ep_cfg) && udc_buf_peek(ep_cfg) != NULL) {
			musb_ep_tx_start(dev, ep_cfg);
		} else if (udc_ep_is_busy(ep_cfg) && !(csr & MUSB_TXCSRL1_TXRDY)) {
			musb_notify(udc_get_private(dev), MUSB_EVENT_TX(idx));
		}
	} else {
		struct udc_musb_data *priv = udc_get_private(dev);

		csr = sys_read8(cfg->base + MUSB_RXCSRL);
		sys_write8((csr & ~(MUSB_RXCSRL1_STALL | MUSB_RXCSRL1_STALLED)) |
			   MUSB_RXCSRL1_CLRDT, cfg->base + MUSB_RXCSRL);

		if ((csr & MUSB_RXCSRL1_RXRDY) != 0U) {
			musb_notify(priv, MUSB_EVENT_RX(idx));
		}
	}

	return 0;
}

int udc_musb_ep_enable(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	uint8_t dir = USB_EP_DIR_IS_IN(ep_cfg->addr) ? 0U : 1U;
	uint16_t mps = udc_mps_ep_size(ep_cfg);
	uint16_t alloc_size;
	uint16_t offset;
	uint8_t csr;

	if (idx >= MUSB_NUM_EPS) {
		return -ENOTSUP;
	}

	musb_select_ep(cfg->base, idx);

	if (idx == 0U) {
		/* EP0 is always 64 bytes and has no type registers. Do not
		 * touch CSRL0 here: a SETUP packet may already be pending.
		 */
		sys_write16(sys_read16(cfg->base + MUSB_TXIE) | BIT(0),
			    cfg->base + MUSB_TXIE);
		return 0;
	}

	/* Periodic endpoints support one transaction per service interval.
	 * Reject high-bandwidth multipliers for both PIO and DMA.
	 */
	if (mps == 0U || mps > MUSB_FIFO_MAX_MPS || ep_cfg->mps != mps) {
		return -ENOTSUP;
	}

	bool double_buffered = mps == MUSB_HS_BULK_MPS &&
		(ep_cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_BULK &&
		(dir ? IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_BULK_OUT_DPB) :
		       IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_BULK_IN_DPB));
	uint16_t bank_size = musb_fifo_round_up(mps);

	alloc_size = double_buffered ? bank_size * 2U : bank_size;
	if (musb_fifo_claim(priv, dir, idx, alloc_size) != 0) {
		LOG_ERR("FIFO RAM exhausted for ep 0x%02x", ep_cfg->addr);
		return -ENOMEM;
	}
	offset = priv->fifo_alloc[dir][idx];
	LOG_DBG("ep 0x%02x FIFO %u B @ %u", ep_cfg->addr, alloc_size, offset);

	musb_select_ep(cfg->base, idx);
	csr = musb_fifo_size_code(bank_size);
	if (double_buffered) {
		priv->dpb_mask[dir] |= BIT(idx);
		csr |= MUSB_FIFOSZ_DPB;
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		sys_write8(csr, cfg->base + MUSB_TXFIFOSZ);
		sys_write16(offset / MUSB_FIFO_ALIGN, cfg->base + MUSB_TXFIFOADD);
	} else {
		sys_write8(csr, cfg->base + MUSB_RXFIFOSZ);
		sys_write16(offset / MUSB_FIFO_ALIGN, cfg->base + MUSB_RXFIFOADD);
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		uint8_t mode = MUSB_TXCSRH1_MODE;

		sys_write16(mps, cfg->base + MUSB_TXMAXP);
		if ((ep_cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_ISO) {
			mode |= MUSB_TXCSRH1_ISO;
		}
		sys_write8(mode, cfg->base + MUSB_TXCSRH);

		musb_flush_banks(cfg->base + MUSB_TXCSRL,
				 MUSB_TXCSRL1_CLRDT | MUSB_TXCSRL1_FLUSH, double_buffered);

		sys_write16(sys_read16(cfg->base + MUSB_TXIE) | BIT(idx),
			    cfg->base + MUSB_TXIE);
	} else {
		uint8_t csrh = 0U;

		sys_write16(mps, cfg->base + MUSB_RXMAXP);

		if ((ep_cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) ==
		    USB_EP_TYPE_INTERRUPT) {
			csrh |= MUSB_RXCSRH1_DISNYET;
		}

		if ((ep_cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) ==
		    USB_EP_TYPE_ISO) {
			csrh |= MUSB_RXCSRH1_ISO;
		}

		sys_write8(csrh, cfg->base + MUSB_RXCSRH);
		musb_flush_banks(cfg->base + MUSB_RXCSRL,
				 MUSB_RXCSRL1_CLRDT | MUSB_RXCSRL1_FLUSH, double_buffered);

		sys_write16(sys_read16(cfg->base + MUSB_RXIE) | BIT(idx),
			    cfg->base + MUSB_RXIE);
	}

	return 0;
}

int udc_musb_ep_disable(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);

	if (musb_dma_owner(dev, ep_cfg->addr)) {
		musb_dma_yield(dev, true);
	}

	musb_select_ep(cfg->base, idx);

	if (idx == 0U) {
		sys_write16(sys_read16(cfg->base + MUSB_TXIE) & ~BIT(0),
			    cfg->base + MUSB_TXIE);
		sys_write16(sys_read16(cfg->base + MUSB_RXIE) & ~BIT(0),
			    cfg->base + MUSB_RXIE);
		return 0;
	}

	struct udc_musb_data *priv = udc_get_private(dev);
	bool in = USB_EP_DIR_IS_IN(ep_cfg->addr);
	uint8_t dir = in ? 0U : 1U;
	mem_addr_t ie = cfg->base + (in ? MUSB_TXIE : MUSB_RXIE);

	sys_write16(sys_read16(ie) & ~BIT(idx), ie);
	musb_flush_banks(cfg->base + (in ? MUSB_TXCSRL : MUSB_RXCSRL),
			 in ? MUSB_TXCSRL1_FLUSH : MUSB_RXCSRL1_FLUSH,
			 priv->dpb_mask[dir] & BIT(idx));
	priv->fifo_size[dir][idx] = 0U;
	priv->dpb_mask[dir] &= ~BIT(idx);
	atomic_and(&priv->pending, ~(in ? MUSB_EVENT_TX(idx) : MUSB_EVENT_RX(idx)));
	udc_ep_set_busy(ep_cfg, false);
	return 0;
}

int udc_musb_set_address(const struct device *dev, const uint8_t addr)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);

	/* Let Chapter 9 validate SET_ADDRESS before the status transaction.
	 * The hardware must switch as soon as the status ACK arrives. A
	 * bus reset also sets address 0, but has no status stage.
	 */
	if (priv->ep0_state == MUSB_EP0_STATUS_IN && priv->setup[0] == 0U &&
	    priv->setup[1] == USB_SREQ_SET_ADDRESS && priv->setup[2] == addr) {
		priv->address = addr;
		priv->address_pending = true;
	} else {
		musb_select_ep(cfg->base, 0);
		sys_write8(addr & 0x7fU, cfg->base + MUSB_FADDR);
	}

	return 0;
}
