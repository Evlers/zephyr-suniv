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

#define SUNIV_BOOT_MAILBOX_MAGIC         0x424F4F54U /* "BOOT" */
#define SUNIV_BOOT_RECORD_VERSION        3U
#define SUNIV_BOOT_RECORD_FLAG_WATCHDOG  0x1U
#define SUNIV_BOOT_MAILBOX_FEL_MAGIC     0xAA55AA55U
#define SUNIV_BOOT_MAILBOX_FEL_CHECK     0x55AA55AAU

/* SRAM 0xB000..0xB03F. All fields are little-endian 32-bit words.
 * xfel SPI staging can overwrite this window. A FEL request is accepted
 * only once and requires both request words and a valid boot record.
 */
struct suniv_boot_record {
	uint32_t magic;         /* Publish last. */
	uint32_t version;
	uint32_t flags;
	uint32_t attempts;      /* Consecutive unconfirmed handoffs. */
	uint32_t dram_size_mb;  /* MiB, or zero if no capacity was detected. */
	uint32_t reserved[2];   /* Write zero, included in the CRC. */
	uint32_t crc32;         /* CRC-32/IEEE over bytes 0..27. */
};

struct suniv_fel_context {
	uint32_t sp;
	uint32_t lr;
	uint32_t cpsr;
	uint32_t sctlr;
};

struct suniv_fel_request {
	uint32_t magic;
	uint32_t check;         /* Commit last, consume even on rejection. */
};

struct suniv_boot_mailbox {
	struct suniv_boot_record boot_record; /* 0xB000 */
	struct suniv_fel_context fel_context; /* 0xB020, saved by BROM entry code */
	struct suniv_fel_request fel_request; /* 0xB030 */
	uint32_t reserved[2];                 /* 0xB038, unused */
};

/**
 * @brief Ask the suniv bootloader to reboot into the BROM FEL mode.
 *
 * Preserves a valid watchdog count or initializes a missing record with
 * watchdog support disabled. Writes the request pair to uncached SRAM
 * and requests a cold reboot. The bootloader consumes the request on
 * its next entry, before changing clocks, DRAM, SPI or MMU state.
 *
 * On success this function does not return.
 *
 * @retval -ENODEV The mailbox device is not ready.
 */
int suniv_boot_request_fel(void);

/**
 * @brief Read the DRAM size published by the suniv bootloader.
 *
 * The capacity and watchdog count belong to the same CRC-protected record.
 * A direct FEL image without a valid handoff has no known capacity.
 *
 * @param[out] size_mb Detected DRAM size in MiB.
 *
 * @retval 0 The size was read.
 * @retval -EINVAL @p size_mb is NULL.
 * @retval -ENODEV The mailbox device is not ready.
 * @retval -ENODATA The mailbox did not contain a valid record or capacity.
 */
int suniv_boot_get_dram_size_mb(uint32_t *size_mb);

/**
 * @brief Clear the retained consecutive-boot counter.
 *
 * The bootloader increments the counter in SRAM before every jump. Call this
 * once the image has reached its first watchdog feed so a later watchdog
 * reset is treated as a new failure sequence. The update is written directly
 * to the uncached mailbox and is valid for hardware watchdog resets.
 *
 * @retval 0 The counter was cleared.
 * @retval -ENODEV The mailbox device is not ready.
 * @retval -ENODATA The bootloader did not initialize the boot_record block.
 * @retval -ENOTSUP The bootloader does not provide the watchdog counter.
 */
int suniv_boot_confirm_boot(void);

#endif /* ZEPHYR_DRIVERS_MISC_SUNIV_BOOT_MAILBOX_H_ */
