/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv USB 2.0 PHY driver.
 *
 * The F1C100s/F1C200s integrates a USB 2.0 UTMI PHY at 0x01c13400. Only
 * USB_DP and USB_DM are connected to the SoC; the ID pin and the VBUS
 * comparator are not wired on the MangoPi R3. The PHY therefore forces the
 * ID state (B-device for UDC, A-device for UHC) and reports VBUS as valid.
 *
 * The reference sequence is the board-verified vendor BSP driver
 * (`drv_usb/usb_phy.c`): SRAM remap to give the controller
 * its FIFO RAM, DPDM/ID pull-ups, forced ID/VBUS, and the three tuning
 * words written through the PHY CSR interface.
 */

#define DT_DRV_COMPAT allwinner_suniv_usb_phy

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/usb/usb_phy_suniv.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(usb_phy_suniv, CONFIG_USB_PHY_SUNIV_LOG_LEVEL);

/* PHY glue registers, relative to the PHY node (0x01c13400). */
#define PHY_ISCR		0x00U
#define PHY_CSR			0x10U
#define PHY_SQUELCH_DETECT	0x3cU

#define ISCR_DPDM_PULLUP_EN	BIT(16)
#define ISCR_ID_PULLUP_EN	BIT(17)
#define ISCR_FORCE_ID_MASK	(0x3U << 14)
#define ISCR_FORCE_ID_DEVICE	(0x3U << 14)
#define ISCR_FORCE_ID_HOST	(0x2U << 14)
#define ISCR_FORCE_VBUS_MASK	(0x3U << 12)
#define ISCR_FORCE_VBUS_LOW	(0x2U << 12)
#define ISCR_FORCE_VBUS_VALID	(0x3U << 12)
#define ISCR_VBUS_VALID_SRC	(0x3U << 10)
/* VBUS/ID/DPDM change flags are write-one-to-clear. */
#define ISCR_CHANGE_FLAGS	(BIT(6) | BIT(5) | BIT(4))

struct usb_phy_suniv_config {
	mem_addr_t regs;
	mem_addr_t sram_remap_reg;
	uint32_t sram_remap_set;
	uint32_t sram_remap_clear;
	const struct device *clock_dev;
	clock_control_subsys_t clock_id;
	struct reset_dt_spec reset;
};

struct usb_phy_suniv_data {
	struct k_mutex lock;
	bool in_use;
	enum suniv_usb_phy_role role;
};

/*
 * The PHY tuning words are shifted into the CSR register one bit at a time.
 * This is the same bit-bang sequence used by the vendor BSP.
 */
static void usb_phy_write(mem_addr_t regs, uint32_t addr, uint32_t data, int len)
{
	uint32_t reg;

	for (int i = 0; i < len; i++) {
		reg = sys_read32(regs + PHY_CSR);
		reg &= ~(0xffU << 8);
		reg |= ((addr + i) & 0xffU) << 8;
		reg &= ~BIT(0);
		if ((data & 0x1U) != 0U) {
			reg |= BIT(7);
		} else {
			reg &= ~BIT(7);
		}
		sys_write32(reg | BIT(0), regs + PHY_CSR);
		sys_write32(reg & ~BIT(0), regs + PHY_CSR);
		data >>= 1;
	}
}

