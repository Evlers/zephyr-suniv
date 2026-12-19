/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal queues and codec state for the Suniv video adapter.
 */

#ifndef SUNIV_VE_VIDEO_PRIV_H_
#define SUNIV_VE_VIDEO_PRIV_H_

#include <zephyr/kernel.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/suniv_ve_video.h>
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
#include "suniv_ve_au.h"

struct ve_stamp {
	uint32_t index, timestamp;
	bool used;
};

struct ve_avc {
	struct suniv_ve_h264 *decoder;
	struct suniv_ve_h264_info info;
	uint8_t sps[1024], pps[1024];
	size_t sps_size, pps_size;
	/* At most 16 delayed pictures and one in progress. */
	struct ve_stamp stamps[17];
	uint32_t submitted;
	uint8_t delayed, held;
	bool failed;
};
#endif

struct ve_slot {
	sys_snode_t node;
	struct video_buffer *buf;
	struct suniv_video_result result;
	enum video_buf_type type;
	bool owned;
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	struct suniv_ve_h264_frame frame;
#endif
};

struct ve_queue {
	struct video_format fmt;
	sys_slist_t pending, done;
};

struct ve_m2m {
	struct k_mutex lock;
	struct k_condvar changed;
	const struct device *ve;
	struct ve_queue in, out;
	struct ve_slot slots[CONFIG_VIDEO_BUFFER_POOL_NUM_MAX];
	uint32_t generation, jpeg_index;
	bool started, draining, eof, stopped;
#ifdef CONFIG_POLL
	struct k_poll_signal *signal;
#endif
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	uint8_t *arena;
	struct ve_avc avc;
#endif
};

#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
/**
 * @brief Process one access unit or drain one delayed picture.
 *
 * @param d Locked device state.
 * @param in Pending input or NULL during drain.
 * @param out Available output slot.
 *
 * @retval 0 Input consumed or drain advanced. Nonzero output bytesused
 *           indicates a completed picture.
 * @return Negative errno on failure. Restart the stream before resubmitting.
 */
int ve_avc_process(struct ve_m2m *d, struct ve_slot *in, struct ve_slot *out);
#endif

#endif /* SUNIV_VE_VIDEO_PRIV_H_ */
