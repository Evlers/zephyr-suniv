/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv framebuffer access, DMA copies and producer submissions.
 */

#include <string.h>

#include <zephyr/logging/log.h>

#include "display_suniv_priv.h"

LOG_MODULE_DECLARE(display_suniv, CONFIG_DISPLAY_LOG_LEVEL);

/*
 * Internal writes must reach SDRAM before DEBE starts scanning the
 * updated buffer. External producers supply their own dirty rectangle.
 */
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB) && \
	defined(CONFIG_DISPLAY_SUNIV_DIRTY_SYNC)
#define SUNIV_DISPLAY_DIRTY_FLUSH 1
#else
#define SUNIV_DISPLAY_DIRTY_FLUSH 0
#endif

/*
 * Dirty-region tracking has two consumers: the cache clean in single-buffer
 * mode (DIRTY_SYNC) and the front-to-back copy when double buffering.  Track
 * the region whenever either of them needs it; DIRTY_SYNC only selects the
 * cache-clean strategy.
 */
#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB) && \
	(defined(CONFIG_DISPLAY_SUNIV_DIRTY_SYNC) || \
	 defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER))
#define SUNIV_DISPLAY_DIRTY_TRACK 1
#else
#define SUNIV_DISPLAY_DIRTY_TRACK 0
#endif

int suniv_display_clean_rows(const void *addr, size_t stride, size_t width, size_t rows)
{
	const uint8_t *base = addr;

	if (stride == width) {
		return suniv_clean(addr, width * rows);
	}
	if (rows != 0U && width != 0U && width <= SIZE_MAX / rows) {
		size_t total = width * rows;

		if (suniv_range_valid(addr, total) && suniv_cache_bulk(total)) {
			int ret = sys_cache_data_flush_all();

			if (ret != -ENOTSUP) {
				return ret;
			}
		}
	}
	for (size_t y = 0; y < rows; y++) {
		int ret = suniv_clean(base + y * stride, width);

		if (ret != 0) {
			return ret;
		}
	}
	return 0;
}

#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)
static void suniv_dma_callback(const struct device *dma_dev, void *user_data,
			       uint32_t channel, int status)
{
	struct suniv_display_data *data = user_data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);
	data->dma_status = status;
	k_sem_give(&data->dma_sem);
}

static int suniv_display_dma_copy(const struct device *dev, void *dst,
				  const void *src, size_t len)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	struct dma_block_config block = {0};
	struct dma_config dma_cfg = {0};
	int ret;

	if (!cfg->has_dma || len < 4096U || (len & 3U) != 0U ||
	    ((uintptr_t)src & 3U) != 0U || ((uintptr_t)dst & 3U) != 0U) {
		return -ENOTSUP;
	}

	ret = suniv_clean(src, len);
	if (ret == 0) {
		ret = suniv_clean(dst, len);
	}
	if (ret != 0) {
		return ret;
	}

	block.source_address = (uint32_t)(uintptr_t)src;
	block.dest_address = (uint32_t)(uintptr_t)dst;
	block.block_size = len;
	block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;

	dma_cfg.channel_direction = MEMORY_TO_MEMORY;
	dma_cfg.source_data_size = 4U;
	dma_cfg.dest_data_size = 4U;
	dma_cfg.source_burst_length = 4U;
	dma_cfg.dest_burst_length = 4U;
	dma_cfg.dma_callback = suniv_dma_callback;
	dma_cfg.user_data = data;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &block;

	k_sem_reset(&data->dma_sem);
	ret = dma_config(cfg->dma, cfg->dma_channel, &dma_cfg);
	if (ret != 0) {
		return ret;
	}
	ret = dma_start(cfg->dma, cfg->dma_channel);
	if (ret != 0) {
		return ret;
	}
	if (k_sem_take(&data->dma_sem, K_MSEC(100)) != 0) {
		(void)dma_stop(cfg->dma, cfg->dma_channel);
		return -ETIMEDOUT;
	}
	ret = suniv_invalidate(dst, len);
	if (ret != 0) {
		return ret;
	}
	if (data->dma_status != DMA_STATUS_COMPLETE) {
		return -EIO;
	}
	data->dma_copy_count++;
	return 0;
}

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
/*
 * Copy a rectangle between buffers whose rows have different pitches.  The
 * suniv DMA controller only moves linear runs, so every row becomes one block
 * of a software block list; the DMA driver walks the chain from the
 * completion interrupt.  display_write() always copies into fb0.
 */
