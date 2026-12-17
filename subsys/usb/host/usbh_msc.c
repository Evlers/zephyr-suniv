/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB host mass storage class: Bulk-Only Transport (BOT) + SCSI read path.
 *
 * Zephyr's host stack has no mass storage class in v4.5. This file adds a
 * small reusable class that binds to the first interface with the Mass
 * Storage class triple (08h/06h/50h), runs the BOT state machine and probes
 * LUN 0 with SCSI TEST UNIT READY, INQUIRY and READ CAPACITY(10).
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

#define MSC_MAX_BYTES	MIN(CONFIG_USBH_MSC_MAX_XFER, CONFIG_UHC_BUF_POOL_SIZE)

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

BUILD_ASSERT(sizeof(struct bot_cbw) == BOT_CBW_LEN);
BUILD_ASSERT(sizeof(struct bot_csw) == BOT_CSW_LEN);

/* The USBH callback can run after a timeout and even after removal. Each
 * request owns its buffer until both the waiter and callback let go.
 */
struct msc_request {
	struct k_sem done;
	atomic_t refs;
};

K_MEM_SLAB_DEFINE_STATIC_TYPE(msc_requests, struct msc_request, CONFIG_UHC_XFER_COUNT);

struct usbh_msc_data {
	struct usb_device *udev;
	uint8_t iface;
	uint8_t ep_in;
	uint8_t ep_out;
	uint32_t block_count;
	uint32_t block_size;
	uint32_t tag;
	uint8_t lun;
	char vendor[9];
	char product[17];
	char revision[5];
	atomic_t ready;
	uint32_t media_id;
	bool recovery_pending;
};

static struct usbh_msc_data msc;
static K_MUTEX_DEFINE(msc_lock);

static void msc_request_put(struct uhc_transfer *xfer)
{
	struct msc_request *req = xfer->priv;

	if (atomic_dec(&req->refs) == 1) {
		net_buf_unref(xfer->buf);
		uhc_xfer_unref(xfer);
		k_mem_slab_free(&msc_requests, req);
	}
}

static int msc_xfer_cb(struct usb_device *const udev,
		       struct uhc_transfer *const xfer)
{
	struct msc_request *req = xfer->priv;

	ARG_UNUSED(udev);
	k_sem_give(&req->done);
	msc_request_put(xfer);
	return 0;
}

/* Called with msc_lock held. Never publish a caller buffer to the callback. */
static int msc_bulk(uint8_t ep, void *data, size_t len, size_t *actual)
{
	struct msc_request *req;
	struct uhc_transfer *xfer;
	bool in = USB_EP_DIR_IS_IN(ep);
	int ret;

	if (k_mem_slab_alloc(&msc_requests, (void **)&req, K_NO_WAIT) != 0) {
		return -ENOMEM;
	}

	xfer = usbh_xfer_alloc(msc.udev, ep, msc_xfer_cb, req);
	if (xfer == NULL) {
		k_mem_slab_free(&msc_requests, req);
		return -ENOMEM;
	}

	xfer->buf = usbh_xfer_buf_alloc(msc.udev, len);
	if (xfer->buf == NULL) {
		uhc_xfer_unref(xfer);
		k_mem_slab_free(&msc_requests, req);
		return -ENOMEM;
	}
	if (!in) {
		net_buf_add_mem(xfer->buf, data, len);
	}

	k_sem_init(&req->done, 0, 1);
	atomic_set(&req->refs, 2);
	ret = usbh_xfer_enqueue(msc.udev, xfer);
	if (ret != 0) {
		/* A rejected enqueue cannot deliver a callback. */
		msc_request_put(xfer);
	} else if (k_sem_take(&req->done, K_SECONDS(5)) != 0) {
		(void)usbh_xfer_dequeue(msc.udev, xfer);
		ret = -ETIMEDOUT;
	} else {
		ret = xfer->err;
		if (ret == 0 && in) {
			if (xfer->buf->len > len) {
				ret = -EOVERFLOW;
			} else {
				*actual = xfer->buf->len;
				memcpy(data, xfer->buf->data, *actual);
			}
		}
	}

	msc_request_put(xfer);
	return ret;
}

/* Bulk-Only Transport reset recovery, in the order required by BOT 5.3.4. */
static int msc_recover_locked(void)
{
	int ret;

	msc.recovery_pending = true;
	ret = usbh_req_setup(msc.udev, 0x21U, 0xffU, 0U, msc.iface, 0U, NULL);
	if (ret == 0) {
		ret = usbh_req_clear_sfs_halt(msc.udev, msc.ep_in);
	}
	if (ret == 0) {
		ret = usbh_req_clear_sfs_halt(msc.udev, msc.ep_out);
	}
	msc.recovery_pending = (ret != 0);
	return ret;
}

