/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Interrupt-driven PIO for the suniv MUSB host. One request at a time
 * owns the shared FIFO. EP0, bulk and interrupt transfers share the same
 * queue, cancellation path and absolute transfer deadline.
 */

#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>

#include "uhc_musb_suniv.h"

static uint8_t musb_fifo_size_code(uint16_t mps)
{
	uint16_t size = MUSB_FIFO_ALIGN;
	uint8_t code = 0U;

	while (size < mps && size < MUSB_PACKET_MAX) {
		size <<= 1;
		code++;
	}

	return code;
}

/*
 * Only one non-control channel is active at a time, so the FIFO RAM can be
 * shared: EP0 always owns the first 64 bytes, the current channel owns the
 * next power-of-two block.
 */
int musb_fifo_config(mem_addr_t base, uint8_t ch, uint16_t mps, bool out)
{
	uint16_t size = (ch == 0U) ? MUSB_EP0_MPS : MIN(mps, MUSB_PACKET_MAX);
	uint16_t offset = (ch == 0U) ? 0U : MUSB_EP0_MPS;
	uint8_t code = musb_fifo_size_code(size);

	if ((uint32_t)offset + (8U << code) >
	    CONFIG_UHC_MUSB_SUNIV_FIFO_RAM_SIZE) {
		return -ENOMEM;
	}

	musb_select_ch(base, ch);

	if (out) {
		sys_write8(code, base + MUSB_TXFIFOSZ);
		sys_write16(offset >> 3, base + MUSB_TXFIFOADD);
	} else {
		sys_write8(code, base + MUSB_RXFIFOSZ);
		sys_write16(offset >> 3, base + MUSB_RXFIFOADD);
	}

	return 0;
}

static uint8_t musb_speed_bits(enum usb_device_speed speed)
{
	switch (speed) {
	case USB_SPEED_SPEED_HS:
		return MUSB_TYPE_SPEED_HS;
	case USB_SPEED_SPEED_LS:
		return MUSB_TYPE_SPEED_LS;
	default:
		return MUSB_TYPE_SPEED_FS;
	}
}

static uint8_t musb_proto_bits(uint8_t type)
{
	switch (type) {
	case USB_EP_TYPE_BULK:
		return MUSB_TYPE_PROTO_BULK;
	case USB_EP_TYPE_INTERRUPT:
		return MUSB_TYPE_PROTO_INT;
	default:
		return 0U;
	}
}

static void musb_channel_config(const struct device *dev,
				struct uhc_transfer *const xfer, bool out)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint8_t ch = priv->active.channel;
	uint8_t interval = xfer->type == USB_EP_TYPE_BULK ? 0U : xfer->interval;
	uint8_t type = musb_speed_bits(priv->speed) |
		       musb_proto_bits(xfer->type) |
		       (xfer->ep & 0x0fU);

	musb_select_ch(base, ch);

	if (out) {
		sys_write16(xfer->mps, base + MUSB_TXMAXP);
		sys_write8(type, base + MUSB_TXTYPE);
		sys_write8(interval, base + MUSB_TXINTERVAL);
		sys_write8(xfer->udev->addr, base + MUSB_TXFUNCADDR);
		sys_write8(0, base + MUSB_TXHUBADDR);
		sys_write8(0, base + MUSB_TXHUBPORT);
		sys_write8(sys_read8(base + MUSB_TXCSRH) | MUSB_TXCSRH_MODE,
			   base + MUSB_TXCSRH);
	} else {
		/* The same local channel can have just sent the CBW. Switch
		 * shared FIFOs back to receive without clearing the data toggle.
		 */
		sys_write8(sys_read8(base + MUSB_TXCSRH) & ~MUSB_TXCSRH_MODE,
			   base + MUSB_TXCSRH);
		sys_write16(xfer->mps, base + MUSB_RXMAXP);
		sys_write8(type, base + MUSB_RXTYPE);
		sys_write8(interval, base + MUSB_RXINTERVAL);
		sys_write8(xfer->udev->addr, base + MUSB_RXFUNCADDR);
		sys_write8(0, base + MUSB_RXHUBADDR);
		sys_write8(0, base + MUSB_RXHUBPORT);
	}
}

static size_t net_buf_total_len(struct net_buf *buf)
{
	size_t len = 0U;

	for (struct net_buf *frag = buf; frag != NULL; frag = frag->frags) {
		len += frag->len;
	}

	return len;
}

