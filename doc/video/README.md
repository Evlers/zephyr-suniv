# Video drivers

[简体中文](README.zh-CN.md) | English

[CSI](../../drivers/video/csi/) captures frames from a parallel camera.
[VE](../../drivers/video/ve/) decodes compressed video. Each driver can be enabled independently.

## CSI

Enable `CONFIG_VIDEO` and the [CSI controller](../../dts/bindings/video/allwinner,suniv-csi.yaml).
Connect the sensor endpoints in devicetree with matching 8-bit DVP timing.
If the SoC supplies the sensor clock, configure `xclk` and `xclk-frequency`
and initialize CSI before the sensor probes.

- Use `video_set_format()` to negotiate RGB565 or YUYV with the sensor.
  CSI preserves the packed byte order. YUYV requires an even width.
- Use `VIDEO_BUF_TYPE_OUTPUT`. Align each buffer and round up `fmt.size`
  to `buf_align` from `video_get_caps()`. After enqueueing a buffer,
  each `video_stream_start()` captures one frame.
- Reuse buffers only after `video_dequeue()` returns them. Cancellation,
  overflow and timeout return empty frames. Stop and dequeue all buffers
  before changing format. Set the timeout with `CONFIG_VIDEO_SUNIV_CSI_TIMEOUT_MS`.

## VE decoding interfaces

![Video driver layers](video-layers.svg)

The video driver exposes two call paths over one shared `suniv_ve` native
engine implementation:

- **Standard Zephyr Video path (M2M)**: callers use the `video_*` queue API on
  the `ve_video` device, implemented by the `suniv_ve_video` adapter. The
  driver owns the static decode workspace; applications supply the negotiated
  input and output buffers (`video_buffer`). Use this path for streaming decode
  and generic Video API clients; see the section below for the protocol.
- **Native VE API path**: callers include `suniv_ve.h`, `suniv_ve_h264.h` and
  `suniv_ve_mjpeg.h` directly, provide their own contiguous DDR workspace, and
  can use `suniv_ve_h264_probe()`, `suniv_ve_reset()`, `suniv_ve_get_info()`,
  single-frame JPEG decode and MJPEG frame scanning. Use this path for driver
  validation, diagnostics and other cases that need these low-level controls.

The M2M adapter is not a second decoder implementation: it calls
`suniv_ve_jpeg_decode()` and `suniv_ve_h264_*` internally and shares the VE
hardware, cache maintenance and reset logic with direct callers. When
`CONFIG_VIDEO_SUNIV_M2M` is disabled, only the native path is built.

## Video DMA cache maintenance

On single-core ARM926EJ-S with data caching enabled, `CONFIG_SUNIV_BULK_CACHE`
uses whole-cache cleaning for contiguous VE and DEFE transfers of at least
256 KiB in thread context. After DMA writes, acquisition cleans and invalidates
the cache so that unrelated dirty data is preserved. Smaller transfers and ISR
calls use range operations. Set the option to `n` for range-only maintenance
when eviction of unrelated cache lines affects latency.

Keep DMA targets aligned and exclusively owned until completion. Do not write to
leased decoder surfaces or reuse a display buffer before its replacement is
acknowledged. During strong downscaling, writing each picture back at the
target size can reduce repeated reads of the full source at panel refresh rate.

## Zephyr Video M2M decoding

Enable the optional `ve_video` device in the application overlay and configuration.
Omit `CONFIG_VIDEO_SUNIV_M2M_H264` for JPEG-only builds to save the static AVC
workspace (13 MiB per device by default). Size `CONFIG_VIDEO_SUNIV_M2M_ARENA_MIB`
for the SPS, compressed input limit and retained pictures.

```dts
&ve { status = "okay"; };

/ {
    ve_video: video-codec {
        compatible = "allwinner,suniv-ve-video";
        suniv,ve = <&ve>;
    };
};
```

```conf
CONFIG_VIDEO=y
CONFIG_VIDEO_SUNIV_M2M=y
CONFIG_VIDEO_SUNIV_M2M_H264=y
CONFIG_VIDEO_BUFFER_POOL_NUM_MAX=6
```

On a board with VE enabled, `CONFIG_VIDEO_SUNIV` defaults to `y`.
The M2M AVC option selects the H.264 backend. Queue clients include
`<zephyr/drivers/video/suniv_ve_video.h>` for MB32 formats and completion
metadata. They do not need the native decoder headers or a session arena.

