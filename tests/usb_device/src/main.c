/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Exercise suniv MUSB endpoints with Zephyr UDC queues and RAM-backed
 * registers. The tests drive ready bits explicitly, without a USB PHY.
 */

#include <zephyr/ztest.h>
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
#include <zephyr/drivers/dma.h>
#endif

#include "udc_musb_suniv.h"

static uint8_t regs[256] __aligned(4);
static struct udc_musb_data priv;
static struct udc_data data = {.priv = &priv};
static struct udc_musb_config config = {.base = (mem_addr_t)regs};
static struct udc_ep_config eps[2][MUSB_NUM_EPS];
static const struct device dev = {.data = &data, .config = &config};
static int completions;
static int result;

NET_BUF_POOL_FIXED_DEFINE(pool, 4, 1024, sizeof(struct udc_buf_info), NULL);

static int complete(const struct device *device, const struct udc_event *event)
{
	ARG_UNUSED(device);
	zassert_equal(event->type, UDC_EVT_EP_REQUEST);
	result = udc_get_buf_info(event->buf)->err;
	completions++;
	return 0;
}

static void *setup(void)
{
	k_mutex_init(&data.mutex);
	k_sem_init(&priv.wake, 0, 1);
	for (uint8_t dir = 0; dir < 2; ++dir) {
		for (uint8_t i = 0; i < MUSB_NUM_EPS; ++i) {
			struct udc_ep_config *ep = &eps[dir][i];

			ep->addr = dir ? i | USB_EP_DIR_IN : i;
			zassert_ok(udc_register_ep(&dev, ep));
		}
	}
	data.event_cb = complete;
	atomic_set_bit(&data.status, UDC_STATUS_INITIALIZED);
	atomic_set_bit(&data.status, UDC_STATUS_ENABLED);
	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	memset(regs, 0, sizeof(regs));
	musb_ep0_reset(&priv);
	musb_fifo_reset(&priv);
	atomic_clear(&priv.pending);
	k_sem_reset(&priv.wake);
	completions = 0;
	result = 0;
	for (uint8_t dir = 0; dir < 2; ++dir) {
		for (uint8_t i = 0; i < MUSB_NUM_EPS; ++i) {
			struct udc_ep_config *ep = &eps[dir][i];

			zassert_is_null(udc_buf_peek(ep));
			ep->stat.enabled = true;
			ep->stat.halted = false;
			ep->stat.busy = false;
			ep->mps = 64;
			ep->attributes = i ? USB_EP_TYPE_BULK : USB_EP_TYPE_CONTROL;
		}
	}
}

static struct net_buf *request(uint8_t addr)
{
	struct net_buf *buf = net_buf_alloc(&pool, K_NO_WAIT);

	zassert_not_null(buf);
	memset(udc_get_buf_info(buf), 0, sizeof(struct udc_buf_info));
	udc_get_buf_info(buf)->ep = addr;
	return buf;
}

ZTEST_SUITE(suniv_udc, NULL, setup, before, NULL, NULL);

ZTEST(suniv_udc, test_fifo_reclaim)
{
	struct udc_ep_config *out = &eps[0][1];
	struct udc_ep_config *in = &eps[1][1];
	struct udc_ep_config *other = &eps[1][2];

	/* Interrupt endpoints always use single buffering. */
	out->attributes = USB_EP_TYPE_INTERRUPT;
	in->attributes = USB_EP_TYPE_INTERRUPT;
	other->attributes = USB_EP_TYPE_INTERRUPT;
	out->mps = 1024;
	in->mps = 512;
	other->mps = 512;
	zassert_ok(udc_musb_ep_enable(&dev, out));
	zassert_ok(udc_musb_ep_enable(&dev, in));
	uint16_t in_offset = priv.fifo_alloc[0][1];

	zassert_equal(udc_musb_ep_enable(&dev, other), -ENOMEM);
	zassert_ok(udc_musb_ep_disable(&dev, out));
	zassert_ok(udc_musb_ep_enable(&dev, other));
	zassert_equal(priv.fifo_alloc[0][2], MUSB_EP0_MPS);
	zassert_equal(priv.fifo_alloc[0][1], in_offset);
	out->mps = 512;
	zassert_ok(udc_musb_ep_enable(&dev, out));
	zassert_equal(priv.fifo_alloc[1][1], MUSB_EP0_MPS + 512);
}

