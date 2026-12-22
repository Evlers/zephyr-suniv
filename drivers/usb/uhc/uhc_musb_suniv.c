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
 * The ISR acknowledges endpoint events and wakes the transfer worker.
 * Port work owns the PHY and the bus reset sequence.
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

#include "uhc_musb_suniv.h"

LOG_MODULE_REGISTER(uhc_musb_suniv, CONFIG_UHC_MUSB_SUNIV_LOG_LEVEL);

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

	atomic_set(&priv->vbuserr_retry, MUSB_VBUSERR_RETRY_COUNT);

	LOG_INF("port reset: POWER %02x DEVCTL %02x FRAME %04x speed %d",
		power, devctl, sys_read16(base + MUSB_FRAME), priv->speed);
}

/* HM is unreliable on this core. Check both the role and the session. */
static bool musb_host_session_active(uint8_t devctl)
{
	return (devctl & (MUSB_DEVCTL_BDEVICE | MUSB_DEVCTL_SESSION)) ==
	       MUSB_DEVCTL_SESSION;
}

static int musb_host_session_start(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	uint8_t power = sys_read8(base + MUSB_POWER);
	uint8_t devctl;

	power &= ~(MUSB_POWER_SOFTCONN | MUSB_POWER_HSMODE |
		   MUSB_POWER_RESET | MUSB_POWER_RESUME |
		   MUSB_POWER_SUSPENDM);
	power |= MUSB_POWER_HSENAB | MUSB_POWER_ISOUPDATE;
	sys_write8(power, base + MUSB_POWER);

	devctl = sys_read8(base + MUSB_DEVCTL);
	sys_write8(devctl | MUSB_DEVCTL_SESSION, base + MUSB_DEVCTL);

	if (!WAIT_FOR(musb_host_session_active(sys_read8(base + MUSB_DEVCTL)),
		      MUSB_SESSION_START_MS * USEC_PER_MSEC, k_msleep(1))) {
		devctl = sys_read8(base + MUSB_DEVCTL);
		LOG_ERR("host session timeout: ISCR %08x DEVCTL %02x POWER %02x",
			sys_read32(cfg->phy_regs), devctl, sys_read8(base + MUSB_POWER));
		sys_write8(devctl & ~MUSB_DEVCTL_SESSION, base + MUSB_DEVCTL);
		return -ETIMEDOUT;
	}

	return 0;
}

/* Recover a lost session while the controller is enabled. Never reset
 * the controller or reprogram its FIFOs on a live port.
 */
