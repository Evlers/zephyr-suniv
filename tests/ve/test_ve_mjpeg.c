/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host tests for the portable suniv VE JPEG parser and MJPEG frame scanner.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/drivers/video/suniv_ve_mjpeg.h>

#include "suniv_ve_jpeg_parse.h"
#include "test_data.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

static int failures;
static int checks;

#define CHECK(cond, ...)                                                       \
	do {                                                                   \
		checks++;                                                      \
		if (!(cond)) {                                                 \
			failures++;                                            \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);   \
			fprintf(stderr, __VA_ARGS__);                          \
			fprintf(stderr, "\n");                                 \
		}                                                              \
	} while (0)

struct collected_frame {
	uint8_t data[8192];
	size_t len;
};

struct scan_run {
	struct collected_frame frames[16];
	unsigned int frame_count;
	unsigned int errors[3]; /* truncated, malformed, too_large */
	unsigned int skipped_bytes;
	bool overflow;
};

static uint32_t find_marker(const uint8_t *data, size_t len, uint8_t marker)
{
	for (size_t i = 0; i + 1U < len; i++) {
		if (data[i] == 0xffU && data[i + 1U] == marker) {
			return (uint32_t)i;
		}
	}
	return UINT32_MAX;
}

static void run_scanner(const uint8_t *stream, size_t len, size_t chunk_size,
			size_t max_frame_len, struct scan_run *run)
{
	struct suniv_ve_mjpeg_scanner scanner = {0};
	uint8_t *buf = calloc(1, max_frame_len);
	size_t have = 0U;
	size_t pos = 0U;
	bool eof = false;

	CHECK(buf != NULL, "allocation failed");
	if (buf == NULL) {
		return;
	}
	memset(run, 0, sizeof(*run));

	for (unsigned int guard = 0U; guard < 1000000U; guard++) {
		if (!eof && have < max_frame_len && pos < len) {
			size_t n = len - pos;

			if (n > chunk_size) {
				n = chunk_size;
			}
			if (n > max_frame_len - have) {
				n = max_frame_len - have;
			}
			if (n == 0U) {
				eof = true;
			} else {
				memcpy(buf + have, stream + pos, n);
				pos += n;
				have += n;
			}
		} else if (pos >= len) {
			eof = true;
		}

		if (have == 0U) {
			if (eof) {
				break;
			}
			continue;
		}

		struct suniv_ve_mjpeg_scan_result res;
		int ret = suniv_ve_mjpeg_scan_frame(buf, have, max_frame_len, eof,
						    &res);

		struct suniv_ve_mjpeg_scan_result step;
		int rc = suniv_ve_mjpeg_scan_update(&scanner, buf, have, max_frame_len,
						   eof, &step);

		CHECK(rc == 0 && ret == 0 && res.status == step.status &&
		      res.offset == step.offset && res.discard == step.discard &&
		      res.frame_len == step.frame_len && res.error == step.error,
		      "incremental scan differs at byte %zu (chunk %zu)", pos, chunk_size);
		CHECK(ret == 0, "scan returned %d", ret);
		if (ret != 0) {
			break;
		}

		if (res.status == SUNIV_VE_MJPEG_SCAN_FRAME) {
			if (res.offset != 0U) {
				memmove(buf, buf + res.offset, have - res.offset);
				have -= res.offset;
			}
			CHECK(res.frame_len <= have, "frame_len %u > have %zu",
			      res.frame_len, have);
			if (run->frame_count < 16U && !run->overflow) {
				struct collected_frame *f =
					&run->frames[run->frame_count];

				if (res.frame_len > sizeof(f->data)) {
					run->overflow = true;
				} else {
					memcpy(f->data, buf, res.frame_len);
					f->len = res.frame_len;
					run->frame_count++;
				}
			} else {
				run->overflow = true;
			}
			if (res.frame_len <= have) {
				size_t rem = have - res.frame_len;

				if (rem > 0U) {
					memmove(buf, buf + res.frame_len, rem);
				}
				have = rem;
			}
			continue;
		}

		if (res.status == SUNIV_VE_MJPEG_SCAN_NEED_MORE) {
			CHECK(!eof, "NEED_MORE at eof (offset %u)", res.offset);
			if (res.discard > 0U) {
				CHECK(res.discard <= have, "bad discard");
				memmove(buf, buf + res.discard,
					have - res.discard);
				have -= res.discard;
			}
			if (eof) {
				break;
			}
			continue;
		}

		if (res.status == SUNIV_VE_MJPEG_SCAN_SKIP) {
			run->skipped_bytes += res.discard;
			if (res.discard > have) {
				CHECK(false, "skip discard %u > have %zu",
				      res.discard, have);
				break;
			}
			if (res.discard > 0U) {
				memmove(buf, buf + res.discard,
					have - res.discard);
				have -= res.discard;
			}
			if (eof) {
				break;
			}
			continue;
		}

		if (res.status == SUNIV_VE_MJPEG_SCAN_ERROR) {
			if (res.error == SUNIV_VE_MJPEG_ERR_TRUNCATED) {
				run->errors[0]++;
			} else if (res.error == SUNIV_VE_MJPEG_ERR_MALFORMED) {
				run->errors[1]++;
			} else if (res.error == SUNIV_VE_MJPEG_ERR_TOO_LARGE) {
				run->errors[2]++;
			} else {
				CHECK(false, "unknown error %d", res.error);
			}
			run->skipped_bytes += res.discard;
			if (res.discard > have) {
				CHECK(false, "error discard %u > have %zu",
				      res.discard, have);
				break;
			}
			if (res.discard > 0U) {
				memmove(buf, buf + res.discard,
					have - res.discard);
				have -= res.discard;
			}
			if (eof && have == 0U) {
				break;
			}
			continue;
		}

		CHECK(false, "unexpected scan status %d", res.status);
		break;
	}

	free(buf);
}

