/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * H.264 Annex B and four-byte length-prefixed access unit parser.
 */

#include <errno.h>
#include <string.h>
#include "suniv_ve_au.h"

static int add_nal(struct suniv_ve_au *au, const uint8_t *p, size_t n)
{
	if (n < 2 || (p[0] & 0x80U)) {
		return -EBADMSG;
	}
	struct suniv_ve_h264_nal nal = {p, n};
	unsigned int type = p[0] & 31U;

	switch (type) {
	case 1:
	case 5:
		/* first_mb_in_slice is unsigned Exp-Golomb. Zero is a single one bit. */
		if ((!au->count) != !!(p[1] & 0x80U) || (au->count && au->idr != (type == 5))) {
			return -EBADMSG;
		}
		if (au->count == sizeof(au->slices) / sizeof(au->slices[0])) {
			return -E2BIG;
		}
		au->idr = type == 5;
		au->slices[au->count++] = nal;
		return 0;
	case 7:
	case 8: {
		struct suniv_ve_h264_nal *ps = type == 7 ? &au->sps : &au->pps;
		if (au->count || ps->data) {
			return -ENOTSUP;
		}
		*ps = nal;
		return 0;
	}
	case 9:
	case 6:
		return au->count ? -EBADMSG : 0;
	case 10:
	case 11:
	case 12:
		return 0;
	default:
		return -ENOTSUP;
	}
}

static size_t prefix(const uint8_t *data, size_t n, size_t from)
{
	for (size_t i = from; i < n && n - i >= 3; i++) {
		if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
			return i;
		}
	}
	return n;
}

int suniv_ve_split_au(const uint8_t *data, size_t bytes, bool avcc, struct suniv_ve_au *au)
{
	if (!data || !bytes || !au) {
		return -EINVAL;
	}
	memset(au, 0, sizeof(*au));
	size_t pos = 0;
	if (!avcc) {
		pos = prefix(data, bytes, 0);
		if (pos == bytes) {
			return -EBADMSG;
		}
		for (size_t i = 0; i < pos; i++) {
			if (data[i]) {
				return -EBADMSG;
			}
		}
	}
	while (pos < bytes) {
		size_t end, next;
		if (avcc) {
			if (bytes - pos < 4) {
				return -EBADMSG;
			}
			const uint8_t *p = data + pos;
			uint32_t len = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
				       ((uint32_t)p[2] << 8) | p[3];
			pos += 4;
			if (len > bytes - pos) {
				return -EBADMSG;
			}
			end = next = pos + len;
		} else {
			pos += 3;
			next = prefix(data, bytes, pos);
			end = next;
			while (end > pos && data[end - 1] == 0) {
				end--;
			}
		}
		int rc = add_nal(au, data + pos, end - pos);
		if (rc) {
			return rc;
		}
		pos = next;
	}
	return 0;
}
