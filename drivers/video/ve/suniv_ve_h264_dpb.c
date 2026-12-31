/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * AVC reference marking, prediction lists and display order for frame pictures.
 */

#include <errno.h>
#include <string.h>

#include "suniv_ve_h264_priv.h"

uint8_t suniv_avc_free_slot(const struct avc_dpb *dpb)
{
	uint32_t in_use = dpb->queued | dpb->retained;
	uint8_t slot = 0;

	for (unsigned int i = 0; i < dpb->used; i++) {
		in_use |= 1U << dpb->order[i];
	}
	while (in_use & (1U << slot)) {
		slot++;
	}
	return slot;
}

/* References are kept newest short-term first, then ascending long-term index. */
static void remove_at(struct avc_dpb *d, unsigned int i)
{
	d->used--;
	memmove(d->order + i, d->order + i + 1, d->used - i);
}

static int remove_long(struct avc_dpb *d, uint8_t id)
{
	for (unsigned int i = 0; i < d->used; i++) {
		if (d->long_id[d->order[i]] == id) {
			remove_at(d, i);
			return 0;
		}
	}
	return -ENODATA;
}

static void insert(struct avc_dpb *d, uint8_t slot, uint8_t id)
{
	unsigned int i = 0;

	while (i < d->used && d->long_id[d->order[i]] < id) {
		i++;
	}
	memmove(d->order + i + 1, d->order + i, d->used - i);
	d->order[i] = slot;
	d->long_id[slot] = id;
	d->used++;
}

static int mark_short(struct avc_dpb *d, const struct avc_mmco *m)
{
	for (unsigned int i = 0; i < d->used; i++) {
		uint8_t slot = d->order[i];

		if (d->long_id[slot] || d->frame_num[slot] != m->target) {
			continue;
		}
		remove_at(d, i);
		if (m->op == 3) {
			(void)remove_long(d, m->index + 1);
			insert(d, slot, m->index + 1);
		}
		return 0;
	}
	return -ENODATA;
}

static int adaptive_mark(struct avc_dpb *d, const struct avc_marking *mark, uint8_t *id)
{
	for (unsigned int i = 0; i < mark->count; i++) {
		const struct avc_mmco *m = &mark->ops[i];
		int ret = 0;

		if ((m->op == 3 || m->op == 6) && m->index >= d->long_limit) {
			return -EBADMSG;
		}
		switch (m->op) {
		case 1:
		case 3:
			ret = mark_short(d, m);
			break;
		case 2:
			ret = remove_long(d, m->index + 1);
			break;
		case 4:
			d->long_limit = m->index;
			while (d->used && d->long_id[d->order[d->used - 1]] > d->long_limit) {
				d->used--;
			}
			break;
		case 5:
			d->used = 0;
			d->long_limit = 0;
			break;
		case 6:
			if (*id) {
				return -EBADMSG;
			}
			*id = m->index + 1;
			(void)remove_long(d, *id);
			break;
		default:
			return -EBADMSG;
		}
		if (ret) {
			return ret;
		}
	}
	return *id > d->long_limit ? -EBADMSG : 0;
}

static bool resets_order(const struct avc_slice *s)
{
	const struct avc_marking *m = &s->marking;

	return s->idr || (m->count && m->ops[m->count - 1].op == 5);
}

int suniv_avc_commit(struct suniv_ve_h264 *ctx, const struct avc_slice *s, uint8_t slot)
{
	struct avc_dpb d = ctx->dpb;
	uint8_t limit = ctx->params.info.max_refs;
	uint8_t id = 0;

	if (!s->reference) {
		return 0;
	}
	/* Work on a snapshot. A malformed command must never partially evict
	 * references before the rest of the commands have been validated.
	 */
	if (s->idr) {
		d.used = 0;
		id = s->marking.idr_long;
		d.long_limit = id;
	} else if (s->marking.adaptive) {
		int ret = adaptive_mark(&d, &s->marking, &id);

		if (ret) {
			return ret;
		}
	} else if (limit && d.used == limit) {
		unsigned int n = d.used;

		while (n && d.long_id[d.order[n - 1]]) {
			n--;
		}
		if (!n) {
			return -EBADMSG;
		}
		remove_at(&d, n - 1);
	}
	if (limit) {
		if (d.used >= limit) {
			return -EBADMSG;
		}
		insert(&d, slot, id);
		d.prev_frame = resets_order(s) ? 0 : s->frame_num;
		int32_t base = resets_order(s) && !s->idr ? s->poc : 0;

		d.prev_absolute = resets_order(s) ? 0 : s->absolute_frame;
		d.prev_poc = s->top - base;
		d.frame_num[slot] = d.prev_frame;
		d.poc[slot] = s->poc - base;
		d.top[slot] = s->top - base;
		d.bottom[slot] = s->bottom - base;
	}
	ctx->dpb = d;
	return 0;
}