int suniv_usb_phy_acquire(const struct device *dev, enum suniv_usb_phy_role role)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;
	uint32_t iscr;
	int ret = 0;

	if (role != SUNIV_USB_PHY_DEVICE && role != SUNIV_USB_PHY_HOST) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->in_use) {
		ret = (data->role == role) ? 0 : -EBUSY;
		goto out;
	}

	/* Reset the PHY so a pull-up left enabled by the BROM FEL code
	 * produces a real disconnect before the application reconnects.
	 */
	ret = reset_line_assert_dt(&cfg->reset);
	if (ret != 0) {
		goto out;
	}
	k_msleep(10);
	ret = reset_line_deassert_dt(&cfg->reset);
	if (ret != 0) {
		goto out;
	}
	k_msleep(1);

	/* Hand the USB FIFO RAM to the OTG controller before it is enabled. */
	if (cfg->sram_remap_reg != 0U) {
		uint32_t old_remap = sys_read32(cfg->sram_remap_reg);
		uint32_t remap = old_remap;

		remap &= ~cfg->sram_remap_clear;
		remap |= cfg->sram_remap_set;
		sys_write32(remap, cfg->sram_remap_reg);
		LOG_INF("sram remap %08x -> %08x", old_remap, remap);
	}

	/*
	 * The vendor BSP writes the pull-up/source, force-ID and force-VBUS
	 * fields in separate register accesses and clears the write-one-to-
	 * clear change flags each time. Follow that order for the host role;
	 * it matters because the PHY latches the forced ID after the pull-up
	 * is enabled.
	 */
	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_DPDM_PULLUP_EN);
	iscr |= ISCR_ID_PULLUP_EN | ISCR_VBUS_VALID_SRC;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_FORCE_ID_MASK);
	/* A-device (host) forces ID low, B-device (peripheral) high. */
	iscr |= (role == SUNIV_USB_PHY_HOST) ? ISCR_FORCE_ID_HOST :
					       ISCR_FORCE_ID_DEVICE;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_FORCE_VBUS_MASK);
	iscr |= ISCR_FORCE_VBUS_LOW;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~ISCR_CHANGE_FLAGS;
	iscr |= ISCR_FORCE_VBUS_VALID;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

	/* 45 ohm regulation, magnitude/rate and disconnect threshold. */
	usb_phy_write(cfg->regs, 0x0c, 0x01, 1);
	usb_phy_write(cfg->regs, 0x20, 0x14, 5);
	usb_phy_write(cfg->regs, 0x2a, 0x03, 2);

	LOG_INF("acquired role %d: iscr %08x", role,
		sys_read32(cfg->regs + PHY_ISCR));

	data->in_use = true;
	data->role = role;
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

int suniv_usb_phy_connect(const struct device *dev)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;
	uint32_t iscr;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->in_use) {
		ret = -EPERM;
		goto out;
	}

	/* The host role is already active after acquire; no pull-up to add. */
	if (data->role == SUNIV_USB_PHY_HOST) {
		goto out;
	}

	iscr = sys_read32(cfg->regs + PHY_ISCR);

	/*
	 * The BROM FEL code can leave the D+ pull-up enabled. Force a visible
	 * disconnect before reconnecting so the host re-enumerates the
	 * application device instead of keeping the FEL device.
	 */
	if ((iscr & ISCR_DPDM_PULLUP_EN) != 0U) {
		sys_write32(iscr & ~(ISCR_CHANGE_FLAGS | ISCR_DPDM_PULLUP_EN),
			    cfg->regs + PHY_ISCR);
		k_msleep(10);
		iscr = sys_read32(cfg->regs + PHY_ISCR);
	}

	iscr &= ~ISCR_CHANGE_FLAGS;
	iscr |= ISCR_DPDM_PULLUP_EN;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

	LOG_INF("connected: iscr %08x", iscr);
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

void suniv_usb_phy_disconnect(const struct device *dev)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;
	uint32_t iscr;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->in_use && data->role == SUNIV_USB_PHY_DEVICE) {
		iscr = sys_read32(cfg->regs + PHY_ISCR);
		iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_DPDM_PULLUP_EN);
		sys_write32(iscr, cfg->regs + PHY_ISCR);
	}

	k_mutex_unlock(&data->lock);
}