static int suniv_display_dma_copy_rows(const struct device *dev, void *dst,
				       size_t dst_stride, const void *src,
				       size_t src_stride, size_t row_bytes,
				       size_t rows)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	struct dma_block_config *blocks = data->dma_blocks;
	uint32_t max_blocks = SUNIV_DISPLAY_DMA_MAX_ROWS;
	size_t row = 0U;
	int ret;

	if (!cfg->has_dma || rows == 0U || row_bytes < 16U ||
	    (row_bytes & 3U) != 0U || (src_stride & 3U) != 0U ||
	    (dst_stride & 3U) != 0U || ((uintptr_t)src & 3U) != 0U ||
	    ((uintptr_t)dst & 3U) != 0U) {
		return -ENOTSUP;
	}

	if (dma_get_attribute(cfg->dma, DMA_ATTR_MAX_BLOCK_COUNT, &max_blocks) != 0 ||
	    max_blocks == 0U) {
		max_blocks = SUNIV_DISPLAY_DMA_MAX_ROWS;
	}
	max_blocks = MIN(max_blocks, (uint32_t)SUNIV_DISPLAY_DMA_MAX_ROWS);

	while (row < rows) {
		size_t count = MIN((size_t)max_blocks, rows - row);
		struct dma_config dma_cfg = {0};

		memset(blocks, 0, sizeof(blocks[0]) * count);
		for (size_t i = 0U; i < count; i++) {
			uint8_t *dst_row = (uint8_t *)dst + (row + i) * dst_stride;
			const uint8_t *src_row =
				(const uint8_t *)src + (row + i) * src_stride;

			ret = suniv_clean(src_row, row_bytes);
			if (ret == 0) {
				ret = suniv_clean(dst_row, row_bytes);
			}
			if (ret != 0) {
				return ret;
			}
			blocks[i].source_address = (uint32_t)(uintptr_t)src_row;
			blocks[i].dest_address = (uint32_t)(uintptr_t)dst_row;
			blocks[i].block_size = (uint32_t)row_bytes;
			blocks[i].source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
			blocks[i].dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
			blocks[i].next_block =
				(i + 1U < count) ? &blocks[i + 1U] : NULL;
		}

		dma_cfg.channel_direction = MEMORY_TO_MEMORY;
		dma_cfg.source_data_size = 4U;
		dma_cfg.dest_data_size = 4U;
		dma_cfg.source_burst_length = 4U;
		dma_cfg.dest_burst_length = 4U;
		dma_cfg.dma_callback = suniv_dma_callback;
		dma_cfg.user_data = data;
		dma_cfg.block_count = count;
		dma_cfg.head_block = &blocks[0];

		k_sem_reset(&data->dma_sem);
		ret = dma_config(cfg->dma, cfg->dma_channel, &dma_cfg);
		if (ret != 0) {
			return ret;
		}
		ret = dma_start(cfg->dma, cfg->dma_channel);
		if (ret != 0) {
			return ret;
		}
		if (k_sem_take(&data->dma_sem, K_MSEC(100)) != 0) {
			(void)dma_stop(cfg->dma, cfg->dma_channel);
			return -ETIMEDOUT;
		}
		if (data->dma_status != DMA_STATUS_COMPLETE) {
			return -EIO;
		}
		for (size_t i = 0U; i < count; i++) {
			ret = suniv_invalidate((uint8_t *)dst + (row + i) * dst_stride,
					       row_bytes);
			if (ret != 0) {
				return ret;
			}
		}
		data->dma_copy_count++;
		row += count;
	}

	return 0;
}
#endif /* CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY */
#endif /* CONFIG_DISPLAY_SUNIV_INTERNAL_FB */

#if defined(CONFIG_DISPLAY_SUNIV_INTERNAL_FB)

