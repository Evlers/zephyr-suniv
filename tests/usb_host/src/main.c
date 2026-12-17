/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host-side regression tests. Exercise real Zephyr UHC queues and the
 * MSC/disk drivers with a scripted transport or RAM-backed PIO registers.
 */

#include <zephyr/fs/fs.h>
#include <zephyr/net_buf.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/class/usbh_msc.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/ztest.h>
#include <ff.h>

#include "uhc_musb_suniv.h"
#include "usbh_class_api.h"
#include "usbh_device.h"

enum fault {
	NORMAL,
	BAD_SIGNATURE,
	BAD_TAG,
	PHASE_ERROR,
	RESERVED,
	RESIDUE,
	SHORT_CSW,
	SHORT_DATA,
	COMMAND_FAILED,
	LATE_CALLBACK,
	STALL_CSW,
};

static uint8_t regs[256] __aligned(4);
static struct musb_uhc_priv priv;
static const struct musb_uhc_config cfg = {.base = (mem_addr_t)regs};
static struct uhc_data controller = {.priv = &priv};
static struct usbh_class_data *msc;
static struct uhc_transfer *late;
static struct usb_device udev;
static enum fault fault;
static bool pio;
static bool fail_reset;
static bool fat_volume;
static uint32_t first_lba;
static uint32_t tag;
static uint32_t block_size;
static uint32_t last_lba;
static int recovery[6];
static size_t steps;
static size_t commands;
static uint8_t data[8192];

static struct {
	struct usb_cfg_descriptor config;
	struct usb_if_descriptor iface;
	struct usb_ep_descriptor in;
	struct usb_ep_descriptor out;
} __packed descriptors = {
	.config = {.bNumInterfaces = 1},
	.iface = {
		.bLength = sizeof(struct usb_if_descriptor),
		.bDescriptorType = USB_DESC_INTERFACE,
		.bNumEndpoints = 2,
		.bInterfaceClass = USB_BCC_MASS_STORAGE,
		.bInterfaceSubClass = 6,
		.bInterfaceProtocol = 0x50,
	},
	.in = {
		.bLength = sizeof(struct usb_ep_descriptor),
		.bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x89,
		.bmAttributes = USB_EP_TYPE_BULK,
		.wMaxPacketSize = 512,
	},
	.out = {
		.bLength = sizeof(struct usb_ep_descriptor),
		.bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x07,
		.bmAttributes = USB_EP_TYPE_BULK,
		.wMaxPacketSize = 512,
	},
};

static int deliver(struct uhc_transfer *xfer)
{
	usbh_udev_cb_t cb = xfer->cb;

	return cb(xfer->udev, xfer);
}

static int event(const struct device *dev, const struct uhc_event *evt)
{
	if (fault == LATE_CALLBACK && evt->xfer->ep == 0x89 &&
	    evt->xfer->buf->len == 512) {
		late = evt->xfer;
		return 0;
	}
	return deliver(evt->xfer);
}

/* Sparse 4 MiB FAT16 volume. One FAT, two root sectors and a two-cluster file. */
static void fat_sector(uint32_t lba, uint8_t *sector)
{
	memset(sector, 0, 512);
	switch (lba) {
	case 0:
		sector[0] = 0xeb;
		sector[1] = 0x3c;
		sector[2] = 0x90;
		memcpy(sector + 3, "MSDOS5.0", 8);
		sys_put_le16(512, sector + 11);
		sector[13] = 1;
		sys_put_le16(1, sector + 14);
		sector[16] = 1;
		sys_put_le16(32, sector + 17);
		sys_put_le16(8192, sector + 19);
		sector[21] = 0xf8;
		sys_put_le16(32, sector + 22);
		memcpy(sector + 54, "FAT16   ", 8);
		sys_put_le16(0xaa55, sector + 510);
		break;
	case 1:
		sys_put_le16(0xfff8, sector);
		sys_put_le16(0xffff, sector + 2);
		sys_put_le16(3, sector + 4);
		sys_put_le16(0xffff, sector + 6);
		break;
	case 33:
		memcpy(sector, "CLIP    MJG", 11);
		sector[11] = 0x20;
		sys_put_le16(2, sector + 26);
		sys_put_le32(1024, sector + 28);
		break;
	case 35:
	case 36:
		memset(sector, lba, 512);
		break;
	}
}