ZTEST(suniv_udc, test_late_tx_and_zlp)
{
	struct udc_ep_config *ep = &eps[1][1];
	struct net_buf *buf = request(ep->addr);

	net_buf_add_mem(buf, regs, 64);
	udc_get_buf_info(buf)->zlp = true;
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	musb_ep_tx_done(&dev, 1);
	zassert_true(udc_ep_buf_has_zlp(buf));
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	zassert_false(udc_ep_buf_has_zlp(buf));
	zassert_equal(completions, 0);
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	musb_ep_tx_done(&dev, 1);
	zassert_equal(completions, 1);
	zassert_ok(result);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_out_tailroom)
{
	struct udc_ep_config *ep = &eps[0][1];
	struct net_buf *buf = request(ep->addr);

	net_buf_reserve(buf, buf->size - 64);
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	regs[MUSB_RXCSRL] = MUSB_RXCSRL1_RXRDY;
	sys_put_le16(64, regs + MUSB_RXCOUNT);
	musb_ep_rx(&dev, 1);
	zassert_equal(buf->len, 64);
	zassert_equal(completions, 1);
	zassert_ok(result);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_out_overflow)
{
	struct udc_ep_config *ep = &eps[0][1];
	struct net_buf *buf = request(ep->addr);

	net_buf_reserve(buf, buf->size - 7);
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	regs[MUSB_RXCSRL] = MUSB_RXCSRL1_RXRDY;
	sys_put_le16(8, regs + MUSB_RXCOUNT);
	musb_ep_rx(&dev, 1);
	zassert_equal(buf->len, 0);
	zassert_equal(completions, 1);
	zassert_equal(result, -EOVERFLOW);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_halt_and_cancel)
{
	struct udc_ep_config *ep = &eps[1][1];
	struct net_buf *buf = request(ep->addr);

	zassert_ok(udc_musb_ep_set_halt(&dev, ep));
	net_buf_add_u8(buf, 0x55);
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	zassert_false(udc_ep_is_busy(ep));
	zassert_ok(udc_musb_ep_clear_halt(&dev, ep));
	ep->stat.halted = false;
	zassert_true(udc_ep_is_busy(ep));
	zassert_ok(udc_musb_ep_dequeue(&dev, ep));
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	zassert_equal(completions, 1);
	zassert_equal(result, -ECONNABORTED);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_control_address)
{
	struct net_buf *buf = request(USB_CONTROL_EP_IN);

	priv.ep0_state = MUSB_EP0_STATUS_IN;
	priv.setup[0] = 0;
	priv.setup[1] = USB_SREQ_SET_ADDRESS;
	priv.setup[2] = 41;
	zassert_ok(udc_musb_set_address(&dev, 41));
	zassert_equal(regs[MUSB_FADDR], 0);
	udc_get_buf_info(buf)->status = true;
	zassert_ok(udc_musb_ep_enqueue(&dev, &eps[1][0], buf));
	musb_ep0_irq(&dev);
	zassert_equal(regs[MUSB_FADDR], 0);
	regs[MUSB_TXCSRL] = 0;
	musb_ep0_irq(&dev);
	zassert_equal(regs[MUSB_FADDR], 41);
	zassert_equal(completions, 1);
	zassert_ok(result);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_pending_bits)
{
	for (int i = 0; i < 128; i++) {
		musb_notify(&priv, MUSB_EVENT_TX(1));
		musb_notify(&priv, MUSB_EVENT_RX(3));
	}
	zassert_ok(k_sem_take(&priv.wake, K_NO_WAIT));
	zassert_equal(atomic_clear(&priv.pending), MUSB_EVENT_TX(1) | MUSB_EVENT_RX(3));
	zassert_not_equal(k_sem_take(&priv.wake, K_NO_WAIT), 0);
}