int suniv_usb_phy_restore_host(const struct device *dev)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;
	uint32_t iscr;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->in_use || data->role != SUNIV_USB_PHY_HOST) {
		ret = -EPERM;
		goto out;
	}

	/*
	 * Re-assert the forced host ID and generate a VBUS rise. The OTG
	 * state machine only leaves B_IDLE when it sees a new VBUS session;
	 * writing the same valid level again is not enough. Keep the ID force
	 * at the host level throughout - toggling it makes the SIE drop the
	 * host session.
	 */
	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_FORCE_ID_MASK |
		  ISCR_FORCE_VBUS_MASK);
	iscr |= ISCR_FORCE_ID_HOST | ISCR_FORCE_VBUS_LOW;
	sys_write32(iscr, cfg->regs + PHY_ISCR);
	k_msleep(10);

	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_FORCE_VBUS_MASK);
	iscr |= ISCR_FORCE_VBUS_VALID;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

	iscr = sys_read32(cfg->regs + PHY_ISCR);
	iscr &= ~ISCR_CHANGE_FLAGS;
	iscr |= ISCR_ID_PULLUP_EN | ISCR_VBUS_VALID_SRC;
	sys_write32(iscr, cfg->regs + PHY_ISCR);

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

void suniv_usb_phy_set_squelch_detect(const struct device *dev, bool enabled)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);

	/*
	 * The PHY register field is active low: 0 enables squelch detection
	 * and 2 disables it. Linux's sunxi MUSB glue uses this sequence around
	 * the root-port reset.
	 */
	if (data->in_use && data->role == SUNIV_USB_PHY_HOST) {
		usb_phy_write(cfg->regs, PHY_SQUELCH_DETECT, enabled ? 0U : 2U, 2);
	}

	k_mutex_unlock(&data->lock);
}

void suniv_usb_phy_release(const struct device *dev, enum suniv_usb_phy_role role)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;
	uint32_t iscr;

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->in_use && data->role == role) {
		iscr = sys_read32(cfg->regs + PHY_ISCR);
		iscr &= ~(ISCR_CHANGE_FLAGS | ISCR_DPDM_PULLUP_EN |
			  ISCR_FORCE_ID_MASK | ISCR_FORCE_VBUS_MASK);
		sys_write32(iscr, cfg->regs + PHY_ISCR);
		data->in_use = false;
	}

	k_mutex_unlock(&data->lock);
}

static int usb_phy_suniv_init(const struct device *dev)
{
	const struct usb_phy_suniv_config *cfg = dev->config;
	struct usb_phy_suniv_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("USB PHY clock controller not ready");
		return -ENODEV;
	}

	if (!device_is_ready(cfg->reset.dev)) {
		LOG_ERR("USB PHY reset controller not ready");
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_id);
	if (ret != 0) {
		LOG_ERR("cannot enable USB PHY clock: %d", ret);
		return ret;
	}

	ret = reset_line_deassert_dt(&cfg->reset);
	if (ret != 0) {
		LOG_ERR("cannot release USB PHY reset: %d", ret);
		(void)clock_control_off(cfg->clock_dev, cfg->clock_id);
		return ret;
	}

	LOG_DBG("ready");
	return 0;
}

#define USB_PHY_SUNIV_INIT(n)                                                      \
	static const struct usb_phy_suniv_config usb_phy_suniv_cfg_##n = {         \
		.regs = DT_INST_REG_ADDR(n),                                        \
		.sram_remap_reg = DT_INST_PROP_OR(n, sram_remap_reg, 0),             \
		.sram_remap_set = DT_INST_PROP_OR(n, sram_remap_set, 0),             \
		.sram_remap_clear = DT_INST_PROP_OR(n, sram_remap_clear, 0),          \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                  \
		.clock_id = (clock_control_subsys_t)(uintptr_t)DT_INST_CLOCKS_CELL(n, clkid), \
		.reset = RESET_DT_SPEC_INST_GET(n),                                  \
	};                                                                          \
	static struct usb_phy_suniv_data usb_phy_suniv_data_##n;                    \
	DEVICE_DT_INST_DEFINE(n, usb_phy_suniv_init, NULL,                           \
			      &usb_phy_suniv_data_##n, &usb_phy_suniv_cfg_##n,       \
			      POST_KERNEL, CONFIG_USB_PHY_SUNIV_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(USB_PHY_SUNIV_INIT)
