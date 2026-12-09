/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv USB 2.0 OTG device controller (Mentor MUSB core).
 *
 * The F1C100s/F1C200s MUSB block uses the sunxi register layout: the indexed
 * endpoint window starts at 0x80 and a two-byte hole precedes TXTYPE, so
 * TXTYPE is at 0x8c. The controller has four endpoint indices; every index
 * provides an IN and an OUT half. Endpoint 0 is shared by both directions.
 *
 * The driver uses the Zephyr UDC device-next API. Control transfers are
 * decoded when the SETUP packet arrives so that an OUT data packet which
 * arrives before the USB stack has queued its buffer is never mistaken for a
 * new SETUP packet. MUSB completes the status OUT stage automatically after
 * an IN data stage when DATAEND is set, which is advertised through the
 * out_ack capability.
 *
 * Reference sequence: CherryUSB port/musb/usb_dc_musb.c and the vendor
 * `drv_usb/usb_phy.c` used by this board; register layout cross-checked with
 * mainline Linux drivers/usb/musb/sunxi.c.
 */

#define DT_DRV_COMPAT allwinner_suniv_musb

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/drivers/usb/usb_phy_suniv.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>

#include "udc_common.h"

LOG_MODULE_REGISTER(udc_musb_suniv, CONFIG_UDC_MUSB_SUNIV_LOG_LEVEL);

#define MUSB_NUM_EPS		4U
#define MUSB_EP0_MPS		64U
#define MUSB_FIFO_ALIGN		8U

/* Global registers. */
#define MUSB_POWER		0x40U
#define MUSB_DEVCTL		0x41U
#define MUSB_EPIDX		0x42U
#define MUSB_VEND0		0x43U
#define MUSB_TXIS		0x44U
#define MUSB_RXIS		0x46U
#define MUSB_TXIE		0x48U
#define MUSB_RXIE		0x4aU
#define MUSB_IS			0x4cU
#define MUSB_IE			0x50U
#define MUSB_FADDR		0x98U

/* Indexed endpoint registers, selected through EPIDX. */
#define MUSB_TXMAXP		0x80U
#define MUSB_TXCSRL		0x82U
#define MUSB_TXCSRH		0x83U
#define MUSB_RXMAXP		0x84U
#define MUSB_RXCSRL		0x86U
#define MUSB_RXCSRH		0x87U
#define MUSB_RXCOUNT		0x88U
#define MUSB_TXFIFOSZ		0x90U
#define MUSB_RXFIFOSZ		0x94U
#define MUSB_TXFIFOADD		0x92U
#define MUSB_RXFIFOADD		0x96U

#define MUSB_FIFO(ep)		(0x00U + 4U * (ep))

/* POWER */
#define MUSB_POWER_SOFTCONN	BIT(6)
#define MUSB_POWER_HSENAB	BIT(5)
#define MUSB_POWER_HSMODE	BIT(4)
#define MUSB_POWER_RESUME	BIT(2)

/* DEVCTL */
#define MUSB_DEVCTL_FSDEV	BIT(6)
#define MUSB_DEVCTL_SESSION	BIT(0)

/* Interrupt status/enable */
#define MUSB_INTR_SUSPEND	BIT(0)
#define MUSB_INTR_RESUME	BIT(1)
#define MUSB_INTR_RESET		BIT(2)
#define MUSB_INTR_SOF		BIT(3)

/* EP0 control status (CSRL0). */
#define MUSB_CSRL0_RXRDY	BIT(0)
#define MUSB_CSRL0_TXRDY	BIT(1)
#define MUSB_CSRL0_STALLED	BIT(2)
#define MUSB_CSRL0_DATAEND	BIT(3)
#define MUSB_CSRL0_SETEND	BIT(4)
#define MUSB_CSRL0_SENDSTALL	BIT(5)
#define MUSB_CSRL0_RXRDYC	BIT(6)
#define MUSB_CSRL0_SETENDC	BIT(7)

/* Non-control TX endpoint (TXCSRL1). */
#define MUSB_TXCSRL1_TXRDY	BIT(0)
#define MUSB_TXCSRL1_FIFONE	BIT(1)
#define MUSB_TXCSRL1_UNDRN	BIT(2)
#define MUSB_TXCSRL1_FLUSH	BIT(3)
#define MUSB_TXCSRL1_STALL	BIT(4)
#define MUSB_TXCSRL1_STALLED	BIT(5)
#define MUSB_TXCSRL1_CLRDT	BIT(6)

/* Non-control RX endpoint (RXCSRL1). */
#define MUSB_RXCSRL1_RXRDY	BIT(0)
#define MUSB_RXCSRL1_FULL	BIT(1)
#define MUSB_RXCSRL1_OVER	BIT(2)
#define MUSB_RXCSRL1_FLUSH	BIT(3)
#define MUSB_RXCSRL1_STALL	BIT(5)
#define MUSB_RXCSRL1_STALLED	BIT(6)
#define MUSB_RXCSRL1_CLRDT	BIT(7)