static size_t net_buf_total_tailroom(struct net_buf *buf)
{
	size_t room = 0U;

	for (struct net_buf *frag = buf; frag != NULL; frag = frag->frags) {
		room += net_buf_tailroom(frag);
	}

	return room;
}

/* Each endpoint retains its hardware data toggle across requests. Map
 * remote endpoint numbers (1..15) to a local half-channel only once.
 */
static int musb_bind_channel(struct musb_uhc_priv *priv, mem_addr_t base,
			     struct uhc_transfer *xfer)
{
	bool in = USB_EP_DIR_IS_IN(xfer->ep);
	uint8_t *map = priv->endpoints[in];
	uint8_t ch;
	int ret;

	for (ch = 1U; ch < MUSB_CHANNELS; ch++) {
		if (map[ch] == xfer->ep || map[ch] == 0U) {
			break;
		}
	}
	if (ch == MUSB_CHANNELS) {
		return -ENOSPC;
	}

	ret = musb_fifo_config(base, ch, xfer->mps, !in);
	if (ret != 0) {
		return ret;
	}

	if (map[ch] == 0U) {
		map[ch] = xfer->ep;
		if (in) {
			sys_write8(MUSB_RXCSRL_CLRDT, base + MUSB_RXCSRL);
		} else {
			sys_write8(MUSB_TXCSRL_CLRDT, base + MUSB_TXCSRL);
		}
	}
	priv->active.channel = ch;
	return 0;
}

static void musb_control_done(struct musb_uhc_priv *priv, mem_addr_t base)
{
	const uint8_t *setup = priv->active.xfer->setup_pkt;
	uint8_t ep = setup[4];
	bool in = USB_EP_DIR_IS_IN(ep);

	if (setup[0] == 0U && setup[1] == USB_SREQ_SET_CONFIGURATION) {
		memset(priv->endpoints, 0, sizeof(priv->endpoints));
	}

	/* CLEAR_FEATURE(ENDPOINT_HALT) also resets the host side to DATA0. */
	if (setup[0] != USB_REQTYPE_RECIPIENT_ENDPOINT || setup[1] != USB_SREQ_CLEAR_FEATURE ||
	    sys_get_le16(&setup[2]) != USB_SFS_ENDPOINT_HALT || USB_EP_GET_IDX(ep) == 0U) {
		return;
	}
	for (uint8_t ch = 1U; ch < MUSB_CHANNELS; ch++) {
		if (priv->endpoints[in][ch] == ep) {
			musb_select_ch(base, ch);
			if (in) {
				sys_write8(MUSB_RXCSRL_CLRDT, base + MUSB_RXCSRL);
			} else {
				sys_write8(MUSB_TXCSRL_CLRDT, base + MUSB_TXCSRL);
			}
			break;
		}
	}
}

static void musb_stop_packet(mem_addr_t base, const struct musb_request *req)
{
	musb_select_ch(base, req->channel);
	if (req->channel == 0U) {
		sys_write8(0U, base + MUSB_CSRL0);
		sys_write16(MUSB_CSR0_FLUSH, base + MUSB_CSRL0);
	} else if (USB_EP_DIR_IS_IN(req->xfer->ep)) {
		/* Stop issuing IN tokens before flushing the receive FIFO. */
		sys_write8(0U, base + MUSB_RXCSRL);
		sys_write8(MUSB_RXCSRL_FLUSH, base + MUSB_RXCSRL);
	} else {
		sys_write8(MUSB_TXCSRL_FLUSH, base + MUSB_TXCSRL);
		sys_write8(0U, base + MUSB_TXCSRL);
	}
}

static void musb_finish(const struct device *dev, int status)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	struct musb_request *req = &priv->active;
	struct uhc_transfer *xfer = req->xfer;
	mem_addr_t base = cfg->base;

	sys_write16(0U, base + MUSB_TXIE);
	sys_write16(0U, base + MUSB_RXIE);
	if (status != 0) {
		musb_stop_packet(base, req);
	} else if (xfer->type == USB_EP_TYPE_CONTROL) {
		musb_control_done(priv, base);
	}

	req->xfer = NULL;
	uhc_xfer_return(dev, xfer, status);
}

/* Caller holds the UHC mutex. IRQ context never manipulates the list. */
void musb_abort_all(const struct device *dev)
{
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	struct uhc_transfer *xfer;

	if (priv->active.xfer != NULL) {
		musb_finish(dev, -ECONNRESET);
	}
	while ((xfer = uhc_xfer_get_next(dev)) != NULL) {
		uhc_xfer_return(dev, xfer, -ECONNRESET);
	}
	priv->owner = NULL;
	memset(priv->endpoints, 0, sizeof(priv->endpoints));
}

