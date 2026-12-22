/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv MUSB host registers and controller-private state.
 */

#ifndef UHC_MUSB_SUNIV_H_
#define UHC_MUSB_SUNIV_H_

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/usb/usb_ch9.h>

#include "uhc_common.h"
#include "../musb_suniv_fifo.h"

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
#define MUSB_CSR0_FLUSH		BIT(8)
#define MUSB_CSR0_NAKTO		BIT(7)

/* Host TX channel status (TXCSRL). */
#define MUSB_TXCSRL_TXRDY	BIT(0)
#define MUSB_TXCSRL_ERROR	BIT(2)
#define MUSB_TXCSRL_FLUSH	BIT(3)
#define MUSB_TXCSRL_STALLED	BIT(5)
#define MUSB_TXCSRL_CLRDT	BIT(6)
#define MUSB_TXCSRL_NAKTO	BIT(7)
#define MUSB_TXCSRH_MODE	BIT(5)

/* Host RX channel status (RXCSRL). */
#define MUSB_RXCSRL_RXRDY	BIT(0)
#define MUSB_RXCSRL_ERROR	BIT(2)
#define MUSB_RXCSRL_NAKTO	BIT(3)
#define MUSB_RXCSRL_FLUSH	BIT(4)
#define MUSB_RXCSRL_CLRDT	BIT(7)
#define MUSB_RXCSRL_REQPKT	BIT(5)
#define MUSB_RXCSRL_STALLED	BIT(6)

/* TXTYPE/RXTYPE speed field. */
#define MUSB_TYPE_SPEED_HS	0x40U
#define MUSB_TYPE_SPEED_FS	0x80U
#define MUSB_TYPE_SPEED_LS	0xc0U
#define MUSB_TYPE_PROTO_BULK	0x20U
#define MUSB_TYPE_PROTO_INT	0x30U

#define MUSB_TRANSFER_TIMEOUT_MS	1000U
#define MUSB_PORT_RESET_MS		50U
#define MUSB_CONNECT_DEBOUNCE_MS	100U
#define MUSB_VBUSERR_RETRY_COUNT	3U
#define MUSB_SESSION_START_MS		200U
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

enum musb_phase {
	MUSB_SETUP,
	MUSB_DATA_IN,
	MUSB_DATA_OUT,
	MUSB_STATUS_IN,
	MUSB_STATUS_OUT,
};

struct musb_request {
	struct uhc_transfer *xfer;
	k_timepoint_t deadline;
	enum musb_phase phase;
	size_t length;
	size_t offset;
	uint8_t channel;
};

struct musb_uhc_priv {
	const struct device *dev;
	struct k_work_delayable port_work;
	struct k_work_delayable session_work;
	atomic_t flags;
	enum usb_device_speed speed;
	atomic_t vbuserr_retry;
	bool enabled;
	bool session_attempted;
	/* Only the worker and UHC operations touch indexed registers, under
	 * the UHC mutex. The ISR acknowledges common registers and wakes us.
	 */
	struct k_sem wake;
	struct k_thread thread;

	K_KERNEL_STACK_MEMBER(stack, CONFIG_UHC_MUSB_SUNIV_STACK_SIZE);
	struct musb_request active;
	struct usb_device *owner;
	uint8_t endpoints[2][MUSB_CHANNELS];
	uint8_t packet[MUSB_PACKET_MAX] __aligned(4);
};

/**
 * @brief Record root port changes from a single interrupt snapshot.
 *
 * Preserve a pending removal across a reconnect, even when DISCONNECT and CONNECT
 * arrive in the same interrupt.
 *
 * @param priv Host controller state.
 * @param events USB interrupt bits sampled by the ISR.
 * @param session_lost True if the previous host session was lost.
 *
 * @retval true Schedule the port worker.
 * @retval false No new port work is needed.
 */
static inline bool musb_latch_port_event(struct musb_uhc_priv *priv, uint8_t events,
					 bool session_lost)
{
	bool connect = (events & MUSB_INTR_CONNECT) != 0U;
	bool disconnect = (events & MUSB_INTR_DISCONNECT) != 0U;

	if (disconnect || (connect && session_lost &&
			   atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED))) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECTED);
		atomic_set_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING);
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
	}
	if (connect && !atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
		atomic_set_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
		return true;
	}
	return disconnect;
}

/**
 * @brief Select the local channel for subsequent indexed register accesses.
 *
 * @param base MUSB register base address.
 * @param ch Local hardware channel index.
 */
static inline void musb_select_ch(mem_addr_t base, uint8_t ch)
{
	sys_write8(ch, base + MUSB_EPIDX);
}

/**
 * @brief Program one direction of the host channel FIFO.
 *
 * EP0 reserves the first 64 bytes. All data channels share the remaining space
 * because the worker runs one transfer at a time.
 *
 * @param base MUSB register base address.
 * @param ch Local channel index. Channel zero is reserved for control transfers.
 * @param mps Maximum packet size in bytes.
 * @param out True for OUT (TX), false for IN (RX).
 *
 * @retval 0 The FIFO was configured.
 * @retval -ENOMEM The FIFO bank would exceed the available RAM.
 */
int musb_fifo_config(mem_addr_t base, uint8_t ch, uint16_t mps, bool out);

/**
 * @brief Queue a transfer for the device attached to the root port.
 *
 * Call with the UHC mutex held. An address-zero control transfer establishes the
 * new owner after a disconnect.
 *
 * @param dev USB host controller.
 * @param xfer Transfer owned by the controller until completion if accepted.
 *
 * @retval 0 The transfer was queued for asynchronous completion.
 * @retval -ENODEV The port is inactive or the transfer belongs to another device.
 * @retval -EINVAL Invalid device, endpoint, direction, packet size or receive buffer.
 * @retval -EMSGSIZE The control buffer cannot accommodate the requested data stage.
 * @retval -ENOTSUP Unsupported transfer type.
 */
int musb_uhc_ep_enqueue(const struct device *dev, struct uhc_transfer *xfer);

/**
 * @brief Cancel a queued or active host transfer with -ECONNRESET.
 *
 * Call with the UHC mutex held. A previously posted completion may still be
 * awaiting its callback and is never posted twice.
 *
 * @param dev USB host controller.
 * @param xfer Transfer to cancel.
 *
 * @retval 0 The transfer was cancelled or was no longer pending.
 */
int musb_uhc_ep_dequeue(const struct device *dev, struct uhc_transfer *xfer);

/**
 * @brief Cancel all host transfers and clear the device and channel mappings.
 *
 * Call with the UHC mutex held. Active and queued transfers complete with
 * -ECONNRESET.
 *
 * @param dev USB host controller.
 */
void musb_abort_all(const struct device *dev);

/**
 * @brief Initialize the wake semaphore and start the host transfer worker.
 *
 * Call once during controller initialization.
 *
 * @param dev USB host controller.
 */
void musb_transfer_init(const struct device *dev);

#endif /* UHC_MUSB_SUNIV_H_ */