#define MUSB_RXCSRH1_ISO	BIT(6)
#define MUSB_RXCSRH1_DISNYET	BIT(4)

#define MUSB_TXCSRH1_MODE	BIT(5)

#define MUSB_FIFO_MIN_SIZE	MUSB_EP0_MPS
#define MUSB_FIFO_MAX_MPS	1024U

enum musb_ep0_state {
	MUSB_EP0_SETUP,
	MUSB_EP0_IN_DATA,
	MUSB_EP0_OUT_DATA,
	MUSB_EP0_STATUS_IN,
	MUSB_EP0_STATUS_OUT,
};

enum musb_msg_type {
	MUSB_MSG_RESET,
	MUSB_MSG_SUSPEND,
	MUSB_MSG_RESUME,
	MUSB_MSG_EP0,
	MUSB_MSG_TX,
	MUSB_MSG_RX,
};

struct musb_msg {
	uint8_t type;
	uint8_t ep;
};

struct udc_musb_config {
	mem_addr_t base;
	uint32_t irqn;
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
	struct reset_dt_spec reset;
	const struct device *phy;
	struct udc_ep_config *in_eps;
	struct udc_ep_config *out_eps;
	k_thread_stack_t *thread_stack;
	size_t thread_stack_size;
};

struct udc_musb_data {
	struct k_msgq msgq;
	char msgq_buf[16U * sizeof(struct musb_msg)];
	struct k_thread thread;
	uint8_t setup[8];
	uint8_t ep0_state;
	bool ep0_in_busy;
	bool ep0_status_pending;
	bool ep0_data_pending;
	bool set_address_pending;
	uint8_t pending_address;
	uint16_t fifo_next;
	uint16_t fifo_alloc[2][MUSB_NUM_EPS];
	uint16_t fifo_size[2][MUSB_NUM_EPS];
};

static inline void musb_select_ep(mem_addr_t base, uint8_t ep)
{
	sys_write8(ep, base + MUSB_EPIDX);
}

static void musb_write_packet(mem_addr_t base, uint8_t ep, const uint8_t *buf, size_t len)
{
	mem_addr_t fifo = base + MUSB_FIFO(ep);

	if (((uintptr_t)buf & 0x3U) == 0U) {
		while (len >= 4U) {
			sys_write32(sys_get_le32(buf), fifo);
			buf += 4;
			len -= 4;
		}
	}

	while (len-- > 0U) {
		sys_write8(*buf++, fifo);
	}
}

static void musb_read_packet(mem_addr_t base, uint8_t ep, uint8_t *buf, size_t len)
{
	mem_addr_t fifo = base + MUSB_FIFO(ep);

	if (((uintptr_t)buf & 0x3U) == 0U) {
		while (len >= 4U) {
			sys_put_le32(sys_read32(fifo), buf);
			buf += 4;
			len -= 4;
		}
	}

	while (len-- > 0U) {
		*buf++ = sys_read8(fifo);
	}
}

static void musb_discard_packet(mem_addr_t base, uint8_t ep, size_t len)
{
	mem_addr_t fifo = base + MUSB_FIFO(ep);

	while (len-- > 0U) {
		(void)sys_read8(fifo);
	}
}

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

static void musb_fifo_reset(struct udc_musb_data *priv)
{
	priv->fifo_next = MUSB_EP0_MPS;

	for (uint8_t dir = 0U; dir < 2U; dir++) {
		for (uint8_t idx = 0U; idx < MUSB_NUM_EPS; idx++) {
			priv->fifo_alloc[dir][idx] = 0xffffU;
			priv->fifo_size[dir][idx] = 0U;
		}
	}
}

static void musb_ep0_fifo_config(mem_addr_t base)
{
	uint8_t code = musb_fifo_size_code(MUSB_EP0_MPS);

	musb_select_ep(base, 0);
	sys_write8(code, base + MUSB_TXFIFOSZ);
	sys_write16(0, base + MUSB_TXFIFOADD);
	sys_write8(code, base + MUSB_RXFIFOSZ);
	sys_write16(0, base + MUSB_RXFIFOADD);
}

static void musb_core_init(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	mem_addr_t base = cfg->base;

	musb_fifo_reset(priv);
	musb_select_ep(base, 0);

	sys_write8(0, base + MUSB_FADDR);
	sys_write8(0xff, base + MUSB_IS);
	sys_write16(0xffff, base + MUSB_TXIS);
	sys_write16(0xffff, base + MUSB_RXIS);
	sys_write16(0, base + MUSB_TXIE);
	sys_write16(0, base + MUSB_RXIE);
	sys_write8(0, base + MUSB_IE);

	/* FIFO (PIO) access; high-speed is enabled on connect. */
	sys_write8(0, base + MUSB_VEND0);
	sys_write8(0, base + MUSB_POWER);
	sys_write8(sys_read8(base + MUSB_DEVCTL) | MUSB_DEVCTL_SESSION,
		   base + MUSB_DEVCTL);

	musb_ep0_fifo_config(base);

	sys_write8(MUSB_INTR_RESET | MUSB_INTR_SUSPEND | MUSB_INTR_RESUME,
		   base + MUSB_IE);

	LOG_INF("MUSB EPINFO %02x RAMINFO %02x", sys_read8(base + 0x78),
		sys_read8(base + 0x79));
}

