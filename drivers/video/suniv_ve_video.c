/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Zephyr video queues for the Suniv memory-to-memory decoder.
 */

#define DT_DRV_COMPAT allwinner_suniv_ve_video

#include <errno.h>
#include <string.h>
#include <zephyr/drivers/video/suniv_ve.h>
#include "suniv_ve_video_priv.h"
#include "video_common.h"

#define NV12 SUNIV_VIDEO_PIX_FMT_MB32_NV12
#define NV16 SUNIV_VIDEO_PIX_FMT_MB32_NV16
#define REF  SUNIV_VIDEO_PIX_FMT_MB32_REF
#define JPEG VIDEO_PIX_FMT_JPEG
#define CAP(code, w, h, step)                                                                      \
	{.pixelformat = code,                                                                      \
	 .width_min = step,                                                                        \
	 .width_max = w,                                                                           \
	 .height_min = step,                                                                       \
	 .height_max = h,                                                                          \
	 .width_step = step,                                                                       \
	 .height_step = step}
#define JPEG_CAP(code) CAP(code, SUNIV_VE_JPEG_MAX_DIM, SUNIV_VE_JPEG_MAX_DIM, 1)
#define AVC_CAP(code)  CAP(code, 1920, 1088, 2)

static const struct video_format_cap compressed[] = {JPEG_CAP(JPEG),
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
						     AVC_CAP(VIDEO_PIX_FMT_H264),
						     AVC_CAP(VIDEO_PIX_FMT_H264_NO_SC),
#endif
						     {0}};
static const struct video_format_cap jpeg_pixels[] = {JPEG_CAP(NV12), JPEG_CAP(NV16), {0}};
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
static const struct video_format_cap avc_pixels[] = {AVC_CAP(NV12), AVC_CAP(REF), {0}};
#endif

static struct ve_queue *queue_for(struct ve_m2m *d, enum video_buf_type type)
{
	switch (type) {
	case VIDEO_BUF_TYPE_INPUT:
		return &d->in;
	case VIDEO_BUF_TYPE_OUTPUT:
		return &d->out;
	default:
		return NULL;
	}
}

static const struct video_format_cap *formats(struct ve_m2m *d, enum video_buf_type type)
{
	if (type == VIDEO_BUF_TYPE_INPUT) {
		return compressed;
	}
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	if (d->in.fmt.pixelformat != JPEG) {
		return avc_pixels;
	}
#endif
	return jpeg_pixels;
}

static int get_caps(const struct device *dev, struct video_caps *caps)
{
	struct ve_m2m *d = dev->data;
	if (!queue_for(d, caps->type)) {
		return -EINVAL;
	}
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	caps->format_caps = formats(d, caps->type);
	caps->min_vbuf_count = 1;
	caps->buf_align = caps->type == VIDEO_BUF_TYPE_INPUT ? 16
			  : d->out.fmt.pixelformat == REF    ? sizeof(void *)
							     : 1024;
	k_mutex_unlock(&d->lock);
	return 0;
}

static void set_layout(struct video_format *f)
{
	if (f->pixelformat == REF) {
		f->pitch = 0;
		f->size = sizeof(struct suniv_video_surface);
	} else {
		uint32_t uv_rows = f->pixelformat == NV12 ? DIV_ROUND_UP(f->height, 2) : f->height;
		f->pitch = ROUND_UP(f->width, 32);
		f->size = f->pitch * (ROUND_UP(f->height, 32) + ROUND_UP(uv_rows, 32));
	}
}

static bool busy(struct ve_m2m *d)
{
	return d->started || !sys_slist_is_empty(&d->in.pending) ||
	       !sys_slist_is_empty(&d->out.pending) || !sys_slist_is_empty(&d->in.done) ||
	       !sys_slist_is_empty(&d->out.done);
}

static int configure(struct ve_m2m *d, struct video_format *f)
{
	if (busy(d)) {
		return -EBUSY;
	}
	const struct video_format_cap *cap = formats(d, f->type);
	while (cap->pixelformat && cap->pixelformat != f->pixelformat) {
		cap++;
	}
	if (!cap->pixelformat || !f->width || !f->height || f->width > cap->width_max ||
	    f->height > cap->height_max || f->width % cap->width_step ||
	    f->height % cap->height_step) {
		return -EINVAL;
	}

	if (f->type == VIDEO_BUF_TYPE_INPUT) {
		if (f->size && (f->size < 2 || f->size > 0xffffffU)) {
			return -EINVAL;
		}
		f->pitch = 0;
		if (!f->size) {
			f->size = MAX(65536U, 2U * f->width * f->height);
		}
		d->in.fmt = *f;
		d->out.fmt = (struct video_format){.type = VIDEO_BUF_TYPE_OUTPUT,
						   .pixelformat = NV12,
						   .width = f->width,
						   .height = f->height};
		set_layout(&d->out.fmt);
	} else {
		if (f->width != d->in.fmt.width || f->height != d->in.fmt.height) {
			return -EINVAL;
		}
		set_layout(f);
		d->out.fmt = *f;
	}
	return 0;
}