#if SUNIV_DISPLAY_DIRTY_TRACK
/* Track the union of the areas written since the last commit. */
static void suniv_display_dirty_add(struct suniv_display_data *data,
				    uint16_t x, uint16_t y, uint16_t width,
				    uint16_t height)
{
	uint16_t x1 = x + width;
	uint16_t y1 = y + height;

	if (!data->dirty_valid) {
		data->dirty_x0 = x;
		data->dirty_y0 = y;
		data->dirty_x1 = x1;
		data->dirty_y1 = y1;
		data->dirty_valid = true;
		return;
	}

	data->dirty_x0 = MIN(data->dirty_x0, x);
	data->dirty_y0 = MIN(data->dirty_y0, y);
	data->dirty_x1 = MAX(data->dirty_x1, x1);
	data->dirty_y1 = MAX(data->dirty_y1, y1);
}
#endif /* SUNIV_DISPLAY_DIRTY_TRACK */

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
/*
 * Copy only the pixels changed in the frame that was just committed from the
 * new front buffer to the new back buffer.  The untouched area is already
 * identical in both buffers.
 */
static int suniv_display_sync_dirty(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint16_t height;
	size_t row_bytes;
	size_t offset;
	uint8_t *src;
	uint8_t *dst;
	int ret;

	if (!data->dirty_valid) {
		return 0;
	}

	height = data->dirty_y1 - data->dirty_y0;
	row_bytes = (size_t)(data->dirty_x1 - data->dirty_x0) *
		    cfg->bytes_per_pixel;
	offset = ((size_t)data->dirty_y0 * cfg->width + data->dirty_x0) *
		 cfg->bytes_per_pixel;
	src = data->fb[data->front] + offset;
	dst = data->fb[data->back] + offset;

	if (data->dirty_x0 == 0U && data->dirty_x1 == cfg->width &&
	    row_bytes * height >= 4096U) {
		ret = suniv_display_dma_copy(dev, dst, src, row_bytes * height);
		if (ret == 0) {
			return 0;
		}
	}

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
	/* Partial-width rows are not contiguous because of the framebuffer
	 * pitch; hand them to the DMA as one block per row. */
	if ((data->dirty_x0 != 0U || data->dirty_x1 != cfg->width) &&
	    row_bytes * height >= 4096U) {
		ret = suniv_display_dma_copy_rows(
			dev, dst, (size_t)cfg->width * cfg->bytes_per_pixel, src,
			(size_t)cfg->width * cfg->bytes_per_pixel, row_bytes,
			height);
		if (ret == 0) {
			return 0;
		}
	}
#endif /* CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY */

	for (uint16_t row = 0U; row < height; row++) {
		memcpy(dst + (size_t)row * cfg->width * cfg->bytes_per_pixel,
		       src + (size_t)row * cfg->width * cfg->bytes_per_pixel,
		       row_bytes);
	}

	return suniv_display_clean_rows(dst, (size_t)cfg->width * cfg->bytes_per_pixel,
					row_bytes, height);
}
#endif /* CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER */

int suniv_display_sync_back(const struct device *dev)
{
#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	struct suniv_display_data *data = dev->data;
	int ret = suniv_display_sync_dirty(dev);

	/* After a failed clean the next commit must cover all copied rows. */
	data->force_full_clean = ret != 0;
	return ret;
#else
	ARG_UNUSED(dev);
	return 0;
#endif
}

static int suniv_display_flush_written(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	size_t pitch = (size_t)cfg->width * cfg->bytes_per_pixel;

#if SUNIV_DISPLAY_DIRTY_FLUSH
	if (data->dirty_valid && !data->force_full_clean) {
		size_t offset = data->dirty_y0 * pitch +
				data->dirty_x0 * cfg->bytes_per_pixel;

		return suniv_display_clean_rows(data->fb[data->back] + offset, pitch,
						(data->dirty_x1 - data->dirty_x0) *
							cfg->bytes_per_pixel,
						data->dirty_y1 - data->dirty_y0);
	}
#endif
	int ret = suniv_clean(data->fb[data->back], pitch * cfg->height);

	data->force_full_clean = ret != 0;
	return ret;
}