static struct udc_ep_config *musb_ep_cfg(const struct device *dev, uint8_t ep)
{
	return udc_get_ep_cfg(dev, ep);
}

static void musb_ep_flush(const struct device *dev, uint8_t ep)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t idx = USB_EP_GET_IDX(ep);

	musb_select_ep(cfg->base, idx);

	if (USB_EP_DIR_IS_IN(ep)) {
		if (idx == 0U) {
			sys_write8(MUSB_CSRL0_RXRDYC, cfg->base + MUSB_TXCSRL);
		} else {
			uint8_t csr = sys_read8(cfg->base + MUSB_TXCSRL);

			sys_write8(csr | MUSB_TXCSRL1_FLUSH | MUSB_TXCSRL1_CLRDT,
				   cfg->base + MUSB_TXCSRL);
		}
	} else {
		if (idx == 0U) {
			sys_write8(MUSB_CSRL0_RXRDYC, cfg->base + MUSB_TXCSRL);
		} else {
			uint8_t csr = sys_read8(cfg->base + MUSB_RXCSRL);

			sys_write8(csr | MUSB_RXCSRL1_FLUSH | MUSB_RXCSRL1_CLRDT,
				   cfg->base + MUSB_RXCSRL);
		}
	}
}

static void musb_ep0_decode_setup(struct udc_musb_data *priv)
{
	uint8_t bm_request_type = priv->setup[0];
	uint8_t b_request = priv->setup[1];
	uint16_t w_length = sys_get_le16(&priv->setup[6]);

	if ((bm_request_type & BIT(7)) != 0U) {
		priv->ep0_state = (w_length != 0U) ? MUSB_EP0_IN_DATA :
						    MUSB_EP0_STATUS_IN;
	} else {
		priv->ep0_state = (w_length != 0U) ? MUSB_EP0_OUT_DATA :
						    MUSB_EP0_STATUS_IN;
	}

	priv->ep0_status_pending = false;
	priv->ep0_data_pending = false;
	priv->set_address_pending = false;

	if (b_request == USB_SREQ_SET_ADDRESS) {
		priv->pending_address = priv->setup[2] & 0x7fU;
		priv->set_address_pending = true;
	}
}

static void musb_ep0_start_tx(const struct device *dev, struct net_buf *buf)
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

