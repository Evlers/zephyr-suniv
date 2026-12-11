/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv bootloader mailbox interface.
 */

#ifndef ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_
#define ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_

#include <stdint.h>

/*
 * Layout of the 64-byte SRAM mailbox at 0x7fc0. Keep in sync with
 * suniv-bootloader/include/sunxi/boot_mailbox.h; the driver asserts the
 * offsets it relies on.
 */
struct suniv_boot_mailbox {
	/* Valid when magic and version match; flags says which fields are live. */
	struct {
		uint32_t magic;
		uint32_t version;
		uint32_t flags;
		uint32_t attempts;
		uint32_t reserved[4];
	} boot_record;
	/* Historical FEL context at 0x7fe0. */
	struct {
		uint32_t sp;
		uint32_t lr;
		uint32_t cpsr;
		uint32_t sctlr;
		uint32_t vbar;
		uint32_t cr;
	} fel_context;
	uint32_t fel_request;
	uint32_t dram_size_mb;
};

#define SUNIV_BOOT_MAILBOX_MAGIC        0x424F4F54U /* "BOOT" */
#define SUNIV_BOOT_MAILBOX_FEL_MAGIC    0xAA55AA55U
#define SUNIV_BOOT_RECORD_VERSION        1U
#define SUNIV_BOOT_RECORD_FLAG_WATCHDOG  0x1U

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
 * The bootloader stores the detected capacity in mailbox offset 60 before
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

/**
 * @brief Clear the retained consecutive-boot counter.
 *
 * The bootloader increments the counter in SRAM before every jump. Call this
 * once the image has reached its first watchdog feed so a later watchdog
 * reset is treated as a new failure sequence.
 *
 * @retval 0 The counter was cleared.
 * @retval -ENODEV The mailbox device is not ready.
 * @retval -ENODATA The bootloader did not initialize the boot_record block.
 * @retval -ENOTSUP The bootloader does not provide the watchdog counter.
 */
int suniv_boot_confirm_boot(void);

#endif /* ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_ */
