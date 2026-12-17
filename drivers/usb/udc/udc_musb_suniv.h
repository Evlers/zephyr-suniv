/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv MUSB device controller registers and private state.
 */

#ifndef UDC_MUSB_SUNIV_H_
#define UDC_MUSB_SUNIV_H_

#include <string.h>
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
#include "../musb_suniv_fifo.h"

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

#define MUSB_TXCSRH1_ISO	BIT(6)
#define MUSB_TXCSRH1_MODE	BIT(5)

#define MUSB_FIFOSZ_DPB		BIT(4)
#define MUSB_HS_BULK_MPS	512U

#define MUSB_FIFO_MIN_SIZE	MUSB_EP0_MPS
#define MUSB_FIFO_MAX_MPS	1024U

enum musb_ep0_state {
	MUSB_EP0_SETUP,
	MUSB_EP0_IN_DATA,
	MUSB_EP0_OUT_DATA,
	MUSB_EP0_STATUS_IN,
	MUSB_EP0_STATUS_OUT,
};

#define MUSB_TX_SHIFT		8U
#define MUSB_RX_SHIFT		16U
#define MUSB_EVENT_TX(idx)	BIT(MUSB_TX_SHIFT + (idx))
#define MUSB_EVENT_RX(idx)	BIT(MUSB_RX_SHIFT + (idx))

struct udc_musb_config {
	mem_addr_t base;
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
	const struct device *dma;
	uintptr_t sdram_start;
	size_t sdram_size;
	uint8_t dma_channel;
	uint8_t dma_slot;
#endif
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
	struct k_sem wake;
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
	atomic_t dma_result;
	uint8_t tx_dma;
	uint8_t tx_saved;
	size_t tx_len;
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA_OUT
	struct k_sem rx_done;
#endif
#endif
	atomic_t pending;
	bool reset_pending;
	struct k_thread thread;
	uint8_t setup[8];
	uint8_t ep0_state;
	bool ep0_in_busy;
	bool ep0_status_pending;
	bool ep0_data_pending;
	bool address_pending;
	uint8_t address;
	uint8_t dpb_mask[2];
	uint16_t fifo_alloc[2][MUSB_NUM_EPS];
	uint16_t fifo_size[2][MUSB_NUM_EPS];
};

/**
 * @brief Select the endpoint for subsequent indexed register accesses.
 *
 * @param base MUSB register base address.
 * @param ep Hardware endpoint index without a direction bit.
 */
static inline void musb_select_ep(mem_addr_t base, uint8_t ep)
{
	sys_write8(ep, base + MUSB_EPIDX);
}

/**
 * @brief Look up a device endpoint by address.
 *
 * @param dev USB device controller.
 * @param ep USB endpoint address including the direction bit.
 *
 * @return Endpoint configuration, or NULL if the endpoint is unavailable.
 */
static inline struct udc_ep_config *musb_ep_cfg(const struct device *dev, uint8_t ep)
{
	return udc_get_ep_cfg(dev, ep);
}

/**
 * @brief Clear the EP0 software state and discard any pending address.
 *
 * @param priv Device controller state.
 */
static inline void musb_ep0_reset(struct udc_musb_data *priv)
{
	priv->ep0_state = MUSB_EP0_SETUP;
	priv->ep0_in_busy = false;
	priv->ep0_status_pending = false;
	priv->ep0_data_pending = false;
	priv->address_pending = false;
}

/**
 * @brief Flush each FIFO bank of the selected endpoint.
 *
 * @param reg Address of the low byte of the TX or RX control register.
 * @param csr Control value with the FIFO flush bit set.
 * @param double_buffered True to issue two flushes, since each flush removes one packet.
 */
static inline void musb_flush_banks(mem_addr_t reg, uint8_t csr, bool double_buffered)
{
	sys_write8(csr, reg);
	if (double_buffered) {
		sys_write8(csr, reg);
	}
}

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
#define MUSB_EVENT_DMA BIT(24)