static void musb_ep0_status_in_start(const struct device *dev)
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
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *in_cfg = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	struct net_buf *buf;

	/* Apply SET_ADDRESS at the end of the status stage, as required by
	 * USB 2.0. The stack applies it again when it sees the completion.
	 */
	if (priv->set_address_pending) {
		sys_write8(priv->pending_address, cfg->base + MUSB_FADDR);
		priv->set_address_pending = false;
		LOG_DBG("address %u applied", priv->pending_address);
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
	size_t room;
	size_t len;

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

		room = net_buf_tailroom(buf);
		len = MIN(count, room);
		musb_read_packet(cfg->base, 0, net_buf_tail(buf), len);
		net_buf_add(buf, len);

		if (count < MUSB_EP0_MPS || len < count ||
		    buf->len >= buf->size) {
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

static void musb_ep0_irq(const struct device *dev)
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
		priv->ep0_state = MUSB_EP0_SETUP;
		priv->ep0_in_busy = false;
		priv->ep0_status_pending = false;
		priv->ep0_data_pending = false;
		priv->set_address_pending = false;
		csr0 = sys_read8(cfg->base + MUSB_TXCSRL);
	}

	if ((csr0 & MUSB_CSRL0_SETEND) != 0U) {
		/* A new SETUP ended the data stage before it completed. The
		 * stack cancels the obsolete buffer when it gets the setup.
		 */
		sys_write8(MUSB_CSRL0_SETENDC, cfg->base + MUSB_TXCSRL);
		priv->ep0_state = MUSB_EP0_SETUP;
		priv->ep0_in_busy = false;
		priv->ep0_status_pending = false;
		priv->ep0_data_pending = false;
		priv->set_address_pending = false;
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

static void musb_ep_tx_start(const struct device *dev, struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	struct net_buf *buf = udc_buf_peek(ep_cfg);
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	size_t len;

	if (buf == NULL) {
		return;
	}

	len = MIN(buf->len, udc_mps_ep_size(ep_cfg));
	musb_select_ep(cfg->base, idx);

	if (len > 0U) {
		musb_write_packet(cfg->base, idx, buf->data, len);
		buf->data += len;
		buf->len -= len;
	}

	sys_write8(MUSB_TXCSRL1_TXRDY, cfg->base + MUSB_TXCSRL);
	udc_ep_set_busy(ep_cfg, true);
}

static void musb_ep_tx_done(const struct device *dev, uint8_t idx)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_ep_config *ep_cfg = musb_ep_cfg(dev, USB_EP_DIR_IN | idx);
	struct net_buf *buf;

	if (ep_cfg == NULL) {
		return;
	}

	udc_ep_set_busy(ep_cfg, false);

	musb_select_ep(cfg->base, idx);
	if ((sys_read8(cfg->base + MUSB_TXCSRL) & MUSB_TXCSRL1_UNDRN) != 0U) {
		sys_write8(sys_read8(cfg->base + MUSB_TXCSRL) & ~MUSB_TXCSRL1_UNDRN,
			   cfg->base + MUSB_TXCSRL);
	}

	buf = udc_buf_peek(ep_cfg);
	if (buf == NULL) {
		return;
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

static void musb_ep_rx(const struct device *dev, uint8_t idx)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_ep_config *ep_cfg = musb_ep_cfg(dev, idx);
	struct net_buf *buf;
	uint16_t count;
	size_t room;
	size_t len;
	uint8_t csr;

	musb_select_ep(cfg->base, idx);
	csr = sys_read8(cfg->base + MUSB_RXCSRL);
	if ((csr & MUSB_RXCSRL1_RXRDY) == 0U) {
		return;
	}

	if (ep_cfg == NULL) {
		musb_discard_packet(cfg->base, idx, sys_read16(cfg->base + MUSB_RXCOUNT));
		sys_write8(csr & ~MUSB_RXCSRL1_RXRDY, cfg->base + MUSB_RXCSRL);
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
	len = MIN(count, room);

	musb_read_packet(cfg->base, idx, net_buf_tail(buf), len);
	net_buf_add(buf, len);

	/* Clear RXRDY after consuming the packet. */
	sys_write8(csr & ~MUSB_RXCSRL1_RXRDY, cfg->base + MUSB_RXCSRL);

	if (len < count) {
		LOG_WRN("ep 0x%02x packet %u truncated to %u", ep_cfg->addr,
			count, len);
	}

	if (count < udc_mps_ep_size(ep_cfg) || len < count ||
	    buf->len >= buf->size) {
		buf = udc_buf_get(ep_cfg);
		(void)udc_submit_ep_event(dev, buf, 0);
	}
}

static void musb_bus_reset(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);

	musb_select_ep(cfg->base, 0);
	sys_write8(0, cfg->base + MUSB_FADDR);
	sys_write16(BIT(0), cfg->base + MUSB_TXIE);
	sys_write16(0, cfg->base + MUSB_RXIE);
	sys_write8(0xff, cfg->base + MUSB_IS);
	sys_write16(0xffff, cfg->base + MUSB_TXIS);
	sys_write16(0xffff, cfg->base + MUSB_RXIS);

	priv->ep0_state = MUSB_EP0_SETUP;
	priv->ep0_in_busy = false;
	priv->ep0_status_pending = false;
	priv->ep0_data_pending = false;
	priv->set_address_pending = false;
	musb_fifo_reset(priv);

	for (uint8_t idx = 0U; idx < MUSB_NUM_EPS; idx++) {
		struct udc_ep_config *in_cfg = musb_ep_cfg(dev, USB_EP_DIR_IN | idx);
		struct udc_ep_config *out_cfg = musb_ep_cfg(dev, USB_EP_DIR_OUT | idx);

		if (in_cfg != NULL) {
			udc_ep_set_busy(in_cfg, false);
			in_cfg->stat.halted = false;
		}
		if (out_cfg != NULL) {
			udc_ep_set_busy(out_cfg, false);
			out_cfg->stat.halted = false;
		}

		if (idx == 0U) {
			continue;
		}

		musb_select_ep(cfg->base, idx);
		sys_write8(MUSB_TXCSRL1_FLUSH | MUSB_TXCSRL1_CLRDT,
			   cfg->base + MUSB_TXCSRL);
		sys_write8(MUSB_RXCSRL1_FLUSH | MUSB_RXCSRL1_CLRDT,
			   cfg->base + MUSB_RXCSRL);
	}

	LOG_INF("bus reset: POWER %02x DEVCTL %02x",
		sys_read8(cfg->base + MUSB_POWER),
		sys_read8(cfg->base + MUSB_DEVCTL));

	udc_set_suspended(dev, false);
	(void)udc_submit_event(dev, UDC_EVT_RESET, 0);
}

static void musb_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct musb_msg msg;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		k_msgq_get(&priv->msgq, &msg, K_FOREVER);
		udc_lock_internal(dev, K_FOREVER);

		switch (msg.type) {
		case MUSB_MSG_RESET:
			musb_bus_reset(dev);
			break;
		case MUSB_MSG_SUSPEND:
			udc_set_suspended(dev, true);
			(void)udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
			break;
		case MUSB_MSG_RESUME:
			udc_set_suspended(dev, false);
			(void)udc_submit_event(dev, UDC_EVT_RESUME, 0);
			break;
		case MUSB_MSG_EP0:
			musb_ep0_irq(dev);
			break;
		case MUSB_MSG_TX:
			musb_ep_tx_done(dev, msg.ep);
			break;
		case MUSB_MSG_RX:
			musb_ep_rx(dev, msg.ep);
			break;
		default:
			break;
		}

		udc_unlock_internal(dev);
	}
}