static int scripted_enqueue(const struct device *dev, struct uhc_transfer *xfer)
{
	struct net_buf *buf = xfer->buf;
	int err = 0;

	if (pio) {
		return musb_uhc_ep_enqueue(dev, xfer);
	}
	uhc_xfer_append(dev, xfer);
	if (xfer->type == USB_EP_TYPE_CONTROL) {
		if (fail_reset) {
			err = -EPIPE;
		}
		if (steps < ARRAY_SIZE(recovery)) {
			recovery[steps++] = xfer->setup_pkt[1] == 0xff ? 0xff : xfer->setup_pkt[4];
		}
	} else if (xfer->ep == 0x07) {
		tag = sys_get_le32(buf->data + 4);
		first_lba = sys_get_be32(buf->data + 17);
		commands++;
	} else if (xfer->ep != 0x89) {
		err = -EINVAL;
	} else if (net_buf_tailroom(buf) == 13) {
		if (fault == STALL_CSW) {
			fault = NORMAL;
			err = -EPIPE;
		} else {
			net_buf_add_le32(buf, fault == BAD_SIGNATURE ? 0 : 0x53425355);
			net_buf_add_le32(buf, fault == BAD_TAG ? tag + 1U : tag);
			net_buf_add_le32(buf, fault == RESIDUE ? 512 : 0);
			if (fault != SHORT_CSW) {
				net_buf_add_u8(buf, fault == PHASE_ERROR ? 2 : fault == RESERVED ?
					       3 : fault == COMMAND_FAILED ? 1 : 0);
			}
		}
	} else if (net_buf_tailroom(buf) == 8) {
		net_buf_add_be32(buf, last_lba);
		net_buf_add_be32(buf, block_size);
	} else if (fat_volume && net_buf_tailroom(buf) >= 512) {
		while (net_buf_tailroom(buf) >= 512) {
			fat_sector(first_lba++, net_buf_add(buf, 512));
		}
	} else {
		size_t len = net_buf_tailroom(buf) - (fault == SHORT_DATA ? 1 : 0);

		memset(net_buf_add(buf, len), 0xa5, len);
	}
	uhc_xfer_return(dev, xfer, err);
	return 0;
}

static int lock(const struct device *dev)
{
	return uhc_lock_internal(dev, K_FOREVER);
}

static int init(const struct device *dev)
{
	priv.enabled = true;
	priv.speed = USB_SPEED_SPEED_HS;
	atomic_set_bit(&priv.flags, MUSB_UHC_CONNECTED);
	musb_transfer_init(dev);
	return 0;
}

static DEVICE_API(uhc, test_api) = {
	.init = init,
	.lock = lock,
	.unlock = uhc_unlock_internal,
	.ep_enqueue = scripted_enqueue,
	.ep_dequeue = musb_uhc_ep_dequeue,
};

DEVICE_DEFINE(test_uhc, "test_uhc", NULL, NULL, &controller, &cfg,
	      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &test_api);

static const struct device *const dev = DEVICE_GET(test_uhc);
static struct usbh_context host = {.dev = DEVICE_GET(test_uhc)};

static void *setup(void)
{
	k_mutex_init(&controller.mutex);
	STRUCT_SECTION_FOREACH(usbh_class_node, node) {
		if (strcmp(node->c_data->name, "usbh_msc") == 0) {
			msc = node->c_data;
		}
	}
	zassert_not_null(msc);
	udev.ctx = &host;
	udev.speed = USB_SPEED_SPEED_HS;
	udev.dev_desc.bMaxPacketSize0 = 64;
	descriptors.config.wTotalLength = sizeof(descriptors);
	udev.cfg_desc = &descriptors.config;
	udev.ifaces[0].dhp = (void *)&descriptors.iface;
	udev.ep_in[9].desc = &descriptors.in;
	udev.ep_out[7].desc = &descriptors.out;
	zassert_ok(uhc_init(dev, event, &host));
	return NULL;
}