static bool parse_ok(const uint8_t *data, size_t len,
		     struct suniv_ve_jpeg_hdr *hdr)
{
	static struct suniv_ve_jpeg_hdr scratch;
	struct suniv_ve_jpeg_hdr *h = hdr != NULL ? hdr : &scratch;

	return suniv_ve_jpeg_parse(data, len, h) == 0;
}

static bool parse_fails(const uint8_t *data, size_t len, int expected)
{
	struct suniv_ve_jpeg_hdr hdr;
	int ret = suniv_ve_jpeg_parse(data, len, &hdr);

	if (expected == 0) {
		return ret != 0;
	}
	return ret == expected;
}

static void test_parser(void)
{
	struct suniv_ve_jpeg_hdr hdr;
	struct suniv_ve_jpeg_hdr ref;
	struct suniv_ve_jpeg_hdr nodht;
	struct suniv_ve_jpeg_hdr partial;

	CHECK(parse_ok(frame_420, sizeof(frame_420), &hdr), "420 parse");
	ref = hdr;
	CHECK(hdr.width == 64U && hdr.height == 48U, "420 dims %ux%u",
	      hdr.width, hdr.height);
	CHECK(hdr.subsampling == SUNIV_VE_JPEG_SUB_420, "420 sampling %u",
	      hdr.subsampling);
	CHECK(hdr.hmax == 2U && hdr.vmax == 2U, "420 max %u/%u", hdr.hmax,
	      hdr.vmax);
	CHECK(hdr.scan_ncomp == 3U, "420 scan ncomp %u", hdr.scan_ncomp);
	CHECK(hdr.ecs_offset > 20U && hdr.ecs_offset < sizeof(frame_420),
	      "420 ecs offset %zu", hdr.ecs_offset);
	for (int i = 0; i < 4; i++) {
		CHECK(hdr.htable[i] != NULL, "420 htable[%d] null", i);
	}
	CHECK(hdr.qtable_len[hdr.q_sel[0]] == 64U, "420 luma qtable len");

	CHECK(parse_ok(frame_422, sizeof(frame_422), &hdr), "422 parse");
	CHECK(hdr.subsampling == SUNIV_VE_JPEG_SUB_422, "422 sampling %u",
	      hdr.subsampling);
	CHECK(hdr.hmax == 2U && hdr.vmax == 1U, "422 max %u/%u", hdr.hmax,
	      hdr.vmax);

	CHECK(parse_ok(frame_444, sizeof(frame_444), &hdr), "444 parse");
	CHECK(hdr.subsampling == SUNIV_VE_JPEG_SUB_444, "444 sampling %u",
	      hdr.subsampling);
	CHECK(hdr.hmax == 1U && hdr.vmax == 1U, "444 max %u/%u", hdr.hmax,
	      hdr.vmax);

	CHECK(parse_ok(frame_420_nodht, sizeof(frame_420_nodht), &nodht),
	      "no-DHT parse failed");
	CHECK(nodht.htable[0] != NULL && nodht.htable_len[0] == 28U,
	      "default DC luma");
	CHECK(nodht.htable[1] != NULL && nodht.htable_len[1] == 28U,
	      "default DC chroma");
	CHECK(nodht.htable[2] != NULL && nodht.htable_len[2] == 178U,
	      "default AC luma");
	CHECK(nodht.htable[3] != NULL && nodht.htable_len[3] == 178U,
	      "default AC chroma");
	for (int i = 0; i < 4; i++) {
		CHECK(nodht.htable_len[i] == ref.htable_len[i] &&
		      memcmp(nodht.htable[i], ref.htable[i],
			     ref.htable_len[i]) == 0,
		      "default htable[%d] differs from stream table", i);
	}

	CHECK(parse_ok(frame_420_partial_dht, sizeof(frame_420_partial_dht),
		       &partial), "partial-DHT parse failed");
	CHECK(partial.htable[3] != NULL && partial.htable_len[3] == 178U,
	      "partial DHT AC chroma fallback");
	for (int i = 0; i < 4; i++) {
		CHECK(partial.htable_len[i] == ref.htable_len[i] &&
		      memcmp(partial.htable[i], ref.htable[i],
			     ref.htable_len[i]) == 0,
		      "partial htable[%d] differs from stream table", i);
	}

	CHECK(parse_ok(frame_thumb, sizeof(frame_thumb), &hdr), "thumb parse");
	CHECK(hdr.width == 64U && hdr.height == 48U, "thumb dims");

	/* Missing EOI byte. */
	CHECK(parse_fails(frame_420, sizeof(frame_420) - 1U, 0),
	      "missing EOI accepted");
	CHECK(parse_fails(frame_420, sizeof(frame_420) - 2U, 0),
	      "truncated frame accepted");
	CHECK(parse_fails(frame_420, 3U, 0), "short frame accepted");

	/* Wrong SOI. */
	{
		uint8_t buf[sizeof(frame_420)];

		memcpy(buf, frame_420, sizeof(buf));
		buf[1] = 0x00U;
		CHECK(parse_fails(buf, sizeof(buf), 0), "bad SOI accepted");
	}

	/* Bad dimensions in SOF0. */
	{
		uint32_t sof = find_marker(frame_420, sizeof(frame_420), 0xc0);
		uint8_t buf[sizeof(frame_420)];

		CHECK(sof != UINT32_MAX, "SOF0 not found");
		memcpy(buf, frame_420, sizeof(buf));
		buf[sof + 5U] = 0x00U;
		buf[sof + 6U] = 0x00U; /* height = 0 */
		CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP),
		      "zero height accepted");
		memcpy(buf, frame_420, sizeof(buf));
		buf[sof + 7U] = 0x08U;
		buf[sof + 8U] = 0x01U; /* width = 2049 */
		CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP),
		      "oversize width accepted");
		memcpy(buf, frame_420, sizeof(buf));
		buf[sof + 1U] = 0xc2U; /* progressive */
		CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP),
		      "progressive accepted");
		memcpy(buf, frame_420, sizeof(buf));
		buf[sof + 9U] = 2U; /* component count 2 */
		CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP),
		      "2-component SOF accepted");
	}

	/* Non-baseline scan parameters / component mismatch in SOS. */
	{
		uint32_t sos = find_marker(frame_420, sizeof(frame_420), 0xda);
		uint8_t buf[sizeof(frame_420)];

		CHECK(sos != UINT32_MAX, "SOS not found");
		memcpy(buf, frame_420, sizeof(buf));
		buf[sos + 12U] = 62U; /* Se != 63 */
		CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP),
		      "bad spectral selection accepted");
		memcpy(buf, frame_420, sizeof(buf));
		buf[sos + 5U] = 0x09U; /* first scan component id mismatch */
		CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP),
		      "scan component mismatch accepted");
	}

	/* Missing DQT: turn the DQT marker into an ignored APP segment. */
	{
		uint32_t dqt = find_marker(frame_420, sizeof(frame_420), 0xdb);
		uint8_t buf[sizeof(frame_420)];

		CHECK(dqt != UINT32_MAX, "DQT not found");
		memcpy(buf, frame_420, sizeof(buf));
		buf[dqt + 1U] = 0xe2U;
		CHECK(parse_fails(buf, sizeof(buf), 0),
		      "missing DQT accepted");
	}

	/* Oversubscribed Huffman counts must be rejected. */
	{
		uint32_t dht = find_marker(frame_420, sizeof(frame_420), 0xc4);
		uint8_t buf[sizeof(frame_420)];

		CHECK(dht != UINT32_MAX, "DHT not found");
		memcpy(buf, frame_420, sizeof(buf));
		buf[dht + 5U] = 0x03U;
		buf[dht + 6U] = 0xffU;
		CHECK(parse_fails(buf, sizeof(buf), 0),
		      "oversubscribed DHT accepted");

		/* Keep 12 DC symbols but fill all codes at depths 3 and 4. */
		memcpy(buf, frame_420, sizeof(buf));
		memset(buf + dht + 5U, 0, 16U);
		buf[dht + 7U] = 4U;
		buf[dht + 8U] = 8U;
		CHECK(parse_fails(buf, sizeof(buf), -EINVAL),
		      "all-ones Huffman code accepted");
	}

	/* NULL arguments. */
	CHECK(suniv_ve_jpeg_parse(NULL, sizeof(frame_420), &hdr) == -EINVAL,
	      "NULL src");
	CHECK(suniv_ve_jpeg_parse(frame_420, sizeof(frame_420), NULL) == -EINVAL,
	      "NULL hdr");
}