static void musb_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	uint8_t is = sys_read8(cfg->base + MUSB_IS);
	uint16_t txis = sys_read16(cfg->base + MUSB_TXIS);
	uint16_t rxis = sys_read16(cfg->base + MUSB_RXIS);
	struct musb_msg msg;

	if (is != 0U) {
		sys_write8(is, cfg->base + MUSB_IS);
	}

	if (txis != 0U) {
		sys_write16(txis, cfg->base + MUSB_TXIS);
	}

	if (rxis != 0U) {
		sys_write16(rxis, cfg->base + MUSB_RXIS);
	}

	if ((is & MUSB_INTR_RESET) != 0U) {
		msg = (struct musb_msg){.type = MUSB_MSG_RESET};
		(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
	}

	if ((is & MUSB_INTR_SUSPEND) != 0U) {
		msg = (struct musb_msg){.type = MUSB_MSG_SUSPEND};
		(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
	}

	if ((is & MUSB_INTR_RESUME) != 0U) {
		msg = (struct musb_msg){.type = MUSB_MSG_RESUME};
		(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
	}

	if ((txis & BIT(0)) != 0U) {
		msg = (struct musb_msg){.type = MUSB_MSG_EP0};
		(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
		txis &= ~BIT(0);
	}

	for (uint8_t idx = 1U; idx < MUSB_NUM_EPS; idx++) {
		if ((txis & BIT(idx)) != 0U) {
			msg = (struct musb_msg){.type = MUSB_MSG_TX, .ep = idx};
			(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
		}

		if ((rxis & BIT(idx)) != 0U) {
			msg = (struct musb_msg){.type = MUSB_MSG_RX, .ep = idx};
			(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
		}
	}
}

static int udc_musb_ep_enqueue(const struct device *dev,
			       struct udc_ep_config *ep_cfg,
			       struct net_buf *buf)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);

	udc_buf_put(ep_cfg, buf);

	if (idx == 0U) {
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
				struct musb_msg msg = {.type = MUSB_MSG_EP0};

				(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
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
			struct musb_msg msg = {.type = MUSB_MSG_RX, .ep = idx};

			(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
		}
	}

	return 0;
}

static int udc_musb_ep_dequeue(const struct device *dev,
			       struct udc_ep_config *ep_cfg)
{
	struct udc_musb_data *priv = udc_get_private(dev);

	musb_ep_flush(dev, ep_cfg->addr);
	udc_ep_set_busy(ep_cfg, false);

	if (USB_EP_GET_IDX(ep_cfg->addr) == 0U) {
		priv->ep0_in_busy = false;
		priv->ep0_status_pending = false;
		priv->ep0_data_pending = false;
		priv->set_address_pending = false;
		priv->ep0_state = MUSB_EP0_SETUP;
	}

	udc_ep_cancel_queued(dev, ep_cfg);

	return 0;
}

static int udc_musb_ep_set_halt(const struct device *dev,
				struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);
	uint8_t csr;

	musb_select_ep(cfg->base, idx);

	if (idx == 0U) {
		struct udc_musb_data *priv = udc_get_private(dev);

		sys_write8(MUSB_CSRL0_SENDSTALL | MUSB_CSRL0_RXRDYC,
			   cfg->base + MUSB_TXCSRL);
		priv->ep0_in_busy = false;
		priv->ep0_status_pending = false;
		priv->ep0_data_pending = false;
		priv->set_address_pending = false;
		priv->ep0_state = MUSB_EP0_SETUP;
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

static int udc_musb_ep_clear_halt(const struct device *dev,
				  struct udc_ep_config *ep_cfg)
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
		}
	} else {
		struct udc_musb_data *priv = udc_get_private(dev);

		csr = sys_read8(cfg->base + MUSB_RXCSRL);
		sys_write8((csr & ~(MUSB_RXCSRL1_STALL | MUSB_RXCSRL1_STALLED)) |
			   MUSB_RXCSRL1_CLRDT, cfg->base + MUSB_RXCSRL);

		if ((csr & MUSB_RXCSRL1_RXRDY) != 0U) {
			struct musb_msg msg = {.type = MUSB_MSG_RX, .ep = idx};

			(void)k_msgq_put(&priv->msgq, &msg, K_NO_WAIT);
		}
	}

	return 0;
}

static int udc_musb_ep_enable(const struct device *dev,
			      struct udc_ep_config *ep_cfg)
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

	if (mps > MUSB_FIFO_MAX_MPS) {
		return -ENOTSUP;
	}

	if (priv->fifo_alloc[dir][idx] == 0xffffU) {
		alloc_size = musb_fifo_round_up(mps);
		if (priv->fifo_next + alloc_size >
		    CONFIG_UDC_MUSB_SUNIV_FIFO_RAM_SIZE) {
			LOG_ERR("FIFO RAM exhausted for ep 0x%02x", ep_cfg->addr);
			return -ENOMEM;
		}

		offset = priv->fifo_next;
		priv->fifo_next += alloc_size;
		priv->fifo_alloc[dir][idx] = offset;
		priv->fifo_size[dir][idx] = alloc_size;
	} else {
		offset = priv->fifo_alloc[dir][idx];
		alloc_size = priv->fifo_size[dir][idx];
		if (mps > alloc_size) {
			LOG_ERR("ep 0x%02x needs %u B, FIFO is %u B",
				ep_cfg->addr, mps, alloc_size);
			return -ENOMEM;
		}
	}

	LOG_DBG("ep 0x%02x FIFO %u B @ %u", ep_cfg->addr, alloc_size, offset);

	musb_select_ep(cfg->base, idx);
	csr = musb_fifo_size_code(alloc_size);

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		sys_write8(csr, cfg->base + MUSB_TXFIFOSZ);
		sys_write16(offset / MUSB_FIFO_ALIGN, cfg->base + MUSB_TXFIFOADD);
	} else {
		sys_write8(csr, cfg->base + MUSB_RXFIFOSZ);
		sys_write16(offset / MUSB_FIFO_ALIGN, cfg->base + MUSB_RXFIFOADD);
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		sys_write16(mps, cfg->base + MUSB_TXMAXP);
		sys_write8(MUSB_TXCSRH1_MODE, cfg->base + MUSB_TXCSRH);

		csr = sys_read8(cfg->base + MUSB_TXCSRL);
		csr |= MUSB_TXCSRL1_CLRDT;
		if ((csr & MUSB_TXCSRL1_FIFONE) != 0U) {
			csr |= MUSB_TXCSRL1_FLUSH;
		}
		sys_write8(csr, cfg->base + MUSB_TXCSRL);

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
		sys_write8(MUSB_RXCSRL1_CLRDT | MUSB_RXCSRL1_FLUSH,
			   cfg->base + MUSB_RXCSRL);
		sys_write8(MUSB_RXCSRL1_CLRDT | MUSB_RXCSRL1_FLUSH,
			   cfg->base + MUSB_RXCSRL);

		sys_write16(sys_read16(cfg->base + MUSB_RXIE) | BIT(idx),
			    cfg->base + MUSB_RXIE);
	}

	return 0;
}

