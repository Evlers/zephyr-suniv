/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv display source layout, scaled presentation and write-back.
 */

#include "display_suniv_fe.h"
#include "display_suniv_priv.h"
#include <suniv_video_cache.h>

struct suniv_source_plane {
	uint32_t row_bytes;
	uint32_t rows;
};

struct suniv_source_layout {
	struct suniv_source_plane plane[3];
	uint8_t count;
};

/* Use the same geometry for bounds, overlap and cache maintenance.
 * A tiled plane includes the complete padding at the right and bottom.
 */
static int suniv_display_check_frame(const struct suniv_display_frame *src,
				     struct suniv_source_layout *layout,
				     const void *dst, size_t dst_bytes)
{
	struct suniv_source_plane *plane = layout->plane;
	uint32_t w = src->width;
	uint32_t h = src->height;

	if (src->color_range != SUNIV_DISPLAY_RANGE_LIMITED &&
	    src->color_range != SUNIV_DISPLAY_RANGE_FULL) {
		return -EINVAL;
	}
	plane[0] = (struct suniv_source_plane){w, h};
	switch (src->fmt) {
	case SUNIV_DISPLAY_FMT_RGB565:
	case SUNIV_DISPLAY_FMT_YUYV:
		plane[0].row_bytes = w * 2U;
		layout->count = 1U;
		break;
	case SUNIV_DISPLAY_FMT_NV12:
		plane[1] = (struct suniv_source_plane){w, h / 2U};
		layout->count = 2U;
		break;
	case SUNIV_DISPLAY_FMT_YUV420:
		plane[1] = (struct suniv_source_plane){w / 2U, h / 2U};
		plane[2] = plane[1];
		layout->count = 3U;
		break;
	case SUNIV_DISPLAY_FMT_NV12_TILED:
	case SUNIV_DISPLAY_FMT_NV16_TILED:
		for (size_t i = 0U; i < 2U; i++) {
			if (src->stride[i] < w || !IS_ALIGNED(src->stride[i], 32U) ||
			    src->stride[i] > UINT32_MAX / 32U) {
				return -EINVAL;
			}
			plane[i].row_bytes = src->stride[i];
			plane[i].rows = ROUND_UP(h, 32U);
		}
		if (src->fmt == SUNIV_DISPLAY_FMT_NV12_TILED) {
			plane[1].rows = ROUND_UP(h, 64U) / 2U;
		}
		layout->count = 2U;
		break;
	default:
		return -ENOTSUP;
	}

	for (size_t i = 0U; i < layout->count; i++) {
		uintptr_t base = (uintptr_t)src->data[i];
		uint32_t stride = src->stride[i];
		size_t span;

		if (plane[i].rows == 0U || plane[i].row_bytes == 0U ||
		    stride < plane[i].row_bytes ||
		    plane[i].rows - 1U > (SIZE_MAX - plane[i].row_bytes) / stride) {
			return -EINVAL;
		}
		span = (plane[i].rows - 1U) * stride + plane[i].row_bytes;
		if (!suniv_range_valid(src->data[i], span) ||
		    (dst != NULL && base < (uintptr_t)dst + dst_bytes &&
		     (uintptr_t)dst < base + span)) {
			return -EINVAL;
		}
	}
	return 0;
}

#if defined(CONFIG_DISPLAY_SUNIV_FE)
static int suniv_display_prepare_fe_frame_locked(const struct device *dev,
						 const struct suniv_display_frame *src,
						 const struct suniv_source_layout *layout,
						 uint16_t dst_w, uint16_t dst_h,
						 struct suniv_fe_frame *frame)
{
	struct suniv_display_data *data = dev->data;
	int ret;

	frame->src_w = src->width;
	frame->src_h = src->height;
	frame->dst_w = dst_w;
	frame->dst_h = dst_h;
	frame->full_range = src->color_range == SUNIV_DISPLAY_RANGE_FULL;