static void before(void *unused)
{
	fault = NORMAL;
	block_size = 512;
	last_lba = 1023;
	steps = 0;
	commands = 0;
	pio = false;
	fail_reset = false;
	fat_volume = false;
	memset(data, 0, sizeof(data));
}

static void after(void *unused)
{
	if (usbh_msc_ready()) {
		zassert_ok(usbh_class_removed(msc));
	}
}

ZTEST_SUITE(suniv_usb, NULL, setup, before, after, NULL);

ZTEST(suniv_usb, test_bot)
{
	zassert_ok(usbh_class_probe(msc, &udev, 0));
	commands = 0;
	zassert_ok(usbh_msc_read_blocks(0, data, 16));
	zassert_equal(commands, 2);
	zassert_equal(data[8191], 0xa5);
	for (fault = BAD_SIGNATURE; fault <= SHORT_CSW; fault++) {
		steps = 0;
		zassert_true(usbh_msc_read_blocks(0, data, 1) < 0);
		if (fault != RESIDUE) {
			zassert_equal(steps, 3);
			zassert_equal(recovery[0], 0xff);
			zassert_equal(recovery[1], 0x89);
			zassert_equal(recovery[2], 7);
		}
	}
	fault = SHORT_DATA;
	zassert_equal(usbh_msc_read_blocks(0, data, 1), -EIO);
	fault = COMMAND_FAILED;
	zassert_equal(usbh_msc_read_blocks(0, data, 1), -EIO);
	fault = STALL_CSW;
	steps = 0;
	zassert_ok(usbh_msc_read_blocks(0, data, 1));
	zassert_equal(steps, 1);
	zassert_equal(recovery[0], 0x89);
}

ZTEST(suniv_usb, test_replacement)
{
	struct usbh_msc_info info;

	zassert_ok(usbh_class_probe(msc, &udev, 0));
	zassert_ok(usbh_msc_get_info(&info));
	zassert_ok(disk_access_init("USB"));
	zassert_ok(disk_access_read("USB", data, 0, 1));
	zassert_equal(disk_access_write("USB", data, 0, 1), -EROFS);
	zassert_ok(usbh_class_removed(msc));
	zassert_equal(usbh_msc_read_blocks(0, data, 1), -ENODEV);
	block_size = 4096;
	zassert_ok(usbh_class_probe(msc, &udev, 0));
	zassert_equal(disk_access_read("USB", data, 0, 1), -ENODEV);
	zassert_ok(disk_access_ioctl("USB", DISK_IOCTL_CTRL_DEINIT, NULL));
	zassert_equal(disk_access_init("USB"), -ENOTSUP);
	zassert_equal(usbh_msc_read_blocks_checked(info.media_id, 0, data, 512, 1), -ENODEV);
	zassert_ok(usbh_msc_get_info(&info));
	zassert_equal(usbh_msc_read_blocks_checked(info.media_id, 0, data, 512, 1), -EMSGSIZE);
	zassert_equal(data[512], 0);
}

ZTEST(suniv_usb, test_late_callback)
{
	zassert_ok(usbh_class_probe(msc, &udev, 0));
	fault = LATE_CALLBACK;
	zassert_equal(usbh_msc_read_blocks(0, data, 1), -ETIMEDOUT);
	zassert_not_null(late);
	fault = NORMAL;
	zassert_ok(usbh_msc_read_blocks(0, &data[512], 1));
	zassert_ok(deliver(late));
	late = NULL;
	zassert_equal(data[0], 0);
	zassert_equal(data[512], 0xa5);
}