void suniv_avc_lists(const struct avc_dpb *dpb, struct avc_slice *s)
{
	uint8_t sorted[AVC_MAX_REFS];
	unsigned int n = 0;
	unsigned int split = 0;

	memset(s->list, UINT8_MAX, sizeof(s->list));
	memset(s->list1, UINT8_MAX, sizeof(s->list1));
	if (s->type != 1) {
		memcpy(s->list, dpb->order, dpb->used);
		return;
	}
	while (n < dpb->used && !dpb->long_id[dpb->order[n]]) {
		uint8_t slot = dpb->order[n];
		unsigned int j = n;

		while (j && dpb->poc[sorted[j - 1]] > dpb->poc[slot]) {
			sorted[j] = sorted[j - 1];
			j--;
		}
		sorted[j] = slot;
		n++;
	}
	while (split < n && dpb->poc[sorted[split]] < s->poc) {
		split++;
	}
	/* L0 starts with earlier pictures, L1 with later pictures. Both
	 * partitions begin with the nearest picture in presentation order.
	 */
	for (unsigned int i = 0; i < split; i++) {
		s->list[i] = sorted[split - 1 - i];
		s->list1[n - split + i] = s->list[i];
	}
	memcpy(s->list + split, sorted + split, n - split);
	memcpy(s->list1, sorted + split, n - split);
	memcpy(s->list + n, dpb->order + n, dpb->used - n);
	memcpy(s->list1 + n, dpb->order + n, dpb->used - n);
	if (dpb->used > 1 && !memcmp(s->list, s->list1, dpb->used)) {
		s->list1[0] = s->list[1];
		s->list1[1] = s->list[0];
	}
}

int suniv_avc_output(struct suniv_ve_h264 *ctx, const struct avc_slice *s, uint8_t slot,
		     struct suniv_ve_h264_frame *frame)
{
	struct avc_output *q = &ctx->output;
	struct avc_dpb *d = &ctx->dpb;
	uint8_t discarded = 0;

	if (s) {
		if (resets_order(s)) {
			if (s->marking.discard_prior) {
				discarded = q->count;
				q->count = 0;
				d->queued = 0;
			}
			q->boundary = q->count;
			q->emitted = false;
		}
		if (q->count > AVC_MAX_REFS || (q->emitted && frame->poc <= q->last_poc)) {
			return -EBADMSG;
		}
		/* Do not sort a new IDR sequence ahead of the preceding tail. */
		unsigned int i = q->count;

		while (i > q->boundary && ctx->frames[q->order[i - 1]].poc > frame->poc) {
			q->order[i] = q->order[i - 1];
			i--;
		}
		if (i > q->boundary && ctx->frames[q->order[i - 1]].poc == frame->poc) {
			return -EBADMSG;
		}
		/* Discards describe this submission, never the queued picture. */
		frame->discarded = 0;
		ctx->frames[slot] = *frame;
		q->order[i] = slot;
		q->count++;
		d->queued |= 1U << slot;
		if (q->count <= ctx->params.info.reorder_depth) {
			*frame = (struct suniv_ve_h264_frame){.discarded = discarded};
			return 0;
		}
	}
	if (!q->count) {
		return -ENODATA;
	}
	slot = q->order[0];
	*frame = ctx->frames[slot];
	frame->discarded = discarded;
	d->queued &= ~(1U << slot);
	if (ctx->params.output_buffers) {
		d->retained |= 1U << slot;
		ctx->held_count++;
	}
	memmove(q->order, q->order + 1, --q->count);
	if (q->boundary) {
		q->boundary--;
	} else {
		q->emitted = true;
		q->last_poc = frame->poc;
	}
	return 0;
}

int suniv_ve_h264_release(struct suniv_ve_h264 *session,
			  const struct suniv_ve_h264_frame *frame)
{
	if (!session || !frame || !frame->y) {
		return -EINVAL;
	}
	for (unsigned int i = 0; i < session->params.slot_count; i++) {
		const struct suniv_ve_h264_frame *held = &session->frames[i];

		if ((session->dpb.retained & (1U << i)) && held->y == frame->y &&
		    held->uv == frame->uv && held->decode_index == frame->decode_index) {
			session->dpb.retained &= ~(1U << i);
			session->held_count--;
			return 0;
		}
	}
	return -EINVAL;
}