ZTEST(suniv_udc, test_control_setup_end)
{
	priv.ep0_state = MUSB_EP0_STATUS_IN;
	priv.setup[0] = 0;
	priv.setup[1] = USB_SREQ_SET_ADDRESS;
	priv.setup[2] = 37;
	zassert_ok(udc_musb_set_address(&dev, 37));
	priv.ep0_status_pending = true;
	regs[MUSB_TXCSRL] = MUSB_CSRL0_SETEND;
	musb_ep0_irq(&dev);
	zassert_false(priv.address_pending);
	zassert_equal(priv.ep0_state, MUSB_EP0_SETUP);
	zassert_equal(regs[MUSB_FADDR], 0);
}

ZTEST(suniv_udc, test_rx_waits_for_buffer)
{
	struct udc_ep_config *ep = &eps[0][1];
	struct net_buf *buf = request(ep->addr);

	regs[MUSB_RXCSRL] = MUSB_RXCSRL1_RXRDY;
	sys_put_le16(3, regs + MUSB_RXCOUNT);
	regs[MUSB_FIFO(1)] = 0x7d;
	musb_ep_rx(&dev, 1);
	zassert_equal(regs[MUSB_RXCSRL], MUSB_RXCSRL1_RXRDY);
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	zassert_true(atomic_get(&priv.pending) & MUSB_EVENT_RX(1));
	musb_ep_rx(&dev, 1);
	musb_ep_rx(&dev, 1);
	zassert_equal(completions, 1);
	zassert_equal(buf->len, 3);
	zassert_equal(buf->data[2], 0x7d);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_iso_config)
{
	struct udc_ep_config *ep = &eps[1][2];

	ep->attributes = USB_EP_TYPE_ISO;
	ep->mps = 512 | BIT(11);
	zassert_equal(udc_musb_ep_enable(&dev, ep), -ENOTSUP);
	zassert_equal(priv.fifo_size[0][2], 0);
	ep->mps = 512;
	zassert_ok(udc_musb_ep_enable(&dev, ep));
	zassert_true(regs[MUSB_TXCSRH] & MUSB_TXCSRH1_ISO);
}

ZTEST(suniv_udc, test_unaligned_fifo)
{
	uint8_t src[10] __aligned(4) = {0, 0x54, 0x23, 0x11, 0x19};
	uint8_t dst[10] __aligned(4) = {0xff};

	musb_write_packet(config.base, 2, &src[1], 4);
	zassert_mem_equal(&regs[MUSB_FIFO(2)], &src[1], 4);
	musb_read_packet(config.base, 2, &dst[1], 7);
	zassert_mem_equal(&dst[1], &src[1], 4);
	zassert_equal(dst[0], 0xff);
	zassert_equal(dst[7], 0x54);
	zassert_equal(dst[8], 0);
}

ZTEST(suniv_udc, test_bulk_fifo_layout)
{
	struct udc_ep_config *in = &eps[1][1];
	struct udc_ep_config *out = &eps[0][1];
	bool tx = IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_BULK_IN_DPB);
	bool rx = IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_BULK_OUT_DPB);

	in->mps = MUSB_HS_BULK_MPS;
	out->mps = MUSB_HS_BULK_MPS;
	zassert_ok(udc_musb_ep_enable(&dev, in));
	zassert_ok(udc_musb_ep_enable(&dev, out));
	zassert_equal(priv.fifo_size[0][1], tx ? 1024 : 512);
	zassert_equal(priv.fifo_size[1][1], rx ? 1024 : 512);
	zassert_equal(regs[MUSB_TXFIFOSZ], 6 | (tx ? MUSB_FIFOSZ_DPB : 0));
	zassert_equal(regs[MUSB_RXFIFOSZ], 6 | (rx ? MUSB_FIFOSZ_DPB : 0));
	zassert_equal(priv.fifo_alloc[1][1], MUSB_EP0_MPS + priv.fifo_size[0][1]);
	zassert_ok(udc_musb_ep_disable(&dev, in));
	zassert_ok(udc_musb_ep_disable(&dev, out));
	zassert_equal(priv.dpb_mask[0] | priv.dpb_mask[1], 0);
	in->mps = 64;
	out->mps = 64;
	zassert_ok(udc_musb_ep_enable(&dev, in));
	zassert_ok(udc_musb_ep_enable(&dev, out));
	zassert_equal(regs[MUSB_TXFIFOSZ] | regs[MUSB_RXFIFOSZ], 3);
}

