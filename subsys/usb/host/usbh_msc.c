/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB host mass storage class: Bulk-Only Transport (BOT) + SCSI read path.
 *
 * Zephyr's host stack has no mass storage class in v4.5. This file adds a
 * small reusable class that binds to the first interface with the Mass
 * Storage class triple (08h/06h/50h), runs the BOT state machine and keeps
 * the LUN enumerated with SCSI INQUIRY and READ CAPACITY(10).
 *
 * Only read-only commands are implemented:
 *   TEST UNIT READY (00h), INQUIRY (12h), READ CAPACITY(10) (25h),
 *   READ(10) (28h) and the class-specific BOT reset (FFh).
 *
 * The transfer helpers (usbh_xfer_*, usbh_req_setup, usbh_desc_*) are the
 * host stack's internal interfaces. They are stable in the pinned v4.5.0
 * tree and are used the same way the in-tree class drivers use them.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/usbh_msc.h>
#include <zephyr/usb/usbh.h>

#include "usbh_ch9.h"
#include "usbh_class.h"
#include "usbh_desc.h"
#include "usbh_device.h"

LOG_MODULE_REGISTER(usbh_msc, CONFIG_USBH_MSC_LOG_LEVEL);

#define BOT_CBW_SIGNATURE	0x43425355U
#define BOT_CSW_SIGNATURE	0x53425355U
#define BOT_CBW_LEN		31U
#define BOT_CSW_LEN		13U

#define SCSI_CMD_TEST_UNIT_READY	0x00U
#define SCSI_CMD_INQUIRY		0x12U
#define SCSI_CMD_READ_CAPACITY10	0x25U
#define SCSI_CMD_READ10			0x28U

#define MSC_READY_RETRIES		20U
#define MSC_READY_RETRY_MS		100U

struct bot_cbw {
	uint32_t signature;
	uint32_t tag;
	uint32_t data_len;
	uint8_t flags;
	uint8_t lun;
	uint8_t cb_len;
	uint8_t cb[16];
} __packed;

struct bot_csw {
	uint32_t signature;
	uint32_t tag;
	uint32_t residue;
	uint8_t status;
} __packed;

struct msc_xfer_ctx {
	struct k_sem sem;
	uint8_t *in_buf;
	size_t in_len;
	size_t got;
	int err;
};

struct usbh_msc_data {
	struct k_mutex lock;
	struct usb_device *udev;
	uint8_t iface;
	uint8_t ep_in;
	uint8_t ep_out;
	uint16_t mps_in;
	uint16_t mps_out;
	uint32_t block_count;
	uint32_t block_size;
	uint32_t tag;
	uint8_t lun;
	char vendor[9];
	char product[17];
	char revision[5];
	bool ready;
	struct msc_xfer_ctx xfer_ctx;
};

static struct usbh_msc_data msc;

static int msc_xfer_cb(struct usb_device *const udev,
		       struct uhc_transfer *const xfer)
{
	struct msc_xfer_ctx *ctx = xfer->priv;

	ctx->err = xfer->err;
	ctx->got = 0U;

	if (xfer->err == 0 && ctx->in_buf != NULL && xfer->buf != NULL) {
		ctx->got = MIN(xfer->buf->len, ctx->in_len);
		memcpy(ctx->in_buf, xfer->buf->data, ctx->got);
	}

	usbh_xfer_buf_free(udev, xfer->buf);
	(void)uhc_xfer_unref(xfer);
	k_sem_give(&ctx->sem);

	return 0;
}

