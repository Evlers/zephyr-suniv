/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Portable MJPEG byte-stream frame boundary scanner.
 *
 * JPEG entropy-coded data uses byte stuffing (FF 00), restart markers
 * (FF D0..D7) and fill bytes, and APPn segments may contain embedded
 * thumbnails with their own SOI/EOI markers.  The scanner walks marker
 * segments using their length fields and only accepts an EOI seen in the
 * correct state, so it can frame concatenated MJPEG streams and resync after
 * damaged or truncated frames.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/video/suniv_ve_mjpeg.h>

static bool is_sof_marker(uint8_t marker)
{
	switch (marker) {
	case 0xc0U:
	case 0xc1U:
	case 0xc2U:
	case 0xc3U:
	case 0xc5U:
	case 0xc6U:
	case 0xc7U:
	case 0xc9U:
	case 0xcaU:
	case 0xcbU:
	case 0xcdU:
	case 0xceU:
	case 0xcfU:
		return true;
	default:
		return false;
	}
}

static uint32_t find_soi(const uint8_t *data, size_t len, size_t start)
{
	for (size_t i = start; i < len && len - i >= 2U; i++) {
		if (data[i] == 0xffU && data[i + 1U] == 0xd8U) {
			return (uint32_t)i;
		}
	}

	return UINT32_MAX;
}

static void finish_error(const uint8_t *data, size_t len, size_t search_from,
			 bool eof, enum suniv_ve_mjpeg_error error,
			 struct suniv_ve_mjpeg_scan_result *result)
{
	uint32_t next;

	if (search_from > len) {
		search_from = len;
	}
	next = find_soi(data, len, search_from);

	result->status = SUNIV_VE_MJPEG_SCAN_ERROR;
	result->error = error;
	result->offset = 0U;
	result->frame_len = 0U;
	if (next != UINT32_MAX) {
		result->discard = next;
	} else if (eof) {
		result->discard = (uint32_t)len;
	} else {
		size_t keep = (len > 0U && data[len - 1U] == 0xffU) ? 1U : 0U;

		result->discard = (uint32_t)(len - keep);
	}
	if (result->discard == 0U && len > 0U) {
		result->discard = 1U;
	}
}

static void finish_incomplete(const uint8_t *data, size_t len, uint32_t soi,
			      size_t resume, size_t max_frame_len, bool eof,
			      struct suniv_ve_mjpeg_scan_result *result)
{
	/* Only search the unfinished part after the frame is irrecoverable.
	 * Earlier complete APP segments may contain valid JPEG thumbnails.
	 */
	if (eof || len - soi >= max_frame_len) {
		finish_error(data, len, resume, eof,
			     eof ? SUNIV_VE_MJPEG_ERR_TRUNCATED : SUNIV_VE_MJPEG_ERR_TOO_LARGE,
			     result);
		return;
	}

	result->status = SUNIV_VE_MJPEG_SCAN_NEED_MORE;
	result->error = SUNIV_VE_MJPEG_ERR_NONE;
	result->offset = soi;
	result->discard = soi;
	result->frame_len = 0U;
}

static void finish_frame(uint32_t soi, size_t end,
			 struct suniv_ve_mjpeg_scan_result *result)
{
	result->status = SUNIV_VE_MJPEG_SCAN_FRAME;
	result->error = SUNIV_VE_MJPEG_ERR_NONE;
	result->offset = soi;
	result->discard = soi;
	result->frame_len = (uint32_t)(end - (size_t)soi);
}

