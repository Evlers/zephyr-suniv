/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv USB 2.0 OTG host controller (Mentor MUSB core).
 *
 * This driver implements the Zephyr UHC interface for the F1C100s/F1C200s
 * MUSB block in host mode. It shares the register layout with the UDC driver
 * in drivers/usb/udc: the indexed endpoint window starts at 0x80, TXTYPE is
 * at 0x8c because of the two-byte hole, and the FIFO for channel N is at
 * 0x00 + 4 * N.
 *
 * The controller is used in PIO mode. Transfers are executed synchronously in
 * uhc_ep_enqueue(), which runs under the UHC driver mutex. This keeps the
 * driver small and is sufficient for control and bulk traffic; there is no
 * DMA channel management. Root port connect and disconnect are reported from
 * a delayed work item so that the bus reset has finished before the host
 * stack starts enumerating.
 *
 * The register sequences are derived from mainline Linux
 * drivers/usb/musb/musb_host.c and musb_virthub.c, cross-checked with the
 * CherryUSB port/musb/usb_hc_musb.c used by the F101 vendor tree.
 */

#define DT_DRV_COMPAT allwinner_suniv_musb

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/drivers/usb/usb_phy_suniv.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>

#include "uhc_common.h"

LOG_MODULE_REGISTER(uhc_musb_suniv, CONFIG_UHC_MUSB_SUNIV_LOG_LEVEL);

#define MUSB_EP0_MPS		64U
#define MUSB_FIFO_ALIGN		8U
#define MUSB_CHANNELS		4U
#define MUSB_PACKET_MAX		1024U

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
#define MUSB_FRAME		0x54U
#define MUSB_FADDR		0x98U

/* Indexed window registers. */
#define MUSB_TXMAXP		0x80U
#define MUSB_CSRL0		0x82U
#define MUSB_TXCSRL		0x82U
#define MUSB_TXCSRH		0x83U
#define MUSB_RXMAXP		0x84U
#define MUSB_RXCSRL		0x86U
#define MUSB_RXCSRH		0x87U
#define MUSB_RXCOUNT		0x88U
#define MUSB_NAKLMT		0x8bU
#define MUSB_TXTYPE		0x8cU
#define MUSB_TXINTERVAL		0x8dU
#define MUSB_RXTYPE		0x8eU
#define MUSB_RXINTERVAL		0x8fU
#define MUSB_TXFIFOSZ		0x90U
#define MUSB_TXFIFOADD		0x92U
#define MUSB_RXFIFOSZ		0x94U
#define MUSB_RXFIFOADD		0x96U
#define MUSB_TXFUNCADDR		0x98U
#define MUSB_TXHUBADDR		0x9aU
#define MUSB_TXHUBPORT		0x9bU
#define MUSB_RXFUNCADDR		0x9cU
#define MUSB_RXHUBADDR		0x9eU
#define MUSB_RXHUBPORT		0x9fU

#define MUSB_FIFO(ep)		(0x00U + 4U * (ep))

/* POWER */
#define MUSB_POWER_ISOUPDATE	BIT(7)
#define MUSB_POWER_SOFTCONN	BIT(6)
#define MUSB_POWER_HSENAB	BIT(5)
#define MUSB_POWER_HSMODE	BIT(4)
#define MUSB_POWER_RESET	BIT(3)
#define MUSB_POWER_RESUME	BIT(2)
#define MUSB_POWER_SUSPENDM	BIT(1)

/* DEVCTL */
#define MUSB_DEVCTL_BDEVICE	BIT(7)
#define MUSB_DEVCTL_LSDEV	BIT(5)
#define MUSB_DEVCTL_FSDEV	BIT(6)
#define MUSB_DEVCTL_HM		BIT(2)
#define MUSB_DEVCTL_SESSION	BIT(0)

/* Interrupt status/enable. */
#define MUSB_INTR_SUSPEND	BIT(0)
#define MUSB_INTR_RESUME	BIT(1)
#define MUSB_INTR_SOF		BIT(3)
#define MUSB_INTR_CONNECT	BIT(4)
#define MUSB_INTR_DISCONNECT	BIT(5)
#define MUSB_INTR_VBUSERROR	BIT(7)

/* Host EP0 control status (CSRL0). */
#define MUSB_CSR0_TXRDY		BIT(1)
#define MUSB_CSR0_RXRDY		BIT(0)
#define MUSB_CSR0_STALLED	BIT(2)
#define MUSB_CSR0_SETUP		BIT(3)
#define MUSB_CSR0_ERROR		BIT(4)
#define MUSB_CSR0_REQPKT	BIT(5)
#define MUSB_CSR0_STATUS	BIT(6)
#define MUSB_CSR0_NAKTO		BIT(7)

/* Host TX channel status (TXCSRL). */
#define MUSB_TXCSRL_TXRDY	BIT(0)
#define MUSB_TXCSRL_FIFONE	BIT(1)
#define MUSB_TXCSRL_ERROR	BIT(2)
#define MUSB_TXCSRL_FLUSH	BIT(3)
#define MUSB_TXCSRL_STALLED	BIT(5)
#define MUSB_TXCSRL_NAKTO	BIT(7)
#define MUSB_TXCSRH_MODE	BIT(5)

/* Host RX channel status (RXCSRL). */
#define MUSB_RXCSRL_RXRDY	BIT(0)
#define MUSB_RXCSRL_ERROR	BIT(2)
#define MUSB_RXCSRL_NAKTO	BIT(3)
#define MUSB_RXCSRL_REQPKT	BIT(5)
#define MUSB_RXCSRL_STALLED	BIT(6)

/* TXTYPE/RXTYPE speed field. */
#define MUSB_TYPE_SPEED_HS	0x40U
#define MUSB_TYPE_SPEED_FS	0x80U
#define MUSB_TYPE_SPEED_LS	0xc0U
#define MUSB_TYPE_PROTO_BULK	0x20U
#define MUSB_TYPE_PROTO_INT	0x30U

