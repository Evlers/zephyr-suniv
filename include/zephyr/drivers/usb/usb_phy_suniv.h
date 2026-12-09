/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv USB 2.0 PHY driver interface.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_USB_USB_PHY_SUNIV_H_
#define ZEPHYR_INCLUDE_DRIVERS_USB_USB_PHY_SUNIV_H_

#include <stdbool.h>

#include <zephyr/device.h>

/**
 * @brief Allwinner suniv USB PHY roles
 *
 * The F1C200s exposes a single UTMI PHY. The role selects the forced ID
 * state: B-device for the UDC driver, A-device for the UHC driver. The two
 * roles are mutually exclusive because they share the controller.
 */
enum suniv_usb_phy_role {
	SUNIV_USB_PHY_DEVICE = 0,
	SUNIV_USB_PHY_HOST,
};

/**
 * @brief Acquire the shared USB PHY for a role
 *
 * Applies the SRAM remap, PHY tuning and the forced ID/VBUS state used on
 * boards where neither the ID pin nor VBUS is wired to the SoC.
 *
 * @param[in] dev  PHY device
 * @param[in] role Requested role
 *
 * @retval 0 PHY acquired
 * @retval -EBUSY PHY already acquired for another role
 * @retval -ENOTSUP Role not supported
 */
int suniv_usb_phy_acquire(const struct device *dev, enum suniv_usb_phy_role role);

/**
 * @brief Enable the D+ pull-up so the host can detect the device
 *
 * @param[in] dev PHY device
 *
 * @retval 0 Pull-up enabled
 * @retval -EPERM PHY was not acquired
 */
int suniv_usb_phy_connect(const struct device *dev);

/**
 * @brief Disable the D+ pull-up and disconnect from the host
 *
 * @param[in] dev PHY device
 */
void suniv_usb_phy_disconnect(const struct device *dev);

/**
 * @brief Release the USB PHY and disconnect the D+ pull-up
 *
 * @param[in] dev  PHY device
 * @param[in] role Role that was acquired
 */
void suniv_usb_phy_release(const struct device *dev, enum suniv_usb_phy_role role);

/**
 * @brief Re-apply the forced host ID and pulse VBUS
 *
 * A hot-plug disconnect can clear DEVCTL.SESSION and leave the OTG state
 * machine in B_IDLE. Re-assert the forced host ID and generate a VBUS
 * low-to-valid transition so the controller can start a new host session.
 *
 * @param[in] dev PHY device
 *
 * @retval 0 Host state restored
 * @retval -EPERM PHY is not acquired for the host role
 */
int suniv_usb_phy_restore_host(const struct device *dev);

/**
 * @brief Control the UTMI squelch detector
 *
 * The sunxi MUSB glue disables squelch detection while the root port reset is
 * asserted and restores it afterwards. The F1C100s PHY needs the same
 * sequence for reliable high-speed host enumeration.
 *
 * @param[in] dev     PHY device
 * @param[in] enabled True to enable squelch detection
 */
void suniv_usb_phy_set_squelch_detect(const struct device *dev, bool enabled);

#endif /* ZEPHYR_INCLUDE_DRIVERS_USB_USB_PHY_SUNIV_H_ */
