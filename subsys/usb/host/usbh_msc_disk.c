/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Read-only Zephyr disk interface for the USB host mass storage class.
 *
 * Registers the bound mass storage LUN as disk "USB" so the file system
 * stack (ELM FATFS) can mount it. Each read uses usbh_msc_read_blocks_checked()
 * to validate the mounted attachment ID and the buffer capacity for 512-byte
 * sectors. Write and erase requests return -EROFS.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/disk.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/usb/class/usbh_msc.h>

#define USBH_MSC_DISK_NAME   "USB"
#define USBH_MSC_SECTOR_SIZE 512U

/* A mounted volume must never silently follow a replacement device. */
static atomic_t mounted_id;

static int disk_media(struct usbh_msc_info *info)
{
	int ret = usbh_msc_get_info(info);

	if (ret != 0) {
		return ret;
	}
	return info->media_id == (uint32_t)atomic_get(&mounted_id) ? 0 : -ENODEV;
}

static int usbh_msc_disk_init(struct disk_info *disk)
{
	struct usbh_msc_info info;
	int ret;

	ARG_UNUSED(disk);

	ret = usbh_msc_get_info(&info);
	if (ret != 0) {
		return ret;
	}

	if (info.block_size != USBH_MSC_SECTOR_SIZE) {
		return -ENOTSUP;
	}
	atomic_set(&mounted_id, info.media_id);
	return 0;
}

static int usbh_msc_disk_status(struct disk_info *disk)
{
	struct usbh_msc_info info;

	ARG_UNUSED(disk);
	if (!usbh_msc_ready()) {
		return DISK_STATUS_NOMEDIA | DISK_STATUS_UNINIT;
	}
	return disk_media(&info) == 0 ? DISK_STATUS_OK : DISK_STATUS_UNINIT;
}

static int usbh_msc_disk_read(struct disk_info *disk, uint8_t *data_buf,
			      uint32_t start_sector, uint32_t num_sector)
{
	ARG_UNUSED(disk);

	if (num_sector > SIZE_MAX / USBH_MSC_SECTOR_SIZE) {
		return -EINVAL;
	}
	return usbh_msc_read_blocks_checked((uint32_t)atomic_get(&mounted_id),
					    start_sector, data_buf,
					    (size_t)num_sector * USBH_MSC_SECTOR_SIZE,
					    num_sector);
}

static int usbh_msc_disk_write(struct disk_info *disk, const uint8_t *data_buf,
			       uint32_t start_sector, uint32_t num_sector)
{
	ARG_UNUSED(disk);
	ARG_UNUSED(data_buf);
	ARG_UNUSED(start_sector);
	ARG_UNUSED(num_sector);

	return -EROFS;
}

static int usbh_msc_disk_erase(struct disk_info *disk, uint32_t start_sector,
			       uint32_t num_sector)
{
	ARG_UNUSED(disk);
	ARG_UNUSED(start_sector);
	ARG_UNUSED(num_sector);

	return -EROFS;
}

static int usbh_msc_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buff)
{
	struct usbh_msc_info info;
	int ret;

	ARG_UNUSED(disk);

	switch (cmd) {
	case DISK_IOCTL_CTRL_SYNC:
		return disk_media(&info);
	case DISK_IOCTL_CTRL_DEINIT:
		atomic_clear(&mounted_id);
		return 0;
	case DISK_IOCTL_CTRL_INIT:
		return usbh_msc_disk_init(disk);
	case DISK_IOCTL_GET_SECTOR_COUNT:
	case DISK_IOCTL_GET_SECTOR_SIZE:
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		if (buff == NULL) {
			return -EINVAL;
		}
		ret = disk_media(&info);
		if (ret != 0) {
			return ret;
		}
		break;
	default:
		return -EINVAL;
	}

	switch (cmd) {
	case DISK_IOCTL_GET_SECTOR_COUNT:
		*(uint32_t *)buff = info.block_count;
		break;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		*(uint32_t *)buff = info.block_size;
		break;
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		*(uint32_t *)buff = 1U;
		break;
	default:
		break;
	}

	return 0;
}

static const struct disk_operations usbh_msc_disk_ops = {
	.init = usbh_msc_disk_init,
	.status = usbh_msc_disk_status,
	.read = usbh_msc_disk_read,
	.write = usbh_msc_disk_write,
	.erase = usbh_msc_disk_erase,
	.ioctl = usbh_msc_disk_ioctl,
};

static struct disk_info usbh_msc_disk = {
	.name = USBH_MSC_DISK_NAME,
	.ops = &usbh_msc_disk_ops,
};

static int usbh_msc_disk_register(void)
{
	return disk_access_register(&usbh_msc_disk);
}

SYS_INIT(usbh_msc_disk_register, POST_KERNEL, 90);