/**
 * @brief Stop the active IN DMA transfer and release the shared FIFO port.
 *
 * Call with the UDC lock held and a TX DMA owner. When resuming, account for bytes
 * already transferred and finish any partial packet. Fail the request if DMA
 * progress cannot be determined safely.
 *
 * @param dev USB device controller.
 * @param cancel True to discard progress during teardown, false to resume via PIO.
 */
void musb_dma_stop_tx(const struct device *dev, bool cancel);

/**
 * @brief Start asynchronous DMA for the full-packet prefix of a bulk IN buffer.
 *
 * DMA requires at least two full 512-byte packets in SDRAM. Align the data
 * to a cache line with the data cache enabled, otherwise to a 32-bit word.
 * Keep the buffer queued until the FIFO drains after DMA completion.
 *
 * @param dev USB device controller.
 * @param ep Selected bulk IN endpoint.
 * @param buf Queued buffer with data in aligned SDRAM.
 *
 * @retval true DMA started.
 * @retval false DMA did not start and the caller can use PIO.
 */
bool musb_dma_tx(const struct device *dev, struct udc_ep_config *ep, struct net_buf *buf);

/**
 * @brief Receive one high-speed bulk OUT packet synchronously using mode 0 DMA.
 *
 * Available with CONFIG_UDC_MUSB_SUNIV_DMA_OUT. Use the same SDRAM alignment
 * as musb_dma_tx(). Only a zero result permits a PIO retry. On error the FIFO
 * may already have been consumed.
 *
 * @param dev USB device controller.
 * @param ep Selected bulk OUT endpoint with RXRDY asserted.
 * @param[out] dst Destination buffer in aligned SDRAM.
 * @param count Packet length in bytes. Only 512-byte packets qualify for DMA.
 *
 * @retval 1 The entire packet was copied.
 * @retval 0 The packet remains available for PIO.
 * @retval -ETIMEDOUT DMA completion timed out.
 * @retval -EIO DMA or cache invalidation failed.
 */
int musb_dma_rx(const struct device *dev, struct udc_ep_config *ep, uint8_t *dst, size_t count);
#endif

/**
 * @brief Check whether an endpoint owns the shared TX DMA channel.
 *
 * @param dev USB device controller.
 * @param ep USB endpoint address including the direction bit.
 *
 * @retval true The endpoint owns the active transfer.
 * @retval false The endpoint is not the owner or DMA is disabled.
 */
static inline bool musb_dma_owner(const struct device *dev, uint8_t ep)
{
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
	struct udc_musb_data *priv = udc_get_private(dev);

	return priv->tx_dma && ep == (USB_EP_DIR_IN | priv->tx_dma);
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(ep);
	return false;
#endif
}

/**
 * @brief Release the shared FIFO port if TX DMA is active.
 *
 * Call with the UDC lock held before accessing another FIFO. Stopping DMA can
 * change the selected endpoint.
 *
 * @param dev USB device controller.
 * @param cancel True to discard progress during teardown, false to resume via PIO.
 */
static inline void musb_dma_yield(const struct device *dev, bool cancel)
{
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
	struct udc_musb_data *priv = udc_get_private(dev);

	if (priv->tx_dma) {
		musb_dma_stop_tx(dev, cancel);
	}
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(cancel);
#endif
}

/**
 * @brief Clear software FIFO allocations and double-buffer flags.
 *
 * @param priv Device controller state.
 */
void musb_fifo_reset(struct udc_musb_data *priv);

/**
 * @brief Configure both EP0 directions at FIFO offset zero with a 64-byte bank.
 *
 * @param base MUSB register base address.
 */
void musb_ep0_fifo_config(mem_addr_t base);

/**
 * @brief Service a non-control IN endpoint after a transmit event.
 *
 * Wait for the FIFO to drain before completing a transfer, including any required
 * zero-length packet.
 *
 * @param dev USB device controller.
 * @param idx Hardware endpoint index without a direction bit.
 */
void musb_ep_tx_done(const struct device *dev, uint8_t idx);

/**
 * @brief Drain a ready non-control OUT packet into the queued buffer.
 *
 * Leave the packet in the FIFO if no receive buffer is queued.
 *
 * @param dev USB device controller.
 * @param idx Hardware endpoint index without a direction bit.
 */
