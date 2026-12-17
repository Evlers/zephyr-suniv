/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv MUSB control endpoint state machine. See udc_musb_suniv.c
 * for the controller reference sequence. Caller holds the UDC lock.
 */

#include "udc_musb_suniv.h"

LOG_MODULE_DECLARE(udc_musb_suniv, CONFIG_UDC_MUSB_SUNIV_LOG_LEVEL);

static void musb_discard_packet(mem_addr_t base, uint8_t ep, size_t len)
{
	mem_addr_t fifo = base + MUSB_FIFO(ep);

	while (len-- != 0U) {
		(void)sys_read8(fifo);
	}
}

static void musb_ep0_decode_setup(struct udc_musb_data *priv)
{
	uint8_t bm_request_type = priv->setup[0];
	uint16_t w_length = sys_get_le16(&priv->setup[6]);

	if (w_length == 0U) {
		priv->ep0_state = MUSB_EP0_STATUS_IN;
	} else {
		priv->ep0_state = (bm_request_type & BIT(7)) ?
			MUSB_EP0_IN_DATA : MUSB_EP0_OUT_DATA;
	}
	priv->ep0_status_pending = false;
	priv->ep0_data_pending = false;
	priv->address_pending = false;
}

void musb_ep0_start_tx(const struct device *dev, struct net_buf *buf)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	size_t len = MIN(buf->len, MUSB_EP0_MPS);
	uint8_t csr = MUSB_CSRL0_TXRDY;
	bool zlp = udc_ep_buf_has_zlp(buf);

	musb_select_ep(cfg->base, 0);

	if (len > 0U) {
		musb_write_packet(cfg->base, 0, buf->data, len);
		buf->data += len;
		buf->len -= len;
	}

	if (buf->len == 0U) {
		if (zlp && len > 0U) {
			/* Last data packet; the ZLP follows and carries
			 * DATAEND.
			 */
			priv->ep0_state = MUSB_EP0_IN_DATA;
		} else {
			if (zlp) {
				udc_ep_buf_clear_zlp(buf);
			}
			csr |= MUSB_CSRL0_DATAEND;
			priv->ep0_state = MUSB_EP0_STATUS_OUT;
			priv->ep0_data_pending = true;
		}
	} else {
		priv->ep0_state = MUSB_EP0_IN_DATA;
	}

	sys_write8(csr, cfg->base + MUSB_TXCSRL);
	priv->ep0_in_busy = true;

	LOG_DBG("EP0 TX len %u state %u zlp %u", len, priv->ep0_state, zlp);
}

static void musb_ep0_tx_done(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *in_cfg = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	struct net_buf *buf = udc_buf_peek(in_cfg);

	if (buf == NULL) {
		priv->ep0_in_busy = false;
		return;
	}

	if (buf->len > 0U) {
		musb_ep0_start_tx(dev, buf);
		return;
	}

	if (udc_ep_buf_has_zlp(buf)) {
		udc_ep_buf_clear_zlp(buf);
		sys_write8(MUSB_CSRL0_TXRDY | MUSB_CSRL0_DATAEND,
			   cfg->base + MUSB_TXCSRL);
		priv->ep0_state = MUSB_EP0_STATUS_OUT;
		priv->ep0_data_pending = true;
		return;
	}

	/* The final packet should have carried DATAEND. Complete the buffer
	 * here instead of leaving it stuck if it did not.
	 */
	buf = udc_buf_get(in_cfg);
	priv->ep0_in_busy = false;
	priv->ep0_state = MUSB_EP0_SETUP;
	(void)udc_submit_ep_event(dev, buf, 0);
}

void musb_ep0_status_in_start(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);

	musb_select_ep(cfg->base, 0);

	/* The MUSB core completes the status stage when DATAEND is set;
	 * TXPKTRDY is not used for this zero-length status packet.
	 */
	sys_write8(MUSB_CSRL0_RXRDYC | MUSB_CSRL0_DATAEND,
		   cfg->base + MUSB_TXCSRL);
	priv->ep0_state = MUSB_EP0_STATUS_IN;
	priv->ep0_status_pending = true;
	priv->ep0_in_busy = false;

	LOG_DBG("EP0 status IN start");
}

static void musb_ep0_complete_status_in(const struct device *dev)
{
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *in_cfg = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	struct net_buf *buf;

	if (priv->address_pending) {
		const struct udc_musb_config *cfg = dev->config;

		sys_write8(priv->address, cfg->base + MUSB_FADDR);
		priv->address_pending = false;
	}
	buf = udc_buf_get(in_cfg);
	priv->ep0_status_pending = false;
	priv->ep0_in_busy = false;
	priv->ep0_state = MUSB_EP0_SETUP;

	if (buf != NULL) {
		(void)udc_submit_ep_event(dev, buf, 0);
	}
}

static void musb_ep0_complete_data_in(const struct device *dev)
{
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *in_cfg = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	struct net_buf *buf = udc_buf_get(in_cfg);

	priv->ep0_data_pending = false;
	priv->ep0_in_busy = false;
	priv->ep0_state = MUSB_EP0_SETUP;

	if (buf != NULL) {
		(void)udc_submit_ep_event(dev, buf, 0);
	}
}

