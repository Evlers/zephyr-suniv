/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Cache maintenance for Suniv video engine and display frame transfers.
 */

#ifndef SUNIV_VIDEO_CACHE_H_
#define SUNIV_VIDEO_CACHE_H_

#include <zephyr/cache.h>
#include <zephyr/kernel.h>

/**
 * @brief Select whole-cache maintenance for large video transfers.
 *
 * Walking a 256 KiB range requires 8192 operations on ARM926EJ-S.
 * Keep interrupt handlers and small transfers on the range path.
 *
 * @param bytes Size of the validated transfer in bytes.
 *
 * @retval true The calling thread may use the whole data cache.
 * @retval false Only the requested range may be maintained.
 */
static inline bool suniv_video_bulk_cache(size_t bytes)
{
	return IS_ENABLED(CONFIG_SUNIV_VIDEO_BULK_CACHE) && bytes >= KB(256) && !k_is_in_isr();
}

/**
 * @brief Publish CPU writes before a video DMA transfer.
 *
 * @param addr Start of the validated memory range.
 * @param bytes Length of the range in bytes.
 *
 * @retval 0 Maintenance completed or the data cache is disabled.
 * @return Negative error code from the cache implementation on failure.
 */
static inline int suniv_video_clean(const void *addr, size_t bytes)
{
	if (!IS_ENABLED(CONFIG_DCACHE)) {
		return 0;
	}
	if (suniv_video_bulk_cache(bytes)) {
		int rc = sys_cache_data_flush_all();
		if (rc != -ENOTSUP) {
			return rc;
		}
	}
	return sys_cache_data_flush_range((void *)addr, bytes);
}

/**
 * @brief Acquire a completed, exclusively device-written frame.
 *
 * The destination was cleaned before DMA and must not be written by
 * software until this call returns. Preserve dirty lines elsewhere in
 * the system. Never issue an invalidate-only operation on the whole cache.
 *
 * @param addr Cache-line-aligned DMA destination.
 * @param bytes Cache-line-aligned transfer span in bytes.
 *
 * @retval 0 Maintenance completed or the data cache is disabled.
 * @return Negative error code from the cache implementation on failure.
 */
static inline int suniv_video_acquire(void *addr, size_t bytes)
{
	if (!IS_ENABLED(CONFIG_DCACHE)) {
		return 0;
	}
	if (suniv_video_bulk_cache(bytes)) {
		int rc = sys_cache_data_flush_and_invd_all();
		if (rc != -ENOTSUP) {
			return rc;
		}
	}
	return sys_cache_data_invd_range(addr, bytes);
}

#endif /* SUNIV_VIDEO_CACHE_H_ */
