/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB host mass storage class API.
 */

#ifndef ZEPHYR_INCLUDE_USB_CLASS_USBH_MSC_H_
#define ZEPHYR_INCLUDE_USB_CLASS_USBH_MSC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * @brief USB host mass storage (BOT/SCSI) class
 *
 * The class binds to the first USB Mass Storage Bulk-Only Transport
 * interface found by the Zephyr USB host stack and keeps the device
 * enumerated with SCSI INQUIRY and READ CAPACITY(10).
 *
 * Only read-only block access is implemented: TEST UNIT READY, INQUIRY,
 * READ CAPACITY(10) and READ(10). No write path, no formatting and no
 * partition or filesystem handling is done by the class itself.
 *
 * @defgroup usbh_msc USB host mass storage
 * @{
 */

/** Information collected from the selected LUN. */
struct usbh_msc_info {
	/** Number of addressable blocks. */
	uint32_t block_count;
	/** Block size in bytes. */
	uint32_t block_size;
	/** Logical unit number (always 0 for now). */
	uint8_t lun;
	/** T10 vendor identification, NUL terminated. */
	char vendor[9];
	/** T10 product identification, NUL terminated. */
	char product[17];
	/** T10 product revision, NUL terminated. */
	char revision[5];
	/** True while the device is bound and initialized. */
	bool ready;
	/** Nonzero identifier for this attachment, invalid after unplug. */
	uint32_t media_id;
};

/**
 * @brief Check whether a mass storage device is ready.
 *
 * @retval true A BOT/SCSI device is bound and initialized.
 * @retval false No device is ready.
 */
bool usbh_msc_ready(void);

/**
 * @brief Get information about the bound mass storage device.
 *
 * @param[out] info Filled with capacity and INQUIRY strings.
 *
 * @retval 0 Success.
 * @retval -ENODEV No device is ready.
 */
int usbh_msc_get_info(struct usbh_msc_info *info);

/**
 * @brief Read blocks from the bound mass storage device.
 *
 * The call blocks until the transfers complete. Large requests are split
 * into chunks that fit the UHC buffer pool.
 *
 * @param[in]  lba   First logical block address.
 * @param[out] buf   Destination buffer.
 * @param[in]  count Number of blocks to read.
 *
 * @retval 0 Success.
 * @retval -ENODEV No device is ready.
 * @retval -EINVAL Invalid arguments.
 * @retval -EIO SCSI command failed.
 * @retval -ETIMEDOUT Transfer timed out.
 */
int usbh_msc_read_blocks(uint32_t lba, void *buf, uint32_t count);

/**
 * @brief Read from the attachment returned by usbh_msc_get_info().
 *
 * The attachment and byte capacity are checked under the same lock as
 * READ(10). Prefer this API for hot-pluggable media and fixed buffers.
 *
 * @param media_id Nonzero attachment identifier from usbh_msc_info.
 * @param lba First logical block.
 * @param buf Destination buffer.
 * @param capacity Available bytes at buf.
 * @param count Number of logical blocks.
 * @return 0 on success, -ENODEV on removal or replacement, -EMSGSIZE
 *         for insufficient capacity, or another negative error.
 */
int usbh_msc_read_blocks_checked(uint32_t media_id, uint32_t lba, void *buf,
				 size_t capacity, uint32_t count);

/**
 * @brief Reset the mass storage bulk-only transport.
 *
 * Sends the class-specific Bulk-Only Mass Storage Reset request and clears
 * the SCSI state. Normally only needed after a phase error.
 *
 * @retval 0 Success.
 * @retval -ENODEV No device is ready.
 */
int usbh_msc_bot_reset(void);

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_USB_CLASS_USBH_MSC_H_ */