#define MUSB_TRANSFER_TIMEOUT_MS	1000U
#define MUSB_NAK_RETRY_MS		500U
#define MUSB_PORT_RESET_MS		50U
#define MUSB_CONNECT_DEBOUNCE_MS	100U
#define MUSB_VBUSERR_RETRY_COUNT	3U
#define MUSB_SESSION_POLL_MS		1000U

enum musb_uhc_flags {
	MUSB_UHC_CONNECTED,
	MUSB_UHC_CONNECT_PENDING,
	MUSB_UHC_REMOVED_PENDING,
};

struct musb_uhc_config {
	mem_addr_t base;
	mem_addr_t phy_regs;
	uint32_t irqn;
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
	struct reset_dt_spec reset;
	const struct device *phy;
};

struct musb_uhc_priv {
	const struct device *dev;
	struct k_work_delayable port_work;
	struct k_work_delayable session_work;
	atomic_t flags;
	enum usb_device_speed speed;
	uint8_t vbuserr_retry;
	bool enabled;
	uint8_t packet[MUSB_PACKET_MAX] __aligned(4);
};

static inline void musb_select_ch(mem_addr_t base, uint8_t ch)
{
	sys_write8(ch, base + MUSB_EPIDX);
}

static void musb_write_packet(mem_addr_t base, uint8_t ch, const uint8_t *buf,
			      size_t len)
{
	mem_addr_t fifo = base + MUSB_FIFO(ch);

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

static void musb_read_packet(mem_addr_t base, uint8_t ch, uint8_t *buf,
			     size_t len)
{
	mem_addr_t fifo = base + MUSB_FIFO(ch);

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
static int musb_fifo_config(mem_addr_t base, uint8_t ch, uint16_t mps,
			    bool out)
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
	uint8_t ch = USB_EP_GET_IDX(xfer->ep);
	uint8_t type = musb_speed_bits(priv->speed) |
		       musb_proto_bits(xfer->type) |
		       (xfer->ep & 0x0fU);

	musb_select_ch(base, ch);
	sys_write8(0xff, base + MUSB_NAKLMT);

	if (out) {
		sys_write16(xfer->mps, base + MUSB_TXMAXP);
		sys_write8(type, base + MUSB_TXTYPE);
		sys_write8((uint8_t)xfer->interval, base + MUSB_TXINTERVAL);
		sys_write8(xfer->udev->addr, base + MUSB_TXFUNCADDR);
		sys_write8(0, base + MUSB_TXHUBADDR);
		sys_write8(0, base + MUSB_TXHUBPORT);
		sys_write8(sys_read8(base + MUSB_TXCSRH) | MUSB_TXCSRH_MODE,
			   base + MUSB_TXCSRH);
	} else {
		sys_write16(xfer->mps, base + MUSB_RXMAXP);
		sys_write8(type, base + MUSB_RXTYPE);
		sys_write8((uint8_t)xfer->interval, base + MUSB_RXINTERVAL);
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

static int musb_wait_tx_done(mem_addr_t base, uint32_t timeout_ms)
{
	uint32_t deadline = k_uptime_get_32() + timeout_ms;

	while (true) {
		uint8_t csr = sys_read8(base + MUSB_TXCSRL);

		if ((csr & MUSB_TXCSRL_STALLED) != 0U) {
			sys_write8(0, base + MUSB_TXCSRL);
			return -EPIPE;
		}
		if ((csr & MUSB_TXCSRL_ERROR) != 0U) {
			sys_write8(0, base + MUSB_TXCSRL);
			return -EIO;
		}
		if ((csr & MUSB_TXCSRL_NAKTO) != 0U) {
			sys_write8(csr & ~MUSB_TXCSRL_NAKTO,
				   base + MUSB_TXCSRL);
			return -EAGAIN;
		}
		if ((csr & MUSB_TXCSRL_TXRDY) == 0U) {
			return 0;
		}
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			sys_write8(0, base + MUSB_TXCSRL);
			return -ETIMEDOUT;
		}

		k_msleep(1);
	}
}

/*
 * EP0 has different status bits from the bulk channels, so TXPKTRDY must be
 * polled through a CSRL0-specific helper.
 */
static int musb_ep0_wait_tx_done(mem_addr_t base, uint32_t timeout_ms)
{
	uint32_t deadline = k_uptime_get_32() + timeout_ms;

	while (true) {
		uint8_t csr = sys_read8(base + MUSB_CSRL0);

		if ((csr & (MUSB_CSR0_STALLED | MUSB_CSR0_ERROR)) != 0U) {
			sys_write8(0, base + MUSB_CSRL0);
			return -EIO;
		}
		if ((csr & MUSB_CSR0_NAKTO) != 0U) {
			sys_write8(csr & ~MUSB_CSR0_NAKTO, base + MUSB_CSRL0);
			return -EAGAIN;
		}
		if ((csr & MUSB_CSR0_TXRDY) == 0U) {
			return 0;
		}
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			sys_write8(0, base + MUSB_CSRL0);
			return -ETIMEDOUT;
		}

		k_msleep(1);
	}
}

static int musb_wait_rx_ready(mem_addr_t base, uint32_t timeout_ms,
			      uint16_t *count)
{
	uint32_t deadline = k_uptime_get_32() + timeout_ms;

	while (true) {
		uint8_t csr = sys_read8(base + MUSB_RXCSRL);

		if ((csr & MUSB_RXCSRL_STALLED) != 0U) {
			sys_write8(0, base + MUSB_RXCSRL);
			return -EPIPE;
		}
		if ((csr & MUSB_RXCSRL_ERROR) != 0U) {
			sys_write8(0, base + MUSB_RXCSRL);
			return -EIO;
		}
		if ((csr & MUSB_RXCSRL_NAKTO) != 0U) {
			sys_write8(csr & ~MUSB_RXCSRL_NAKTO,
				   base + MUSB_RXCSRL);
			return -EAGAIN;
		}
		if ((csr & MUSB_RXCSRL_RXRDY) != 0U) {
			*count = sys_read16(base + MUSB_RXCOUNT);
			return 0;
		}
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			sys_write8(0, base + MUSB_RXCSRL);
			return -ETIMEDOUT;
		}

		k_msleep(1);
	}
}