void musb_ep_rx(const struct device *dev, uint8_t idx);

/**
 * @brief Queue a device endpoint buffer and start any pending work.
 *
 * @param dev USB device controller.
 * @param ep_cfg Endpoint configuration for the requested direction.
 * @param buf Buffer submitted to the controller.
 *
 * @retval 0 The buffer was accepted. Completion is reported by an endpoint event.
 */
int udc_musb_ep_enqueue(const struct device *dev,
			struct udc_ep_config *ep_cfg, struct net_buf *buf);

/**
 * @brief Cancel active and queued buffers for one endpoint direction.
 *
 * @param dev USB device controller.
 * @param ep_cfg Endpoint configuration for the requested direction.
 *
 * @retval 0 The endpoint queue is empty.
 */
int udc_musb_ep_dequeue(const struct device *dev, struct udc_ep_config *ep_cfg);

/**
 * @brief Request a STALL on the selected endpoint.
 *
 * @param dev USB device controller.
 * @param ep_cfg Endpoint configuration for the requested direction.
 *
 * @retval 0 The stall request was programmed.
 */
int udc_musb_ep_set_halt(const struct device *dev, struct udc_ep_config *ep_cfg);

/**
 * @brief Clear the endpoint stall condition.
 *
 * For non-control endpoints, reset the data toggle and resume pending work.
 *
 * @param dev USB device controller.
 * @param ep_cfg Endpoint configuration for the requested direction.
 *
 * @retval 0 The stall condition was cleared.
 */
int udc_musb_ep_clear_halt(const struct device *dev, struct udc_ep_config *ep_cfg);

/**
 * @brief Configure an endpoint FIFO and enable its interrupt.
 *
 * @param dev USB device controller.
 * @param ep_cfg Endpoint configuration for the requested direction.
 *
 * @retval 0 The endpoint was enabled.
 * @retval -ENOTSUP Unsupported endpoint index, packet size or transaction multiplier.
 * @retval -ENOMEM Insufficient FIFO RAM for the requested banks.
 */
int udc_musb_ep_enable(const struct device *dev, struct udc_ep_config *ep_cfg);

/**
 * @brief Mask endpoint interrupts and free non-control FIFO banks.
 *
 * Call udc_musb_ep_dequeue() separately to cancel queued buffers.
 *
 * @param dev USB device controller.
 * @param ep_cfg Endpoint configuration for the requested direction.
 *
 * @retval 0 The endpoint was disabled.
 */
int udc_musb_ep_disable(const struct device *dev, struct udc_ep_config *ep_cfg);

/**
 * @brief Apply a USB device address or defer it until the status ACK.
 *
 * Only a matching SET_ADDRESS request defers the update. A bus reset sets address
 * zero immediately.
 *
 * @param dev USB device controller.
 * @param addr Seven-bit USB device address.
 *
 * @retval 0 The address was applied or saved for the status stage.
 */
int udc_musb_set_address(const struct device *dev, const uint8_t addr);

/**
 * @brief Atomically post events and wake the UDC worker.
 *
 * May be called from interrupt context.
 *
 * @param priv Device controller state.
 * @param events Bit mask of pending controller events.
 */
void musb_notify(struct udc_musb_data *priv, atomic_val_t events);

/**
 * @brief Load the next EP0 IN data packet into the FIFO.
 *
 * @param dev USB device controller.
 * @param[in,out] buf Queued buffer advanced by the number of bytes written.
 */
void musb_ep0_start_tx(const struct device *dev, struct net_buf *buf);

/**
 * @brief Start the zero-length IN status stage on EP0.
 *
 * @param dev USB device controller.
 */
void musb_ep0_status_in_start(const struct device *dev);

/**
 * @brief Process pending EP0 setup, data and status events in the UDC worker.
 *
 * @param dev USB device controller.
 */
void musb_ep0_irq(const struct device *dev);

#endif /* UDC_MUSB_SUNIV_H_ */