static void test_parser_tables_and_scan(void)
{
	struct suniv_ve_jpeg_hdr h;
	uint8_t buf[sizeof(frame_420)];
	size_t ecs;

	memcpy(buf, frame_420, sizeof(buf));
	if (!parse_ok(buf, sizeof(buf), &h)) {
		CHECK(false, "baseline fixture must parse");
		return;
	}
	ecs = h.ecs_offset;
	for (size_t i = 0; i < 2; i++) {
		size_t q = h.qtable[i] - buf;

		buf[q + 63] = 0;
		CHECK(parse_fails(buf, sizeof(buf), -EINVAL), "zero DQT %zu", i);
		memcpy(buf, frame_420, sizeof(buf));
	}
	/* Cb selects 1/1. Changing only Cr must not silently reuse Cb. */
	buf[ecs - 4] = 0x01;
	CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP), "Cr DC mismatch");
	buf[ecs - 4] = 0x10;
	CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP), "Cr AC mismatch");

	/* Equal table contents are representable even with different IDs. */
	for (size_t i = 0; i < 4; i += 2) {
		size_t off = h.htable[i] - buf;

		CHECK(h.htable_len[i] == h.htable_len[i + 1], "fixture DHT length");
		memcpy(buf + off, h.htable[i + 1], h.htable_len[i + 1]);
	}
	buf[ecs - 4] = 0;
	CHECK(parse_ok(buf, sizeof(buf), NULL), "equivalent chroma DHTs rejected");
	buf[h.htable[0] - buf + 16] ^= 1;
	CHECK(parse_fails(buf, sizeof(buf), -ENOTSUP), "different DC symbol");

	memcpy(buf, frame_420, sizeof(buf));
	buf[ecs] = 0xff;
	buf[ecs + 1] = 0xd9;
	CHECK(parse_fails(buf, ecs + 2, -EINVAL), "empty scan");
	buf[ecs + 1] = 0xff;
	buf[ecs + 2] = 0xd9;
	CHECK(parse_fails(buf, ecs + 3, -EINVAL), "fill-only scan");
	buf[ecs + 1] = 0;
	buf[ecs + 2] = 0xff;
	buf[ecs + 3] = 0xd9;
	CHECK(parse_ok(buf, ecs + 4, NULL), "stuffed data byte rejected");

	memcpy(buf, frame_420_nodht, sizeof(frame_420_nodht));
	if (!parse_ok(buf, sizeof(frame_420_nodht), &h)) {
		CHECK(false, "default Huffman fixture must parse");
		return;
	}
	buf[h.ecs_offset - 4] = 0x10;
	CHECK(parse_fails(buf, sizeof(frame_420_nodht), -ENOTSUP),
	      "Cr AC mismatch with default tables");
}