int suniv_display_write(const struct device *dev, uint16_t x, uint16_t y,
			const struct display_buffer_descriptor *desc, const void *buf)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint8_t *dst_base;
	const uint8_t *src = buf;
	size_t row_bytes;
	int ret = 0;

	if (!data->started || desc == NULL || buf == NULL) {
		return -EAGAIN;
	}
	if (desc->width == 0U || desc->height == 0U ||
	    x >= cfg->width || y >= cfg->height ||
	    (uint32_t)x + desc->width > cfg->width ||
	    (uint32_t)y + desc->height > cfg->height) {
		return -EINVAL;
	}
	if (desc->pitch < desc->width) {
		return -EINVAL;
	}
	if ((size_t)desc->pitch > SIZE_MAX / desc->height / cfg->bytes_per_pixel ||
	    desc->buf_size < (size_t)desc->pitch * desc->height * cfg->bytes_per_pixel ||
	    !suniv_range_valid(buf, desc->buf_size)) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		k_mutex_unlock(&data->lock);
		return ret;
	}
	dst_base = data->fb[data->back] +
		   ((size_t)y * cfg->width + x) * cfg->bytes_per_pixel;
	row_bytes = (size_t)desc->width * cfg->bytes_per_pixel;

	if (src == dst_base && desc->pitch == cfg->width) {
		/* Direct rendering through display_get_framebuffer(): the
		 * pixels are already in the back buffer; only the dirty
		 * bookkeeping, cache clean and commit remain. */
	} else if (x == 0U && desc->width == cfg->width &&
		   desc->pitch == cfg->width && desc->height > 0U) {
		size_t bytes = row_bytes * desc->height;

		ret = suniv_display_dma_copy(dev, dst_base, src, bytes);
		if (ret != 0) {
			data->dma_fallback_count++;
			memcpy(dst_base, src, bytes);
			ret = 0;
		}
	} else {
		size_t bytes = row_bytes * desc->height;
		bool copied = false;

#if defined(CONFIG_DISPLAY_SUNIV_DMA_ROW_COPY)
		/* With a single internal framebuffer the copy lands in the
		 * scanned frame, so the panel can show a partially updated
		 * frame while the DMA runs; with double buffering it lands
		 * in the back buffer and stays invisible until the swap.
		 * The transfer is still faster than the per-row CPU copy. */
		if (bytes >= 4096U) {
			ret = suniv_display_dma_copy_rows(
				dev, dst_base,
				(size_t)cfg->width * cfg->bytes_per_pixel, src,
				(size_t)desc->pitch * cfg->bytes_per_pixel,
				row_bytes, desc->height);
			if (ret == 0) {
				copied = true;
			} else {
				data->dma_fallback_count++;
				ret = 0;
			}
		}
#else
		ARG_UNUSED(bytes);
#endif
		if (!copied) {
			for (uint16_t row = 0U; row < desc->height; row++) {
				memcpy(dst_base +
					       (size_t)row * cfg->width *
						       cfg->bytes_per_pixel,
				       src + (size_t)row * desc->pitch *
						     cfg->bytes_per_pixel,
				       row_bytes);
			}
		}
	}

#if SUNIV_DISPLAY_DIRTY_TRACK
	if (ret == 0) {
		suniv_display_dirty_add(data, x, y, desc->width, desc->height);
	}