static int scan_buffer(struct suniv_ve_mjpeg_scanner *scanner,
		       const uint8_t *data, size_t len, size_t max_frame_len,
		       bool eof, struct suniv_ve_mjpeg_scan_result *result)
{
	uint32_t soi;
	size_t p;
	bool in_entropy = scanner->in_entropy;
	bool resume_entropy = scanner->resume_entropy;
	bool saw_sof = scanner->saw_sof;
	bool saw_sos = scanner->saw_sos;

	if (result == NULL || data == NULL || max_frame_len < 4U ||
	    max_frame_len > UINT32_MAX || len > UINT32_MAX) {
		return -EINVAL;
	}

	result->status = SUNIV_VE_MJPEG_SCAN_NEED_MORE;
	result->error = SUNIV_VE_MJPEG_ERR_NONE;
	result->discard = 0U;
	result->offset = 0U;
	result->frame_len = 0U;

	if (len == 0U) {
		result->status = eof ? SUNIV_VE_MJPEG_SCAN_SKIP :
				       SUNIV_VE_MJPEG_SCAN_NEED_MORE;
		return 0;
	}

	soi = scanner->pos != 0U ? 0U : find_soi(data, len, 0U);
	if (soi == UINT32_MAX) {
		size_t keep = 0U;

		result->status = SUNIV_VE_MJPEG_SCAN_SKIP;
		if (!eof && data[len - 1U] == 0xffU) {
			keep = 1U;
		}
		result->discard = (uint32_t)(len - keep);
		return 0;
	}

	p = scanner->pos != 0U ? scanner->pos : (size_t)soi + 2U;

	for (;;) {
		if (p - (size_t)soi > max_frame_len) {
			finish_error(data, len, p, eof,
				     SUNIV_VE_MJPEG_ERR_TOO_LARGE, result);
			return 0;
		}
		/* Skip plain entropy in bulk, bounded by the current frame.
		 * Leave marker parsing (including a split FF) to the same
		 * state machine used by a single-buffer scan.
		 */
		if (in_entropy && p < len && p - soi < max_frame_len) {
			size_t limit = max_frame_len - (p - soi);
			size_t n = len - p < limit ? len - p : limit;
			const uint8_t *ff = memchr(data + p, 0xff, n);

			p = ff != NULL ? (size_t)(ff - data) : p + n;
		}

		/* Only checkpoint between markers. A partial length or payload
		 * restarts at its marker, never inside an APP thumbnail.
		 */
		scanner->pos = p - soi;
		scanner->in_entropy = in_entropy;
		scanner->resume_entropy = resume_entropy;
		scanner->saw_sof = saw_sof;
		scanner->saw_sos = saw_sos;
		if (p >= len) {
			finish_incomplete(data, len, soi, p, max_frame_len, eof,
					  result);
			return 0;
		}

		if (in_entropy) {
			uint8_t byte = data[p];

			if (byte != 0xffU) {
				p++;
				continue;
			}

			/* 0xFF may be followed by a stuffed 0x00, a
			 * restart marker, fill 0xFF bytes, EOI or a new
			 * segment marker.  Leave a trailing FF for the
			 * next read. */
			if (max_frame_len - (p - soi) < 2U) {
				finish_error(data, len, p, eof,
					     SUNIV_VE_MJPEG_ERR_TOO_LARGE,
					     result);
				return 0;
			}
			if (p + 1U >= len) {
				finish_incomplete(data, len, soi, p,
						  max_frame_len, eof, result);
				return 0;
			}

			uint8_t next = data[p + 1U];

			if (next == 0x00U) {
				p += 2U;
				continue;
			}
			if (next >= 0xd0U && next <= 0xd7U) {
				p += 2U;
				continue;
			}
			if (next == 0xffU) {
				p++;
				continue;
			}
			if (next == 0xd9U) {
				if (!saw_sof || !saw_sos) {
					finish_error(data, len, p + 2U, eof,
						     SUNIV_VE_MJPEG_ERR_MALFORMED,
						     result);
					return 0;
				}
				finish_frame(soi, p + 2U, result);
				return 0;
			}
			if (next == 0xd8U) {
				result->status = SUNIV_VE_MJPEG_SCAN_ERROR;
				result->error = SUNIV_VE_MJPEG_ERR_TRUNCATED;
				result->discard = (uint32_t)p;
				return 0;
			}

			/* Another marker (for example DQT/DHT/SOS in a
			 * multi-scan stream or DNL): parse its segment and
			 * resume entropy afterwards unless it is a new SOS. */
			in_entropy = false;
			resume_entropy = true;
			continue;
		}

		/* Marker state: data[p] must start an FF marker. */
		{
			size_t ff_pos;
			uint8_t marker;
			uint16_t seg_len;
			size_t seg_end;

			if (data[p] != 0xffU) {
				finish_error(data, len, p, eof,
					     SUNIV_VE_MJPEG_ERR_MALFORMED,
					     result);
				return 0;
			}
			ff_pos = p;
			while (p < len && data[p] == 0xffU) {
				p++;
			}
			if (p >= len) {
				finish_incomplete(data, len, soi, p,
						  max_frame_len, eof, result);
				return 0;
			}
			marker = data[p++];

			if (marker == 0x00U) {
				finish_error(data, len, p, eof,
					     SUNIV_VE_MJPEG_ERR_MALFORMED,
					     result);
				return 0;
			}
			if (marker == 0xd8U) {
				result->status = SUNIV_VE_MJPEG_SCAN_ERROR;
				result->error = SUNIV_VE_MJPEG_ERR_TRUNCATED;
				result->discard = (uint32_t)ff_pos;
				return 0;
			}
			if (marker == 0xd9U) {
				if (!saw_sof || !saw_sos) {
					finish_error(data, len, p, eof,
						     SUNIV_VE_MJPEG_ERR_MALFORMED,
						     result);
					return 0;
				}
				if (p - (size_t)soi > max_frame_len) {
					finish_error(data, len, p, eof,
						     SUNIV_VE_MJPEG_ERR_TOO_LARGE,
						     result);
					return 0;
				}
				finish_frame(soi, p, result);
				return 0;
			}
			if (marker == 0x01U ||
			    (marker >= 0xd0U && marker <= 0xd7U)) {
				if (resume_entropy) {
					resume_entropy = false;
					in_entropy = true;
				}
				continue;
			}

			if (len - p < 2U) {
				finish_incomplete(data, len, soi, p,
						  max_frame_len, eof, result);
				return 0;
			}
			seg_len = (uint16_t)(((uint16_t)data[p] << 8) |
					     data[p + 1U]);
			if (seg_len < 2U) {
				finish_error(data, len, p, eof,
					     SUNIV_VE_MJPEG_ERR_MALFORMED,
					     result);
				return 0;
			}
			if (p - soi > max_frame_len || seg_len > max_frame_len - (p - soi)) {
				finish_error(data, len, p, eof,
					     SUNIV_VE_MJPEG_ERR_TOO_LARGE,
					     result);
				return 0;
			}
			if (seg_len > len - p) {
				finish_incomplete(data, len, soi, p,
						  max_frame_len, eof, result);
				return 0;
			}

			seg_end = p + seg_len;
			if (is_sof_marker(marker)) {
				saw_sof = true;
			}
			if (marker == 0xdaU) {
				saw_sos = true;
				p = seg_end;
				in_entropy = true;
				resume_entropy = false;
				continue;
			}
			p = seg_end;
			if (resume_entropy) {
				resume_entropy = false;
				in_entropy = true;
			}
		}
	}
}

int suniv_ve_mjpeg_scan_update(struct suniv_ve_mjpeg_scanner *scanner,
			       const uint8_t *data, size_t len, size_t max_frame_len,
			       bool eof, struct suniv_ve_mjpeg_scan_result *result)
{
	int ret;

	if (scanner == NULL) {
		return -EINVAL;
	}
	if (scanner->pos > len || scanner->pos > max_frame_len) {
		ret = -EINVAL;
	} else {
		ret = scan_buffer(scanner, data, len, max_frame_len, eof, result);
	}
	if (ret != 0 || result->status != SUNIV_VE_MJPEG_SCAN_NEED_MORE) {
		*scanner = (struct suniv_ve_mjpeg_scanner){0};
	}
	return ret;
}

int suniv_ve_mjpeg_scan_frame(const uint8_t *data, size_t len,
			      size_t max_frame_len, bool eof,
			      struct suniv_ve_mjpeg_scan_result *result)
{
	struct suniv_ve_mjpeg_scanner scanner = {0};

	return suniv_ve_mjpeg_scan_update(&scanner, data, len, max_frame_len, eof, result);
}