static int musb_bulk_out(const struct device *dev,
			 struct uhc_transfer *const xfer)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint8_t ch = USB_EP_GET_IDX(xfer->ep);
	size_t total = net_buf_total_len(xfer->buf);
	size_t offset = 0U;
	uint32_t nak_deadline;

	if (musb_fifo_config(base, ch, xfer->mps, true) != 0) {
		return -ENOMEM;
	}

	musb_channel_config(dev, xfer, true);

	while (offset < total) {
		size_t chunk = MIN((size_t)xfer->mps, total - offset);
		int ret;

		net_buf_linearize(priv->packet, sizeof(priv->packet), xfer->buf,
				  offset, chunk);
		musb_write_packet(base, ch, priv->packet, chunk);

		musb_select_ch(base, ch);
		sys_write8(MUSB_TXCSRL_TXRDY, base + MUSB_TXCSRL);

		nak_deadline = k_uptime_get_32() + MUSB_NAK_RETRY_MS;
		do {
			ret = musb_wait_tx_done(base, MUSB_TRANSFER_TIMEOUT_MS);
			if (ret == -EAGAIN) {
				if (!atomic_test_bit(&priv->flags,
						     MUSB_UHC_CONNECTED) ||
				    (int32_t)(k_uptime_get_32() - nak_deadline) >= 0) {
					return -ECONNRESET;
				}
				/* Flush the timed-out packet and reload it. */
				sys_write8(MUSB_TXCSRL_FLUSH,
					   base + MUSB_TXCSRL);
				k_busy_wait(50);
				musb_write_packet(base, ch, priv->packet, chunk);
				sys_write8(MUSB_TXCSRL_TXRDY,
					   base + MUSB_TXCSRL);
			}
		} while (ret == -EAGAIN);

		if (ret != 0) {
			return ret;
		}

		offset += chunk;
	}

	return 0;
}

static int musb_bulk_in(const struct device *dev,
			struct uhc_transfer *const xfer)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint8_t ch = USB_EP_GET_IDX(xfer->ep);
	size_t capacity = net_buf_total_tailroom(xfer->buf);
	size_t received = 0U;
	uint32_t nak_deadline;

	if (musb_fifo_config(base, ch, xfer->mps, false) != 0) {
		return -ENOMEM;
	}

	musb_channel_config(dev, xfer, false);

	while (received < capacity) {
		uint16_t count = 0U;
		int ret;

		musb_select_ch(base, ch);
		sys_write8(MUSB_RXCSRL_REQPKT, base + MUSB_RXCSRL);

		nak_deadline = k_uptime_get_32() + MUSB_NAK_RETRY_MS;
		do {
			ret = musb_wait_rx_ready(base, MUSB_TRANSFER_TIMEOUT_MS,
						 &count);
			if (ret == -EAGAIN) {
				if (!atomic_test_bit(&priv->flags,
						     MUSB_UHC_CONNECTED) ||
				    (int32_t)(k_uptime_get_32() - nak_deadline) >= 0) {
					return -ECONNRESET;
				}
				sys_write8(MUSB_RXCSRL_REQPKT,
					   base + MUSB_RXCSRL);
			}
		} while (ret == -EAGAIN);

		if (ret != 0) {
			return ret;
		}

		if (count > capacity - received) {
			/* Drain the packet so the channel is left clean. */
			musb_read_packet(base, ch, priv->packet,
					 MIN(count, (uint16_t)sizeof(priv->packet)));
			sys_write8(sys_read8(base + MUSB_RXCSRL) &
				   ~MUSB_RXCSRL_RXRDY, base + MUSB_RXCSRL);
			return -EMSGSIZE;
		}

		if (count > net_buf_tailroom(xfer->buf)) {
			return -EMSGSIZE;
		}

		uint8_t *dst = net_buf_add(xfer->buf, count);

		musb_read_packet(base, ch, dst, count);
		sys_write8(sys_read8(base + MUSB_RXCSRL) & ~MUSB_RXCSRL_RXRDY,
			   base + MUSB_RXCSRL);

		received += count;

		if (count < xfer->mps) {
			break;
		}
	}

	return 0;
}

static int musb_ep0_wait_status_in(mem_addr_t base)
{
	uint32_t deadline = k_uptime_get_32() + MUSB_TRANSFER_TIMEOUT_MS;

	while (true) {
		uint8_t csr = sys_read8(base + MUSB_CSRL0);

		if ((csr & (MUSB_CSR0_STALLED | MUSB_CSR0_ERROR |
			    MUSB_CSR0_NAKTO)) != 0U) {
			sys_write8(0, base + MUSB_CSRL0);
			return -EIO;
		}
		if ((csr & MUSB_CSR0_RXRDY) != 0U) {
			sys_write8(csr & ~(MUSB_CSR0_RXRDY | MUSB_CSR0_STATUS),
				   base + MUSB_CSRL0);
			return 0;
		}
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			sys_write8(0, base + MUSB_CSRL0);
			return -ETIMEDOUT;
		}

		k_msleep(1);
	}
}

