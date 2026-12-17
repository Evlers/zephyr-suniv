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

#include "udc_musb_suniv.h"

LOG_MODULE_REGISTER(udc_musb_suniv, CONFIG_UDC_MUSB_SUNIV_LOG_LEVEL);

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

static void musb_bus_reset(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);

	musb_select_ep(cfg->base, 0);
	sys_write8(0, cfg->base + MUSB_FADDR);
	sys_write16(BIT(0), cfg->base + MUSB_TXIE);
	sys_write16(0, cfg->base + MUSB_RXIE);
	/* The ISR acknowledged the captured bits. Do not clear new SETUP
	 * or bus events that arrived while reset was pending.
	 */
	((struct udc_data *)dev->data)->setup_pending = false;
	musb_ep0_reset(priv);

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
		musb_flush_banks(cfg->base + MUSB_TXCSRL,
				 MUSB_TXCSRL1_FLUSH | MUSB_TXCSRL1_CLRDT,
				 priv->dpb_mask[0] & BIT(idx));
		musb_flush_banks(cfg->base + MUSB_RXCSRL,
				 MUSB_RXCSRL1_FLUSH | MUSB_RXCSRL1_CLRDT,
				 priv->dpb_mask[1] & BIT(idx));
	}
	musb_fifo_reset(priv);

	LOG_INF("bus reset: POWER %02x DEVCTL %02x",
		sys_read8(cfg->base + MUSB_POWER),
		sys_read8(cfg->base + MUSB_DEVCTL));

	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
	}
	priv->reset_pending = true;
}

static void musb_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	struct udc_musb_data *priv = udc_get_private(dev);

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		atomic_val_t events;

		k_sem_take(&priv->wake, K_FOREVER);
		udc_lock_internal(dev, K_FOREVER);
		events = atomic_clear(&priv->pending);
		if (!udc_is_enabled(dev)) {
			goto out;
		}
		if (events & MUSB_INTR_RESET) {
			musb_dma_yield(dev, true);
			musb_bus_reset(dev);
		}
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
		if (events & (MUSB_EVENT_DMA | MUSB_EVENT_TX(0) | MUSB_INTR_SUSPEND)) {
			musb_dma_yield(dev, false);
		}
#endif
		if (priv->reset_pending) {
			/* The stack uses a bounded event queue. If it is full,
			 * let its thread drain it before delivering new SETUP.
			 * Do not repeat the hardware reset or sleep under lock.
			 */
			int ret = udc_submit_event(dev, UDC_EVT_RESET, 0);

			if (ret == -ENOMSG || ret == -EAGAIN) {
				udc_unlock_internal(dev);
				k_sleep(K_TICKS(1));
				k_sem_give(&priv->wake);
				continue;
			}
			priv->reset_pending = false;
			if (ret != 0) {
				LOG_ERR("Failed to post bus reset: %d", ret);
				goto out;
			}
			/* SETUP can arrive before this thread handles reset. */
			events |= MUSB_EVENT_TX(0);
		}
		if (events & (MUSB_INTR_SUSPEND | MUSB_INTR_RESUME)) {
			bool suspended = (events & MUSB_INTR_RESUME) == 0U;

			if (suspended != udc_is_suspended(dev)) {
				udc_set_suspended(dev, suspended);
				(void)udc_submit_event(dev, suspended ? UDC_EVT_SUSPEND :
						       UDC_EVT_RESUME, 0);
			}
		}
		if (events & MUSB_EVENT_TX(0)) {
			musb_ep0_irq(dev);
		}
		for (uint8_t idx = 1U; idx < MUSB_NUM_EPS; idx++) {
			if (events & MUSB_EVENT_TX(idx)) {
				musb_ep_tx_done(dev, idx);
			}
			if (events & MUSB_EVENT_RX(idx)) {
				musb_ep_rx(dev, idx);
			}
		}
out:
		udc_unlock_internal(dev);
	}
}

static void musb_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	mem_addr_t base = cfg->base;
	uint8_t is = sys_read8(base + MUSB_IS);
	uint16_t tx = sys_read16(base + MUSB_TXIS);
	uint16_t rx = sys_read16(base + MUSB_RXIS);
	atomic_val_t events = is & (MUSB_INTR_RESET | MUSB_INTR_SUSPEND | MUSB_INTR_RESUME);

	if (is != 0U) {
		sys_write8(is, base + MUSB_IS);
	}
	if (tx != 0U) {
		sys_write16(tx, base + MUSB_TXIS);
	}
	if (rx != 0U) {
		sys_write16(rx, base + MUSB_RXIS);
	}

	if (events & MUSB_INTR_RESET) {
		atomic_set(&priv->pending, MUSB_INTR_RESET);
		k_sem_give(&priv->wake);
		return;
	}
	if (events & (MUSB_INTR_SUSPEND | MUSB_INTR_RESUME)) {
		/* Preserve the latest bus state if notifications coalesce. */
		atomic_and(&priv->pending, ~(MUSB_INTR_SUSPEND | MUSB_INTR_RESUME));
	}
	events |= (tx & BIT_MASK(MUSB_NUM_EPS)) << MUSB_TX_SHIFT;
	events |= (rx & BIT_MASK(MUSB_NUM_EPS) & ~BIT(0)) << MUSB_RX_SHIFT;
	if (events != 0) {
		musb_notify(priv, events);
	}
}

