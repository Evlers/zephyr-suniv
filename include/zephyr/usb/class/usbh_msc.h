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
 * @brief USB host mass storage (BOT/SCSI) class.
 *
 * The class binds to the first USB Mass Storage Bulk-Only Transport
 * interface found by the Zephyr USB host stack and probes LUN 0 with
 * SCSI TEST UNIT READY, INQUIRY and READ CAPACITY(10).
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
 * This snapshot does not pin the device against removal.
 *
 * @retval true A BOT/SCSI device is bound and initialized.
 * @retval false No device is ready.
 */
bool usbh_msc_ready(void);

/**
 * @brief Get a snapshot of the bound mass storage device.
 *
 * @param[out] info Capacity, identification strings and attachment ID on success.
 *
 * @retval 0 The snapshot was copied.
 * @retval -EINVAL The output pointer is NULL.
 * @retval -ENODEV No device is ready.
 */
int usbh_msc_get_info(struct usbh_msc_info *info);

/**
 * @brief Read logical blocks synchronously from the current device.
 *
 * This call assumes sufficient storage and does not check the attachment ID.
 * Prefer usbh_msc_read_blocks_checked() for removable media. An error can leave
 * the buffer partially filled.
 *
 * @param lba First logical block address.
 * @param[out] buf Storage for at least count times the current block size in bytes.
 * @param count Number of logical blocks to read, greater than zero.
 *
 * @retval 0 All requested blocks were read.
 * @retval -EINVAL The buffer is NULL, the count is zero or the range is invalid.
 * @retval -ENODEV No device is ready.
 * @retval -EMSGSIZE The byte count exceeds the addressable buffer size.
 * @retval -ENOTSUP One block exceeds the transport buffer size.
 * @retval -ENOMEM A transfer resource could not be allocated.
 * @retval -EIO The command failed or returned incomplete data.
 * @retval -EPROTO The BOT status was invalid.
 * @retval -ETIMEDOUT A transfer timed out.
 * @return Other negative errors from the USB host stack.
 */
int usbh_msc_read_blocks(uint32_t lba, void *buf, uint32_t count);

/**
 * @brief Read logical blocks synchronously from a specific attachment.
 *
 * Check the attachment ID and buffer capacity under the same lock as READ(10).
 * Large requests are split into chunks. An error can leave the buffer partially
 * filled.
 *
 * @param media_id Nonzero attachment ID from usbh_msc_get_info().
 * @param lba First logical block address.
 * @param[out] buf Destination buffer.
 * @param capacity Available space in the destination buffer in bytes.
 * @param count Number of logical blocks to read, greater than zero.
 *
 * @retval 0 All requested blocks were read.
 * @retval -EINVAL The buffer is NULL, the count is zero or the range is invalid.
 * @retval -ENODEV No device is ready or the attachment ID is zero or stale.
 * @retval -EMSGSIZE The destination is too small for the requested blocks.
 * @retval -ENOTSUP One block exceeds the transport buffer size.
 * @retval -ENOMEM A transfer resource could not be allocated.
 * @retval -EIO The command failed or returned incomplete data.
 * @retval -EPROTO The BOT status was invalid.
 * @retval -ETIMEDOUT A transfer timed out.
 * @return Other negative errors from the USB host stack.
 */
int usbh_msc_read_blocks_checked(uint32_t media_id, uint32_t lba, void *buf,
				 size_t capacity, uint32_t count);

/**
 * @brief Perform Bulk-Only Transport reset recovery.
 *
 * Send the class reset request, then clear the bulk IN halt followed by the bulk
 * OUT halt. Stop at the first failure.
 *
 * @retval 0 All three recovery requests succeeded.
 * @retval -ENODEV No device is ready.
 * @return Other negative errors from the failed control request.
 */
int usbh_msc_bot_reset(void);

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_USB_CLASS_USBH_MSC_H_ */