static int musb_ep0_status_out(mem_addr_t base)
{
	uint32_t deadline = k_uptime_get_32() + MUSB_TRANSFER_TIMEOUT_MS;

	sys_write8(MUSB_CSR0_STATUS | MUSB_CSR0_TXRDY, base + MUSB_CSRL0);

	while (true) {
		uint8_t csr = sys_read8(base + MUSB_CSRL0);

		if ((csr & (MUSB_CSR0_STALLED | MUSB_CSR0_ERROR |
			    MUSB_CSR0_NAKTO)) != 0U) {
			sys_write8(0, base + MUSB_CSRL0);
			return -EIO;
		}
		if ((csr & MUSB_CSR0_TXRDY) == 0U) {
			return 0;
		}
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			sys_write8(0, base + MUSB_CSRL0);
			return -ETIMEDOUT;
		}

		k_msleep(1);
	}
}

static int musb_ep0_data_in(const struct device *dev,
			    struct uhc_transfer *const xfer, uint16_t length)
{
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	uint16_t remaining = length;

	while (remaining > 0U) {
		uint32_t deadline = k_uptime_get_32() + MUSB_TRANSFER_TIMEOUT_MS;
		uint16_t count;
		int ret;

		sys_write8(MUSB_CSR0_REQPKT, base + MUSB_CSRL0);

		while (true) {
			uint8_t csr = sys_read8(base + MUSB_CSRL0);

			if ((csr & (MUSB_CSR0_STALLED | MUSB_CSR0_ERROR)) != 0U) {
				sys_write8(0, base + MUSB_CSRL0);
				return -EIO;
			}
			if ((csr & MUSB_CSR0_NAKTO) != 0U) {
				sys_write8(csr & ~MUSB_CSR0_NAKTO,
					   base + MUSB_CSRL0);
				ret = -EAGAIN;
				break;
			}
			if ((csr & MUSB_CSR0_RXRDY) != 0U) {
				ret = 0;
				break;
			}
			if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
				LOG_WRN("EP0 IN timeout: CSRL0 %02x RXCOUNT %u "
					"remaining %u", csr,
					sys_read16(base + MUSB_RXCOUNT),
					remaining);
				sys_write8(0, base + MUSB_CSRL0);
				return -ETIMEDOUT;
			}

			k_msleep(1);
		}

		if (ret == -EAGAIN) {
			continue;
		}

		count = sys_read16(base + MUSB_RXCOUNT);
		if (count > remaining) {
			count = remaining;
		}
		if (count > net_buf_tailroom(xfer->buf)) {
			sys_write8(sys_read8(base + MUSB_CSRL0) &
				   ~MUSB_CSR0_RXRDY, base + MUSB_CSRL0);
			return -EMSGSIZE;
		}

		uint8_t *dst = net_buf_add(xfer->buf, count);

		musb_read_packet(base, 0, dst, count);
		sys_write8(sys_read8(base + MUSB_CSRL0) & ~MUSB_CSR0_RXRDY,
			   base + MUSB_CSRL0);

		remaining -= count;
		if (count < xfer->mps) {
			break;
		}
	}

	return 0;
}

static int musb_ep0_data_out(const struct device *dev,
			     struct uhc_transfer *const xfer, uint16_t length)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	size_t offset = 0U;

	while (offset < length) {
		size_t chunk = MIN((size_t)xfer->mps, length - offset);
		int ret;

		net_buf_linearize(priv->packet, sizeof(priv->packet), xfer->buf,
				  offset, chunk);
		musb_write_packet(base, 0, priv->packet, chunk);

		uint32_t nak_deadline = k_uptime_get_32() + MUSB_NAK_RETRY_MS;

		sys_write8(MUSB_CSR0_TXRDY, base + MUSB_CSRL0);

		do {
			ret = musb_ep0_wait_tx_done(base,
						    MUSB_TRANSFER_TIMEOUT_MS);
			if (ret == -EAGAIN) {
				if ((int32_t)(k_uptime_get_32() - nak_deadline) >= 0) {
					return -ECONNRESET;
				}
				sys_write8(MUSB_CSR0_TXRDY, base + MUSB_CSRL0);
			}
		} while (ret == -EAGAIN);

		if (ret != 0) {
			return ret;
		}

		offset += chunk;
	}

	return 0;
}

static int musb_control_transfer(const struct device *dev,
				 struct uhc_transfer *const xfer)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	const uint8_t *setup = xfer->setup_pkt;
	uint16_t length = (uint16_t)setup[6] | ((uint16_t)setup[7] << 8);
	bool dir_in = (setup[0] & 0x80U) != 0U;
	int ret;

	LOG_DBG("EP0 setup %02x %02x value %02x%02x index %02x%02x len %u "
		"speed %d", setup[0], setup[1], setup[3], setup[2], setup[5],
		setup[4], length, priv->speed);

	if (musb_fifo_config(base, 0, MUSB_EP0_MPS, true) != 0 ||
	    musb_fifo_config(base, 0, MUSB_EP0_MPS, false) != 0) {
		return -ENOMEM;
	}

	musb_select_ch(base, 0);
	sys_write8(musb_speed_bits(priv->speed), base + MUSB_TXTYPE);
	sys_write8(xfer->udev->addr, base + MUSB_TXFUNCADDR);
	sys_write8(0, base + MUSB_TXHUBADDR);
	sys_write8(0, base + MUSB_TXHUBPORT);
	sys_write8(0, base + MUSB_CSRL0);

	musb_write_packet(base, 0, setup, 8);
	sys_write8(MUSB_CSR0_SETUP | MUSB_CSR0_TXRDY, base + MUSB_CSRL0);

	/* Wait for the setup packet to leave the FIFO. */
	{
		uint32_t deadline = k_uptime_get_32() +
				    MUSB_TRANSFER_TIMEOUT_MS;

		while (true) {
			uint8_t csr = sys_read8(base + MUSB_CSRL0);

			if ((csr & (MUSB_CSR0_STALLED | MUSB_CSR0_ERROR)) != 0U) {
				LOG_ERR("EP0 setup failed: CSRL0 %02x", csr);
				sys_write8(0, base + MUSB_CSRL0);
				return -EIO;
			}
			if ((csr & MUSB_CSR0_NAKTO) != 0U) {
				sys_write8(csr & ~MUSB_CSR0_NAKTO,
					   base + MUSB_CSRL0);
				continue;
			}
			if ((csr & MUSB_CSR0_TXRDY) == 0U) {
				break;
			}
			if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
				LOG_ERR("EP0 setup timeout: CSRL0 %02x RXCOUNT %u",
					csr, sys_read16(base + MUSB_RXCOUNT));
				sys_write8(0, base + MUSB_CSRL0);
				return -ETIMEDOUT;
			}

			k_msleep(1);
		}
	}

	if (length == 0U) {
		sys_write8(MUSB_CSR0_STATUS | MUSB_CSR0_REQPKT,
			   base + MUSB_CSRL0);
		return musb_ep0_wait_status_in(base);
	}

	if (dir_in) {
		ret = musb_ep0_data_in(dev, xfer, length);
		if (ret != 0) {
			return ret;
		}

		return musb_ep0_status_out(base);
	}

	ret = musb_ep0_data_out(dev, xfer, length);
	if (ret != 0) {
		return ret;
	}

	sys_write8(MUSB_CSR0_STATUS | MUSB_CSR0_REQPKT, base + MUSB_CSRL0);

	return musb_ep0_wait_status_in(base);
}