#endif

	if (ret != 0 || desc->frame_incomplete) {
		goto out;
	}

	ret = suniv_display_flush_written(dev);
	if (ret != 0) {
		goto out;
	}
	if (data->blanked) {
		/* Framebuffer content is retained while blanked; blanking_off()
		 * will make fb0 the scanned frame. */
		data->blank_write = true;
		data->frame_count++;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	/* Wait for the next frame boundary, hand scanout to the completed
	 * back buffer, then refresh the changed region in the new back
	 * buffer so the next partial update starts from this frame. */
	k_sem_reset(&data->vsync_sem);
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		data->frame_drops++;
		LOG_WRN("VSYNC timeout; frame dropped, indices retained");
		/* Discard the failed back buffer so the next partial update
		 * starts from the frame still being scanned. */
		if (suniv_display_sync_back(dev) != 0) {
			LOG_WRN("Back buffer needs full cache clean after rollback");
		}
		data->dirty_valid = false;
		ret = -ETIMEDOUT;
		goto out;
	}

	ret = suniv_display_commit_address(dev, data->fb[data->back], false);
	if (ret != 0) {
		if (suniv_display_sync_back(dev) != 0) {
			LOG_WRN("Back buffer needs full cache clean after rollback");
		}
		data->dirty_valid = false;
		goto out;
	}

	data->front = data->back;
	data->back = (data->back + 1U) % SUNIV_DISPLAY_NUM_FB;
	data->last_presented = data->fb[data->front];
	data->frame_count++;
	data->swap_count++;
	/* Only the dirty pixels differ between the old and the new front. */
	ret = suniv_display_sync_back(dev);
	data->dirty_valid = false;
#else
	/* Single internal buffer: DEBE already scans the buffer that was just
	 * written.  Program the address anyway so scanout returns to the
	 * internal framebuffer after an external present(), then let the DEBE
	 * pick up the new pixels on its next pass.  No VSYNC wait, so a write
	 * may land while the frame is being scanned (tearing). */
	ret = suniv_display_commit_address(dev, data->fb[data->back], false);
	if (ret != 0) {
		goto out;
	}
	data->last_presented = data->fb[data->back];
	data->frame_count++;
	data->dirty_valid = false;
#endif

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

int suniv_display_read(const struct device *dev, uint16_t x, uint16_t y,
		       const struct display_buffer_descriptor *desc, void *buf)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	uint8_t *dst = buf;

	if (!data->started || desc == NULL || buf == NULL) {
		return -EAGAIN;
	}
	if (desc->width == 0U || desc->height == 0U ||
	    x >= cfg->width || y >= cfg->height ||
	    (uint32_t)x + desc->width > cfg->width ||
	    (uint32_t)y + desc->height > cfg->height ||
	    desc->pitch < desc->width ||
	    (size_t)desc->pitch > SIZE_MAX / desc->height / cfg->bytes_per_pixel ||
	    !suniv_range_valid(buf, desc->buf_size) ||
	    desc->buf_size <
		    (size_t)desc->pitch * desc->height * cfg->bytes_per_pixel) {
		return -EINVAL;
	}

	/* Double buffering: read the last committed frame.  Writes still
	 * pending in the back buffer are not visible until the commit. */
	const uint8_t *fb = data->blanked ?
				    data->fb[data->back] :
				    data->fb[data->front];

	for (uint16_t row = 0U; row < desc->height; row++) {
		memcpy(dst + (size_t)row * desc->pitch * cfg->bytes_per_pixel,
		       fb + ((size_t)(y + row) * cfg->width + x) *
				    cfg->bytes_per_pixel,
		       (size_t)desc->width * cfg->bytes_per_pixel);
	}
	return 0;
}