static int udc_musb_ep_disable(const struct device *dev,
			       struct udc_ep_config *ep_cfg)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t idx = USB_EP_GET_IDX(ep_cfg->addr);

	musb_select_ep(cfg->base, idx);

	if (idx == 0U) {
		sys_write16(sys_read16(cfg->base + MUSB_TXIE) & ~BIT(0),
			    cfg->base + MUSB_TXIE);
		sys_write16(sys_read16(cfg->base + MUSB_RXIE) & ~BIT(0),
			    cfg->base + MUSB_RXIE);
		return 0;
	}

	if (USB_EP_DIR_IS_IN(ep_cfg->addr)) {
		sys_write16(sys_read16(cfg->base + MUSB_TXIE) & ~BIT(idx),
			    cfg->base + MUSB_TXIE);
		sys_write8(MUSB_TXCSRL1_FLUSH, cfg->base + MUSB_TXCSRL);
	} else {
		sys_write16(sys_read16(cfg->base + MUSB_RXIE) & ~BIT(idx),
			    cfg->base + MUSB_RXIE);
		sys_write8(MUSB_RXCSRL1_FLUSH, cfg->base + MUSB_RXCSRL);
	}

	udc_ep_set_busy(ep_cfg, false);
	return 0;
}

static int udc_musb_set_address(const struct device *dev, const uint8_t addr)
{
	const struct udc_musb_config *cfg = dev->config;

	musb_select_ep(cfg->base, 0);
	sys_write8(addr & 0x7fU, cfg->base + MUSB_FADDR);

	return 0;
}

static int udc_musb_host_wakeup(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t power = sys_read8(cfg->base + MUSB_POWER);

	sys_write8(power | MUSB_POWER_RESUME, cfg->base + MUSB_POWER);
	k_msleep(10);
	sys_write8(power & ~MUSB_POWER_RESUME, cfg->base + MUSB_POWER);

	return 0;
}

static enum udc_bus_speed udc_musb_device_speed(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;

	if ((sys_read8(cfg->base + MUSB_POWER) & MUSB_POWER_HSMODE) != 0U) {
		return UDC_BUS_SPEED_HS;
	}

	return UDC_BUS_SPEED_FS;
}

