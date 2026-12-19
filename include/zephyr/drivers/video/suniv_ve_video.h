/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv memory-to-memory decoder formats for the Zephyr video API.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_VIDEO_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_VIDEO_H_

#include <zephyr/video/video.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file
 * @brief Video queue contract for the Suniv memory-to-memory decoder.
 *
 * Enqueue a valid INPUT buffer with bytesused zero to end a stream.
 * The driver returns it in order without consuming an OUTPUT. Continue to
 * dequeue pictures and supply OUTPUT buffers until dequeue returns -ENODATA.
 * An unused OUTPUT is returned with -ECANCELED in its result. Stop before
 * restarting, including after an AVC error. No backend flush call is required.
 *
 * With CONFIG_POLL, register a signal for the duration of a stream. Events
 * can coalesce. Inspect both queues for all completions and individual
 * statuses. Stop detaches the signal before returning.
 */

/** Caller-owned MB32 pixels. Both planes use the negotiated pitch.
 * UV follows pitch * ROUND_UP(height, 32) bytes of Y. Each plane is
 * padded independently to whole 32-byte by 32-row tiles.
 */
#define SUNIV_VIDEO_PIX_FMT_MB32_NV12 VIDEO_FOURCC('t', 'N', 'V', '2')
#define SUNIV_VIDEO_PIX_FMT_MB32_NV16 VIDEO_FOURCC('t', 'N', 'V', '6')

/** H.264 only. Payload is a suniv_video_surface, not a linear pixel array.
 * Both planes are read-only until this OUTPUT buffer is enqueued again or
 * the stream is stopped or canceled. Fence scanout before either operation.
 * Keep descriptor storage imported until stop, even after dequeue.
 * Return it through the same OUTPUT buffer to release a picture early.
 */
#define SUNIV_VIDEO_PIX_FMT_MB32_REF VIDEO_FOURCC('t', 'R', 'V', '2')

struct suniv_video_surface {
	const uint8_t *y;
	const uint8_t *uv;
	uint32_t pitch;
};

/** Completion metadata in video_buffer.driver_data after successful dequeue.
 * Valid until re-enqueue or video_buffer_release(). A failed or canceled
 * output has bytesused == 0. Timestamps follow the input picture through
 * reordering. Layout and color range belong to the decoded picture.
 */
struct suniv_video_result {
	int status; /**< Zero, -ECANCELED or a negative decoder error. */
	bool full_range;
	/** On successful AVC INPUT completion, number of older pictures
	 * discarded by this IDR before output. Completed OUTPUT buffers and
	 * their leases are unaffected. Zero for all other completions.
	 */
	uint8_t discarded;
	uint32_t decode_index; /**< Zero-based picture number in decoding order. */
};

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_VIDEO_H_ */