static int set_format(const struct device *dev, struct video_format *f)
{
	struct ve_m2m *d = dev->data;
	if (!queue_for(d, f->type)) {
		return -EINVAL;
	}
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	int rc = configure(d, f);
	k_mutex_unlock(&d->lock);
	return rc;
}

static int get_format(const struct device *dev, struct video_format *f)
{
	struct ve_m2m *d = dev->data;
	struct ve_queue *q = queue_for(d, f->type);
	if (!q) {
		return -EINVAL;
	}
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	*f = q->fmt;
	k_mutex_unlock(&d->lock);
	return 0;
}

static struct ve_slot *first(struct ve_queue *q)
{
	sys_snode_t *node = sys_slist_peek_head(&q->pending);
	return node ? CONTAINER_OF(node, struct ve_slot, node) : NULL;
}

static void notify(struct ve_m2m *d, int rc)
{
#ifdef CONFIG_POLL
	if (d->signal) {
		int event = rc == -ECANCELED ? VIDEO_BUF_ABORTED
			    : rc             ? VIDEO_BUF_ERROR
					     : VIDEO_BUF_DONE;

		k_poll_signal_raise(d->signal, event);
	}
#else
	ARG_UNUSED(d);
	ARG_UNUSED(rc);
#endif
}

static void complete(struct ve_m2m *d, struct ve_queue *q, int rc)
{
	struct ve_slot *s = first(q);

	sys_slist_get(&q->pending);
	s->result.status = rc;
	s->buf->driver_data = &s->result;
	if (rc || s->type == VIDEO_BUF_TYPE_INPUT) {
		s->buf->bytesused = 0;
	}
	sys_slist_append(&q->done, &s->node);
	notify(d, rc);
}

static void cancel_pending(struct ve_m2m *d, struct ve_queue *q)
{
	while (first(q)) {
		complete(d, q, -ECANCELED);
	}
}

static bool failed(const struct ve_m2m *d)
{
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	return d->avc.failed;
#else
	ARG_UNUSED(d);
	return false;
#endif
}

static int decode_jpeg(struct ve_m2m *d, struct ve_slot *in, struct ve_slot *out)
{
	struct suniv_ve_jpeg_result r;
	const struct video_format *fmt = &d->out.fmt;
	int rc = suniv_ve_jpeg_decode(d->ve, in->buf->buffer, in->buf->bytesused, out->buf->buffer,
				      fmt->size, &r);
	if (rc) {
		return rc;
	}
	if (r.width != fmt->width || r.height != fmt->height ||
	    (r.output == SUNIV_VE_JPEG_OUT_NV12_TILED) != (fmt->pixelformat == NV12)) {
		return -EINVAL;
	}
	out->result.full_range = true;
	out->result.decode_index = d->jpeg_index++;
	out->buf->timestamp = in->buf->timestamp;
	out->buf->bytesused = r.luma_size + r.chroma_size;
	return 0;
}

static bool delayed(const struct ve_m2m *d)
{
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	return d->avc.delayed != 0;
#else
	ARG_UNUSED(d);
	return false;
#endif
}

/* The calling thread owns the codec. Never wait here for a free buffer:
 * a consumer may need to dequeue and display the previous picture first.
 */
static void pump(struct ve_m2m *d)
{
	if (!d->started || d->eof || failed(d)) {
		return;
	}
	for (;;) {
		struct ve_slot *in = first(&d->in);
		struct ve_slot *out = first(&d->out);
		int rc;

		/* A zero-byte INPUT is an ordered drain marker. Return it even
		 * when the last available picture is still on the display.
		 */
		if (in && !in->buf->bytesused) {
			complete(d, &d->in, 0);
			continue;
		}
		if (!out || (!in && !(d->draining && delayed(d)))) {
			break;
		}
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
		if (d->in.fmt.pixelformat != JPEG) {
			if (d->avc.held >= CONFIG_VIDEO_SUNIV_M2M_SURFACES) {
				break;
			}
			rc = ve_avc_process(d, in, out);
		} else
#endif
		{
			rc = decode_jpeg(d, in, out);
		}
		if (in) {
			complete(d, &d->in, rc);
		}
		if (rc || out->buf->bytesused) {
			complete(d, &d->out, rc);
		}
		if (failed(d)) {
			/* A broken AVC reference chain needs a restart. No further
			 * buffer submission should be needed to reclaim either queue.
			 */
			cancel_pending(d, &d->in);
			cancel_pending(d, &d->out);
			break;
		}
	}
	if (!failed(d) && d->draining && !first(&d->in) && !delayed(d)) {
		d->eof = true;
		cancel_pending(d, &d->out);
	}
	k_condvar_broadcast(&d->changed);
}

