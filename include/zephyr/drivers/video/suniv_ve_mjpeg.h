/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Portable declarations for the suniv video engine JPEG/MJPEG support:
 * decoded frame geometry and the byte-stream frame boundary scanner.
 * This header has no Zephyr dependencies so it can be used by host tests
 * and by the device driver.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_MJPEG_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_MJPEG_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Largest JPEG frame dimension accepted by the driver (pixels). */
#define SUNIV_VE_JPEG_MAX_DIM 2048U

/* Chroma subsampling of a decoded JPEG frame. */
enum suniv_ve_jpeg_subsampling {
	SUNIV_VE_JPEG_SUB_420 = 0,
	SUNIV_VE_JPEG_SUB_422,
	SUNIV_VE_JPEG_SUB_444,
	SUNIV_VE_JPEG_SUB_422T,
};

/* Memory layout of the decoder output planes (MB32 tile layout). */
enum suniv_ve_jpeg_output {
	/* NV12: 4:2:0 chroma in 32x64-pixel (luma coordinates) tiles. */
	SUNIV_VE_JPEG_OUT_NV12_TILED = 0,
	/* NV16: 4:2:2 chroma in 32x32-pixel (luma coordinates) tiles. */
	SUNIV_VE_JPEG_OUT_NV16_TILED,
};

/* Geometry and output layout of a decoded JPEG frame. */
struct suniv_ve_jpeg_result {
	uint16_t width;		/* visible frame width in pixels */
	uint16_t height;	/* visible frame height in pixels */
	uint8_t subsampling;	/* enum suniv_ve_jpeg_subsampling (source) */
	uint8_t output;		/* enum suniv_ve_jpeg_output (decoded layout) */
	uint32_t stride;	/* MB32 tile-row pitch, ALIGN(width, 32) */
	uint32_t luma_size;	/* stride * ALIGN(height, 32) bytes */
	/* NV12 output: stride * ALIGN(ALIGN(height, 32), 64) / 2 bytes;
	 * NV16 output: stride * ALIGN(height, 32) bytes.
	 */
	uint32_t chroma_size;
	uint32_t decode_us;	/* decode wall time in microseconds */
};

/* MJPEG frame boundary scanner result status. */
enum suniv_ve_mjpeg_scan_status {
	/* Complete JPEG frame found at data[offset], length frame_len. */
	SUNIV_VE_MJPEG_SCAN_FRAME = 0,
	/* A candidate frame starts at offset but has no EOI yet. */
	SUNIV_VE_MJPEG_SCAN_NEED_MORE,
	/* No candidate frame; discard 'discard' leading bytes. */
	SUNIV_VE_MJPEG_SCAN_SKIP,
	/* A damaged/truncated/oversized frame was dropped; see error. */
	SUNIV_VE_MJPEG_SCAN_ERROR,
};

/* Reason for a SUNIV_VE_MJPEG_SCAN_ERROR result. */
enum suniv_ve_mjpeg_error {
	SUNIV_VE_MJPEG_ERR_NONE = 0,
	/* End of stream or a new SOI arrived before EOI. */
	SUNIV_VE_MJPEG_ERR_TRUNCATED,
	/* Invalid marker, segment length or frame structure. */
	SUNIV_VE_MJPEG_ERR_MALFORMED,
	/* Frame is larger than max_frame_len. */
	SUNIV_VE_MJPEG_ERR_TOO_LARGE,
};

struct suniv_ve_mjpeg_scan_result {
	enum suniv_ve_mjpeg_scan_status status;
	enum suniv_ve_mjpeg_error error;
	/* Bytes to drop from the front of the input buffer. */
	uint32_t discard;
	/* Start offset of the candidate frame (for FRAME/NEED_MORE). */
	uint32_t offset;
	/* Complete frame length including SOI and EOI (for FRAME). */
	uint32_t frame_len;
};

/** Incremental scanner. Zero-initialize before the first chunk or after seeking. */
struct suniv_ve_mjpeg_scanner {
	size_t pos;
	bool in_entropy;
	bool resume_entropy;
	bool saw_sof;
	bool saw_sos;
};

/**
 * @brief Continue a scan without rescanning earlier entropy data.
 *
 * Apply the discard count exactly as for suniv_ve_mjpeg_scan_frame().
 * After NEED_MORE, keep the remaining bytes unchanged and append the
 * next chunk with the same frame limit. All other results reset the
 * scanner. No pointers into the buffer are retained.
 */
int suniv_ve_mjpeg_scan_update(struct suniv_ve_mjpeg_scanner *scanner,
			       const uint8_t *data, size_t len, size_t max_frame_len,
			       bool eof, struct suniv_ve_mjpeg_scan_result *result);

/**
 * @brief Scan a buffered MJPEG byte stream for the next complete JPEG frame.
 *
 * The scanner understands JPEG marker segments (including APPn segments with
 * embedded thumbnails), entropy-coded data with byte stuffing (FF 00),
 * restart markers (FF D0..D7) and fill bytes, so an EOI inside an EXIF
 * thumbnail or stuffed data cannot terminate a frame early.  It can be
 * called repeatedly as bytes are appended to the buffer; pass eof=true when
 * no more bytes will arrive to flush a truncated trailing frame.
 *
 * Result handling for the caller:
 * - FRAME: decode data + offset, length frame_len; drop offset + frame_len
 *   bytes from the front of the buffer.
 * - NEED_MORE: drop result->discard bytes (bytes before the candidate SOI),
 *   keep the remainder and append more input.
 * - SKIP: drop result->discard bytes (may keep one trailing 0xFF for a
 *   marker split across reads).
 * - ERROR: drop result->discard bytes and count one damaged frame;
 *   result->error tells why.  If further bytes remain they may contain the
 *   next frame (for example after a new SOI caused a TRUNCATED result).
 *
 * @param data          Buffered stream bytes.
 * @param len           Number of valid bytes in @p data.
 * @param max_frame_len Maximum acceptable frame length in bytes, must be
 *                      at least 4.
 * @param eof           True when @p data is the end of the stream.
 * @param result        Scan result.
 *
 * @retval 0 Scan completed (inspect result->status).
 * @retval -EINVAL Invalid arguments.
 */
int suniv_ve_mjpeg_scan_frame(const uint8_t *data, size_t len,
			      size_t max_frame_len, bool eof,
			      struct suniv_ve_mjpeg_scan_result *result);

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_MJPEG_H_ */