static int udc_musb_init(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	int ret;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("USB clock controller not ready");
		return -ENODEV;
	}

	if (!device_is_ready(cfg->reset.dev)) {
		LOG_ERR("USB reset controller not ready");
		return -ENODEV;
	}

	if (!device_is_ready(cfg->phy)) {
		LOG_ERR("USB PHY not ready");
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_id);
	if (ret != 0) {
		LOG_ERR("cannot enable USB bus clock: %d", ret);
		return ret;
	}

	/* Pulse the controller reset so a device left connected by the BROM
	 * FEL code is disconnected before the application connects.
	 */
	(void)reset_line_assert_dt(&cfg->reset);
	k_msleep(1);
	ret = reset_line_deassert_dt(&cfg->reset);
	if (ret != 0) {
		LOG_ERR("cannot release USB bus reset: %d", ret);
		return ret;
	}

	ret = suniv_usb_phy_acquire(cfg->phy, SUNIV_USB_PHY_DEVICE);
	if (ret != 0) {
		LOG_ERR("cannot acquire USB PHY: %d", ret);
		return ret;
	}

	musb_core_init(dev);

	return 0;
}

static int udc_musb_enable(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *ep0_out = musb_ep_cfg(dev, USB_CONTROL_EP_OUT);
	struct udc_ep_config *ep0_in = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	int ret;

	priv->ep0_state = MUSB_EP0_SETUP;
	priv->ep0_in_busy = false;
	priv->ep0_status_pending = false;
	priv->ep0_data_pending = false;
	priv->set_address_pending = false;
	musb_fifo_reset(priv);

	if (!ep0_out->stat.enabled) {
		ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT,
					     USB_EP_TYPE_CONTROL, MUSB_EP0_MPS, 0);
		if (ret != 0) {
			return ret;
		}
	}

	if (!ep0_in->stat.enabled) {
		ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_IN,
					     USB_EP_TYPE_CONTROL, MUSB_EP0_MPS, 0);
		if (ret != 0) {
			return ret;
		}
	}

	sys_write8(0xff, cfg->base + MUSB_IS);
	sys_write16(0xffff, cfg->base + MUSB_TXIS);
	sys_write16(0xffff, cfg->base + MUSB_RXIS);
	sys_write8(MUSB_INTR_RESET | MUSB_INTR_SUSPEND | MUSB_INTR_RESUME,
		   cfg->base + MUSB_IE);
	sys_write8(sys_read8(cfg->base + MUSB_DEVCTL) | MUSB_DEVCTL_SESSION,
		   cfg->base + MUSB_DEVCTL);

	uint8_t power = sys_read8(cfg->base + MUSB_POWER);

	if (IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_HIGH_SPEED)) {
		power |= MUSB_POWER_HSENAB;
	} else {
		power &= ~MUSB_POWER_HSENAB;
	}
	power |= MUSB_POWER_SOFTCONN;
	sys_write8(power, cfg->base + MUSB_POWER);

	irq_enable(cfg->irqn);

	/* Connect last so that no reset or SETUP event can be missed. */
	ret = suniv_usb_phy_connect(cfg->phy);
	if (ret != 0) {
		irq_disable(cfg->irqn);
		return ret;
	}

	LOG_INF("MUSB POWER %02x DEVCTL %02x IS %02x IE %02x TXIE %04x",
		sys_read8(cfg->base + MUSB_POWER),
		sys_read8(cfg->base + MUSB_DEVCTL),
		sys_read8(cfg->base + MUSB_IS),
		sys_read8(cfg->base + MUSB_IE),
		sys_read16(cfg->base + MUSB_TXIE));

	LOG_DBG("enabled");
	return 0;
}

static int udc_musb_disable(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_ep_config *ep0_out = musb_ep_cfg(dev, USB_CONTROL_EP_OUT);
	struct udc_ep_config *ep0_in = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	int ret = 0;

	irq_disable(cfg->irqn);

	sys_write8(sys_read8(cfg->base + MUSB_POWER) & ~MUSB_POWER_SOFTCONN,
		   cfg->base + MUSB_POWER);
	suniv_usb_phy_disconnect(cfg->phy);
	sys_write8(0, cfg->base + MUSB_IE);
	sys_write16(0, cfg->base + MUSB_TXIE);
	sys_write16(0, cfg->base + MUSB_RXIE);

	if (ep0_out->stat.enabled) {
		ret = udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	}

	if (ep0_in->stat.enabled) {
		ret = udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);
	}

	return ret;
}

static int udc_musb_shutdown(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;

	(void)udc_musb_disable(dev);
	suniv_usb_phy_release(cfg->phy, SUNIV_USB_PHY_DEVICE);
	(void)clock_control_off(cfg->clock_dev, cfg->clock_id);

	return 0;
}

static void udc_musb_lock(const struct device *dev)
{
	(void)udc_lock_internal(dev, K_FOREVER);
}

static void udc_musb_unlock(const struct device *dev)
{
	(void)udc_unlock_internal(dev);
}

static const struct udc_api udc_musb_api = {
	.device_speed = udc_musb_device_speed,
	.ep_enqueue = udc_musb_ep_enqueue,
	.ep_dequeue = udc_musb_ep_dequeue,
	.ep_set_halt = udc_musb_ep_set_halt,
	.ep_clear_halt = udc_musb_ep_clear_halt,
	.ep_try_config = NULL,
	.ep_enable = udc_musb_ep_enable,
	.ep_disable = udc_musb_ep_disable,
	.host_wakeup = udc_musb_host_wakeup,
	.set_address = udc_musb_set_address,
	.test_mode = NULL,
	.enable = udc_musb_enable,
	.disable = udc_musb_disable,
	.init = udc_musb_init,
	.shutdown = udc_musb_shutdown,
	.lock = udc_musb_lock,
	.unlock = udc_musb_unlock,
};

