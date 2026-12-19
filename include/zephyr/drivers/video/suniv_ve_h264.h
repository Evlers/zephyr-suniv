/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Suniv VE progressive H.264 picture decoder.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H264_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H264_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct device;
struct suniv_ve_h264;

#define SUNIV_VE_H264_ALIGNMENT 1024U

/** Maximum coded height in macroblocks. One slice per row avoids vertical
 * chroma intra prediction across macroblock rows on VE 0x1663.
 */
#define SUNIV_VE_H264_MAX_MB_ROWS 68U

/** One complete NAL unit including its header, without start code or length prefix. */
struct suniv_ve_h264_nal {
	const uint8_t *data;
	size_t size;
};

struct suniv_ve_h264_config {
	struct suniv_ve_h264_nal sps;
	struct suniv_ve_h264_nal pps;
	size_t max_slice_bytes; /**< 2..16777215 bytes including the NAL header. */
	/** Ordered output capacity. Zero borrows until the next decode.
	 * Values 1 and 2 require explicit release of each nonempty output.
	 */
	uint8_t output_buffers;
};

struct suniv_ve_h264_info {
	size_t workspace_bytes;
	uint16_t width;  /**< Visible width after right cropping. */
	uint16_t height; /**< Visible height after bottom cropping. */
	uint16_t stride; /**< Bytes per row before MB32 tiling. */
	uint8_t max_refs;
	uint8_t full_range;
	uint8_t reorder_depth; /**< Delayed pictures allowed before output. */
};

/**
 * Read-only MB32 tiled NV12. Consume before the next decode unless the
 * application has requested explicit ownership of ordered output.
 */
struct suniv_ve_h264_frame {
	const uint8_t *y;
	const uint8_t *uv;
	uint32_t decode_us;
	/** Zero-based input picture index, retained through reordering. */
	uint32_t decode_index;
	uint16_t frame_num;
	uint8_t idr;
	uint8_t slice_type; /**< First slice type, 0 for P, 1 for B, 2 for I. */
	int32_t poc; /**< Picture order count within this coded sequence. */
	uint8_t discarded; /**< Pending pictures discarded by this submission. */
};

/**
 * @brief Inspect a progressive 8-bit 4:2:0 AVC parameter set pair.
 *
 * Accepts progressive I/P/B streams in the Baseline, Main and High subset,
 * POC types 0, 1 and 2, CABAC or CAVLC, and weighted prediction.
 * Maximum coded size is 1920 x 1088, with right and bottom cropping.
 * Custom scaling lists, slice groups and fields are
 * unsupported. Slice-level restrictions are checked at decode time.
 *
 * @param config Raw SPS, PPS and maximum input NAL size.
 * @param[out] info Image geometry and exact arena requirement on success.
 *
 * @retval 0 Supported configuration.
 * @retval -EINVAL Invalid arguments or allocation limits.
 * @retval -EBADMSG Invalid or truncated parameter set.
 * @retval -ENOTSUP Unsupported syntax or geometry.
 */
int suniv_ve_h264_probe(const struct suniv_ve_h264_config *config,
			struct suniv_ve_h264_info *info);

/**
 * @brief Initialize a decoder in caller-owned contiguous DMA-accessible DDR.
 *
 * Use thread context. The workspace must not overlap input or output arguments.
 * Keep it exclusively owned until all calls and consumers have finished. No
 * heap or persistent hardware resources are acquired. Reinitialize for a new
 * parameter set pair. The configuration is consumed synchronously.
 *
 * @param dev Ready suniv VE device.
 * @param config Stream parameters as for suniv_ve_h264_probe().
 * @param workspace DDR arena aligned to SUNIV_VE_H264_ALIGNMENT. Large
 *                  statically allocated pools may use __noinit, as the
 *                  driver initializes all required bytes.
 * @param bytes Available arena bytes.
 * @param[out] session Handle residing inside the arena on success.
 *
 * @retval 0 Session ready for an IDR picture.
 * @retval -EINVAL Invalid arguments, alignment or DDR address range.
 * @retval -ENOSPC Arena too small.
 * @retval -ENODEV VE unavailable.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -EIO Cache maintenance failed.
 * @return Parameter set errors from suniv_ve_h264_probe().
 */
int suniv_ve_h264_init(const struct device *dev, const struct suniv_ve_h264_config *config,
		       void *workspace, size_t bytes, struct suniv_ve_h264 **session);