static void musb_port_reset_locked(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint8_t power;
	uint8_t devctl;

	power = sys_read8(base + MUSB_POWER) & 0xf0U;
	sys_write8(power | MUSB_POWER_RESET, base + MUSB_POWER);
	k_msleep(MUSB_PORT_RESET_MS);

	/*
	 * Follow the sunxi MUSB glue: squelch is disabled only around the
	 * reset release, then enabled again immediately. Do not re-apply the
	 * forced ID/VBUS state or write POWER again here; the PHY force bits
	 * are not cleared by POWER.RESET, and the extra writes stop the host
	 * frame timer (FRAME/SOF never resume).
	 */
	suniv_usb_phy_set_squelch_detect(cfg->phy, false);
	sys_write8(power & ~MUSB_POWER_RESET, base + MUSB_POWER);
	suniv_usb_phy_set_squelch_detect(cfg->phy, true);

	/* Give the device time to recover from reset before enumerating. */
	k_msleep(20);

	power = sys_read8(base + MUSB_POWER);
	devctl = sys_read8(base + MUSB_DEVCTL);

	if ((power & MUSB_POWER_HSMODE) != 0U) {
		priv->speed = USB_SPEED_SPEED_HS;
	} else if ((devctl & MUSB_DEVCTL_LSDEV) != 0U) {
		priv->speed = USB_SPEED_SPEED_LS;
	} else {
		priv->speed = USB_SPEED_SPEED_FS;
	}

	priv->vbuserr_retry = MUSB_VBUSERR_RETRY_COUNT;

	LOG_INF("port reset: POWER %02x DEVCTL %02x FRAME %04x speed %d",
		power, devctl, sys_read16(base + MUSB_FRAME), priv->speed);
}

/*
 * A hot-plug disconnect can clear DEVCTL.SESSION and return the OTG state
 * machine to B_IDLE. Re-create the boot-time host session before resetting
 * the port: end the stale session, pulse VBUS through the PHY, set the host
 * power bits and start a new session.
 */
static int musb_host_session_restore(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	uint32_t deadline;
	uint8_t devctl;
	uint8_t power;
	int ret;

	devctl = sys_read8(base + MUSB_DEVCTL);
	if ((devctl & (MUSB_DEVCTL_BDEVICE | MUSB_DEVCTL_SESSION)) ==
	    MUSB_DEVCTL_SESSION) {
		return 0;
	}

	LOG_DBG("restoring host session: DEVCTL %02x", devctl);

	if ((devctl & MUSB_DEVCTL_SESSION) != 0U) {
		sys_write8(devctl & ~MUSB_DEVCTL_SESSION, base + MUSB_DEVCTL);
	}

	ret = suniv_usb_phy_restore_host(cfg->phy);
	if (ret != 0) {
		return ret;
	}

	power = sys_read8(base + MUSB_POWER);
	power &= ~(MUSB_POWER_SOFTCONN | MUSB_POWER_HSMODE |
		   MUSB_POWER_RESET | MUSB_POWER_RESUME |
		   MUSB_POWER_SUSPENDM);
	power |= MUSB_POWER_HSENAB | MUSB_POWER_ISOUPDATE;
	sys_write8(power, base + MUSB_POWER);

	devctl = sys_read8(base + MUSB_DEVCTL);
	sys_write8(devctl | MUSB_DEVCTL_SESSION, base + MUSB_DEVCTL);

	deadline = k_uptime_get_32() + 200U;
	while ((sys_read8(base + MUSB_DEVCTL) & MUSB_DEVCTL_BDEVICE) != 0U) {
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			LOG_ERR("host session did not start, DEVCTL %02x",
				sys_read8(base + MUSB_DEVCTL));
			return -ETIMEDOUT;
		}
		k_msleep(1);
	}

	return 0;
}

/*
 * The MUSB core stops reporting host connect/disconnect interrupts once its
 * OTG state machine falls back to B_IDLE, so a lost session cannot be fixed
 * from the interrupt path alone. Poll DEVCTL and rebuild the session when it
 * disappears; this is what makes a hot-plugged device work after the previous
 * one was removed.
 */