static void udc_musb_ep_init(struct udc_ep_config *cfg, uint8_t addr)
{
	cfg->addr = addr;
	cfg->caps.in = USB_EP_DIR_IS_IN(addr);
	cfg->caps.out = USB_EP_DIR_IS_OUT(addr);

	if (USB_EP_GET_IDX(addr) == 0U) {
		cfg->caps.control = 1;
		cfg->caps.mps = MUSB_EP0_MPS;
	} else {
		cfg->caps.bulk = 1;
		cfg->caps.interrupt = 1;
		cfg->caps.iso = 1;
		cfg->caps.mps = MUSB_FIFO_MAX_MPS;
	}
}

#define UDC_MUSB_DEFINE(n)                                                         \
	K_THREAD_STACK_DEFINE(udc_musb_stack_##n, CONFIG_UDC_MUSB_SUNIV_STACK_SIZE); \
	static struct udc_ep_config udc_musb_in_ep_##n[MUSB_NUM_EPS];               \
	static struct udc_ep_config udc_musb_out_ep_##n[MUSB_NUM_EPS];              \
	static struct udc_musb_data udc_musb_priv_##n;                              \
	static struct udc_data udc_musb_data_##n = {                                \
		.mutex = Z_MUTEX_INITIALIZER(udc_musb_data_##n.mutex),              \
		.priv = &udc_musb_priv_##n,                                         \
	};                                                                          \
	static const struct udc_musb_config udc_musb_cfg_##n = {                    \
		.base = DT_INST_REG_ADDR(n),                                        \
		.irqn = DT_INST_IRQN(n),                                            \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                 \
		.clock_id = (clock_control_subsys_t)(uintptr_t)                     \
			    DT_INST_CLOCKS_CELL(n, clkid),                          \
		.reset = RESET_DT_SPEC_INST_GET(n),                                 \
		.phy = DEVICE_DT_GET(DT_INST_PHANDLE(n, phys)),                     \
		.in_eps = udc_musb_in_ep_##n,                                       \
		.out_eps = udc_musb_out_ep_##n,                                     \
		.thread_stack = udc_musb_stack_##n,                                 \
		.thread_stack_size = K_THREAD_STACK_SIZEOF(udc_musb_stack_##n),     \
	};                                                                          \
	static int udc_musb_preinit_##n(const struct device *dev)                   \
	{                                                                           \
		const struct udc_musb_config *cfg = dev->config;                    \
		struct udc_musb_data *priv = udc_get_private(dev);                  \
		int ret;                                                            \
		for (uint8_t i = 0U; i < MUSB_NUM_EPS; i++) {                       \
			udc_musb_ep_init(&cfg->in_eps[i], USB_EP_DIR_IN | i);       \
			ret = udc_register_ep(dev, &cfg->in_eps[i]);                \
			if (ret != 0) {                                             \
				return ret;                                         \
			}                                                           \
			udc_musb_ep_init(&cfg->out_eps[i], USB_EP_DIR_OUT | i);     \
			ret = udc_register_ep(dev, &cfg->out_eps[i]);               \
			if (ret != 0) {                                             \
				return ret;                                         \
			}                                                           \
		}                                                                   \
		udc_musb_data_##n.caps.rwup = true;                                 \
		udc_musb_data_##n.caps.out_ack = true;                              \
		udc_musb_data_##n.caps.addr_before_status = false;                  \
		udc_musb_data_##n.caps.can_detect_vbus = false;                     \
		udc_musb_data_##n.caps.hs =                                         \
			IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_HIGH_SPEED);              \
		udc_musb_data_##n.caps.mps0 = UDC_MPS0_64;                          \
		k_msgq_init(&priv->msgq, priv->msgq_buf, sizeof(struct musb_msg),   \
			    ARRAY_SIZE(priv->msgq_buf) / sizeof(struct musb_msg));  \
		k_thread_create(&priv->thread, cfg->thread_stack,                   \
				cfg->thread_stack_size, musb_thread,                \
				(void *)dev, NULL, NULL,                            \
				K_PRIO_COOP(CONFIG_UDC_MUSB_SUNIV_THREAD_PRIORITY), \
				K_ESSENTIAL, K_NO_WAIT);                            \
		k_thread_name_set(&priv->thread, dev->name);                        \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), musb_isr,    \
			    DEVICE_DT_INST_GET(n), 0);                              \
		return 0;                                                           \
	}                                                                           \
	DEVICE_DT_INST_DEFINE(n, udc_musb_preinit_##n, NULL, &udc_musb_data_##n,    \
			      &udc_musb_cfg_##n, POST_KERNEL,                       \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &udc_musb_api);

DT_INST_FOREACH_STATUS_OKAY(UDC_MUSB_DEFINE)
