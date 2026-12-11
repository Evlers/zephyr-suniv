/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv bootloader mailbox driver.
 *
 * The bootloader publishes the detected DRAM size and consumes the FEL
 * reboot request through a small shared-memory mailbox.
 */

#define DT_DRV_COMPAT allwinner_suniv_boot_mailbox

#include <stddef.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/misc/suniv_boot_mailbox.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_SHELL
#include <zephyr/shell/shell.h>
#endif

/* Keep in sync with suniv-bootloader/include/sunxi/boot_mailbox.h. */
BUILD_ASSERT(sizeof(struct suniv_boot_mailbox) == 64U,
	     "mailbox ABI must remain 64 bytes");
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.version) == 4U,
	     "version offset");
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.flags) == 8U,
	     "flags offset");
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, boot_record.attempts) == 12U,
	     "attempts offset");
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, fel_request) == 56U,
	     "fel_request offset");
BUILD_ASSERT(offsetof(struct suniv_boot_mailbox, dram_size_mb) == 60U,
	     "dram_size_mb offset");

struct suniv_boot_mailbox_config
{
	volatile struct suniv_boot_mailbox *mailbox;
};

static const struct suniv_boot_mailbox_config suniv_boot_mailbox_cfg = {
	.mailbox = (volatile struct suniv_boot_mailbox *)DT_INST_REG_ADDR(0),
};

static int suniv_boot_mailbox_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

DEVICE_DT_INST_DEFINE(0, suniv_boot_mailbox_init, NULL, NULL,
		      &suniv_boot_mailbox_cfg, POST_KERNEL,
		      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

int suniv_boot_request_fel(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	const struct suniv_boot_mailbox_config *cfg = dev->config;
	volatile uint32_t *request = &cfg->mailbox->fel_request;

	if (!device_is_ready(dev))
		return -ENODEV;

	*request = SUNIV_BOOT_MAILBOX_FEL_MAGIC;
	sys_cache_data_flush_range((void *)request, sizeof(*request));
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

int suniv_boot_get_dram_size_mb(uint32_t *size_mb)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	const struct suniv_boot_mailbox_config *cfg = dev->config;
	uint32_t value;

	if (size_mb == NULL)
		return -EINVAL;
	if (!device_is_ready(dev))
		return -ENODEV;

	value = cfg->mailbox->dram_size_mb;
	if (value == 0U)
		return -ENODATA;

	*size_mb = value;
	return 0;
}

int suniv_boot_confirm_boot(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_DRV_INST(0));
	const struct suniv_boot_mailbox_config *cfg = dev->config;
	volatile uint32_t *attempts = &cfg->mailbox->boot_record.attempts;

	if (!device_is_ready(dev))
		return -ENODEV;

	/* Only clear the counter when the bootloader initialized this layout and
	 * advertises the watchdog counter; a direct FEL exec has neither. */
	if (cfg->mailbox->boot_record.magic != SUNIV_BOOT_MAILBOX_MAGIC ||
	    cfg->mailbox->boot_record.version != SUNIV_BOOT_RECORD_VERSION)
		return -ENODATA;
	if ((cfg->mailbox->boot_record.flags & SUNIV_BOOT_RECORD_FLAG_WATCHDOG) == 0U)
		return -ENOTSUP;

	*attempts = 0U;
	sys_cache_data_flush_range((void *)attempts, sizeof(*attempts));
	return 0;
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
	if (ret != 0)
		shell_error(sh, "cannot request FEL: %d", ret);
	return ret;
}

SHELL_CMD_REGISTER(bootinfo, NULL, "Show bootloader mailbox information",
		   cmd_bootinfo);
SHELL_CMD_REGISTER(fel, NULL, "Reboot into the Boot ROM FEL mode", cmd_fel);
#endif