	switch (src->fmt) {
	case SUNIV_DISPLAY_FMT_YUYV:
		frame->fmt = SUNIV_FE_INPUT_YUYV;
		break;
	case SUNIV_DISPLAY_FMT_NV12:
		frame->fmt = SUNIV_FE_INPUT_NV12;
		break;
	case SUNIV_DISPLAY_FMT_YUV420:
		frame->fmt = SUNIV_FE_INPUT_YUV420;
		break;
	case SUNIV_DISPLAY_FMT_NV12_TILED:
		frame->fmt = SUNIV_FE_INPUT_NV12_TILED;
		break;
	case SUNIV_DISPLAY_FMT_NV16_TILED:
		frame->fmt = SUNIV_FE_INPUT_NV16_TILED;
		break;
	case SUNIV_DISPLAY_FMT_RGB565: {
		size_t bytes = suniv_fe_xrgb8888_bytes(src->width, src->height);
		uint8_t slot = data->scratch_next;
		void *buf = data->scratch[slot].buf;

		if (bytes > data->scratch[slot].size) {
			/* Only the idle slot may be discarded, even on failure. */
			if (buf != NULL) {
				k_free(buf);
			}
			buf = k_aligned_alloc(32U, bytes);
			data->scratch[slot].buf = buf;
			data->scratch[slot].size = buf != NULL ? bytes : 0U;
			if (buf == NULL) {
				return -ENOMEM;
			}
		}
		suniv_fe_convert_rgb565(src->data[0], src->stride[0], buf,
					src->width, src->height);
		ret = suniv_clean(buf, bytes);
		if (ret != 0) {
			return ret;
		}
		frame->src_addr[0] = (uint32_t)(uintptr_t)buf;
		frame->src_stride[0] = (uint32_t)src->width * 4U;
		frame->fmt = SUNIV_FE_INPUT_XRGB8888;
		data->fe_conversions++;
		return 0;
	}
	default:
		return -ENOTSUP;
	}

	for (size_t i = 0U; i < layout->count; i++) {
		const struct suniv_source_plane *plane = &layout->plane[i];

		if (src->stride[i] == plane->row_bytes) {
			ret = suniv_video_clean(src->data[i], (size_t)plane->row_bytes * plane->rows);
		} else {
			ret = suniv_display_clean_rows(src->data[i], src->stride[i],
						       plane->row_bytes, plane->rows);
		}
		if (ret != 0) {
			return ret;
		}
		frame->src_addr[i] = (uint32_t)(uintptr_t)src->data[i];
		frame->src_stride[i] = src->stride[i];
	}
	return 0;
}
#endif /* CONFIG_DISPLAY_SUNIV_FE */

/*
 * The frontend reads the source from SDRAM and streams packed XRGB8888
 * into one DEBE video channel (LAY_ATT_CTRL_REG0 bit 1, manual 5.3.5.23).
 * On layer 0 this replaces SDRAM scanout. Layers 1..3 overlay it.
 */
int suniv_display_present_scaled(const struct device *dev, uint8_t layer,
				 const struct suniv_display_frame *src,
				 uint16_t dst_x, uint16_t dst_y,
				 uint16_t dst_w, uint16_t dst_h)
{
	const struct suniv_display_config *cfg;
	struct suniv_display_data *data;
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	struct suniv_fe_frame frame = {0};
#endif
	struct suniv_source_layout layout;
	int ret;

	if (dev == NULL || src == NULL || src->data[0] == NULL || layer > 3U ||
	    src->width == 0U || src->height == 0U) {
		return -EINVAL;
	}
	cfg = dev->config;
	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}

	if (dst_w == 0U || dst_h == 0U ||
	    (uint32_t)dst_x + dst_w > cfg->width ||
	    (uint32_t)dst_y + dst_h > cfg->height) {
		return -EINVAL;
	}

	ret = suniv_display_check_frame(src, &layout, NULL, 0U);
	if (ret != 0) {
		return ret;
	}
	/* Same size, same place, same format: keep the original zero-copy
	 * DEBE scanout and leave the frontend off.  Only meaningful on
	 * LAYER0; an overlay layer always goes through the frontend. */
	if (layer == 0U && src->fmt == SUNIV_DISPLAY_FMT_RGB565 &&
	    cfg->bytes_per_pixel == 2U && src->stride[0] == (uint32_t)src->width * 2U &&
	    src->width == cfg->width && src->height == cfg->height &&
	    dst_x == 0U && dst_y == 0U &&
	    dst_w == cfg->width && dst_h == cfg->height) {
		return suniv_display_present_fb(dev, src->data[0], NULL);
	}

#if !defined(CONFIG_DISPLAY_SUNIV_FE)
	return -ENOTSUP;