int suniv_display_clear(const struct device *dev)
{
	const struct suniv_display_config *cfg = dev->config;
	struct suniv_display_data *data = dev->data;
	int ret = 0;

	if (!data->started) {
		return -EAGAIN;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		k_mutex_unlock(&data->lock);
		return ret;
	}
	memset(data->fb[data->back], 0,
	       (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel);
#if SUNIV_DISPLAY_DIRTY_TRACK
	/* The whole frame changed; keep the full area marked for the next
	 * cache clean or back-buffer sync. */
	suniv_display_dirty_add(data, 0U, 0U, cfg->width, cfg->height);
#endif

	ret = suniv_display_flush_written(dev);
	if (ret != 0) {
		goto out;
	}
	if (data->blanked) {
		data->blank_write = true;
		data->frame_count++;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}

#if defined(CONFIG_DISPLAY_SUNIV_DOUBLE_BUFFER)
	k_sem_reset(&data->vsync_sem);
	if (k_sem_take(&data->vsync_sem,
		       K_MSEC(CONFIG_DISPLAY_SUNIV_VSYNC_TIMEOUT_MS)) != 0) {
		data->vsync_timeouts++;
		data->frame_drops++;
		LOG_WRN("VSYNC timeout during clear; clear dropped");
		if (suniv_display_sync_back(dev) != 0) {
			LOG_WRN("Back buffer needs full cache clean after rollback");
		}
		data->dirty_valid = false;
		ret = -ETIMEDOUT;
		goto out;
	}

	ret = suniv_display_commit_address(dev, data->fb[data->back], false);
	if (ret != 0) {
		if (suniv_display_sync_back(dev) != 0) {
			LOG_WRN("Back buffer needs full cache clean after rollback");
		}
		data->dirty_valid = false;
		goto out;
	}

	data->front = data->back;
	data->back = (data->back + 1U) % SUNIV_DISPLAY_NUM_FB;
	data->last_presented = data->fb[data->front];
	data->frame_count++;
	data->swap_count++;
	ret = suniv_display_sync_back(dev);
	data->dirty_valid = false;
#else
	ret = suniv_display_commit_address(dev, data->fb[data->back], false);
	if (ret != 0) {
		goto out;
	}
	data->last_presented = data->fb[data->back];
	data->frame_count++;
	data->dirty_valid = false;
#endif
out:
	k_mutex_unlock(&data->lock);
	return ret;
}

void *suniv_display_get_framebuffer(const struct device *dev)
{
	struct suniv_display_data *data = dev->data;

	return data->fb[data->back];
}

#else /* CONFIG_DISPLAY_SUNIV_INTERNAL_FB */

int suniv_display_write(const struct device *dev, uint16_t x, uint16_t y,
			const struct display_buffer_descriptor *desc, const void *buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(x);
	ARG_UNUSED(y);
	ARG_UNUSED(desc);
	ARG_UNUSED(buf);

	return -ENOTSUP;
}

int suniv_display_read(const struct device *dev, uint16_t x, uint16_t y,
		       const struct display_buffer_descriptor *desc, void *buf)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(x);
	ARG_UNUSED(y);
	ARG_UNUSED(desc);
	ARG_UNUSED(buf);

	return -ENOTSUP;
}

int suniv_display_clear(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -ENOTSUP;
}

void *suniv_display_get_framebuffer(const struct device *dev)
{
	ARG_UNUSED(dev);

	return NULL;
}

#endif /* CONFIG_DISPLAY_SUNIV_INTERNAL_FB */

#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
/*
 * Active-time accounting: sum the interval between consecutive submissions
 * while it stays below the frame-gap threshold.  Longer pauses are scene
 * setup or inter-scene gaps and are excluded from the effective time.
 */
#define SUNIV_SWAP_GAP_CYCLES (CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / 20U) /* 50 ms */

static inline void suniv_swap_stats_note_submit(struct suniv_display_data *data)
{
	uint32_t now = k_cycle_get_32();

	if (data->have_last_submit) {
		uint32_t delta = now - data->last_submit_cycle;

		if (delta < SUNIV_SWAP_GAP_CYCLES) {
			data->active_cycles += delta;
		} else {
			data->excluded_cycles += delta;
			data->gap_count++;
		}
	}
	data->last_submit_cycle = now;
	data->have_last_submit = true;

	if (data->submit_since_vsync) {
		data->overwritten_count++;
	}
	data->submit_since_vsync = true;
}
#endif

/*
 * Clean the pixels written into the presented framebuffer.  The whole-frame
 * case is contiguous; partial-width rows need one clean per row because of
 * the framebuffer pitch.
 */