static void musb_session_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct musb_uhc_priv *priv = CONTAINER_OF(dwork, struct musb_uhc_priv,
						  session_work);
	const struct device *dev = priv->dev;
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	uint8_t devctl;
	bool connected;

	if (!uhc_is_initialized(dev) || !priv->enabled) {
		return;
	}

	(void)uhc_lock_internal(dev, K_FOREVER);

	devctl = sys_read8(base + MUSB_DEVCTL);
	if ((devctl & (MUSB_DEVCTL_BDEVICE | MUSB_DEVCTL_SESSION)) ==
	    MUSB_DEVCTL_SESSION) {
		goto reschedule;
	}

	LOG_DBG("host session lost, DEVCTL %02x", devctl);

	connected = atomic_test_and_clear_bit(&priv->flags,
					      MUSB_UHC_CONNECTED);
	if (connected) {
		uhc_submit_event(dev, UHC_EVT_DEV_REMOVED, 0);
	}

	if (musb_host_session_restore(dev) != 0) {
		goto reschedule;
	}

	priv->vbuserr_retry = MUSB_VBUSERR_RETRY_COUNT;

	devctl = sys_read8(base + MUSB_DEVCTL);
	if ((devctl & (MUSB_DEVCTL_BDEVICE | MUSB_DEVCTL_SESSION)) ==
	    MUSB_DEVCTL_SESSION &&
	    (devctl & (MUSB_DEVCTL_FSDEV | MUSB_DEVCTL_LSDEV |
		       MUSB_DEVCTL_HM)) != 0U) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING);
		atomic_set_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
		(void)k_work_reschedule(&priv->port_work,
					K_MSEC(MUSB_CONNECT_DEBOUNCE_MS));
	}

reschedule:
	if (IS_ENABLED(CONFIG_UHC_MUSB_SUNIV_SESSION_WATCHDOG) &&
	    priv->enabled) {
		(void)k_work_reschedule(&priv->session_work,
					K_MSEC(MUSB_SESSION_POLL_MS));
	}
	uhc_unlock_internal(dev);
}

static void musb_port_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct musb_uhc_priv *priv = CONTAINER_OF(dwork, struct musb_uhc_priv,
						  port_work);
	const struct device *dev = priv->dev;

	if (!uhc_is_initialized(dev)) {
		return;
	}

	(void)uhc_lock_internal(dev, K_FOREVER);

	if (atomic_test_and_clear_bit(&priv->flags,
				      MUSB_UHC_REMOVED_PENDING)) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECTED);
		uhc_submit_event(dev, UHC_EVT_DEV_REMOVED, 0);

		/*
		 * A new device can connect while the old one is still being
		 * retired. Process the pending connect in a follow-up run so
		 * the host stack sees the removal first.
		 */
		if (atomic_test_bit(&priv->flags,
				    MUSB_UHC_CONNECT_PENDING)) {
			(void)k_work_reschedule(&priv->port_work, K_NO_WAIT);
		}

		goto out;
	}

	if (!atomic_test_and_clear_bit(&priv->flags,
				       MUSB_UHC_CONNECT_PENDING)) {
		goto out;
	}

	/*
	 * Mark the device connected before resetting the port. The controller
	 * reports CONNECT again after a bus reset; treating that as a new
	 * device causes a second reset while the host stack is already reading
	 * the descriptor.
	 */
	atomic_set_bit(&priv->flags, MUSB_UHC_CONNECTED);
	(void)musb_host_session_restore(dev);
	musb_port_reset_locked(dev);

	if (!atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
		/* A disconnect arrived while the reset was in progress. */
		goto out;
	}

	atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);

	switch (priv->speed) {
	case USB_SPEED_SPEED_HS:
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_HS, 0);
		break;
	case USB_SPEED_SPEED_LS:
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_LS, 0);
		break;
	default:
		uhc_submit_event(dev, UHC_EVT_DEV_CONNECTED_FS, 0);
		break;
	}

out:
	uhc_unlock_internal(dev);
}

static void musb_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint8_t is = sys_read8(base + MUSB_IS);

	if (is == 0U) {
		return;
	}

	/* All common interrupt bits are write-one-to-clear. */
	sys_write8(is, base + MUSB_IS);

	uint8_t devctl = sys_read8(base + MUSB_DEVCTL);
	bool session_lost = (devctl & (MUSB_DEVCTL_BDEVICE |
				       MUSB_DEVCTL_SESSION)) !=
			    MUSB_DEVCTL_SESSION;

	if ((is & MUSB_INTR_DISCONNECT) != 0U) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECTED);
		atomic_set_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING);
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
		(void)k_work_reschedule(&priv->port_work, K_NO_WAIT);
	} else if ((is & MUSB_INTR_CONNECT) != 0U) {
		bool connected = atomic_test_bit(&priv->flags,
						 MUSB_UHC_CONNECTED);

		if (!connected || session_lost) {
			/*
			 * A hot-plug disconnect can drop the host session
			 * without a DISCONNECT interrupt. If the driver still
			 * thinks a device is present, retire it before
			 * re-enumerating the new one.
			 */
			if (connected && session_lost) {
				LOG_DBG("connect with host session lost");
				atomic_clear_bit(&priv->flags,
						 MUSB_UHC_CONNECTED);
				atomic_set_bit(&priv->flags,
					       MUSB_UHC_REMOVED_PENDING);
			} else if (!connected) {
				atomic_clear_bit(&priv->flags,
						 MUSB_UHC_REMOVED_PENDING);
			}

			atomic_set_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
			(void)k_work_reschedule(&priv->port_work,
						K_MSEC(MUSB_CONNECT_DEBOUNCE_MS));
		}
	}

	if ((is & MUSB_INTR_VBUSERROR) != 0U) {
		uint8_t vbus_devctl = sys_read8(base + MUSB_DEVCTL);

		/*
		 * Match Linux musb_handle_intr_vbuserr(): an A-device can see
		 * short VBUS dips from a bus-powered device's inrush current.
		 * Re-arm SESSION immediately (up to three interrupts) so the
		 * OTG state machine does not fall back to B_IDLE.
		 */
		if (priv->vbuserr_retry > 0U) {
			priv->vbuserr_retry--;
			LOG_DBG("VBUS error, re-arm session (retry left %u)",
				priv->vbuserr_retry);

			if ((vbus_devctl & MUSB_DEVCTL_BDEVICE) == 0U) {
				sys_write8(vbus_devctl | MUSB_DEVCTL_SESSION,
					   base + MUSB_DEVCTL);
			}
		} else {
			LOG_ERR("VBUS error retry exhausted");
		}

		/* Full PHY recovery if the session already fell to B_IDLE. */
		(void)k_work_reschedule(&priv->session_work, K_NO_WAIT);
	}
}

