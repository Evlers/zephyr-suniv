/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared suniv MUSB host and device FIFO access.
 */

#ifndef MUSB_SUNIV_FIFO_H_
#define MUSB_SUNIV_FIFO_H_

#include <string.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>

#define MUSB_FIFO(ep) (4U * (ep))

/* On ARM926 the peripheral window is non-cacheable and non-bufferable.
 * Stream volatile words to the same port, fencing the packet at its
 * boundaries. Never widen a tail access or assume net_buf alignment.
 */
static inline void musb_write_packet(mem_addr_t base, uint8_t ep, const uint8_t *buf,
				     size_t len)
{
	volatile uint32_t *fifo = (volatile uint32_t *)(base + MUSB_FIFO(ep));

	barrier_dmem_fence_full();
	if (IS_ALIGNED(buf, sizeof(uint32_t))) {
		while (len >= sizeof(uint32_t)) {
			uint32_t word;

			memcpy(&word, __builtin_assume_aligned(buf, 4), sizeof(word));
			*fifo = sys_cpu_to_le32(word);
			buf += sizeof(word);
			len -= sizeof(word);
		}
	} else {
		while (len >= sizeof(uint32_t)) {
			*fifo = sys_get_le32(buf);
			buf += sizeof(uint32_t);
			len -= sizeof(uint32_t);
		}
	}
	while (len-- != 0U) {
		*(volatile uint8_t *)fifo = *buf++;
	}
	barrier_dmem_fence_full();
}

static inline void musb_read_packet(mem_addr_t base, uint8_t ep, uint8_t *buf, size_t len)
{
	volatile uint32_t *fifo = (volatile uint32_t *)(base + MUSB_FIFO(ep));

	barrier_dmem_fence_full();
	if (IS_ALIGNED(buf, sizeof(uint32_t))) {
		/* Read one cache line from the fixed FIFO port before
		 * writing RAM. Keep the port reads ordered and 32 bits wide.
		 */
		while (len >= 32U) {
			uint32_t words[8];

			words[0] = sys_le32_to_cpu(*fifo);
			words[1] = sys_le32_to_cpu(*fifo);
			words[2] = sys_le32_to_cpu(*fifo);
			words[3] = sys_le32_to_cpu(*fifo);
			words[4] = sys_le32_to_cpu(*fifo);
			words[5] = sys_le32_to_cpu(*fifo);
			words[6] = sys_le32_to_cpu(*fifo);
			words[7] = sys_le32_to_cpu(*fifo);
			memcpy(__builtin_assume_aligned(buf, 4), words, sizeof(words));
			buf += sizeof(words);
			len -= sizeof(words);
		}
		while (len >= sizeof(uint32_t)) {
			uint32_t word = sys_le32_to_cpu(*fifo);

			memcpy(__builtin_assume_aligned(buf, 4), &word, sizeof(word));
			buf += sizeof(word);
			len -= sizeof(word);
		}
	} else {
		while (len >= sizeof(uint32_t)) {
			sys_put_le32(*fifo, buf);
			buf += sizeof(uint32_t);
			len -= sizeof(uint32_t);
		}
	}
	while (len-- != 0U) {
		*buf++ = *(volatile uint8_t *)fifo;
	}
	barrier_dmem_fence_full();
}

#endif /* MUSB_SUNIV_FIFO_H_ */