ZTEST(suniv_usb, test_invalid_media)
{
	last_lba = UINT32_MAX;
	zassert_equal(usbh_class_probe(msc, &udev, 0), -ENOTSUP);
	last_lba = 1023;
	descriptors.in.wMaxPacketSize = 0;
	zassert_equal(usbh_class_probe(msc, &udev, 0), -ENOTSUP);
	descriptors.in.wMaxPacketSize = 512;
	descriptors.out.bDescriptorType = USB_DESC_INTERFACE;
	zassert_equal(usbh_class_probe(msc, &udev, 0), -ENOTSUP);
	descriptors.out.bDescriptorType = USB_DESC_ENDPOINT;
}

/* The controller tests exercise the actual worker. Only the FIFO contents,
 * hardware changes to CSR bits and interrupt wake-ups are supplied here.
 */
static int complete(struct usb_device *device, struct uhc_transfer *xfer)
{
	int *count = xfer->priv;

	(*count)++;
	return 0;
}

static struct uhc_transfer *packet(uint8_t ep, size_t size, int *done)
{
	struct uhc_transfer *xfer;

	pio = true;
	priv.owner = &udev;
	xfer = uhc_xfer_alloc_with_buf(dev, ep, &udev, complete, done, size);
	zassert_not_null(xfer);
	return xfer;
}

static void release_packet(struct uhc_transfer *xfer)
{
	uhc_xfer_buf_free(dev, xfer->buf);
	uhc_xfer_unref(xfer);
}

static void next_irq(void)
{
	k_sem_give(&priv.wake);
	k_sleep(K_TICKS(1));
}

ZTEST(suniv_usb, test_control_read)
{
	int done = 0;
	struct uhc_transfer *xfer = packet(0x80, 8, &done);

	priv.owner = NULL;
	xfer->setup_pkt[0] = 0x80;
	xfer->setup_pkt[1] = USB_SREQ_GET_DESCRIPTOR;
	xfer->setup_pkt[6] = 8;
	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_sleep(K_TICKS(1));
	zassert_equal(priv.active.phase, MUSB_SETUP);
	zassert_equal(regs[MUSB_TXIE], 1);
	regs[MUSB_CSRL0] = 0U;
	next_irq();
	zassert_equal(priv.active.phase, MUSB_DATA_IN);
	regs[MUSB_CSRL0] = MUSB_CSR0_RXRDY;
	sys_put_le16(8, &regs[MUSB_RXCOUNT]);
	next_irq();
	zassert_equal(priv.active.phase, MUSB_STATUS_OUT);
	zassert_equal(xfer->buf->len, 8);
	zassert_equal(done, 0);
	regs[MUSB_CSRL0] = 0;
	next_irq();
	zassert_equal(done, 1);
	zassert_ok(xfer->err);
	release_packet(xfer);
}

ZTEST(suniv_usb, test_in_short_packet)
{
	int done = 0;
	struct uhc_transfer *xfer = packet(0x89, 1536, &done);

	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_sleep(K_TICKS(1));
	uint8_t ch = priv.active.channel;

	zassert_true(ch > 0 && ch < MUSB_CHANNELS);
	zassert_equal(regs[MUSB_RXTYPE] & 15, 9);
	zassert_equal(regs[MUSB_TXCSRH] & MUSB_TXCSRH_MODE, 0);
	zassert_equal(regs[MUSB_RXIE], BIT(ch));
	next_irq();
	zassert_equal(xfer->buf->len, 0);
	for (int i = 0; i < 2; i++) {
		memset(&regs[MUSB_FIFO(ch)], i + 1, 4);
		sys_put_le16(i == 0 ? 512 : 5, &regs[MUSB_RXCOUNT]);
		regs[MUSB_RXCSRL] = MUSB_RXCSRL_RXRDY;
		next_irq();
		zassert_equal(done, i);
	}
	zassert_equal(xfer->buf->len, 517);
	zassert_equal(xfer->buf->data[511], 1);
	zassert_equal(xfer->buf->data[516], 2);
	zassert_equal(regs[MUSB_RXIE], 0);
	zassert_ok(xfer->err);
	release_packet(xfer);
}