static void musb_ep0_rx(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *out_cfg = musb_ep_cfg(dev, USB_CONTROL_EP_OUT);
	struct net_buf *buf;
	uint16_t count;

	count = sys_read16(cfg->base + MUSB_RXCOUNT);

	if (priv->ep0_state == MUSB_EP0_SETUP) {
		if (count == 8U) {
			musb_read_packet(cfg->base, 0, priv->setup, 8);
			musb_ep0_decode_setup(priv);

			/* For a no-data request the status IN must service the
			 * pending SETUP packet; leave RXRDY set until the stack
			 * queues the status buffer and writes RXRDYC|DATAEND.
			 */
			if (priv->ep0_state != MUSB_EP0_STATUS_IN) {
				sys_write8(MUSB_CSRL0_RXRDYC,
					   cfg->base + MUSB_TXCSRL);
			}

			priv->ep0_in_busy = false;
			LOG_DBG("SETUP %02x %02x %04x %04x %04x", priv->setup[0],
				priv->setup[1], sys_get_le16(&priv->setup[2]),
				sys_get_le16(&priv->setup[4]),
				sys_get_le16(&priv->setup[6]));
			udc_setup_received(dev, priv->setup);
		} else {
			musb_discard_packet(cfg->base, 0, count);
			sys_write8(MUSB_CSRL0_RXRDYC, cfg->base + MUSB_TXCSRL);
		}

		return;
	}

	if (priv->ep0_state == MUSB_EP0_OUT_DATA) {
		buf = udc_buf_peek(out_cfg);
		if (buf == NULL || !udc_get_buf_info(buf)->data) {
			/* Leave RXRDY set so the endpoint NAKs until the
			 * stack queues the data OUT buffer.
			 */
			return;
		}

		if (count > net_buf_tailroom(buf) || count > MUSB_EP0_MPS) {
			sys_write8(MUSB_CSRL0_SENDSTALL | MUSB_CSRL0_RXRDYC,
				   cfg->base + MUSB_TXCSRL);
			priv->ep0_state = MUSB_EP0_SETUP;
			buf = udc_buf_get(out_cfg);
			(void)udc_submit_ep_event(dev, buf, -EOVERFLOW);
			return;
		}
		musb_read_packet(cfg->base, 0, net_buf_add(buf, count), count);

		if (count < MUSB_EP0_MPS || net_buf_tailroom(buf) == 0U) {
			/* Keep RXRDY pending: the status IN writes
			 * RXRDYC|DATAEND and services this last OUT packet.
			 */
			buf = udc_buf_get(out_cfg);
			priv->ep0_state = MUSB_EP0_STATUS_IN;
			(void)udc_submit_ep_event(dev, buf, 0);
		} else {
			sys_write8(MUSB_CSRL0_RXRDYC, cfg->base + MUSB_TXCSRL);
		}

		return;
	}

	if (priv->ep0_state == MUSB_EP0_STATUS_IN) {
		/* The pending packet is the SETUP/last OUT packet that the
		 * status stage will service; leave RXRDY set.
		 */
		return;
	}

	/* Unexpected OUT packet in the IN/status states: discard it. */
	musb_discard_packet(cfg->base, 0, count);
	sys_write8(MUSB_CSRL0_RXRDYC, cfg->base + MUSB_TXCSRL);
}

void musb_ep0_irq(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t csr0;

	musb_select_ep(cfg->base, 0);
	csr0 = sys_read8(cfg->base + MUSB_TXCSRL);

	LOG_DBG("EP0 irq csr0 %02x state %u busy %u", csr0,
		priv->ep0_state, priv->ep0_in_busy);

	/* While DATAEND is set the core is still completing the status
	 * stage. Linux MUSB does not process any other event in this state.
	 */
	if ((csr0 & MUSB_CSRL0_DATAEND) != 0U) {
		return;
	}

	if ((csr0 & MUSB_CSRL0_STALLED) != 0U) {
		sys_write8(csr0 & ~MUSB_CSRL0_STALLED, cfg->base + MUSB_TXCSRL);
		musb_ep0_reset(priv);
		csr0 = sys_read8(cfg->base + MUSB_TXCSRL);
	}

	if ((csr0 & MUSB_CSRL0_SETEND) != 0U) {
		/* A new SETUP ended the data stage before it completed. The
		 * stack cancels the obsolete buffer when it gets the setup.
		 */
		sys_write8(MUSB_CSRL0_SETENDC, cfg->base + MUSB_TXCSRL);
		musb_ep0_reset(priv);
		csr0 = sys_read8(cfg->base + MUSB_TXCSRL);
	}

	if (priv->ep0_status_pending) {
		musb_ep0_complete_status_in(dev);
		csr0 = sys_read8(cfg->base + MUSB_TXCSRL);
		if ((csr0 & MUSB_CSRL0_DATAEND) != 0U) {
			return;
		}
	}

	if (priv->ep0_data_pending) {
		musb_ep0_complete_data_in(dev);
		csr0 = sys_read8(cfg->base + MUSB_TXCSRL);
		if ((csr0 & MUSB_CSRL0_DATAEND) != 0U) {
			return;
		}
	}

	if ((csr0 & MUSB_CSRL0_RXRDY) != 0U) {
		musb_ep0_rx(dev);
	}

	if (priv->ep0_state == MUSB_EP0_IN_DATA && priv->ep0_in_busy) {
		csr0 = sys_read8(cfg->base + MUSB_TXCSRL);
		if ((csr0 & MUSB_CSRL0_TXRDY) == 0U) {
			musb_ep0_tx_done(dev);
		}
	}
}