static int musb_issue_data(struct musb_uhc_priv *priv, mem_addr_t base)
{
	struct musb_request *req = &priv->active;
	struct uhc_transfer *xfer = req->xfer;
	uint8_t ch = req->channel;
	size_t chunk;

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		req->phase = MUSB_DATA_IN;
		if (ch == 0U) {
			sys_write8(MUSB_CSR0_REQPKT, base + MUSB_CSRL0);
		} else {
			sys_write8(MUSB_RXCSRL_REQPKT, base + MUSB_RXCSRL);
		}
	} else {
		req->phase = MUSB_DATA_OUT;
		chunk = MIN((size_t)xfer->mps, req->length - req->offset);
		if (chunk != 0U) {
			const uint8_t *src;

			if (req->offset + chunk <= xfer->buf->len) {
				src = xfer->buf->data + req->offset;
			} else {
				if (net_buf_linearize(priv->packet, sizeof(priv->packet),
						      xfer->buf, req->offset, chunk) != chunk) {
					return -EMSGSIZE;
				}
				src = priv->packet;
			}
			musb_write_packet(base, ch, src, chunk);
			req->offset += chunk;
		}
		if (ch == 0U) {
			sys_write8(MUSB_CSR0_TXRDY, base + MUSB_CSRL0);
		} else {
			sys_write8(MUSB_TXCSRL_TXRDY, base + MUSB_TXCSRL);
		}
	}
	return -EINPROGRESS;
}

static int musb_start(const struct device *dev, struct uhc_transfer *xfer)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	struct musb_request *req = &priv->active;
	mem_addr_t base = cfg->base;
	bool in = USB_EP_DIR_IS_IN(xfer->ep);
	int ret;

	*req = (struct musb_request){
		.deadline = sys_timepoint_calc(K_MSEC(MUSB_TRANSFER_TIMEOUT_MS)),
		.length = in ? net_buf_total_tailroom(xfer->buf) : net_buf_total_len(xfer->buf),
	};

	if (xfer->type == USB_EP_TYPE_CONTROL) {
		req->length = sys_get_le16(&xfer->setup_pkt[6]);
		musb_select_ch(base, 0);
		sys_write8(musb_speed_bits(priv->speed), base + MUSB_TXTYPE);
		sys_write8(0U, base + MUSB_TXINTERVAL); /* NAKLIMIT0 */
		sys_write8(xfer->udev->addr, base + MUSB_TXFUNCADDR);
		sys_write8(0, base + MUSB_TXHUBADDR);
		sys_write8(0, base + MUSB_TXHUBPORT);
		sys_write8(0, base + MUSB_CSRL0);
		req->phase = MUSB_SETUP;
	} else {
		ret = musb_bind_channel(priv, base, xfer);
		if (ret != 0) {
			return ret;
		}
		musb_channel_config(dev, xfer, !in);
	}

	req->xfer = xfer;
	/* Clear stale W1C bits before enabling the IRQ and launching a token.
	 * EP0 uses the TX interrupt for both directions.
	 */
	uint16_t mask = BIT(req->channel);

	if (req->channel != 0U && in) {
		sys_write16(mask, base + MUSB_RXIS);
		sys_write16(mask, base + MUSB_RXIE);
	} else {
		sys_write16(mask, base + MUSB_TXIS);
		sys_write16(mask, base + MUSB_TXIE);
	}

	if (req->channel == 0U) {
		musb_write_packet(base, 0, xfer->setup_pkt, 8U);
		sys_write8(MUSB_CSR0_SETUP | MUSB_CSR0_TXRDY, base + MUSB_CSRL0);
		return -EINPROGRESS;
	}
	return musb_issue_data(priv, base);
}

static int musb_receive(struct musb_request *req, mem_addr_t base)
{
	struct net_buf *buf = req->xfer->buf;
	uint16_t count = sys_read16(base + MUSB_RXCOUNT);
	size_t left = count;

	if (count > req->xfer->mps || count > req->length - req->offset) {
		return -EMSGSIZE;
	}

	while (left != 0U && buf != NULL) {
		size_t n = MIN(left, net_buf_tailroom(buf));

		if (n != 0U) {
			musb_read_packet(base, req->channel, net_buf_add(buf, n), n);
			left -= n;
		}
		buf = buf->frags;
	}
	if (left != 0U) {
		return -EMSGSIZE;
	}

	sys_write8(0, base + (req->channel == 0U ? MUSB_CSRL0 : MUSB_RXCSRL));
	req->offset += count;
	return count;
}