ZTEST(suniv_usb, test_cancel)
{
	int done1 = 0;
	int done2 = 0;
	struct uhc_transfer *a = packet(0x89, 512, &done1);
	struct uhc_transfer *b = packet(0x07, 31, &done2);

	net_buf_add(b->buf, 31);
	zassert_ok(uhc_ep_enqueue(dev, a));
	zassert_ok(uhc_ep_enqueue(dev, b));
	k_sleep(K_TICKS(1));
	zassert_equal(priv.active.xfer, a);
	zassert_ok(uhc_ep_dequeue(dev, b));
	zassert_ok(uhc_ep_dequeue(dev, a));
	zassert_ok(uhc_ep_dequeue(dev, a));
	next_irq();
	zassert_equal(done1, 1);
	zassert_equal(done2, 1);
	zassert_equal(a->err, -ECONNRESET);
	zassert_equal(b->err, -ECONNRESET);
	zassert_is_null(priv.active.xfer);
	zassert_equal(regs[MUSB_RXIE], 0);
	release_packet(a);
	release_packet(b);
}

ZTEST(suniv_usb, test_out_timeout)
{
	int done = 0;
	struct uhc_transfer *xfer = packet(7, 1024, &done);

	net_buf_add(xfer->buf, 1024);
	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_msleep(600);
	zassert_equal(priv.active.offset, 512);
	regs[MUSB_TXCSRL] = 0;
	next_irq();
	zassert_equal(priv.active.offset, 1024);
	k_msleep(500);
	zassert_equal(done, 1);
	zassert_equal(xfer->err, -ETIMEDOUT);
	zassert_equal(regs[MUSB_TXIE], 0);
	release_packet(xfer);
}

ZTEST(suniv_usb, test_error_and_disconnect)
{
	int done = 0;
	struct uhc_transfer *xfer = packet(0x89, 13, &done);

	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_sleep(K_TICKS(1));
	sys_put_le16(14, &regs[MUSB_RXCOUNT]);
	regs[MUSB_RXCSRL] = MUSB_RXCSRL_RXRDY;
	next_irq();
	zassert_equal(xfer->err, -EMSGSIZE);
	zassert_equal(xfer->buf->len, 0);
	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_sleep(K_TICKS(1));
	regs[MUSB_RXCSRL] = MUSB_RXCSRL_STALLED;
	next_irq();
	zassert_equal(xfer->err, -EPIPE);
	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_sleep(K_TICKS(1));
	atomic_clear_bit(&priv.flags, MUSB_UHC_CONNECTED);
	next_irq();
	zassert_equal(xfer->err, -ECONNRESET);
	zassert_equal(done, 3);
	zassert_equal(uhc_ep_enqueue(dev, xfer), -ENODEV);
	atomic_set_bit(&priv.flags, MUSB_UHC_CONNECTED);
	zassert_equal(uhc_ep_enqueue(dev, xfer), -ENODEV);
	release_packet(xfer);
}

ZTEST(suniv_usb, test_fast_reconnect)
{
	struct musb_uhc_priv *port = &priv;

	atomic_set_bit(&port->flags, MUSB_UHC_CONNECTED);
	zassert_false(musb_latch_port_event(port, MUSB_INTR_CONNECT, false));
	zassert_true(musb_latch_port_event(port, MUSB_INTR_DISCONNECT, false));
	zassert_true(musb_latch_port_event(port, MUSB_INTR_CONNECT, false));
	zassert_true(atomic_test_bit(&port->flags, MUSB_UHC_REMOVED_PENDING));
	zassert_true(atomic_test_bit(&port->flags, MUSB_UHC_CONNECT_PENDING));
	zassert_false(atomic_test_bit(&port->flags, MUSB_UHC_CONNECTED));
	atomic_set(&port->flags, BIT(MUSB_UHC_CONNECTED));
	zassert_true(musb_latch_port_event(port, MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT, false));
	zassert_true(atomic_test_bit(&port->flags, MUSB_UHC_REMOVED_PENDING));
	zassert_true(atomic_test_bit(&port->flags, MUSB_UHC_CONNECT_PENDING));
	atomic_set(&port->flags, BIT(MUSB_UHC_CONNECTED));
	zassert_true(musb_latch_port_event(port, MUSB_INTR_CONNECT, true));
	zassert_true(atomic_test_bit(&port->flags, MUSB_UHC_REMOVED_PENDING));
	atomic_set(&port->flags, BIT(MUSB_UHC_CONNECTED));
}

