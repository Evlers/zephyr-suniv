# 视频驱动

简体中文 | [English](README.md)

[CSI](../../drivers/video/csi/) 从并行摄像头采集图像，[VE](../../drivers/video/ve/)
解码压缩码流。两者可独立启用。

## CSI

启用 `CONFIG_VIDEO`，在设备树中启用 [CSI 控制器](../../dts/bindings/video/allwinner,suniv-csi.yaml)
并连接传感器端点。两端须使用相同的 8 位 DVP 时序。若由 SoC 提供传感器时钟，
配置 `xclk` 和 `xclk-frequency`，确保 CSI 在传感器探测前完成初始化。

- 通过 `video_set_format()` 协商传感器支持的 RGB565 或 YUYV 模式。CSI 原样接收
  紧凑排列的像素字节，YUYV 宽度必须为偶数。
- 使用 `VIDEO_BUF_TYPE_OUTPUT`。按 `video_get_caps()` 返回的 `buf_align` 对齐
  地址并向上取整 `fmt.size`。入队后每次 `video_stream_start()` 采集一帧。
- `video_dequeue()` 返回缓冲后才能复用。取消、溢出或超时会返回空帧。
  切换格式前先停止采集，再取回所有缓冲。超时由 `CONFIG_VIDEO_SUNIV_CSI_TIMEOUT_MS` 控制。

## VE 解码接口

![视频驱动分层](video-layers.svg)

本驱动有两条调用路径，底层共用同一个 `suniv_ve` 原生引擎实现：

- **标准 Zephyr Video 路径（M2M）**：调用方通过 `video_*` 队列接口使用
  `ve_video` 设备，由 `suniv_ve_video` 适配层实现。驱动持有静态解码工作区，
  应用负责提供协商后的输入和输出缓冲（`video_buffer`）。流式解码和通用
  Video API 客户端使用这条路径，接口细节见下文。
- **原生 VE API 路径**：调用方直接包含 `suniv_ve.h`、`suniv_ve_h264.h`、
  `suniv_ve_mjpeg.h`，自行提供连续 DDR 工作区，并可使用
  `suniv_ve_h264_probe()`、`suniv_ve_reset()`、`suniv_ve_get_info()`、
  单帧 JPEG 解码和 MJPEG 帧扫描。驱动验证、诊断及需要上述底层控制的场景
  使用这条路径。

M2M 适配层不是另一套解码实现：它内部调用 `suniv_ve_jpeg_decode()` 和
`suniv_ve_h264_*`，与直接调用者共享 VE 硬件、缓存维护和复位逻辑。没有
启用 `CONFIG_VIDEO_SUNIV_M2M` 时，仅原生路径编译进镜像。

## 视频 DMA 缓存维护

单核 ARM926EJ-S 开启数据缓存时，`CONFIG_SUNIV_BULK_CACHE` 默认使
VE 和 DEFE 在线程中对至少 256 KiB 的连续大块传输执行全数据缓存写回。
接收 DMA 输出时先写回再失效，保留其他区域的脏数据。小块传输和中断上下文
仍按地址范围操作。若其他任务对缓存失效带来的延迟敏感，可将该选项设为 `n`。

按接口要求对齐目标缓冲区，传输完成前保持 DMA 独占。解码器借出的帧只读，
显示硬件确认切换到下一帧后再回收旧帧。大幅缩小时，可先把每帧写回为目标尺寸，
减少面板刷新时重复读取整幅源图的带宽。

## Zephyr Video M2M 解码

在应用 overlay 和配置文件中启用可选的 `ve_video` 设备。只解 JPEG 时去掉
`CONFIG_VIDEO_SUNIV_M2M_H264`，即可省去每个实例默认 13 MiB 的静态解码工作区。
可用 `CONFIG_VIDEO_SUNIV_M2M_ARENA_MIB` 调节容量，实际需求取决于 SPS、输入上限和保留的帧数。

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