static int udc_musb_host_wakeup(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	uint8_t power = sys_read8(cfg->base + MUSB_POWER);

	if (!udc_is_suspended(dev)) {
		return -EAGAIN;
	}
	/* A 10 ms sleep can take 20 ms at 100 Hz, outside the 1..15 ms
	 * device remote wakeup window. Keep IRQs enabled for this pulse.
	 */
	sys_write8(power | MUSB_POWER_RESUME, cfg->base + MUSB_POWER);
	k_busy_wait(2000);
	power = sys_read8(cfg->base + MUSB_POWER);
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
	ret = reset_line_assert_dt(&cfg->reset);
	if (ret == 0) {
		k_msleep(1);
		ret = reset_line_deassert_dt(&cfg->reset);
	}
	if (ret != 0) {
		LOG_ERR("cannot reset USB bus: %d", ret);
		(void)clock_control_off(cfg->clock_dev, cfg->clock_id);
		return ret;
	}

	ret = suniv_usb_phy_acquire(cfg->phy, SUNIV_USB_PHY_DEVICE);
	if (ret != 0) {
		LOG_ERR("cannot acquire USB PHY: %d", ret);
		(void)clock_control_off(cfg->clock_dev, cfg->clock_id);
		return ret;
	}

	musb_core_init(dev);

	return 0;
}

/**
 * @brief Disconnect the device, mask interrupts and disable both EP0 directions.
 *
 * @param dev USB device controller.
 *
 * @retval 0 The controller was disabled.
 * @return The first negative error from disabling an EP0 direction.
 */
static int udc_musb_disable(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_ep_config *ep0_out = musb_ep_cfg(dev, USB_CONTROL_EP_OUT);
	struct udc_ep_config *ep0_in = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	struct udc_musb_data *priv = udc_get_private(dev);
	int ret = 0;

	irq_disable(cfg->irqn);
	musb_dma_yield(dev, true);
	priv->reset_pending = false;
	atomic_clear(&priv->pending);
	((struct udc_data *)dev->data)->setup_pending = false;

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
		int err = udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);

		if (ret == 0) {
			ret = err;
		}
	}

	return ret;
}

static int udc_musb_enable(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	struct udc_musb_data *priv = udc_get_private(dev);
	struct udc_ep_config *ep0_out = musb_ep_cfg(dev, USB_CONTROL_EP_OUT);
	struct udc_ep_config *ep0_in = musb_ep_cfg(dev, USB_CONTROL_EP_IN);
	int ret;

	musb_ep0_reset(priv);
	musb_fifo_reset(priv);
#ifdef CONFIG_UDC_MUSB_SUNIV_DMA_OUT
	k_sem_init(&priv->rx_done, 0, 1);
#endif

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
			(void)udc_musb_disable(dev);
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
		(void)udc_musb_disable(dev);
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

static int udc_musb_shutdown(const struct device *dev)
{
	const struct udc_musb_config *cfg = dev->config;
	int ret = udc_musb_disable(dev);
	int err;

	suniv_usb_phy_release(cfg->phy, SUNIV_USB_PHY_DEVICE);
	err = clock_control_off(cfg->clock_dev, cfg->clock_id);
	return ret != 0 ? ret : err;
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

#ifdef CONFIG_UDC_MUSB_SUNIV_DMA
#define MUSB_DMA_CONFIG(n)                                                         \
	.dma = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, usb)),                   \
	.sdram_start = CONFIG_SRAM_BASE_ADDRESS,                                   \
	.sdram_size = KB(CONFIG_SRAM_SIZE),                                        \
	.dma_channel = DT_INST_DMAS_CELL_BY_NAME(n, usb, channel),                 \
	.dma_slot = DT_INST_PROP(n, dma_slot),
#else
#define MUSB_DMA_CONFIG(n)
#endif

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
		MUSB_DMA_CONFIG(n)                                                  \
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
		udc_musb_data_##n.caps.addr_before_status = true;                   \
		udc_musb_data_##n.caps.can_detect_vbus = false;                     \
		udc_musb_data_##n.caps.hs =                                         \
			IS_ENABLED(CONFIG_UDC_MUSB_SUNIV_HIGH_SPEED);              \
		udc_musb_data_##n.caps.mps0 = UDC_MPS0_64;                          \
		k_sem_init(&priv->wake, 0, 1);                                      \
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