static void test_scanner_resync(void)
{
	static const uint8_t broken[] = {0xff, 0xd8, 0xff, 0xe1, 0x20, 0, 0x44, 0x33};
	struct suniv_ve_mjpeg_scan_result r;
	uint8_t buf[sizeof(frame_420) + sizeof(frame_420_nodht)];
	const size_t cut = sizeof(frame_420) - 2;
	size_t total = sizeof(broken) + sizeof(frame_420);
	int ret;

	memcpy(buf, broken, sizeof(broken));
	memcpy(buf + sizeof(broken), frame_420, sizeof(frame_420));
	ret = suniv_ve_mjpeg_scan_frame(buf, total, 16384, false, &r);
	CHECK(!ret && r.status == SUNIV_VE_MJPEG_SCAN_NEED_MORE && !r.discard,
	      "premature resync inside pending APP1");
	ret = suniv_ve_mjpeg_scan_frame(buf, total, 16384, true, &r);
	CHECK(!ret && r.status == SUNIV_VE_MJPEG_SCAN_ERROR &&
	      r.error == SUNIV_VE_MJPEG_ERR_TRUNCATED && r.discard == sizeof(broken),
	      "truncated APP1 lost next frame: %u", r.discard);
	ret = suniv_ve_mjpeg_scan_frame(buf + r.discard, total - r.discard, 16384, true, &r);
	CHECK(!ret && r.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
	      r.frame_len == sizeof(frame_420), "frame after broken APP1");

	/* A complete APP segment remains opaque even if the outer EOI is missing. */
	ret = suniv_ve_mjpeg_scan_frame(frame_thumb, sizeof(frame_thumb) - 2,
					sizeof(frame_thumb), true, &r);
	CHECK(!ret && r.status == SUNIV_VE_MJPEG_SCAN_ERROR &&
	      r.discard == sizeof(frame_thumb) - 2, "resynced into a valid thumbnail");

	memcpy(buf, frame_420, cut);
	memcpy(buf + cut, frame_420_nodht, sizeof(frame_420_nodht));
	total = cut + sizeof(frame_420_nodht);
	for (size_t n = cut + 1; n <= total; n++) {
		ret = suniv_ve_mjpeg_scan_frame(buf, n, cut + 1, n == total, &r);
		CHECK(!ret && r.status == SUNIV_VE_MJPEG_SCAN_ERROR &&
		      r.discard == cut, "lost split SOI n=%zu discard=%u", n, r.discard);
	}
	ret = suniv_ve_mjpeg_scan_frame(buf + cut, total - cut, cut + 1, true, &r);
	CHECK(!ret && r.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
	      r.frame_len == sizeof(frame_420_nodht), "next frame after limit");
}