1. Obtain the device with `DEVICE_DT_GET(DT_NODELABEL(ve_video))`. In a worker
   thread, use `video_get_caps()` and `video_set_format()` for INPUT first,
   then query and configure OUTPUT. Specify visible dimensions and the maximum
   compressed packet `size`. Changing INPUT resets the OUTPUT format.
2. Submit one baseline JPEG per `VIDEO_PIX_FMT_JPEG` buffer. Split MJPEG first.
   Use `VIDEO_PIX_FMT_H264` for Annex B or `VIDEO_PIX_FMT_H264_NO_SC` for
   four-byte big-endian lengths. Submit at most one picture and 68 slices per
   buffer. Send SPS and PPS (up to 1024 bytes each) before or with the first
   IDR. Applications demux MP4 and extract parameter sets. Stop and restart
   after a parameter change or AVC decode error.
3. [Output formats and results](../../include/zephyr/drivers/video/suniv_ve_video.h)
   describe MB32 tiles. Select `SUNIV_VIDEO_PIX_FMT_MB32_NV12` for JPEG 4:2:0
   and AVC or `SUNIV_VIDEO_PIX_FMT_MB32_NV16` for JPEG 4:2:2 and 4:4:4.
   JPEG writes directly to these caller-owned buffers. AVC copies pixels into
   them. For zero-copy AVC, select `SUNIV_VIDEO_PIX_FMT_MB32_REF` to receive a
   descriptor for a read-only surface. `CONFIG_VIDEO_SUNIV_M2M_SURFACES` caps
   retained pictures. Use two for double-buffered scanout.
4. Use `video_import_buffer()` or `video_buffer_aligned_alloc()` with distinct
   storage, negotiated `size` and `buf_align`. Set `type` on the original pool
   object, plus `bytesused` and `timestamp` for input. Calling `video_stream_start()`
   on either endpoint starts both queues. Submit empty outputs and compressed
   inputs via `video_enqueue()`. Decoding runs in the calling thread and leaves
   input queued when output is unavailable. Pass a pointer initially referring
   to an object with the desired `type` to `video_dequeue()`. Collect both queues
   and check `suniv_video_result.status` in `driver_data`. Reordered pictures
   retain the corresponding input timestamp. Requeue a display descriptor only
   after scanout has switched to the next picture. An AVC INPUT completion
   reports the number of pictures removed from the reorder queue in
   `suniv_video_result.discarded`. This does not revoke completed outputs.
5. To drain via the public Zephyr queue API, submit a valid INPUT buffer
   with `bytesused = 0`. This Suniv convention marks the end of the stream.
   Reclaim the marker in order. Continue to provide OUTPUT buffers as needed
   and dequeue pictures until `-ENODATA`. The marker itself needs no output
   buffer. Unused outputs return with status `-ECANCELED`. A further input
   is rejected with `-EPIPE`. Existing driver-level users can still call
   `video_driver_flush(dev, false)` and retry after recycling outputs on `-EAGAIN`.
6. On an AVC error, collect the failing buffers and the remaining canceled
   requests. Empty queues report `-EPIPE` until stop. A malformed JPEG affects
   only its own pair. With `CONFIG_POLL=y`, use `video_set_signal()` once per
   stream. Notifications can coalesce. Reset the signal before draining both
   queues and check individual results. Keep the signal alive until stop.
7. Fence scanout before `video_stream_stop()`. Stop cancels queued requests,
   invalidates borrowed frames, wakes waiting callers and detaches the signal.
   Keep the storage of all borrowed descriptors registered until stop. Dequeue
   both queues before releasing buffers or reconfiguring. Serialize control
   operations in one thread.

### M2M buffer sizing

Use `suniv_ve_h264_probe()` with the stream's SPS and PPS, the negotiated
input limit and the number of retained output surfaces. Its `workspace_bytes`
includes decoder state, the slice buffer, picture and line stores, tiled Y/UV
and motion vectors. The driver uses the coded dimensions before cropping.
With two borrowed surfaces and a 256 KiB input limit, the AVC arena needs
the following capacities for a stream declaring `max_dec_frame_buffering = 2`.
JPEG columns give the combined size of two caller-owned outputs.