static int musb_host_session_restore(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	uint8_t devctl = sys_read8(base + MUSB_DEVCTL);
	int ret;

	if (musb_host_session_active(devctl)) {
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

	return musb_host_session_start(dev);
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

	(void)uhc_lock_internal(dev, K_FOREVER);
	if (!uhc_is_initialized(dev) || !priv->enabled) {
		uhc_unlock_internal(dev);
		return;
	}

	devctl = sys_read8(base + MUSB_DEVCTL);
	if (musb_host_session_active(devctl)) {
		goto reschedule;
	}

	LOG_DBG("host session lost, DEVCTL %02x", devctl);

	connected = atomic_test_and_clear_bit(&priv->flags,
					      MUSB_UHC_CONNECTED);
	if (connected) {
		musb_abort_all(dev);
		atomic_set_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING);
		(void)k_work_reschedule(&priv->port_work, K_NO_WAIT);
	}

	if (musb_host_session_restore(dev) != 0) {
		goto reschedule;
	}

	atomic_set(&priv->vbuserr_retry, MUSB_VBUSERR_RETRY_COUNT);

	devctl = sys_read8(base + MUSB_DEVCTL);
	if (musb_host_session_active(devctl) &&
	    (devctl & (MUSB_DEVCTL_FSDEV | MUSB_DEVCTL_LSDEV |
		       MUSB_DEVCTL_HM)) != 0U) {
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

/* Keep the removal ahead of the next connection even if the bus queue is full. */
static int musb_report_removal(const struct device *dev)
{
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	int ret = uhc_submit_event(dev, UHC_EVT_DEV_REMOVED, 0);

	if (ret != 0) {
		atomic_set_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING);
		(void)k_work_reschedule(&priv->port_work, K_TICKS(1));
	}
	return ret;
}

static void musb_port_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct musb_uhc_priv *priv = CONTAINER_OF(dwork, struct musb_uhc_priv,
						  port_work);
	const struct device *dev = priv->dev;

	(void)uhc_lock_internal(dev, K_FOREVER);
	if (!uhc_is_initialized(dev)) {
		goto out;
	}

	if (atomic_test_and_clear_bit(&priv->flags,
				      MUSB_UHC_REMOVED_PENDING)) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECTED);
		if (priv->enabled) {
			musb_abort_all(dev);
		}
		if (musb_report_removal(dev) != 0 || !priv->enabled) {
			goto out;
		}

		/*
		 * A new device can connect while the old one is still being
		 * retired. Process the pending connect in a follow-up run so
		 * the host stack sees the removal first.
		 */
		if (atomic_test_bit(&priv->flags,
				    MUSB_UHC_CONNECT_PENDING)) {
			(void)k_work_reschedule(&priv->port_work,
						K_MSEC(MUSB_CONNECT_DEBOUNCE_MS));
		}

		goto out;
	}

	if (!priv->enabled || !atomic_test_and_clear_bit(&priv->flags,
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
	if (musb_host_session_restore(dev) != 0) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECTED);
		(void)k_work_reschedule(&priv->session_work, K_MSEC(MUSB_SESSION_POLL_MS));
		goto out;
	}
	musb_port_reset_locked(dev);

	if (!atomic_test_bit(&priv->flags, MUSB_UHC_CONNECTED)) {
		/* A disconnect arrived while the reset was in progress. */
		goto out;
	}

	enum uhc_event_type event;

	switch (priv->speed) {
	case USB_SPEED_SPEED_HS:
		event = UHC_EVT_DEV_CONNECTED_HS;
		break;
	case USB_SPEED_SPEED_LS:
		event = UHC_EVT_DEV_CONNECTED_LS;
		break;
	default:
		event = UHC_EVT_DEV_CONNECTED_FS;
		break;
	}

	if (uhc_submit_event(dev, event, 0) != 0) {
		atomic_clear_bit(&priv->flags, MUSB_UHC_CONNECTED);
		atomic_set_bit(&priv->flags, MUSB_UHC_CONNECT_PENDING);
		(void)k_work_reschedule(&priv->port_work, K_MSEC(MUSB_CONNECT_DEBOUNCE_MS));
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
	uint16_t tx = sys_read16(base + MUSB_TXIS);
	uint16_t rx = sys_read16(base + MUSB_RXIS);

	/* The indexed CSR and FIFO belong to the worker. An endpoint IRQ
	 * may arrive without any common interrupt bit set.
	 */
	if (tx != 0U) {
		sys_write16(tx, base + MUSB_TXIS);
	}
	if (rx != 0U) {
		sys_write16(rx, base + MUSB_RXIS);
	}
	if (tx != 0U || rx != 0U) {
		k_sem_give(&priv->wake);
	}
	if (is == 0U) {
		return;
	}

	/* All common interrupt bits are write-one-to-clear. */
	sys_write8(is, base + MUSB_IS);

	uint8_t devctl = sys_read8(base + MUSB_DEVCTL);
	bool session_lost = !musb_host_session_active(devctl);

	if (musb_latch_port_event(priv, is, session_lost)) {
		bool removed = atomic_test_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING);

		if (removed) {
			k_sem_give(&priv->wake);
		}
		(void)k_work_reschedule(&priv->port_work,
					removed ? K_NO_WAIT : K_MSEC(MUSB_CONNECT_DEBOUNCE_MS));
	}

	if ((is & MUSB_INTR_VBUSERROR) != 0U) {
		uint8_t vbus_devctl = sys_read8(base + MUSB_DEVCTL);

		/*
		 * Match Linux musb_handle_intr_vbuserr(): an A-device can see
		 * short VBUS dips from a bus-powered device's inrush current.
		 * Re-arm SESSION immediately (up to three interrupts) so the
		 * OTG state machine does not fall back to B_IDLE.
		 */
		atomic_val_t retries = atomic_get(&priv->vbuserr_retry);

		if (retries > 0) {
			atomic_dec(&priv->vbuserr_retry);
			LOG_DBG("VBUS error, re-arm session (retry left %u)",
				(unsigned int)(retries - 1));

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

/* The PHY must already force the A-device role when reset is released. */
static int musb_controller_reset(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	mem_addr_t base = cfg->base;
	int ret;

	ret = reset_line_assert_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}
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

	return 0;
}

static int musb_uhc_init(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	int ret;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock controller not ready");
		return -ENODEV;
	}

	if (!device_is_ready(cfg->phy) || !device_is_ready(cfg->reset.dev)) {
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
		(void)clock_control_off(cfg->clock_dev, cfg->clock_id);
		return ret;
	}

	ret = musb_controller_reset(dev);
	if (ret != 0) {
		suniv_usb_phy_release(cfg->phy, SUNIV_USB_PHY_HOST);
		(void)clock_control_off(cfg->clock_dev, cfg->clock_id);
		return ret;
	}
	priv->session_attempted = false;

	LOG_INF("MUSB host init, EPINFO %02x RAMINFO %02x ISCR %08x DEVCTL %02x",
		sys_read8(cfg->base + 0x78), sys_read8(cfg->base + 0x79),
		sys_read32(cfg->phy_regs), sys_read8(cfg->base + MUSB_DEVCTL));

	return 0;
}