板级已启用 VE 且满足时钟和复位依赖时，`CONFIG_VIDEO_SUNIV` 默认开启。
M2M 的 AVC 选项会选中 H.264 后端。应用通过 `<zephyr/drivers/video/suniv_ve_video.h>`
使用 MB32 格式和完成结果，无需包含原生解码头文件或提供解码工作区。

1. 通过 `DEVICE_DT_GET(DT_NODELABEL(ve_video))` 取得设备。在工作线程调用
   `video_get_caps()`、`video_set_format()`，先设 INPUT，再查询和设置 OUTPUT。
   输入宽高为可见尺寸，`size` 为单次压缩数据上限。切换输入会重置输出格式。
2. `VIDEO_PIX_FMT_JPEG` 每次送一张完整的基线 JPEG。MJPEG 需先分帧。
   `VIDEO_PIX_FMT_H264` 接受 Annex B，`VIDEO_PIX_FMT_H264_NO_SC` 接受四字节大端长度前缀。
   每次最多一幅图像、68 个切片。首个 IDR 之前或同一包内提供 SPS 和 PPS，每个最多 1024 字节。
   MP4 解封装和参数集提取由应用负责。更换参数集或 AVC 解码报错后需停流重启。
3. [输出格式和结果](../../include/zephyr/drivers/video/suniv_ve_video.h)采用 MB32 分块布局。
   JPEG 4:2:0 和 AVC 用 `SUNIV_VIDEO_PIX_FMT_MB32_NV12`，JPEG 4:2:2 和 4:4:4
   用 `SUNIV_VIDEO_PIX_FMT_MB32_NV16`。这两种格式由应用持有像素，JPEG 直接写入，
   AVC 拷贝输出。AVC 零拷贝选 `SUNIV_VIDEO_PIX_FMT_MB32_REF`，输出缓冲只存只读帧描述符。
   `CONFIG_VIDEO_SUNIV_M2M_SURFACES` 限制同时持有的帧数，双缓冲直显时设为 2。
4. 按协商后的 `size` 和 `buf_align` 用 `video_import_buffer()` 或
   `video_buffer_aligned_alloc()` 取得互不重叠的缓冲。用返回的原对象设置 `type`，
   输入还需设置 `bytesused` 和 `timestamp`。两端共享一个流，任一端调用
   `video_stream_start()` 即启动。用 `video_enqueue()` 提交空输出和压缩输入。
   解码在调用线程推进，缺输出时保留输入。`video_dequeue()` 的指针初始需指向
   带目标 `type` 的对象。分别回收两端，检查 `driver_data` 中的 `suniv_video_result.status`。
   B 帧按显示顺序返回，时间戳仍对应原输入。直显切换确认后再将上一帧的描述符重新入队。
   AVC 的 INPUT 完成结果中，`suniv_video_result.discarded` 给出本次 IDR 从重排队列
   丢弃的旧帧数，已完成的 OUTPUT 及借帧仍然有效。
5. 用 `video_enqueue()` 提交一个有效的 INPUT 缓冲，令 `bytesused = 0`。
   这是 Suniv 驱动在公共队列接口上的流结束约定。结束标记按顺序归还，本身不消耗
   输出缓冲。继续按需补充 OUTPUT 缓冲，取完尾帧，直到 `video_dequeue()` 返回
   `-ENODATA`。多余输出的状态为 `-ECANCELED`，再次提交输入返回 `-EPIPE`。
   已使用驱动层 `video_driver_flush(dev, false)` 的代码仍可沿用，遇到 `-EAGAIN`
   时归还可用的输出缓冲再重试。
6. AVC 出错后，取回失败及取消的缓冲。队列取空后返回 `-EPIPE`，需要停止再启动。
   单张 JPEG 解码失败只影响对应的一对输入输出。启用 `CONFIG_POLL=y` 后，
   每次启动可用 `video_set_signal()` 注册一个信号。信号可能合并，先复位信号，
   再取回两端已完成的缓冲并逐一检查结果。信号对象必须一直有效到停流结束。
7. 确认显示硬件已停止读取后调用 `video_stream_stop()`，取消待处理请求，
   使借出的帧引用失效，唤醒等待线程并解绑信号。借帧描述符的存储在停流前
   必须保持注册。取回两端剩余缓冲再释放或重新配置。流控制操作由同一线程串行执行。

