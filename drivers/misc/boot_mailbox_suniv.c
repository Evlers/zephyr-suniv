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

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/misc/suniv_boot_mailbox.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/sys_io.h>

#ifdef CONFIG_SHELL
#include <zephyr/shell/shell.h>
#endif

#define SUNIV_BOOT_MAILBOX_FEL_OFFSET 24U
#define SUNIV_BOOT_MAILBOX_DRAM_SIZE_OFFSET 28U
#define SUNIV_BOOT_MAILBOX_FEL_MAGIC  0xAA55AA55U

struct suniv_boot_mailbox_config
{
	uintptr_t base;
};

static const struct suniv_boot_mailbox_config suniv_boot_mailbox_cfg = {
	.base = DT_INST_REG_ADDR(0),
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
	volatile uint32_t *request =
		(volatile uint32_t *)(cfg->base + SUNIV_BOOT_MAILBOX_FEL_OFFSET);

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

	value = sys_read32(cfg->base + SUNIV_BOOT_MAILBOX_DRAM_SIZE_OFFSET);
	if (value == 0U)
		return -ENODATA;

	*size_mb = value;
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
