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
 * @brief Allwinner suniv USB PHY roles.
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
 * @brief Acquire the shared USB PHY for one role.
 *
 * The first acquisition resets and tunes the PHY, configures FIFO RAM and forces
 * the ID and VBUS state. This can sleep. Acquiring the same role again succeeds
 * without taking another reference.
 *
 * @param dev USB PHY device.
 * @param role Requested host or device role.
 *
 * @retval 0 The requested role is active.
 * @retval -EBUSY The other role owns the PHY.
 * @retval -ENOTSUP The requested role is invalid.
 * @return Other negative errors from the reset controller.
 */
int suniv_usb_phy_acquire(const struct device *dev, enum suniv_usb_phy_role role);

/**
 * @brief Enable the device pull-up so the host can detect the device.
 *
 * If the boot ROM left the pull-up enabled, disconnect briefly before
 * reconnecting. The host role needs no additional setup.
 *
 * @param dev USB PHY device.
 *
 * @retval 0 The device pull-up is enabled or the host role is already active.
 * @retval -EPERM The PHY has not been acquired.
 */
int suniv_usb_phy_connect(const struct device *dev);

/**
 * @brief Disable the device pull-up while retaining ownership of the PHY.
 *
 * Has no effect outside the device role.
 *
 * @param dev USB PHY device.
 */
void suniv_usb_phy_disconnect(const struct device *dev);

/**
 * @brief Clear the pull-up and forced ID and VBUS state for the owning role.
 *
 * A single release ends ownership even after repeated acquisitions. A mismatched
 * role has no effect.
 *
 * @param dev USB PHY device.
 * @param role Previously acquired role.
 */
void suniv_usb_phy_release(const struct device *dev, enum suniv_usb_phy_role role);

/**
 * @brief Restore the forced host ID and signal a new VBUS session.
 *
 * After a disconnect the OTG state machine can remain in B_IDLE. Hold the host ID
 * and force the internal VBUS signal low for 10 ms before restoring it to valid.
 * External port power is unchanged.
 *
 * @param dev USB PHY device.
 *
 * @retval 0 The host signals were restored.
 * @retval -EPERM The PHY is not held in the host role.
 */
int suniv_usb_phy_restore_host(const struct device *dev);

/**
 * @brief Control the UTMI squelch detector in host mode.
 *
 * Disable detection while asserting root port reset and restore it afterwards for
 * reliable high-speed enumeration. Other roles are unaffected.
 *
 * @param dev USB PHY device.
 * @param enabled True to enable detection, false to disable it.
 */
void suniv_usb_phy_set_squelch_detect(const struct device *dev, bool enabled);

#endif /* ZEPHYR_INCLUDE_DRIVERS_USB_USB_PHY_SUNIV_H_ */