static int musb_uhc_init(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	int ret;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock controller not ready");
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_id);
	if (ret != 0) {
		return ret;
	}

	/*
	 * Force the A-device ID state before resetting the controller, so the
	 * OTG state machine samples the host role on reset.
	 */
	ret = suniv_usb_phy_acquire(cfg->phy, SUNIV_USB_PHY_HOST);
	if (ret != 0) {
		LOG_ERR("cannot acquire USB PHY for host role: %d", ret);
		return ret;
	}

	(void)reset_line_assert_dt(&cfg->reset);
	k_msleep(1);
	ret = reset_line_deassert_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}

	musb_select_ch(base, 0);
	sys_write8(0, base + MUSB_VEND0);
	sys_write8(0, base + MUSB_FADDR);
	sys_write8(0xff, base + MUSB_IS);
	sys_write16(0xffff, base + MUSB_TXIS);
	sys_write16(0xffff, base + MUSB_RXIS);
	sys_write16(0, base + MUSB_TXIE);
	sys_write16(0, base + MUSB_RXIE);
	sys_write8(0, base + MUSB_IE);

	LOG_INF("MUSB host init, EPINFO %02x RAMINFO %02x ISCR %08x DEVCTL %02x",
		sys_read8(base + 0x78), sys_read8(base + 0x79),
		sys_read32(cfg->phy_regs), sys_read8(base + MUSB_DEVCTL));

	return 0;
}

static int musb_uhc_enable(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint32_t deadline;
	uint8_t power;
	uint8_t devctl;

	atomic_clear(&priv->flags);
	priv->speed = USB_SPEED_SPEED_FS;

	/* EP0 owns the first 64 bytes of FIFO RAM. */
	if (musb_fifo_config(base, 0, MUSB_EP0_MPS, true) != 0 ||
	    musb_fifo_config(base, 0, MUSB_EP0_MPS, false) != 0) {
		return -ENOMEM;
	}

	/* Host mode: no device soft-connect, HS chirp enabled. */
	power = sys_read8(base + MUSB_POWER);
	power &= ~(MUSB_POWER_SOFTCONN | MUSB_POWER_HSMODE |
		   MUSB_POWER_RESET | MUSB_POWER_RESUME |
		   MUSB_POWER_SUSPENDM);
	power |= MUSB_POWER_HSENAB | MUSB_POWER_ISOUPDATE;
	sys_write8(power, base + MUSB_POWER);

	devctl = sys_read8(base + MUSB_DEVCTL);
	sys_write8(devctl | MUSB_DEVCTL_SESSION, base + MUSB_DEVCTL);

	LOG_INF("host enable: ISCR %08x DEVCTL %02x POWER %02x",
		sys_read32(cfg->phy_regs), sys_read8(base + MUSB_DEVCTL),
		sys_read8(base + MUSB_POWER));

	/*
	 * Linux treats a cleared BDEVICE bit with SESSION set as host mode;
	 * the HM status bit is not reliable on this core. Poll BDEVICE.
	 */
	deadline = k_uptime_get_32() + 100U;
	while ((sys_read8(base + MUSB_DEVCTL) & MUSB_DEVCTL_BDEVICE) != 0U) {
		if ((int32_t)(k_uptime_get_32() - deadline) >= 0) {
			LOG_ERR("controller did not enter host mode, ISCR %08x DEVCTL %02x",
				sys_read32(cfg->phy_regs),
				sys_read8(base + MUSB_DEVCTL));
			return -EIO;
		}
		k_msleep(1);
	}

	sys_write8(0xff, base + MUSB_IS);
	sys_write8(MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT |
		   MUSB_INTR_VBUSERROR, base + MUSB_IE);

	/*
	 * The sunxi MUSB host glue in CherryUSB primes EP0 with a dummy
	 * TXRDY write. Without it the first SETUP packet can stay in the FIFO
	 * with CSRL0.TXRDY set and never reach the bus.
	 */
	musb_select_ch(base, 0);
	sys_write8(MUSB_CSR0_TXRDY, base + MUSB_CSRL0);

	irq_enable(cfg->irqn);

	/* A device may already have been connected while IE was off. */
	if ((sys_read8(base + MUSB_IS) &
	     (MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT)) != 0U) {
		sys_write8(0xff, base + MUSB_IS);
		atomic_set_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
		(void)k_work_reschedule(&priv->port_work,
					K_MSEC(MUSB_CONNECT_DEBOUNCE_MS));
	}

	priv->enabled = true;
	priv->vbuserr_retry = MUSB_VBUSERR_RETRY_COUNT;
	if (IS_ENABLED(CONFIG_UHC_MUSB_SUNIV_SESSION_WATCHDOG)) {
		(void)k_work_reschedule(&priv->session_work,
					K_MSEC(MUSB_SESSION_POLL_MS));
	}

	LOG_INF("MUSB host enabled, POWER %02x DEVCTL %02x FRAME %04x",
		sys_read8(base + MUSB_POWER), sys_read8(base + MUSB_DEVCTL),
		sys_read16(base + MUSB_FRAME));

	return 0;
}