/**
 * @brief Decode one complete I, P or B picture in decoding order.
 *
 * Provide ordered VCL NAL units only. Input and output arguments must remain
 * stable outside the arena throughout the call. Serialize producers and
 * consumers of the same session. Different sessions and JPEG share the VE
 * mutex. After a lost picture or decode failure resume with an IDR.
 *
 * A returned picture must not be modified, even after display. Its bytes
 * may still be used by the VE as a reference. Copy to separate storage if
 * a consumer needs to retain it across calls.
 *
 * @warning VE 0x1663 can produce incorrect chroma on steep intra plane
 * gradients without reporting an error. See the H.264 scope in the README.
 *
 * This function returns pictures immediately in decoding order. Do not mix
 * with suniv_ve_h264_decode_ordered() on the same session.
 *
 * @param session Initialized decoder.
 * @param slices Array of raw slices, without emulation prevention removal.
 * @param count Number of slices in this picture.
 * @param[out] frame Borrowed output on success.
 *
 * @retval 0 Decoded picture available.
 * @retval -EINVAL Invalid arguments or overlapping buffers.
 * @retval -EOVERFLOW Picture order count exceeds the supported range.
 * @retval -EMSGSIZE Input exceeds the configured capacity.
 * @retval -EBADMSG Invalid bitstream or incomplete picture.
 * @retval -ENOTSUP Unsupported coding tool or slice type.
 * @retval -ENODATA Missing reference picture or IDR required.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval -ETIMEDOUT Hardware deadline expired.
 * @retval -EIO Hardware error or cache maintenance failure.
 * @retval -ENODEV Engine faulted. Recover with suniv_ve_reset().
 */
int suniv_ve_h264_decode(struct suniv_ve_h264 *session,
			 const struct suniv_ve_h264_nal *slices, size_t count,
			 struct suniv_ve_h264_frame *frame);

/**
 * @brief Decode in bitstream order and return pictures in presentation order.
 *
 * Submit one complete picture per call. A successful call consumes the input
 * even if frame->y is NULL during initial buffering. At end of stream call
 * repeatedly with NULL and zero until -ENODATA. Start a new stream at an IDR.
 * Use frame->decode_index to look up the input picture's timestamp when
 * frame->y is non-NULL. Each successful submission consumes one index,
 * including delayed pictures. Draining and failed submissions consume none.
 * The counter starts at zero on initialization and wraps modulo 2^32.
 * An IDR does not restart the counter. On every successful submission,
 * check frame->discarded even if frame->y is NULL. A nonzero value means
 * the IDR discarded all previously queued pictures. Retire their pending
 * timestamps before registering this input. Already returned pictures
 * remain valid. Drain calls never report a discard.
 *
 * With output_buffers set, each nonempty output occupies one application
 * buffer until suniv_ve_h264_release(). Empty output, errors, IDRs and
 * draining never reclaim a held buffer. The application supplies the pool
 * inside the workspace. A displayed frame can still be a VE reference.
 * Quiesce all consumers before reinitializing or reusing the workspace.
 *
 * Do not mix with immediate output on the same session. Thread context,
 * ownership, buffer lifetime and recovery follow suniv_ve_h264_decode().
 *
 * @param session Initialized decoder.
 * @param slices Ordered VCL NAL units, or NULL to drain delayed pictures.
 * @param count Number of slices, or zero when draining.
 * @param[out] frame Ordered output or an empty frame while buffering.
 *
 * @retval 0 Input consumed or a delayed picture returned.
 * @retval -EAGAIN All output buffers held. Release one and retry the same input.
 * @retval -ENODATA Queue drained or required reference missing.
 * @retval -EINVAL Invalid arguments or mixed output modes.
 * @return Other decode errors from suniv_ve_h264_decode().
 */
int suniv_ve_h264_decode_ordered(struct suniv_ve_h264 *session,
				 const struct suniv_ve_h264_nal *slices, size_t count,
				 struct suniv_ve_h264_frame *frame);

/**
 * @brief Return an ordered output after all its consumers have finished.
 *
 * Serialize with all calls on the session. Pass the original descriptor
 * from this session exactly once. Reinitialization invalidates descriptors.
 * Releasing the application reference does not remove a VE reference.
 *
 * @param session Decoder configured with nonzero output_buffers.
 * @param frame Nonempty output from suniv_ve_h264_decode_ordered().
 *
 * @retval 0 Application ownership returned.
 * @retval -EINVAL Invalid descriptor or frame not currently held.
 */
int suniv_ve_h264_release(struct suniv_ve_h264 *session,
			  const struct suniv_ve_h264_frame *frame);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_H264_H_ */