| Visible size | JPEG NV12 (KiB) | JPEG NV16 (KiB) | AVC workspace (KiB) | Minimum AVC arena (MiB) |
| --- | ---: | ---: | ---: | ---: |
| 160×120 | 60 | 80 | 599 | 1 |
| 320×240 | 240 | 320 | 1079 | 2 |
| 480×270 | 420 | 540 | 1543 | 2 |
| 480×272 | 420 | 540 | 1543 | 2 |
| 480×320 | 450 | 600 | 1651 | 2 |
| 480×800 | 1140 | 1500 | 3521 | 4 |
| 640×360 | 720 | 960 | 2359 | 3 |
| 640×480 | 920 | 1200 | 2897 | 3 |
| 720×480 | 1058 | 1380 | 3253 | 4 |
| 720×576 | 1242 | 1656 | 3769 | 4 |
| 800×480 | 1150 | 1500 | 3509 | 4 |
| 854×480 | 1242 | 1620 | 3765 | 4 |
| 960×540 | 1560 | 2040 | 4617 | 5 |
| 1024×600 | 1856 | 2432 | 5409 | 6 |
| 1280×720 | 2800 | 3680 | 7903 | 8 |
| 1280×800 | 3040 | 4000 | 8593 | 9 |
| 1920×1080 | 6120 | 8160 | 16885 | 17 |

At 1920×1080 each additional AVC slot costs 4080 KiB. A stream requiring
four DPB pictures takes 25045 KiB with two borrowed outputs. The default 13 MiB
arena fits a single DPB picture (with two borrowed output surfaces) at this size. For copied AVC output, use
`output_buffers = 0` when probing, then budget caller-owned NV12 frames
separately. Compressed input buffers and any display or write-back buffers
are outside this arena. Explicitly set the compressed INPUT `size` to match
the largest packet you will submit.

## H.264 decoding scope

Enable `CONFIG_VIDEO_SUNIV_H264=y`. Supply complete SPS, PPS and slice NAL
units, including their header and emulation prevention bytes. Strip the
start code or container length prefix. Query dimensions and allocation size
with `suniv_ve_h264_probe()` and initialize dedicated contiguous DDR with
`suniv_ve_h264_init()`. Large static arenas can use `__noinit` because the
driver initializes the required memory.

Start at an IDR and submit all VCL slices of each picture in bitstream order.
Choose one output mode per session. `suniv_ve_h264_decode()` returns the
current picture immediately. `suniv_ve_h264_decode_ordered()` returns pictures
in presentation order. If it succeeds with `frame.y == NULL`, submit the next
picture. At end of stream, pass `NULL, 0` repeatedly until `-ENODATA`.

Pictures are read-only. By default consume them before the next decode.
For ordered output set `output_buffers` to 1 or 2 before probing. The
decoder uses application-provided DDR for the reference pictures, reorder
queue and output buffers. A buffer can have both a decoder reference and an
application owner. Return each nonempty output with `suniv_ve_h264_release()`
only after the display has acknowledged its replacement. A full pool returns
`-EAGAIN` without consuming input. Release a picture and retry. The combined
slot count must fit the 18 hardware entries. Use DEFE write-back to separate
RGB buffers when the application needs writable pixels. Resume at an IDR
after an error or a lost picture. Reinitialize when the parameter sets change.

The progressive Baseline, Main and High subset includes CAVLC, CABAC,
weighted prediction, POC types 0 through 2, B pictures, short-term and
long-term references and adaptive marking. Interlacing, slice groups,
frame number gaps and custom scaling lists are unsupported.

**VE 0x1663 chroma limitation.** On F1C100s, steep gradients in 8×8 intra
chroma plane prediction can yield incorrect chroma without a hardware
error. The difference can propagate to dependent pictures. For controlled
content, exclude this prediction mode when either computed coefficient
has magnitude 1024 or greater. Validate assets against a software decoder
before deployment. The decoder does not detect or repair this condition.

For controlled progressive 4:2:0 streams, an alternative with stock libx264 is
one slice per macroblock row. Set `slices=ceil(height/16)` and `sliced-threads=0`
after scaling and rotation. For 1920×1080 use 68 slices. The top neighbor
belongs to another slice, so chroma intra plane prediction is unavailable.
This costs additional slice headers and hardware submissions. Existing streams
need re-encoding to change their slice boundaries.