static int queue_buffer(struct ve_m2m *d, struct video_buffer *b)
{
	struct ve_queue *q = queue_for(d, b->type);
	if (!q || b->index >= ARRAY_SIZE(d->slots)) {
		return -EINVAL;
	}
	struct ve_slot *s = &d->slots[b->index];
	bool input = q == &d->in;
	uintptr_t addr = (uintptr_t)b->buffer;
	size_t align = input ? 16 : q->fmt.pixelformat == REF ? sizeof(void *) : 1024;
	if (s->owned) {
		return -EBUSY;
	}
	if (failed(d) || d->eof || (d->draining && input)) {
		return -EPIPE;
	}
	if (!addr || !b->size || !IS_ALIGNED(addr, align) || b->size > UINTPTR_MAX - addr) {
		return -EINVAL;
	}
	if (input) {
		if (b->bytesused > b->size || b->bytesused > q->fmt.size) {
			return -EINVAL;
		}
	} else if (b->size < q->fmt.size) {
		return -ENOSPC;
	}
	for (size_t i = 0; i < ARRAY_SIZE(d->slots); i++) {
		struct ve_slot *other = &d->slots[i];
		/* A dequeued descriptor still owns a read-only surface. */
		bool retained = false;
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
		retained = other->frame.y != NULL;
#endif
		if (other == s || (!other->owned && !retained)) {
			continue;
		}
		uintptr_t start = (uintptr_t)other->buf->buffer;
		if (addr < start + other->buf->size && start < addr + b->size) {
			return -EINVAL;
		}
	}
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	if (s->frame.y) {
		if (input || s->buf != b) {
			return -EINVAL;
		}
		int rc = suniv_ve_h264_release(d->avc.decoder, &s->frame);
		if (rc) {
			return rc;
		}
		d->avc.held--;
	}
#endif
	*s = (struct ve_slot){.buf = b, .type = b->type, .owned = true};
	b->driver_data = NULL;
	b->line_offset = 0;
	if (!input) {
		b->bytesused = 0;
		b->timestamp = 0;
	}
	if (input && !b->bytesused) {
		d->draining = true;
	}
	d->stopped = false;
	sys_slist_append(&q->pending, &s->node);
	pump(d);
	return 0;
}

static int enqueue(const struct device *dev, struct video_buffer *b)
{
	struct ve_m2m *d = dev->data;
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	int rc = queue_buffer(d, b);
	k_mutex_unlock(&d->lock);
	return rc;
}

static int dequeue(const struct device *dev, struct video_buffer **b, k_timeout_t timeout)
{
	struct ve_m2m *d = dev->data;
	struct ve_queue *q = *b ? queue_for(d, (*b)->type) : NULL;
	if (!q) {
		return -EINVAL;
	}
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_timepoint_t end = sys_timepoint_calc(timeout);
	if (k_mutex_lock(&d->lock, timeout)) {
		return -EAGAIN;
	}
	uint32_t generation = d->generation;
	int rc = 0;
	while (sys_slist_is_empty(&q->done)) {
		if (failed(d) || d->stopped) {
			rc = failed(d) ? -EPIPE : -ECANCELED;
			break;
		}
		if (d->eof || (q == &d->in && d->draining && !first(q))) {
			rc = -ENODATA;
			break;
		}
		if (sys_timepoint_expired(end) ||
		    k_condvar_wait(&d->changed, &d->lock, sys_timepoint_timeout(end))) {
			rc = -EAGAIN;
			break;
		}
		if (generation != d->generation) {
			rc = -ECANCELED;
			break;
		}
	}
	if (!rc) {
		struct ve_slot *s = CONTAINER_OF(sys_slist_get(&q->done), struct ve_slot, node);
		s->owned = false;
		*b = s->buf;
		(*b)->type = s->type;
	}
	k_mutex_unlock(&d->lock);
	return rc;
}