static int musb_uhc_enable(const struct device *dev)
{
	const struct musb_uhc_config *cfg = dev->config;
	struct musb_uhc_priv *priv = uhc_get_private(dev);
	mem_addr_t base = cfg->base;
	int ret;

	if (atomic_test_bit(&priv->flags, MUSB_UHC_REMOVED_PENDING)) {
		(void)k_work_reschedule(&priv->port_work, K_NO_WAIT);
		return -EAGAIN;
	}
	atomic_clear(&priv->flags);
	priv->speed = USB_SPEED_SPEED_FS;

	/* init() prepared the first session. After disable or a failed start,
	 * the PHY still forces VBUS valid and SESSION alone can leave MUSB
	 * in B_IDLE. Recreate the internal VBUS edge before resetting the
	 * idle controller, keeping exclusive PHY ownership throughout.
	 */
	if (priv->session_attempted) {
		LOG_INF("restarting host session: DEVCTL %02x", sys_read8(base + MUSB_DEVCTL));
		ret = suniv_usb_phy_restore_host(cfg->phy);
		if (ret != 0) {
			return ret;
		}
		ret = musb_controller_reset(dev);
		if (ret != 0) {
			return ret;
		}
	}
	priv->session_attempted = true;

	/* EP0 owns the first 64 bytes of FIFO RAM. */
	if (musb_fifo_config(base, 0, MUSB_EP0_MPS, true) != 0 ||
	    musb_fifo_config(base, 0, MUSB_EP0_MPS, false) != 0) {
		return -ENOMEM;
	}

	ret = musb_host_session_start(dev);
	if (ret != 0) {
		return ret;
	}

	/* Preserve a connect latched while waiting for the A-device role. */
	sys_write8(MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT |
		   MUSB_INTR_VBUSERROR, base + MUSB_IE);

	/*
	 * The sunxi MUSB host glue in CherryUSB primes EP0 with a dummy
	 * TXRDY write. Without it the first SETUP packet can stay in the FIFO
	 * with CSRL0.TXRDY set and never reach the bus.
	 */
	musb_select_ch(base, 0);
	sys_write8(MUSB_CSR0_TXRDY, base + MUSB_CSRL0);

	/* The ISR consumes pending W1C status after IRQ enable. */
	priv->enabled = true;
	atomic_set(&priv->vbuserr_retry, MUSB_VBUSERR_RETRY_COUNT);
	irq_enable(cfg->irqn);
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
	atomic_val_t flags;

	priv->enabled = false;
	irq_disable(cfg->irqn);
	sys_write8(0, base + MUSB_IE);
	sys_write16(0, base + MUSB_TXIE);
	sys_write16(0, base + MUSB_RXIE);
	(void)k_work_cancel_delayable(&priv->port_work);
	(void)k_work_cancel_delayable(&priv->session_work);
	flags = atomic_clear(&priv->flags);
	musb_abort_all(dev);
	sys_write8(sys_read8(base + MUSB_DEVCTL) & ~MUSB_DEVCTL_SESSION,
		   base + MUSB_DEVCTL);

	/* IRQs are masked, so ending SESSION cannot deliver a disconnect.
	 * Retire the root device and its class bindings on the USB bus thread.
	 */
	if (flags & (BIT(MUSB_UHC_CONNECTED) | BIT(MUSB_UHC_REMOVED_PENDING))) {
		(void)musb_report_removal(dev);
	}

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
	return uhc_submit_event(dev, UHC_EVT_RESETED, 0);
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
		musb_transfer_init(dev);					\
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