ZTEST(suniv_udc, test_bulk_waits_for_fifo_empty)
{
	struct udc_ep_config *in = &eps[1][1];
	struct net_buf *buf = request(in->addr);

	in->mps = 512;
	zassert_ok(udc_musb_ep_enable(&dev, in));
	memset(net_buf_add(buf, 1024), 0x37, 1024);
	udc_get_buf_info(buf)->zlp = true;
	zassert_ok(udc_musb_ep_enqueue(&dev, in, buf));
	/* Model the second bank becoming available, then a late interrupt. */
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	zassert_equal(buf->len, 0);
	regs[MUSB_TXCSRL] = MUSB_TXCSRL1_FIFONE;
	musb_ep_tx_done(&dev, 1);
	zassert_true(udc_ep_buf_has_zlp(buf));
	zassert_equal(completions, 0);
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	zassert_false(udc_ep_buf_has_zlp(buf));
	zassert_equal(completions, 0);
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	zassert_equal(completions, 1);
	zassert_ok(result);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_fifo_block_and_tail)
{
	uint8_t dst[72] __aligned(4);

	sys_put_le32(0x04030201, regs + MUSB_FIFO(1));
	for (size_t len = 28; len <= 67; len++) {
		memset(dst, 0xee, sizeof(dst));
		musb_read_packet(config.base, 1, dst, len);
		for (size_t i = 0; i < len; i++) {
			zassert_equal(dst[i], i < (len & ~3U) ? (i % 4) + 1U : 1U);
		}
		zassert_equal(dst[len], 0xee);
	}
}

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
static struct dma_config transfer;
static struct dma_status progress;
static int start_error;
static int stops;

static int fake_config(const struct device *device, uint32_t channel, struct dma_config *cfg)
{
	zassert_equal(channel, 5);
	zassert_equal(cfg->dma_slot, 4);
	zassert_equal(cfg->block_count, 1);
	transfer = *cfg;
	transfer.head_block = NULL;
	progress.pending_length = cfg->head_block->block_size;
	return 0;
}

static int fake_start(const struct device *device, uint32_t channel)
{
	progress.busy = !start_error;
	return start_error;
}

static int fake_status(const struct device *device, uint32_t channel, struct dma_status *status)
{
	*status = progress;
	return 0;
}

static int fake_stop(const struct device *device, uint32_t channel)
{
	stops++;
	progress.busy = false;
	return 0;
}

static DEVICE_API(dma, fake_api) = {
	.config = fake_config,
	.start = fake_start,
	.stop = fake_stop,
	.get_status = fake_status,
};

DEVICE_DEFINE(test_dma, "udc_dma", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &fake_api);

static struct net_buf *dma_request(struct udc_ep_config *ep)
{
	struct net_buf *buf = request(ep->addr);

	ep->mps = MUSB_HS_BULK_MPS;
	k_sem_init(&priv.rx_done, 0, 1);
	config.dma = DEVICE_GET(test_dma);
	config.dma_channel = 5;
	config.dma_slot = 4;
	config.sdram_start = (uintptr_t)buf->data;
	config.sdram_size = 1024;
	stops = 0;
	start_error = 0;
	if (USB_EP_DIR_IS_IN(ep->addr)) {
		net_buf_add(buf, 1024);
		regs[MUSB_TXIE] = BIT(0) | BIT(USB_EP_GET_IDX(ep->addr));
		regs[MUSB_TXCSRH] = MUSB_TXCSRH1_MODE;
	}
	return buf;
}