static void test_scanner_basic(void)
{
	struct suniv_ve_mjpeg_scan_result res;
	int ret;

	ret = suniv_ve_mjpeg_scan_frame(frame_420, sizeof(frame_420),
					sizeof(frame_420), true, &res);
	CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
	      res.offset == 0U && res.frame_len == sizeof(frame_420),
	      "single frame status=%d off=%u len=%u", res.status, res.offset,
	      res.frame_len);

	/* Leading garbage is reported as SKIP or skipped on FRAME. */
	{
		uint8_t buf[sizeof(frame_420) + 4U];

		buf[0] = 0x11U;
		buf[1] = 0x22U;
		buf[2] = 0x33U;
		buf[3] = 0x44U;
		memcpy(buf + 4U, frame_420, sizeof(frame_420));
		ret = suniv_ve_mjpeg_scan_frame(buf, sizeof(buf), sizeof(buf),
						true, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
		      res.offset == 4U &&
		      res.frame_len == sizeof(frame_420),
		      "garbage+frame status=%d off=%u len=%u", res.status,
		      res.offset, res.frame_len);
	}

	/* Thumbnail EOI inside APP1 must not terminate the outer frame. */
	ret = suniv_ve_mjpeg_scan_frame(frame_thumb, sizeof(frame_thumb),
					sizeof(frame_thumb), true, &res);
	CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
	      res.frame_len == sizeof(frame_thumb),
	      "thumb frame status=%d len=%u vs %zu", res.status,
	      res.frame_len, sizeof(frame_thumb));

	/* Synthetic entropy data with stuffing, RSTn and fill FFs. */
	{
		static const uint8_t synth[] = {
			0xff, 0xd8,		/* SOI */
			0xff, 0xc0, 0x00, 0x02,	/* SOF0 (minimal scan marker) */
			0xff, 0xda, 0x00, 0x02,	/* SOS */
			0x12, 0xff, 0x00, 0x34,	/* stuffed FF 00 */
			0xff, 0xd0,		/* RST0 */
			0xff, 0xff, 0xff, 0x00,	/* fill FFs + stuffed FF00 */
			0x55, 0xff, 0xd9,	/* EOI */
		};

		ret = suniv_ve_mjpeg_scan_frame(synth, sizeof(synth),
						sizeof(synth), true, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
		      res.offset == 0U && res.frame_len == sizeof(synth),
		      "synthetic entropy status=%d len=%u vs %zu", res.status,
		      res.frame_len, sizeof(synth));
	}

	/* A DNL marker inside entropy must not end the frame scan early. */
	{
		static const uint8_t dnl[] = {
			0xff, 0xd8,
			0xff, 0xc0, 0x00, 0x02,
			0xff, 0xda, 0x00, 0x02,
			0x12, 0x34,
			0xff, 0xdc, 0x00, 0x04, 0x00, 0x30,
			0x56, 0x78,
			0xff, 0xd9,
		};

		ret = suniv_ve_mjpeg_scan_frame(dnl, sizeof(dnl), sizeof(dnl),
						true, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
		      res.frame_len == sizeof(dnl),
		      "DNL entropy status=%d len=%u vs %zu", res.status,
		      res.frame_len, sizeof(dnl));
	}

	/* Truncated input behaviour. */
	{
		uint8_t buf[sizeof(frame_420)];

		memcpy(buf, frame_420, sizeof(buf));
		ret = suniv_ve_mjpeg_scan_frame(buf, sizeof(buf) - 2U,
						sizeof(buf), false, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_NEED_MORE &&
		      res.discard == 0U, "truncated not NEED_MORE (%d)",
		      res.status);
		ret = suniv_ve_mjpeg_scan_frame(buf, sizeof(buf) - 2U,
						sizeof(buf), true, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_ERROR &&
		      res.error == SUNIV_VE_MJPEG_ERR_TRUNCATED,
		      "truncated at eof status=%d err=%d", res.status,
		      res.error);
	}

	/* New SOI before EOI is reported as a truncated frame and resyncs. */
	{
		size_t cut = sizeof(frame_420) - 2U;
		uint8_t buf[sizeof(frame_420) + sizeof(frame_422)];

		memcpy(buf, frame_420, cut);
		memcpy(buf + cut, frame_422, sizeof(frame_422));
		ret = suniv_ve_mjpeg_scan_frame(buf, cut + sizeof(frame_422),
						sizeof(buf), true, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_ERROR &&
		      res.error == SUNIV_VE_MJPEG_ERR_TRUNCATED &&
		      res.discard == cut,
		      "new SOI trunc status=%d err=%d discard=%u", res.status,
		      res.error, res.discard);
	}

	/* Frame larger than max_frame_len is rejected and resynced. */
	{
		uint8_t buf[sizeof(frame_420) + sizeof(frame_420_nodht)];
		size_t max = sizeof(frame_420_nodht) + 16U;
		size_t total = sizeof(frame_420) + sizeof(frame_420_nodht);

		memcpy(buf, frame_420, sizeof(frame_420));
		memcpy(buf + sizeof(frame_420), frame_420_nodht,
		       sizeof(frame_420_nodht));
		ret = suniv_ve_mjpeg_scan_frame(buf, total, max, true, &res);
		CHECK(ret == 0 && res.status == SUNIV_VE_MJPEG_SCAN_ERROR &&
		      res.error == SUNIV_VE_MJPEG_ERR_TOO_LARGE &&
		      res.discard == sizeof(frame_420),
		      "too large status=%d err=%d discard=%u", res.status,
		      res.error, res.discard);
		if (res.discard <= total) {
			ret = suniv_ve_mjpeg_scan_frame(buf + res.discard,
							total - res.discard,
							max, true, &res);
			CHECK(ret == 0 &&
			      res.status == SUNIV_VE_MJPEG_SCAN_FRAME &&
			      res.frame_len == sizeof(frame_420_nodht),
			      "too large resync status=%d len=%u", res.status,
			      res.frame_len);
		}
	}

	CHECK(suniv_ve_mjpeg_scan_frame(NULL, 0, 10, false, &res) == -EINVAL,
	      "null data");
	CHECK(suniv_ve_mjpeg_scan_frame(frame_420, sizeof(frame_420), 3, false,
					&res) == -EINVAL, "bad max_frame_len");
	CHECK(suniv_ve_mjpeg_scan_frame(frame_420, sizeof(frame_420), 100, false,
					NULL) == -EINVAL, "null result");
}