static int suniv_display_clean_rect(const struct device *dev, uint8_t *fb,
				     const struct suniv_display_rect *dirty)
{
	const struct suniv_display_config *cfg = dev->config;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	struct suniv_display_data *data = dev->data;
	uint32_t t0 = k_cycle_get_32();
#endif
	size_t row_bytes;
	size_t offset;
	uint16_t x = 0U;
	uint16_t y = 0U;
	uint16_t w = cfg->width;
	uint16_t h = cfg->height;

	if (dirty != NULL) {
		x = dirty->x;
		y = dirty->y;
		w = dirty->w;
		h = dirty->h;
	}

	row_bytes = (size_t)w * cfg->bytes_per_pixel;
	offset = ((size_t)y * cfg->width + x) * cfg->bytes_per_pixel;

	if (!suniv_range_valid(fb, (size_t)cfg->width * cfg->height * cfg->bytes_per_pixel)) {
		return -EINVAL;
	}
	int ret = suniv_display_clean_rows(fb + offset, (size_t)cfg->width * cfg->bytes_per_pixel,
					   row_bytes, h);

#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	data->clean_cycles += k_cycle_get_32() - t0;
	data->clean_count++;
#endif
	return ret;
}

/*
 * Clean the requested region (or the whole frame) and hand the buffer to
 * the DEBE without waiting.  The producer applies the fence through
 * suniv_display_wait_presented() before reusing the buffer.
 */
static int suniv_display_present_common(const struct device *dev, const void *fb,
					const struct suniv_display_rect *dirty)
{
	const struct suniv_display_config *cfg;
	struct suniv_display_data *data;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	uint32_t submit_t0;
#endif
	int ret = 0;

	if (dev == NULL || fb == NULL) {
		return -EINVAL;
	}
	cfg = dev->config;
	data = dev->data;

	if (dirty != NULL &&
	    (dirty->w == 0U || dirty->h == 0U ||
	     (uint32_t)dirty->x + dirty->w > cfg->width ||
	     (uint32_t)dirty->y + dirty->h > cfg->height)) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->blanked) {
		ret = -EAGAIN;
		goto out;
	}
	if (data->debe_fault) {
		ret = -EIO;
		goto out;
	}

#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	if (data->pending_fb != NULL && data->vsync_count == data->pending_vsync) {
		data->lap_count++;
	}
#endif
	ret = suniv_display_fence_locked(dev);
	if (ret != 0) {
		goto out;
	}
	ret = suniv_display_clean_rect(dev, (uint8_t *)fb, dirty);
	if (ret != 0) {
		goto out;
	}

#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	submit_t0 = k_cycle_get_32();
#endif
	ret = suniv_display_commit_address(dev, fb, true);
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	data->submit_cycles += k_cycle_get_32() - submit_t0;
#endif
	if (ret != 0) {
		goto out;
	}
	data->submit_count++;
#if defined(CONFIG_DISPLAY_SUNIV_SWAP_STATS)
	suniv_swap_stats_note_submit(data);
#endif
	data->frame_count++;
	data->swap_count++;

out:
	k_mutex_unlock(&data->lock);
	return ret;
}

int suniv_display_present_fb(const struct device *dev, const void *fb,
			     const struct suniv_display_rect *dirty)
{
	return suniv_display_present_common(dev, fb, dirty);
}

const void *suniv_display_last_presented(const struct device *dev)
{
	if (dev == NULL) {
		return NULL;
	}

	struct suniv_display_data *data = dev->data;
	const void *fb;

	k_mutex_lock(&data->lock, K_FOREVER);
	fb = data->pending_fb != NULL ? data->pending_fb : data->last_presented;
	k_mutex_unlock(&data->lock);
	return fb;
}

int suniv_display_wait_presented(const struct device *dev)
{
	struct suniv_display_data *data;
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	uint32_t t0;
	bool blocked;
#endif
	int ret = 0;

	if (dev == NULL) {
		return -EINVAL;
	}
	data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (!data->started || data->blanked) {
		k_mutex_unlock(&data->lock);
		return -EAGAIN;
	}
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	t0 = k_cycle_get_32();
	blocked = data->pending_fb != NULL && data->vsync_count == data->pending_vsync;
#endif
	ret = suniv_display_fence_locked(dev);
#if defined(CONFIG_DISPLAY_SUNIV_TIMING_STATS)
	uint32_t elapsed = k_cycle_get_32() - t0;

	data->vsync_wait_cycles += elapsed;
	data->vsync_wait_count++;
	if (blocked) {
		data->vsync_wait_blocked_cycles += elapsed;
		data->vsync_wait_blocked_count++;
	}
#endif
	k_mutex_unlock(&data->lock);
	return ret;
}