/* Return 0 for a completed stage. Spurious wake-ups never advance a packet. */
static int musb_packet_status(const struct musb_request *req, mem_addr_t base)
{
	bool rx = req->phase == MUSB_DATA_IN || req->phase == MUSB_STATUS_IN;
	uint8_t csr = sys_read8(base + (req->channel != 0U && rx ? MUSB_RXCSRL : MUSB_TXCSRL));
	uint8_t stall, error, nak;

	if (req->channel == 0U) {
		stall = MUSB_CSR0_STALLED;
		error = MUSB_CSR0_ERROR;
		nak = MUSB_CSR0_NAKTO;
	} else if (rx) {
		stall = MUSB_RXCSRL_STALLED;
		error = MUSB_RXCSRL_ERROR;
		nak = MUSB_RXCSRL_NAKTO;
	} else {
		stall = MUSB_TXCSRL_STALLED;
		error = MUSB_TXCSRL_ERROR;
		nak = MUSB_TXCSRL_NAKTO;
	}
	if (csr & stall) {
		return -EPIPE;
	}
	if (csr & error) {
		return -EIO;
	}
	if (csr & nak) {
		/* Bulk has NAKLIMIT=0 (retry in hardware until our deadline). */
		return -ETIMEDOUT;
	}
	if (rx) {
		return (csr & MUSB_RXCSRL_RXRDY) ? 0 : -EINPROGRESS;
	}
	return (csr & (req->channel == 0U ? MUSB_CSR0_TXRDY : MUSB_TXCSRL_TXRDY)) ?
		-EINPROGRESS : 0;
}

static int musb_advance(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	struct musb_request *req = &priv->active;
	mem_addr_t base = cfg->base;
	bool short_packet = false;
	int ret;

	musb_select_ch(base, req->channel);
	ret = musb_packet_status(req, base);
	if (ret != 0) {
		return ret;
	}

	switch (req->phase) {
	case MUSB_STATUS_IN:
		if (sys_read16(base + MUSB_RXCOUNT) != 0U) {
			return -EPROTO;
		}
		sys_write8(0, base + MUSB_CSRL0);
		return 0;
	case MUSB_STATUS_OUT:
		return 0;
	case MUSB_DATA_IN:
		ret = musb_receive(req, base);
		if (ret < 0) {
			return ret;
		}
		short_packet = ret < req->xfer->mps;
		break;
	case MUSB_SETUP:
	case MUSB_DATA_OUT:
		break;
	}

	if (!short_packet && req->offset < req->length) {
		return musb_issue_data(priv, base);
	}
	if (req->channel != 0U || req->xfer->no_status) {
		return 0;
	}

	if (req->phase == MUSB_DATA_IN) {
		req->phase = MUSB_STATUS_OUT;
		sys_write8(MUSB_CSR0_STATUS | MUSB_CSR0_TXRDY, base + MUSB_CSRL0);
	} else {
		req->phase = MUSB_STATUS_IN;
		sys_write8(MUSB_CSR0_STATUS | MUSB_CSR0_REQPKT, base + MUSB_CSRL0);
	}
	return -EINPROGRESS;
}

static void musb_worker(void *arg, void *unused1, void *unused2)
{
	const struct device *dev = arg;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	k_timeout_t timeout = K_FOREVER;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	for (;;) {
		struct uhc_transfer *xfer;
		int ret;

		k_sem_take(&priv->wake, timeout);
		timeout = K_FOREVER;
		uhc_lock_internal(dev, K_FOREVER);
		if (!priv->enabled) {
			goto unlock;
		}
		if (!atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
			musb_abort_all(dev);
			goto unlock;
		}

		if (priv->active.xfer != NULL) {
			if (sys_timepoint_expired(priv->active.deadline)) {
				ret = -ETIMEDOUT;
			} else {
				ret = musb_advance(dev);
			}
			if (ret != -EINPROGRESS) {
				musb_finish(dev, ret);
			}
		}

		while (priv->active.xfer == NULL && (xfer = uhc_xfer_get_next(dev)) != NULL) {
			if (!atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
				musb_abort_all(dev);
				break;
			}
			ret = musb_start(dev, xfer);
			if (ret == -EINPROGRESS) {
				break;
			}
			if (priv->active.xfer == NULL) {
				uhc_xfer_return(dev, xfer, ret);
			} else {
				musb_finish(dev, ret);
			}
		}
		if (priv->active.xfer != NULL) {
			timeout = sys_timepoint_timeout(priv->active.deadline);
		}
unlock:
		uhc_unlock_internal(dev);
	}
}

