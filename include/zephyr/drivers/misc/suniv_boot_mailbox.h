/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv bootloader mailbox interface.
 */

#ifndef ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_
#define ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_

/**
 * @brief Ask the suniv bootloader to reboot into the BROM FEL mode.
 *
 * Writes the mailbox request, flushes the D-cache for the request word and
 * performs a cold reboot. The bootloader consumes the request on its next
 * entry, before changing clocks, DRAM, SPI or MMU state.
 *
 * @retval 0 The request was accepted and the reboot was started.
 * @retval -ENODEV The mailbox device is not ready.
 */
int suniv_boot_request_fel(void);

/**
 * @brief Read the DRAM size published by the suniv bootloader.
 *
 * The bootloader stores the detected capacity in mailbox offset 28 before
 * jumping to the application.
 *
 * @param[out] size_mb Detected DRAM size in MiB.
 *
 * @retval 0 The size was read.
 * @retval -EINVAL @p size_mb is NULL.
 * @retval -ENODEV The mailbox device is not ready.
 * @retval -ENODATA The bootloader did not publish a size.
 */
int suniv_boot_get_dram_size_mb(uint32_t *size_mb);

#endif /* ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_ */