static void check_stream_chunked(const uint8_t *stream, size_t len,
				 size_t chunk_size, size_t max_frame_len,
				 const uint8_t *const *expected,
				 const size_t *expected_len, size_t expected_count,
				 unsigned int trunc, unsigned int malformed,
				 unsigned int too_large)
{
	struct scan_run run;

	run_scanner(stream, len, chunk_size, max_frame_len, &run);
	CHECK(!run.overflow, "overflow at chunk %zu", chunk_size);
	CHECK(run.frame_count == expected_count,
	      "chunk %zu: frames %u != %zu", chunk_size, run.frame_count,
	      expected_count);
	CHECK(run.errors[0] == trunc && run.errors[1] == malformed &&
	      run.errors[2] == too_large,
	      "chunk %zu: errors %u/%u/%u expected %u/%u/%u", chunk_size,
	      run.errors[0], run.errors[1], run.errors[2], trunc, malformed,
	      too_large);
	for (size_t i = 0; i < expected_count &&
			   i < run.frame_count && i < 16U; i++) {
		CHECK(run.frames[i].len == expected_len[i] &&
		      memcmp(run.frames[i].data, expected[i],
			     expected_len[i]) == 0,
		      "chunk %zu frame %zu mismatch (len %zu vs %zu)",
		      chunk_size, i, run.frames[i].len, expected_len[i]);
	}
}