static int musb_validate(struct musb_uhc_priv *priv, struct uhc_transfer *xfer)
{
	bool in = USB_EP_DIR_IS_IN(xfer->ep);
	uint16_t mps = xfer->mps;
	uint8_t ep = USB_EP_GET_IDX(xfer->ep);

	if (xfer->udev == NULL || mps == 0U || mps > MUSB_PACKET_MAX ||
	    (xfer->ep & 0x70U) != 0U) {
		return -EINVAL;
	}
	if (xfer->type == USB_EP_TYPE_CONTROL) {
		uint16_t n = sys_get_le16(&xfer->setup_pkt[6]);

		if (ep != 0U || mps < 8U || mps > MUSB_EP0_MPS || !is_power_of_two(mps) ||
		    in != USB_EP_DIR_IS_IN(xfer->setup_pkt[0])) {
			return -EINVAL;
		}
		if (n > (in ? net_buf_total_tailroom(xfer->buf) : net_buf_total_len(xfer->buf))) {
			return -EMSGSIZE;
		}
		return 0;
	}

	if (ep == 0U || (in && net_buf_total_tailroom(xfer->buf) == 0U)) {
		return -EINVAL;
	}
	switch (xfer->type) {
	case USB_EP_TYPE_BULK:
		if (priv->speed == USB_SPEED_SPEED_HS) {
			return mps == 512U ? 0 : -EINVAL;
		}
		return priv->speed == USB_SPEED_SPEED_FS && mps >= 8U &&
		       mps <= 64U && is_power_of_two(mps) ? 0 : -EINVAL;
	case USB_EP_TYPE_INTERRUPT:
		if ((priv->speed == USB_SPEED_SPEED_LS && mps > 8U) ||
		    (priv->speed == USB_SPEED_SPEED_FS && mps > 64U)) {
			return -EINVAL;
		}
		return 0;
	default:
		return -ENOTSUP;
	}
}

int musb_uhc_ep_enqueue(const struct device *dev, struct uhc_transfer *xfer)
{
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	int ret;

	if (!priv->enabled || !atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
		return -ENODEV;
	}
	ret = musb_validate(priv, xfer);
	if (ret != 0) {
		return ret;
	}

	/* A reattached device starts with address-zero enumeration. Do not
	 * send a stale MSC request while USBH processes the removal event.
	 */
	if (priv->owner == NULL && xfer->type == USB_EP_TYPE_CONTROL && xfer->udev->addr == 0U) {
		priv->owner = xfer->udev;
	}
	if (priv->owner != xfer->udev) {
		return -ENODEV;
	}

	ret = uhc_xfer_append(dev, xfer);
	if (ret == 0) {
		k_sem_give(&priv->wake);
	}
	return ret;
}

int musb_uhc_ep_dequeue(const struct device *dev, struct uhc_transfer *xfer)
{
	struct musb_uhc_priv *priv = uhc_get_private(dev);

	/* Complete queued and in-flight requests exactly once. A completion
	 * already posted to the USBH thread can still be awaiting its callback.
	 */
	if (priv->active.xfer == xfer) {
		musb_finish(dev, -ECONNRESET);
	} else if (sys_dnode_is_linked(&xfer->node)) {
		uhc_xfer_return(dev, xfer, -ECONNRESET);
	}
	k_sem_give(&priv->wake);
	return 0;
}

void musb_transfer_init(const struct device *dev)
{
	struct musb_uhc_priv *priv = uhc_get_private(dev);

	/* Zephyr 4.5 uhc_xfer_return() cannot report a full completion queue. */
#if defined(CONFIG_USB_HOST_STACK)
	BUILD_ASSERT(CONFIG_USBH_MAX_UHC_MSG >= CONFIG_UHC_XFER_COUNT,
		     "USBH needs at least one completion slot per UHC transfer");
#endif

	k_sem_init(&priv->wake, 0, 1);
	k_thread_create(&priv->thread, priv->stack, K_KERNEL_STACK_SIZEOF(priv->stack),
			musb_worker, (void *)dev, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_name_set(&priv->thread, "musb_host");
}