ZTEST(suniv_usb, test_recovery_failure)
{
	zassert_ok(usbh_class_probe(msc, &udev, 0));
	fault = BAD_TAG;
	fail_reset = true;
	zassert_equal(usbh_msc_read_blocks(0, data, 1), -EPROTO);
	size_t submitted = commands;

	fault = NORMAL;
	zassert_equal(usbh_msc_read_blocks(0, data, 1), -EPIPE);
	zassert_equal(commands, submitted);
	fail_reset = false;
	zassert_ok(usbh_msc_read_blocks(0, data, 1));
	zassert_equal(commands, submitted + 1);
	zassert_equal(steps, 5);
	zassert_equal(recovery[3], 0x89);
	zassert_equal(recovery[4], 7);
}

ZTEST(suniv_usb, test_control_halt_clear)
{
	int done = 0;
	struct uhc_transfer *xfer = packet(0, 8, &done);

	priv.endpoints[1][1] = 0x89;
	xfer->setup_pkt[0] = USB_REQTYPE_RECIPIENT_ENDPOINT;
	xfer->setup_pkt[1] = USB_SREQ_CLEAR_FEATURE;
	xfer->setup_pkt[4] = 0x89;
	zassert_ok(uhc_ep_enqueue(dev, xfer));
	k_sleep(K_TICKS(1));
	regs[MUSB_CSRL0] = 0U;
	next_irq();
	zassert_equal(priv.active.phase, MUSB_STATUS_IN);
	sys_put_le16(0, &regs[MUSB_RXCOUNT]);
	regs[MUSB_CSRL0] = MUSB_CSR0_RXRDY;
	next_irq();
	zassert_equal(done, 1);
	zassert_ok(xfer->err);
	zassert_equal(regs[MUSB_RXCSRL], MUSB_RXCSRL_CLRDT);
	release_packet(xfer);
}

ZTEST(suniv_usb, test_fat_remount)
{
	static FATFS volume;
	static struct fs_mount_t mount = {
		.type = FS_FATFS,
		.mnt_point = "/USB:",
		.fs_data = &volume,
		.flags = FS_MOUNT_FLAG_NO_FORMAT | FS_MOUNT_FLAG_READ_ONLY,
	};
	struct fs_file_t file;

	fat_volume = true;
	last_lba = 8191;
	zassert_ok(usbh_class_probe(msc, &udev, 0));
	fs_file_t_init(&file);
	zassert_ok(fs_mount(&mount));
	zassert_equal(fs_open(&file, "/USB:/missing", FS_O_READ), -ENOENT);
	zassert_ok(fs_unmount(&mount));

	zassert_ok(fs_mount(&mount));
	zassert_ok(fs_open(&file, "/USB:/CLIP.MJG", FS_O_READ));
	zassert_equal(fs_read(&file, data, 512), 512);
	zassert_equal(data[0], 35);
	zassert_ok(usbh_class_removed(msc));
	zassert_ok(usbh_class_probe(msc, &udev, 0));
	zassert_true(fs_read(&file, data, 512) < 0);
	(void)fs_close(&file);
	zassert_ok(fs_unmount(&mount));

	fs_file_t_init(&file);
	zassert_ok(fs_mount(&mount));
	zassert_ok(fs_open(&file, "/USB:/CLIP.MJG", FS_O_READ));
	zassert_equal(fs_read(&file, data, sizeof(data)), 1024);
	zassert_equal(data[511], 35);
	zassert_equal(data[512], 36);
	zassert_ok(fs_close(&file));
	zassert_ok(fs_unmount(&mount));
}