static int msc_bulk(uint8_t ep, const void *out, void *in, size_t len,
		    bool dir_in)
{
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	int ret;

	if (msc.udev == NULL) {
		return -ENODEV;
	}

	xfer = usbh_xfer_alloc(msc.udev, ep, msc_xfer_cb, &msc.xfer_ctx);
	if (xfer == NULL) {
		return -ENOMEM;
	}

	buf = usbh_xfer_buf_alloc(msc.udev, len);
	if (buf == NULL) {
		(void)uhc_xfer_unref(xfer);
		return -ENOMEM;
	}

	xfer->buf = buf;

	if (!dir_in && len > 0U) {
		net_buf_add_mem(buf, out, len);
	}

	msc.xfer_ctx.in_buf = dir_in ? in : NULL;
	msc.xfer_ctx.in_len = dir_in ? len : 0U;
	msc.xfer_ctx.got = 0U;
	msc.xfer_ctx.err = 0;
	k_sem_reset(&msc.xfer_ctx.sem);

	ret = usbh_xfer_enqueue(msc.udev, xfer);
	if (ret != 0) {
		usbh_xfer_buf_free(msc.udev, xfer->buf);
		(void)uhc_xfer_unref(xfer);
		return ret;
	}

	/*
	 * The UHC driver completes the transfer before enqueue returns, so the
	 * completion event is already queued. Wait for the host stack thread to
	 * run the callback and release the transfer.
	 */
	if (k_sem_take(&msc.xfer_ctx.sem, K_MSEC(5000)) != 0) {
		LOG_ERR("bulk transfer timeout");
		return -ETIMEDOUT;
	}

	if (msc.xfer_ctx.err != 0) {
		return msc.xfer_ctx.err;
	}

	if (dir_in && msc.xfer_ctx.got != len) {
		return -EIO;
	}

	return 0;
}

int usbh_msc_bot_reset(void)
{
	int ret;

	if (!msc.ready) {
		return -ENODEV;
	}

	k_mutex_lock(&msc.lock, K_FOREVER);

	/* Bulk-Only Mass Storage Reset: OUT, class, interface. */
	ret = usbh_req_setup(msc.udev, 0x21U, 0xffU, 0U, msc.iface, 0U, NULL);
	msc.tag = 0U;
	k_msleep(10);

	k_mutex_unlock(&msc.lock);

	return ret;
}

static int msc_bot_cmd(const uint8_t *cb, uint8_t cb_len, bool dir_in,
		       void *data, uint32_t data_len)
{
	struct bot_cbw cbw = {
		.signature = sys_cpu_to_le32(BOT_CBW_SIGNATURE),
		.data_len = sys_cpu_to_le32(data_len),
		.flags = dir_in ? 0x80U : 0x00U,
		.lun = msc.lun,
		.cb_len = cb_len,
	};
	struct bot_csw csw;
	uint32_t tag = ++msc.tag;
	int ret;

	memcpy(cbw.cb, cb, cb_len);
	cbw.tag = sys_cpu_to_le32(tag);

	ret = msc_bulk(msc.ep_out, &cbw, NULL, sizeof(cbw), false);
	if (ret != 0) {
		goto reset;
	}

	if (data_len > 0U) {
		ret = msc_bulk(dir_in ? msc.ep_in : msc.ep_out,
			       dir_in ? NULL : data,
			       dir_in ? data : NULL, data_len, dir_in);
		if (ret != 0) {
			goto reset;
		}
	}

	ret = msc_bulk(msc.ep_in, NULL, &csw, sizeof(csw), true);
	if (ret != 0) {
		goto reset;
	}

	if (sys_le32_to_cpu(csw.signature) != BOT_CSW_SIGNATURE ||
	    sys_le32_to_cpu(csw.tag) != tag) {
		LOG_ERR("invalid CSW signature/tag");
		goto reset;
	}

	if (csw.status == 2U) {
		LOG_ERR("BOT phase error");
		goto reset;
	}

	if (csw.status == 1U) {
		LOG_WRN("SCSI command %02x failed, residue %u", cb[0],
			sys_le32_to_cpu(csw.residue));
		return -EIO;
	}

	return 0;

reset:
	LOG_ERR("SCSI command %02x failed: %d", cb[0], ret);
	(void)usbh_req_setup(msc.udev, 0x21U, 0xffU, 0U, msc.iface, 0U, NULL);
	msc.tag = 0U;
	return ret;
}

