/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv bootloader mailbox driver.
 *
 * The bootloader publishes the detected DRAM size and consumes the FEL
 * reboot request through a small shared-memory mailbox in the separate SRAM
 * window at 0xB000. The flat MMU leaves low SRAM uncached, so accesses here
 * go directly to the retained memory.
 */

#define DT_DRV_COMPAT allwinner_suniv_boot_mailbox

#include <stddef.h>

#include <zephyr/device.h>
#include <zephyr/drivers/misc/suniv_boot_mailbox.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_SHELL
#include <zephyr/shell/shell.h>
#endif

/* Keep in sync with suniv-bootloader/include/sunxi/boot_mailbox.h. */
BUILD_ASSERT(sizeof(struct suniv_boot_mailbox) == 64U);
BUILD_ASSERT(sizeof(struct suniv_boot_record) == 32U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.magic) == 0U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.version) == 4U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.flags) == 8U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.attempts) == 12U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.dram_size_mb) == 16U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.reserved) == 20U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.crc32) == 28U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, fel_context) == 32U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, fel_request.magic) == 48U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, fel_request.check) == 52U);
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, reserved) == 56U);
BUILD_ASSERT(DT_INST_REG_SIZE(0) == sizeof(struct suniv_boot_mailbox));
BUILD_ASSERT(IS_ALIGNED(DT_INST_REG_ADDR(0), 32U));

static volatile struct suniv_boot_mailbox *const mailbox =
	(volatile struct suniv_boot_mailbox *)DT_INST_REG_ADDR(0);

static int suniv_boot_mailbox_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

DEVICE_DT_INST_DEFINE(0, suniv_boot_mailbox_init, NULL, NULL, NULL,
		      PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

static uint32_t record_crc(const struct suniv_boot_record *record)
{
	return crc32_ieee((const uint8_t *)record, offsetof(struct suniv_boot_record, crc32));
}

/* The first watchdog feed may update attempts and CRC together. */
static bool read_record_locked(struct suniv_boot_record *record)
{
	*record = mailbox->boot_record;
	return record->magic == SUNIV_BOOT_MAILBOX_MAGIC &&
	       record->version == SUNIV_BOOT_RECORD_VERSION &&
	       record->crc32 == record_crc(record);
}

static void publish_record_locked(struct suniv_boot_record *record)
{
	record->magic = SUNIV_BOOT_MAILBOX_MAGIC;
	record->version = SUNIV_BOOT_RECORD_VERSION;
	record->crc32 = record_crc(record);

	/* A reset partway through publication must leave the record invalid. */
	mailbox->boot_record.magic = 0U;
	barrier_dsync_fence_full();
	record->magic = 0U;
	mailbox->boot_record = *record;
	barrier_dsync_fence_full();
	mailbox->boot_record.magic = SUNIV_BOOT_MAILBOX_MAGIC;
	barrier_dsync_fence_full();
}

int suniv_boot_request_fel(void)
{
	struct suniv_boot_record record;

	if (!device_is_ready(DEVICE_DT_GET(DT_DRV_INST(0)))) {
		return -ENODEV;
	}

	/* Keep the request disarmed while repairing a missing handoff. */
	(void)irq_lock();
	mailbox->fel_request.check = 0U;
	barrier_dsync_fence_full();
	if (!read_record_locked(&record)) {
		/* Direct FEL loads have no trusted DRAM size or watchdog state. */
		record = (struct suniv_boot_record){0};
		publish_record_locked(&record);
	}
	mailbox->fel_request.magic = SUNIV_BOOT_MAILBOX_FEL_MAGIC;
	barrier_dsync_fence_full();
	mailbox->fel_request.check = SUNIV_BOOT_MAILBOX_FEL_CHECK;
	barrier_dsync_fence_full();
	sys_reboot(SYS_REBOOT_COLD);
}

int suniv_boot_get_dram_size_mb(uint32_t *size_mb)
{
	struct suniv_boot_record record;
	unsigned int key;
	bool valid;

	if (size_mb == NULL) {
		return -EINVAL;
	}
	if (!device_is_ready(DEVICE_DT_GET(DT_DRV_INST(0)))) {
		return -ENODEV;
	}

	key = irq_lock();
	valid = read_record_locked(&record);
	irq_unlock(key);
	if (!valid || (record.dram_size_mb != 32U && record.dram_size_mb != 64U)) {
		return -ENODATA;
	}

	*size_mb = record.dram_size_mb;
	return 0;
}

int suniv_boot_confirm_boot(void)
{
	struct suniv_boot_record record;
	unsigned int key;
	int ret = 0;

	if (!device_is_ready(DEVICE_DT_GET(DT_DRV_INST(0)))) {
		return -ENODEV;
	}

	key = irq_lock();
	if (!read_record_locked(&record)) {
		ret = -ENODATA;
	} else if (!(record.flags & SUNIV_BOOT_RECORD_FLAG_WATCHDOG)) {
		ret = -ENOTSUP;
	} else if (record.attempts != 0U) {
		record.attempts = 0U;
		publish_record_locked(&record);
	}
	irq_unlock(key);
	return ret;
}

#ifdef CONFIG_SHELL
static int cmd_bootinfo(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t size_mb;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = suniv_boot_get_dram_size_mb(&size_mb);
	if (ret != 0) {
		shell_error(sh, "cannot read bootloader DRAM size: %d", ret);
		return ret;
	}

	shell_print(sh, "DRAM: %u MiB", size_mb);
	return 0;
}

static int cmd_fel(const struct shell *sh, size_t argc, char **argv)
{
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = suniv_boot_request_fel();
	if (ret != 0) {
		shell_error(sh, "cannot request FEL: %d", ret);
	}
	return ret;
}

SHELL_CMD_REGISTER(bootinfo, NULL, "Show bootloader mailbox information",
		   cmd_bootinfo);
SHELL_CMD_REGISTER(fel, NULL, "Reboot into the Boot ROM FEL mode", cmd_fel);
#endif