ZTEST(suniv_udc, test_dma_completion_waits_for_drain)
{
	struct udc_ep_config *ep = &eps[1][1];
	struct net_buf *buf = dma_request(ep);

	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	zassert_equal(regs[MUSB_VEND0], 1);
	zassert_equal(regs[MUSB_TXIE], BIT(0));
	musb_ep_tx_done(&dev, 1);
	zassert_equal(buf->len, 1024);
	progress.busy = false;
	progress.pending_length = 0;
	transfer.dma_callback(config.dma, transfer.user_data, 5, DMA_STATUS_COMPLETE);
	zassert_true(atomic_get(&priv.pending) & MUSB_EVENT_DMA);
	musb_dma_yield(&dev, false);
	zassert_equal(regs[MUSB_VEND0], 0);
	zassert_equal(regs[MUSB_TXCSRH], MUSB_TXCSRH1_MODE);
	zassert_equal(regs[MUSB_TXIE], BIT(0) | BIT(1));
	regs[MUSB_TXCSRL] = MUSB_TXCSRL1_FIFONE;
	musb_ep_tx_done(&dev, 1);
	zassert_equal(completions, 0);
	regs[MUSB_TXCSRL] = 0;
	musb_ep_tx_done(&dev, 1);
	zassert_equal(completions, 1);
	zassert_ok(result);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_dma_takeover_and_cancel)
{
	struct udc_ep_config *ep = &eps[1][2];
	struct net_buf *buf = dma_request(ep);

	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	zassert_equal(regs[MUSB_VEND0], 5);
	progress.pending_length = 768;
	musb_dma_yield(&dev, false);
	zassert_equal(buf->len, 512);
	zassert_equal(regs[MUSB_TXCSRL], MUSB_TXCSRL1_TXRDY);
	zassert_equal(stops, 1);
	zassert_ok(udc_musb_ep_dequeue(&dev, ep));
	zassert_equal(completions, 1);
	net_buf_unref(buf);

	buf = dma_request(ep);
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	zassert_ok(udc_musb_ep_dequeue(&dev, ep));
	zassert_equal(stops, 1);
	zassert_equal(regs[MUSB_VEND0], 0);
	zassert_equal(result, -ECONNABORTED);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_dma_start_failure_falls_back)
{
	struct udc_ep_config *ep = &eps[1][1];
	struct net_buf *buf = dma_request(ep);

	start_error = -EBUSY;
	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	zassert_equal(regs[MUSB_VEND0], 0);
	zassert_equal(regs[MUSB_TXCSRH], MUSB_TXCSRH1_MODE);
	zassert_equal(buf->len, 512);
	zassert_ok(udc_musb_ep_dequeue(&dev, ep));
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_dma_tx_error_releases_fifo)
{
	struct udc_ep_config *ep = &eps[1][1];
	struct net_buf *buf = dma_request(ep);

	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	transfer.dma_callback(config.dma, transfer.user_data, 5, -EIO);
	musb_dma_yield(&dev, false);
	zassert_equal(stops, 1);
	zassert_equal(regs[MUSB_VEND0], 0);
	zassert_false(udc_ep_is_busy(ep));
	zassert_equal(completions, 1);
	zassert_equal(result, -EIO);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_dma_out_eligibility)
{
	struct udc_ep_config *ep = &eps[0][1];
	struct net_buf *buf = dma_request(ep);

	zassert_equal(musb_dma_rx(&dev, ep, buf->data, 511), 0);
	zassert_equal(musb_dma_rx(&dev, ep, buf->data + 1, 512), 0);
	config.sdram_size = 511;
	zassert_equal(musb_dma_rx(&dev, ep, buf->data, 512), 0);
	zassert_equal(stops, 0);
	zassert_equal(regs[MUSB_VEND0], 0);
	net_buf_unref(buf);
}

ZTEST(suniv_udc, test_dma_out_timeout_no_replay)
{
	struct udc_ep_config *ep = &eps[0][1];
	struct net_buf *buf = dma_request(ep);

	zassert_ok(udc_musb_ep_enqueue(&dev, ep, buf));
	regs[MUSB_RXCSRL] = MUSB_RXCSRL1_RXRDY;
	sys_put_le16(512, &regs[MUSB_RXCOUNT]);
	musb_ep_rx(&dev, 1);
	zassert_equal(stops, 1);
	zassert_equal(buf->len, 0);
	zassert_equal(regs[MUSB_VEND0], 0);
	zassert_equal(completions, 1);
	zassert_equal(result, -ETIMEDOUT);
	net_buf_unref(buf);
}
#endif