int usbh_msc_bot_reset(void)
{
	int ret;

	k_mutex_lock(&msc_lock, K_FOREVER);
	ret = atomic_get(&msc.ready) ? msc_recover_locked() : -ENODEV;
	k_mutex_unlock(&msc_lock);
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
	size_t received = 0U;
	size_t csw_len = 0U;
	uint32_t residue;
	int ret;

	if (msc.recovery_pending) {
		ret = msc_recover_locked();
		if (ret != 0) {
			return ret;
		}
	}

	memcpy(cbw.cb, cb, cb_len);
	cbw.tag = sys_cpu_to_le32(tag);

	ret = msc_bulk(msc.ep_out, &cbw, sizeof(cbw), NULL);
	if (ret != 0) {
		goto reset;
	}

	if (data_len > 0U) {
		ret = msc_bulk(msc.ep_in, data, data_len, &received);
		if (ret == -EPIPE) {
			/* A data stall may precede a valid command-failed CSW. */
			ret = usbh_req_clear_sfs_halt(msc.udev, msc.ep_in);
		}
		if (ret != 0) {
			goto reset;
		}
	}

	ret = msc_bulk(msc.ep_in, &csw, sizeof(csw), &csw_len);
	if (ret == -EPIPE) {
		ret = usbh_req_clear_sfs_halt(msc.udev, msc.ep_in);
		if (ret == 0) {
			ret = msc_bulk(msc.ep_in, &csw, sizeof(csw), &csw_len);
		}
	}
	if (ret != 0) {
		goto reset;
	}

	if (csw_len != sizeof(csw) ||
	    sys_le32_to_cpu(csw.signature) != BOT_CSW_SIGNATURE ||
	    sys_le32_to_cpu(csw.tag) != tag || csw.status > 1U) {
		ret = -EPROTO;
		goto reset;
	}

	residue = sys_le32_to_cpu(csw.residue);
	if (residue > data_len) {
		ret = -EPROTO;
		goto reset;
	}
	if (csw.status == 1U) {
		return -EIO;
	}

	/* Every supported command has a fixed response length. */
	return received == data_len && residue == 0U ? 0 : -EIO;

reset:
	if (ret != -ENODEV && ret != -ECONNRESET) {
		int recovery = msc_recover_locked();

		if (recovery != 0) {
			LOG_WRN("BOT recovery failed: %d", recovery);
		}
	}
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

	/* READ CAPACITY(10) uses all ones to request READ CAPACITY(16). */
	if (last_lba == UINT32_MAX || block_size > MSC_MAX_BYTES) {
		return -ENOTSUP;
	}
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

static int msc_find_endpoints(struct usb_device *udev,
			      const struct usb_if_descriptor *iface)
{
	const struct usb_cfg_descriptor *cfg = udev->cfg_desc;
	const uint8_t *end = (const uint8_t *)cfg + cfg->wTotalLength;
	const uint8_t *p = (const uint8_t *)iface + iface->bLength;

	msc.ep_in = 0U;
	msc.ep_out = 0U;

	/* The device-wide endpoint table may include unrelated interfaces. */
	while (p < end) {
		const struct usb_desc_header *hdr = (const void *)p;
		const struct usb_ep_descriptor *ep = (const void *)p;
		uint8_t addr;
		uint8_t index;
		uint16_t mps;

		if ((size_t)(end - p) < sizeof(*hdr) || hdr->bLength < sizeof(*hdr) ||
		    hdr->bLength > end - p) {
			return -EINVAL;
		}
		if (hdr->bDescriptorType == USB_DESC_INTERFACE) {
			break;
		}
		p += hdr->bLength;
		if (hdr->bDescriptorType != USB_DESC_ENDPOINT) {
			continue;
		}
		if (hdr->bLength < sizeof(*ep)) {
			return -EINVAL;
		}
		if ((ep->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) != USB_EP_TYPE_BULK) {
			continue;
		}

		addr = ep->bEndpointAddress;
		index = USB_EP_GET_IDX(addr);
		mps = ep->wMaxPacketSize;
		if (index == 0U || index > 15U) {
			return -EINVAL;
		}
		if (udev->speed == USB_SPEED_SPEED_HS) {
			if (mps != 512U) {
				return -ENOTSUP;
			}
		} else if (udev->speed != USB_SPEED_SPEED_FS || mps < 8U || mps > 64U ||
			   !is_power_of_two(mps)) {
			return -ENOTSUP;
		}

		if (USB_EP_DIR_IS_IN(addr)) {
			if (msc.ep_in != 0U || udev->ep_in[index].desc != ep) {
				return -EINVAL;
			}
			msc.ep_in = addr;
		} else {
			if (msc.ep_out != 0U || udev->ep_out[index].desc != ep) {
				return -EINVAL;
			}
			msc.ep_out = addr;
		}
	}

	return msc.ep_in != 0U && msc.ep_out != 0U ? 0 : -ENOTSUP;
}

static int msc_probe(struct usbh_class_data *const c_data,
		     struct usb_device *const udev, const uint8_t iface)
{
	const struct usb_if_descriptor *ifd = usbh_desc_get_iface(udev, iface);
	int ret;

	ARG_UNUSED(c_data);

	if (ifd == NULL || ifd->bLength < sizeof(*ifd) || ifd->bAlternateSetting != 0U ||
	    ifd->bInterfaceClass != USB_BCC_MASS_STORAGE ||
	    ifd->bInterfaceSubClass != 0x06U ||
	    ifd->bInterfaceProtocol != 0x50U) {
		return -ENOTSUP;
	}

	k_mutex_lock(&msc_lock, K_FOREVER);
	if (msc.udev != NULL) {
		k_mutex_unlock(&msc_lock);
		return -EBUSY;
	}

	msc.udev = udev;
	msc.iface = iface;
	msc.lun = 0U;
	msc.block_count = 0U;
	msc.block_size = 0U;

	ret = msc_find_endpoints(udev, ifd);
	if (ret != 0) {
		goto out;
	}

	msc.recovery_pending = false;

	for (uint32_t i = 0U; i < MSC_READY_RETRIES; i++) {
		ret = msc_test_unit_ready();
		if (ret == 0) {
			break;
		}
		if (ret == -ENODEV || ret == -ECONNRESET || ret == -ETIMEDOUT) {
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

	if (++msc.media_id == 0U) {
		msc.media_id++;
	}
	atomic_set(&msc.ready, 1);

out:
	if (ret != 0) {
		msc.udev = NULL;
	}
	k_mutex_unlock(&msc_lock);

	return ret;
}

static int msc_removed(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	k_mutex_lock(&msc_lock, K_FOREVER);
	atomic_clear(&msc.ready);
	msc.udev = NULL;
	msc.block_count = 0U;
	msc.block_size = 0U;
	k_mutex_unlock(&msc_lock);

	LOG_INF("mass storage device removed");

	return 0;
}

bool usbh_msc_ready(void)
{
	return atomic_get(&msc.ready) != 0;
}

int usbh_msc_get_info(struct usbh_msc_info *info)
{
	if (info == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&msc_lock, K_FOREVER);
	if (!atomic_get(&msc.ready)) {
		k_mutex_unlock(&msc_lock);
		return -ENODEV;
	}
	info->media_id = msc.media_id;
	info->block_count = msc.block_count;
	info->block_size = msc.block_size;
	info->lun = msc.lun;
	info->ready = true;
	memcpy(info->vendor, msc.vendor, sizeof(info->vendor));
	memcpy(info->product, msc.product, sizeof(info->product));
	memcpy(info->revision, msc.revision, sizeof(info->revision));
	k_mutex_unlock(&msc_lock);

	return 0;
}

static int msc_read(uint32_t media_id, uint32_t lba, void *buf, size_t capacity,
		    uint32_t count)
{
	uint32_t block_size;
	uint32_t max_blocks;
	uint8_t *dst = buf;
	int ret = 0;

	if (buf == NULL || count == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&msc_lock, K_FOREVER);

	block_size = msc.block_size;
	if (!atomic_get(&msc.ready) || block_size == 0U ||
	    (media_id != 0U && media_id != msc.media_id)) {
		ret = -ENODEV;
		goto out;
	}
	if (count > capacity / block_size) {
		ret = -EMSGSIZE;
		goto out;
	}
	max_blocks = MIN(UINT16_MAX, MSC_MAX_BYTES / block_size);
	if (max_blocks == 0U) {
		ret = -ENOTSUP;
		goto out;
	}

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
	k_mutex_unlock(&msc_lock);

	return ret;
}

int usbh_msc_read_blocks(uint32_t lba, void *buf, uint32_t count)
{
	return msc_read(0U, lba, buf, SIZE_MAX, count);
}

int usbh_msc_read_blocks_checked(uint32_t media_id, uint32_t lba, void *buf,
				 size_t capacity, uint32_t count)
{
	if (media_id == 0U) {
		return -ENODEV;
	}
	return msc_read(media_id, lba, buf, capacity, count);
}

static int msc_init(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	atomic_clear(&msc.ready);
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