static void cancel(struct ve_m2m *d)
{
	/* Zephyr calls set_stream(false) followed by flush(true). */
	if (d->stopped) {
		return;
	}
	cancel_pending(d, &d->in);
	cancel_pending(d, &d->out);
#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
	for (size_t i = 0; i < ARRAY_SIZE(d->slots); i++) {
		struct ve_slot *s = &d->slots[i];
		if (s->frame.y && s->owned) {
			s->result.status = -ECANCELED;
			s->buf->bytesused = 0;
		}
		s->frame.y = NULL;
	}
	memset(&d->avc, 0, sizeof(d->avc));
#endif
	d->started = false;
	d->stopped = true;
#ifdef CONFIG_POLL
	notify(d, -ECANCELED);
	d->signal = NULL;
#endif
	d->draining = false;
	d->eof = false;
	d->jpeg_index = 0;
	d->generation++;
	k_condvar_broadcast(&d->changed);
}

static int set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	struct ve_m2m *d = dev->data;
	int rc = 0;
	if (!queue_for(d, type)) {
		return -EINVAL;
	}
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	if (!enable) {
		cancel(d);
	} else if (!d->started) {
		if (!sys_slist_is_empty(&d->in.done) || !sys_slist_is_empty(&d->out.done)) {
			rc = -EBUSY;
		} else {
			d->stopped = false;
			d->started = true;
			pump(d);
		}
	}
	k_mutex_unlock(&d->lock);
	return rc;
}

static int flush(const struct device *dev, bool abort_stream)
{
	struct ve_m2m *d = dev->data;
	int rc = 0;
	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	if (abort_stream) {
		cancel(d);
	} else if (!d->started || failed(d)) {
		rc = -EPIPE;
	} else {
		d->draining = true;
		pump(d);
		if (failed(d)) {
			rc = -EPIPE;
		} else if (!d->eof) {
			rc = -EAGAIN;
		}
	}
	k_mutex_unlock(&d->lock);
	return rc;
}

#ifdef CONFIG_POLL
static int set_signal(const struct device *dev, struct k_poll_signal *sig)
{
	struct ve_m2m *d = dev->data;
	int rc = 0;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	k_mutex_lock(&d->lock, K_FOREVER);
	if (sig && d->signal) {
		rc = -EALREADY;
	} else {
		d->signal = sig;
		if (sig) {
			d->stopped = false;
		}
	}
	k_mutex_unlock(&d->lock);
	return rc;
}
#endif

static int init(const struct device *dev)
{
	struct ve_m2m *d = dev->data;
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_INPUT, .pixelformat = JPEG, .width = 320, .height = 240};
	if (!device_is_ready(d->ve)) {
		return -ENODEV;
	}
	k_mutex_init(&d->lock);
	k_condvar_init(&d->changed);
	sys_slist_init(&d->in.pending);
	sys_slist_init(&d->in.done);
	sys_slist_init(&d->out.pending);
	sys_slist_init(&d->out.done);
	return configure(d, &fmt);
}

static DEVICE_API(video, api) = {
	.set_format = set_format,
	.get_format = get_format,
	.get_caps = get_caps,
	.set_stream = set_stream,
	.enqueue = enqueue,
	.dequeue = dequeue,
	.flush = flush,
#ifdef CONFIG_POLL
	.set_signal = set_signal,
#endif
};

#ifdef CONFIG_VIDEO_SUNIV_M2M_H264
#define DECLARE_ARENA(n)                                                                           \
	static uint8_t arena_##n[CONFIG_VIDEO_SUNIV_M2M_ARENA_MIB * 1024U * 1024U]                 \
		__aligned(1024) __noinit
#define ARENA(n) .arena = arena_##n,
#else
#define DECLARE_ARENA(n)
#define ARENA(n)
#endif

#define VE_DEFINE(n)                                                                               \
	DECLARE_ARENA(n);                                                                          \
	static struct ve_m2m data_##n = {.ve = DEVICE_DT_GET(DT_INST_PHANDLE(n, suniv_ve)),        \
					 ARENA(n)};                                                \
	DEVICE_DT_INST_DEFINE(n, init, NULL, &data_##n, NULL, POST_KERNEL,                         \
			      CONFIG_VIDEO_INIT_PRIORITY, &api);                                   \
	VIDEO_DEVICE_DEFINE(suniv_m2m_##n, DEVICE_DT_INST_GET(n), NULL);

DT_INST_FOREACH_STATUS_OKAY(VE_DEFINE)