static int msc_test_unit_ready(void)
{
	uint8_t cb[6] = { SCSI_CMD_TEST_UNIT_READY, 0, 0, 0, 0, 0 };

	return msc_bot_cmd(cb, sizeof(cb), false, NULL, 0U);
}

static int msc_inquiry(void)
{
	uint8_t cb[6] = { SCSI_CMD_INQUIRY, 0, 0, 0, 36, 0 };
	uint8_t data[36];
	int ret;

	ret = msc_bot_cmd(cb, sizeof(cb), true, data, sizeof(data));
	if (ret != 0) {
		return ret;
	}

	memcpy(msc.vendor, &data[8], 8);
	memcpy(msc.product, &data[16], 16);
	memcpy(msc.revision, &data[32], 4);
	msc.vendor[8] = '\0';
	msc.product[16] = '\0';
	msc.revision[4] = '\0';

	LOG_INF("INQUIRY: %.8s %.16s %.4s", msc.vendor, msc.product,
		msc.revision);

	return 0;
}

static int msc_read_capacity(void)
{
	uint8_t cb[10] = { SCSI_CMD_READ_CAPACITY10, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	uint8_t data[8];
	uint32_t last_lba;
	uint32_t block_size;
	int ret;

	ret = msc_bot_cmd(cb, sizeof(cb), true, data, sizeof(data));
	if (ret != 0) {
		return ret;
	}

	last_lba = sys_get_be32(&data[0]);
	block_size = sys_get_be32(&data[4]);

	if (block_size == 0U) {
		return -EIO;
	}

	msc.block_count = last_lba + 1U;
	msc.block_size = block_size;

	LOG_INF("READ CAPACITY: %u blocks x %u bytes = %u KiB",
		msc.block_count, msc.block_size,
		(msc.block_count / 1024U) * msc.block_size);

	return 0;
}

static int msc_find_endpoints(struct usb_device *const udev)
{
	msc.ep_in = 0U;
	msc.ep_out = 0U;

	for (uint8_t i = 1U; i < 16U; i++) {
		struct usb_host_ep *in = &udev->ep_in[i];
		struct usb_host_ep *out = &udev->ep_out[i];

		if (in->desc != NULL && msc.ep_in == 0U &&
		    (in->desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) ==
			    USB_EP_TYPE_BULK) {
			msc.ep_in = in->desc->bEndpointAddress;
			msc.mps_in = sys_get_le16((uint8_t *)&in->desc->wMaxPacketSize);
		}

		if (out->desc != NULL && msc.ep_out == 0U &&
		    (out->desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) ==
			    USB_EP_TYPE_BULK) {
			msc.ep_out = out->desc->bEndpointAddress;
			msc.mps_out = sys_get_le16((uint8_t *)&out->desc->wMaxPacketSize);
		}
	}

	if (msc.ep_in == 0U || msc.ep_out == 0U) {
		LOG_ERR("bulk IN/OUT endpoints not found");
		return -ENOTSUP;
	}

	LOG_INF("bulk endpoints IN 0x%02x (%u) OUT 0x%02x (%u)", msc.ep_in,
		msc.mps_in, msc.ep_out, msc.mps_out);

	return 0;
}

static int msc_probe(struct usbh_class_data *const c_data,
		     struct usb_device *const udev, const uint8_t iface)
{
	const struct usb_if_descriptor *ifd = usbh_desc_get_iface(udev, iface);
	int ret;

	ARG_UNUSED(c_data);

	if (ifd == NULL || ifd->bInterfaceClass != USB_BCC_MASS_STORAGE ||
	    ifd->bInterfaceSubClass != 0x06U ||
	    ifd->bInterfaceProtocol != 0x50U) {
		return -ENOTSUP;
	}

	if (msc.ready) {
		return -EBUSY;
	}

	k_mutex_lock(&msc.lock, K_FOREVER);

	msc.udev = udev;
	msc.iface = iface;
	msc.lun = 0U;
	msc.block_count = 0U;
	msc.block_size = 0U;

	ret = msc_find_endpoints(udev);
	if (ret != 0) {
		goto out;
	}

	(void)usbh_req_setup(udev, 0x21U, 0xffU, 0U, iface, 0U, NULL);
	msc.tag = 0U;

	for (uint32_t i = 0U; i < MSC_READY_RETRIES; i++) {
		ret = msc_test_unit_ready();
		if (ret == 0) {
			break;
		}
		k_msleep(MSC_READY_RETRY_MS);
	}

	if (ret != 0) {
		LOG_ERR("device never became ready: %d", ret);
		goto out;
	}

	ret = msc_inquiry();
	if (ret != 0) {
		goto out;
	}

	ret = msc_read_capacity();
	if (ret != 0) {
		goto out;
	}

	msc.ready = true;

out:
	if (ret != 0) {
		msc.udev = NULL;
	}
	k_mutex_unlock(&msc.lock);

	return ret;
}

static int msc_removed(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	k_mutex_lock(&msc.lock, K_FOREVER);
	msc.ready = false;
	msc.udev = NULL;
	msc.block_count = 0U;
	msc.block_size = 0U;
	k_mutex_unlock(&msc.lock);

	LOG_INF("mass storage device removed");

	return 0;
}

bool usbh_msc_ready(void)
{
	return msc.ready;
}

int usbh_msc_get_info(struct usbh_msc_info *info)
{
	if (!msc.ready) {
		return -ENODEV;
	}

	k_mutex_lock(&msc.lock, K_FOREVER);
	info->block_count = msc.block_count;
	info->block_size = msc.block_size;
	info->lun = msc.lun;
	info->ready = msc.ready;
	memcpy(info->vendor, msc.vendor, sizeof(info->vendor));
	memcpy(info->product, msc.product, sizeof(info->product));
	memcpy(info->revision, msc.revision, sizeof(info->revision));
	k_mutex_unlock(&msc.lock);

	return 0;
}

int usbh_msc_read_blocks(uint32_t lba, void *buf, uint32_t count)
{
	uint32_t block_size;
	uint32_t max_blocks;
	uint8_t *dst = buf;
	int ret = 0;

	if (!msc.ready) {
		return -ENODEV;
	}

	if (buf == NULL || count == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&msc.lock, K_FOREVER);

	block_size = msc.block_size;
	max_blocks = MAX(1U, CONFIG_USBH_MSC_MAX_XFER / block_size);

	if (lba >= msc.block_count || count > msc.block_count - lba) {
		ret = -EINVAL;
		goto out;
	}

	while (count > 0U) {
		uint32_t chunk = MIN(count, max_blocks);
		uint32_t len = chunk * block_size;
		uint8_t cb[10] = { SCSI_CMD_READ10, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

		sys_put_be32(lba, &cb[2]);
		cb[7] = (uint8_t)(chunk >> 8);
		cb[8] = (uint8_t)chunk;

		ret = msc_bot_cmd(cb, sizeof(cb), true, dst, len);
		if (ret != 0) {
			break;
		}

		lba += chunk;
		count -= chunk;
		dst += len;
	}

out:
	k_mutex_unlock(&msc.lock);

	return ret;
}

static int msc_init(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	k_mutex_init(&msc.lock);
	k_sem_init(&msc.xfer_ctx.sem, 0, 1);
	msc.ready = false;
	msc.udev = NULL;

	return 0;
}

static struct usbh_class_api msc_api = {
	.init = msc_init,
	.probe = msc_probe,
	.removed = msc_removed,
};

static const struct usbh_class_filter msc_filters[] = {
	{
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_BCC_MASS_STORAGE,
		.sub = 0x06,
		.proto = 0x50,
	},
	{
		.flags = 0,
	},
};

USBH_DEFINE_CLASS(usbh_msc, &msc_api, &msc, msc_filters)