#else
	ret = suniv_fe_check(src->fmt, src->width, src->height, dst_w, dst_h);
	if (ret != 0) {
		return ret;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		k_mutex_unlock(&data->lock);
		return ret;
	}
	if (data->blanked) {
		ret = -EAGAIN;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}
	if (layer != 0U && data->plane_cfg[layer].enable) {
		/* The layer is in use as an SDRAM overlay. */
		ret = -EBUSY;
		goto out;
	}

	ret = suniv_display_prepare_fe_frame_locked(dev, src, &layout,
						    dst_w, dst_h, &frame);
	if (ret != 0) {
		data->fe_errors++;
		goto out;
	}

	ret = suniv_debe_commit_video_locked(dev, layer, &frame, dst_x, dst_y);
	if (ret != 0) {
		goto out;
	}
	if (src->fmt == SUNIV_DISPLAY_FMT_RGB565) {
		data->scratch_next ^= 1U;
	}
	data->fe_frames++;
	data->frame_count++;
	data->swap_count++;
out:
	k_mutex_unlock(&data->lock);
	return ret;
#endif
}

int suniv_display_writeback_scaled(const struct device *dev,
				   const struct suniv_display_frame *src,
				   uint16_t dst_w, uint16_t dst_h,
				   void *dst, size_t dst_len)
{
	const struct suniv_display_config *cfg;
	struct suniv_display_data *data;
	size_t bytes;
	size_t cache_bytes;
#if defined(CONFIG_DISPLAY_SUNIV_FE)
	struct suniv_fe_frame frame = {0};
	struct suniv_source_layout layout;
	int ret;
#endif

	if (dev == NULL || src == NULL || src->data[0] == NULL || dst == NULL ||
	    src->width == 0U || src->height == 0U ||
	    dst_w == 0U || dst_h == 0U) {
		return -EINVAL;
	}
	cfg = dev->config;
	data = dev->data;
	if (!data->started) {
		return -EAGAIN;
	}
	if (((uintptr_t)dst & 31U) != 0U) {
		return -EINVAL;
	}
	if ((size_t)dst_w > SIZE_MAX / 4U / dst_h) {
		return -EINVAL;
	}
	bytes = (size_t)dst_w * dst_h * 4U;
	if (bytes > SIZE_MAX - 63U) {
		return -EINVAL;
	}
	cache_bytes = ROUND_UP(bytes, 32U) + 32U;
	if (dst_len < cache_bytes || !suniv_range_valid(dst, cache_bytes)) {
		return -EINVAL;
	}

#if !defined(CONFIG_DISPLAY_SUNIV_FE)
	return -ENOTSUP;
#else
	ret = suniv_fe_check(src->fmt, src->width, src->height, dst_w, dst_h);
	if (ret != 0) {
		return ret;
	}
	ret = suniv_display_check_frame(src, &layout, dst, cache_bytes);
	if (ret != 0) {
		return ret;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}
	if (data->fe_active) {
		/* Direct display owns the frontend; keep it running. */
		ret = -EBUSY;
		goto out;
	}

	ret = suniv_display_prepare_fe_frame_locked(dev, src, &layout,
						    dst_w, dst_h, &frame);
	if (ret != 0) {
		goto out;
	}

	/* Clean the destination first so dirty CPU lines cannot overwrite
	 * the write-back result later, then let the frontend write it. */
	ret = suniv_video_clean(dst, cache_bytes);
	if (ret != 0) {
		goto out;
	}

	suniv_fe_start(cfg->defe);
	ret = suniv_fe_program_writeback(cfg->defe, &frame, (uint32_t)(uintptr_t)dst);
	if (ret == 0) {
		ret = suniv_fe_wait_writeback(cfg->defe, CONFIG_DISPLAY_SUNIV_FE_WB_TIMEOUT_MS);
	}
	suniv_fe_stop(cfg->defe);
	/* A timed-out transfer can still have modified a partial frame. */
	int sync_ret = suniv_video_acquire(dst, cache_bytes);

	if (ret == 0) {
		ret = sync_ret;
	}
out:
	if (ret == 0) {
		data->fe_writebacks++;
	} else if (ret != -EBUSY) {
		data->fe_writeback_errors++;
		data->fe_errors++;
	}
	k_mutex_unlock(&data->lock);
	return ret;
#endif
}