static int musb_uhc_disable(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;

	priv->enabled = false;
	(void)k_work_cancel_delayable(&priv->session_work);
	sys_write8(0, base + MUSB_IE);
	irq_disable(cfg->irqn);

	return 0;
}

static int musb_uhc_shutdown(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;

	(void)musb_uhc_disable(dev);
	suniv_usb_phy_release(cfg->phy, SUNIV_USB_PHY_HOST);
	(void)clock_control_off(cfg->clock_dev, cfg->clock_id);

	return 0;
}

static int musb_uhc_bus_reset(const struct device *dev)
{
	/*
	 * The root port is reset in musb_port_work() before the connected
	 * event is submitted, because MUSB only reports the bus speed after
	 * reset. The host stack then calls this callback as part of device
	 * initialization; resetting a second time here would make the device
	 * miss the first control transfer.
	 */
	uhc_submit_event(dev, UHC_EVT_RESETED, 0);

	return 0;
}

static int musb_uhc_sof_enable(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	uint8_t ie = sys_read8(cfg->base + MUSB_IE);

	sys_write8(ie | MUSB_INTR_SOF, cfg->base + MUSB_IE);

	return 0;
}

static int musb_uhc_bus_suspend(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	uint8_t power = sys_read8(cfg->base + MUSB_POWER);

	sys_write8(power | MUSB_POWER_SUSPENDM, cfg->base + MUSB_POWER);
	uhc_submit_event(dev, UHC_EVT_SUSPENDED, 0);

	return 0;
}

static int musb_uhc_bus_resume(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	uint8_t power = sys_read8(cfg->base + MUSB_POWER);

	sys_write8((power & ~MUSB_POWER_SUSPENDM) | MUSB_POWER_RESUME,
		   cfg->base + MUSB_POWER);
	k_msleep(20);
	power = sys_read8(cfg->base + MUSB_POWER);
	sys_write8(power & ~MUSB_POWER_RESUME, cfg->base + MUSB_POWER);
	uhc_submit_event(dev, UHC_EVT_RESUMED, 0);

	return 0;
}

static int musb_uhc_ep_enqueue(const struct device *dev,
			       struct uhc_transfer *const xfer)
{
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	int ret;

	if (!atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
		return -ENODEV;
	}

	/* uhc_xfer_return() removes the transfer from this list. */
	(void)uhc_xfer_append(dev, xfer);

	if (xfer->type == USB_EP_TYPE_CONTROL) {
		ret = musb_control_transfer(dev, xfer);
	} else if (USB_EP_DIR_IS_IN(xfer->ep)) {
		ret = musb_bulk_in(dev, xfer);
	} else {
		ret = musb_bulk_out(dev, xfer);
	}

	uhc_xfer_return(dev, xfer, ret);

	return 0;
}

static int musb_uhc_ep_dequeue(const struct device *dev,
			       struct uhc_transfer *const xfer)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(xfer);

	/* Transfers complete synchronously, so there is nothing to cancel. */
	return 0;
}

static int musb_uhc_lock(const struct device *dev)
{
	return uhc_lock_internal(dev, K_FOREVER);
}

static int musb_uhc_unlock(const struct device *dev)
{
	return uhc_unlock_internal(dev);
}

static DEVICE_API(uhc, musb_uhc_api) = {
	.lock = musb_uhc_lock,
	.unlock = musb_uhc_unlock,
	.init = musb_uhc_init,
	.enable = musb_uhc_enable,
	.disable = musb_uhc_disable,
	.shutdown = musb_uhc_shutdown,
	.bus_reset = musb_uhc_bus_reset,
	.sof_enable = musb_uhc_sof_enable,
	.bus_suspend = musb_uhc_bus_suspend,
	.bus_resume = musb_uhc_bus_resume,
	.ep_enqueue = musb_uhc_ep_enqueue,
	.ep_dequeue = musb_uhc_ep_dequeue,
};

#define UHC_MUSB_DEFINE(n)							\
	static struct musb_uhc_priv musb_priv_##n;				\
	static struct uhc_data musb_uhc_data_##n = {				\
		.caps.hs = 1,							\
		.priv = &musb_priv_##n,						\
	};									\
	static const struct musb_uhc_config musb_cfg_##n = {			\
		.base = DT_INST_REG_ADDR(n),					\
		.phy_regs = DT_REG_ADDR(DT_INST_PHANDLE(n, phys)),		\
		.irqn = DT_INST_IRQN(n),					\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),		\
		.clock_id = (clock_control_subsys_t)(uintptr_t)			\
			    DT_INST_CLOCKS_CELL(n, clkid),			\
		.reset = RESET_DT_SPEC_INST_GET(n),				\
		.phy = DEVICE_DT_GET(DT_INST_PHANDLE(n, phys)),			\
	};									\
	static int musb_uhc_device_init_##n(const struct device *dev)		\
	{									\
		struct uhc_data *data = dev->data;				\
		struct musb_uhc_priv *priv = data->priv;			\
										\
		k_mutex_init(&data->mutex);					\
		priv->dev = dev;						\
		k_work_init_delayable(&priv->port_work, musb_port_work);	\
		k_work_init_delayable(&priv->session_work,			\
				      musb_session_work);			\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),		\
			    musb_isr, DEVICE_DT_INST_GET(n), 0);		\
		return 0;							\
	}									\
	DEVICE_DT_INST_DEFINE(n, musb_uhc_device_init_##n, NULL,		\
			      &musb_uhc_data_##n, &musb_cfg_##n,		\
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE,	\
			      &musb_uhc_api);

DT_INST_FOREACH_STATUS_OKAY(UHC_MUSB_DEFINE)