static void test_streams(void)
{
	size_t common_chunks[] = { 1U, 2U, 3U, 7U, 64U, 4096U };

	/* Continuous stream: 420 + 422 + 444 + no-DHT + thumbnail frame. */
	{
		size_t lengths[5] = {
			sizeof(frame_420), sizeof(frame_422), sizeof(frame_444),
			sizeof(frame_420_nodht), sizeof(frame_thumb),
		};
		const uint8_t *frames[5] = {
			frame_420, frame_422, frame_444, frame_420_nodht,
			frame_thumb,
		};
		size_t total = 0U;
		for (size_t i = 0; i < 5U; i++) {
			total += lengths[i];
		}
		uint8_t *stream = malloc(total);

		CHECK(stream != NULL, "alloc stream");
		if (stream != NULL) {
			size_t off = 0U;
			for (size_t i = 0; i < 5U; i++) {
				memcpy(stream + off, frames[i], lengths[i]);
				off += lengths[i];
			}
			for (size_t ci = 0; ci < ARRAY_SIZE(common_chunks);
			     ci++) {
				check_stream_chunked(stream, total,
						     common_chunks[ci],
						     8192U, frames, lengths, 5U,
						     0U, 0U, 0U);
			}
			free(stream);
		}
	}

	/* Recovery stream: garbage, valid, truncated, garbage, valid,
	 * corrupted-marker frame, valid. */
	{
		size_t trunc_src_len = sizeof(frame_422);
		uint32_t sos = find_marker(frame_422, trunc_src_len, 0xda);
		size_t entropy_start = 0U;
		if (sos != UINT32_MAX) {
			size_t seg_len = ((size_t)frame_422[sos + 2U] << 8) |
					 frame_422[sos + 3U];
			entropy_start = (size_t)sos + 2U + seg_len;
		}
		size_t cut = (entropy_start + trunc_src_len) / 2U;
		const uint8_t garbage1[] = { 0x11U, 0x22U, 0x33U, 0x44U,
					     0x55U, 0x66U, 0x77U };
		const uint8_t garbage2[] = { 0xaaU, 0xbbU, 0xccU };
		uint8_t corrupt[sizeof(frame_420)];
		size_t total = sizeof(garbage1) + sizeof(frame_420) +
			       cut + sizeof(garbage2) + sizeof(frame_444) +
			       sizeof(corrupt) + sizeof(frame_thumb);
		uint8_t *stream = malloc(total);
		size_t off = 0U;
		const uint8_t *frames[3] = { frame_420, frame_444, frame_thumb };
		size_t lengths[3] = { sizeof(frame_420), sizeof(frame_444),
				      sizeof(frame_thumb) };

		CHECK(stream != NULL && sos != UINT32_MAX, "recover setup");
		if (stream != NULL && sos != UINT32_MAX) {
			memcpy(corrupt, frame_420, sizeof(corrupt));
			corrupt[2] = 0x00U;
			memcpy(stream + off, garbage1, sizeof(garbage1));
			off += sizeof(garbage1);
			memcpy(stream + off, frame_420, sizeof(frame_420));
			off += sizeof(frame_420);
			memcpy(stream + off, frame_422, cut);
			off += cut;
			memcpy(stream + off, garbage2, sizeof(garbage2));
			off += sizeof(garbage2);
			memcpy(stream + off, frame_444, sizeof(frame_444));
			off += sizeof(frame_444);
			memcpy(stream + off, corrupt, sizeof(corrupt));
			off += sizeof(corrupt);
			memcpy(stream + off, frame_thumb, sizeof(frame_thumb));
			off += sizeof(frame_thumb);
			CHECK(off == total, "recover size");

			for (size_t ci = 0; ci < ARRAY_SIZE(common_chunks);
			     ci++) {
				check_stream_chunked(stream, total,
						     common_chunks[ci],
						     8192U, frames, lengths, 3U,
						     1U, 1U, 0U);
			}
			free(stream);
		}
	}
}

int main(void)
{
	test_parser();
	test_parser_tables_and_scan();
	test_scanner_resync();
	test_scanner_basic();
	test_streams();

	printf("ve_mjpeg host tests: %d checks, %d failures\n", checks,
	       failures);
	return failures == 0 ? 0 : 1;
}