### M2M 缓冲预算

使用实际 SPS、PPS、协商的压缩输入上限及保留的帧数调用 `suniv_ve_h264_probe()`。
返回的 `workspace_bytes` 包含解码器状态、切片输入、图像参数、行缓存、
分块 Y/UV 和运动矢量区，按裁剪前的编码尺寸计算。下表按最小宏块编码尺寸、
`max_dec_frame_buffering = 2`、256 KiB 输入上限和两帧只读引用估算 AVC。
JPEG 两列分别为应用持有两块同格式像素缓冲的合计容量。

| 可见尺寸 | JPEG NV12 (KiB) | JPEG NV16 (KiB) | AVC 工作区 (KiB) | AVC 最小池 (MiB) |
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

1920×1080 时，每增加一个 AVC 帧槽需 4080 KiB。若码流要求保留四帧 DPB，
加上两帧只读输出需 25045 KiB。默认 13 MiB 池在此尺寸下只够保留一帧 DPB
及两帧只读输出。AVC 拷贝输出时按 `output_buffers = 0` 探测，池外另计
应用持有的 NV12 帧。压缩数据输入缓冲、显示底图和回写目标也在池外。
应按实际最大压缩包显式配置 INPUT 的 `size`。

## H.264 解码范围

启用 `CONFIG_VIDEO_SUNIV_H264=y`。应用从裸流或容器中取出 SPS、PPS 和切片，
保留 NAL 头及防竞争字节，去掉起始码或长度前缀。调用 `suniv_ve_h264_probe()`
查询图像尺寸与工作区大小，再用 `suniv_ve_h264_init()` 初始化独占的连续 DDR。
大块静态工作区可使用 `__noinit`，驱动会初始化所需的内存。

从 IDR 开始，按码流顺序每次提交一幅图的全部 VCL 切片。每个会话只能选择一种
输出方式。`suniv_ve_h264_decode()` 立即返回当前解码的图像。
`suniv_ve_h264_decode_ordered()` 按显示顺序返回图像。若调用成功且
`frame.y == NULL`，继续提交下一幅图。流结束时反复传入 `NULL, 0`，
直到返回 `-ENODATA`。

输出图像只读，默认须在下一次解码前用完。按显示顺序取帧时，可在探测前将
`output_buffers` 设为 1 或 2。参考帧、重排队列和应用持有的输出共用应用
提供的 DDR。显示切换确认后，用 `suniv_ve_h264_release()` 逐帧归还旧输出。
解码器仍在引用的帧不会被覆盖。持帧数已满时返回 `-EAGAIN`，归还一帧后
重试同一输入。总槽位数不得超过 18。需要可写像素时，使用 DEFE 回写到
独立 RGB 缓冲。解码失败或丢帧后等待下一张 IDR，参数集变化时重新初始化。

支持 Baseline、Main 和 High 的部分逐行编码工具，包括 CAVLC、CABAC、
加权预测、POC 类型 0 至 2、B 帧、短期和长期参考帧、自适应参考帧标记。
暂不支持隔行扫描、切片组、参考帧编号跳跃和自定义量化矩阵。

**VE 0x1663 色度限制。** F1C100s 在 8×8 色度帧内平面预测遇到陡峭梯度时，
可能产生色度偏差，硬件不报错，后续参考该图像的帧也会受影响。自行制作片源时，
若任一预测系数的绝对值达到 1024，可排除该色度预测模式。部署前应对照软件解码器
验证素材。当前驱动无法自动识别或修复这种偏差。

可控逐行 4:2:0 片源也可以用普通 libx264 编成每个宏块行一个切片。
按缩放、旋转后的高度设置 `slices=ceil(高度/16)` 和 `sliced-threads=0`，
1920×1080 对应 68 个切片。上方邻居位于不同切片，色度帧内平面预测不可用。
代价是增加切片头和硬件提交次数，已有文件需要重新编码才能改变切片边界。
