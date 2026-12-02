/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv DMA driver (NDMA + DDMA).
 *
 * The suniv DMA controller has four normal channels at 0x100 + n * 0x20
 * and four dedicated channels at 0x300 + n * 0x20. Channels 0-3 are NDMA and
 * channels 4-7 are DDMA. Both use the same register layout for CFG/SRC/DST/
 * COUNT, but DDMA has INCR8 and memory-set bits in place of NDMA's wait-state
 * field. The register layout follows the suniv (F1C200s) User Manual 3.6.7; Linux
 * sun4i-dma.c uses the older A10 layout, so it is only a behavioral reference.
 * DRQ values follow the board-verified RT-Thread BSP.
 *
 * The controller has no hardware linked-list engine. The driver accepts the
 * standard Zephyr DMA block list, copies it into per-channel storage and
 * walks it from the completion interrupt. A block larger than the channel
 * limit (128 KiB for NDMA, 16 MiB for DDMA) is split into consecutive
 * sub-blocks. Peripherals use dma_slot as the DRQ number; the memory side
 * always uses the SDRAM DRQ and linear addressing. NDMA and DDMA use different
 * SDRAM DRQ encodings.
 */

#define DT_DRV_COMPAT allwinner_suniv_dma

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define DMA_IRQ_ENABLE_REG 0x00U
#define DMA_IRQ_STATUS_REG 0x04U
#define DMA_PRIORITY_REG   0x08U

#define NDMA_CHANNEL_BASE(n) (0x100U + (n) * 0x20U)
#define DDMA_CHANNEL_BASE(n) (0x300U + (n) * 0x20U)
#define DMA_CFG_REG          0x00U
#define DMA_SRC_REG          0x04U
#define DMA_DST_REG          0x08U
#define DMA_CNT_REG          0x0cU

/*
 * suniv NDMA CFG layout (User Manual 3.6.7.4). This differs from the
 * older A10 layout used by Linux sun4i-dma.c: BUSY is bit 30, CONT is bit
 * 29, WAIT_STATE is 28:26, DST width is 25:24 and SRC width is 9:8.
 */
#define NDMA_CFG_LOADING       BIT(31)
#define NDMA_CFG_BUSY          BIT(30)
#define NDMA_CFG_CONT_MODE     BIT(29)
#define NDMA_CFG_WAIT_STATE(n) ((uint32_t)(n) << 26)
#define NDMA_CFG_DST_WIDTH(w)  ((uint32_t)(w) << 24)
#define NDMA_CFG_DST_BURST(b)  ((uint32_t)(b) << 23)
#define NDMA_CFG_DST_MODE(m)   ((uint32_t)(m) << 21)
#define NDMA_CFG_DST_DRQ(d)    ((uint32_t)(d) << 16)
#define NDMA_CFG_BYTE_REMAIN   BIT(15)
#define NDMA_CFG_SRC_WIDTH(w)  ((uint32_t)(w) << 8)
#define NDMA_CFG_SRC_BURST(b)  ((uint32_t)(b) << 7)
#define NDMA_CFG_SRC_MODE(m)   ((uint32_t)(m) << 5)
#define NDMA_CFG_SRC_DRQ(d)    ((uint32_t)(d) << 0)

/*
 * suniv DDMA CFG layout. Bits 0:25 match NDMA, but bits 26:29 are
 * DST_INC8/MEM_SET/CONT instead of NDMA's WAIT_STATE/CONT.
 */
#define DDMA_CFG_LOADING      BIT(31)
#define DDMA_CFG_BUSY         BIT(30)
#define DDMA_CFG_CONT_MODE    BIT(29)
#define DDMA_CFG_MEM_SET      BIT(28)
#define DDMA_CFG_DST_INC8     BIT(26)
#define DDMA_CFG_DST_WIDTH(w) ((uint32_t)(w) << 24)
#define DDMA_CFG_DST_BURST(b) ((uint32_t)(b) << 23)
#define DDMA_CFG_DST_MODE(m)  ((uint32_t)(m) << 21)
#define DDMA_CFG_DST_DRQ(d)   ((uint32_t)(d) << 16)
#define DDMA_CFG_BYTE_REMAIN  BIT(15)
#define DDMA_CFG_SRC_INC8     BIT(10)
#define DDMA_CFG_SRC_WIDTH(w) ((uint32_t)(w) << 8)
#define DDMA_CFG_SRC_BURST(b) ((uint32_t)(b) << 7)
#define DDMA_CFG_SRC_MODE(m)  ((uint32_t)(m) << 5)
#define DDMA_CFG_SRC_DRQ(d)   ((uint32_t)(d) << 0)

#define NDMA_ADDR_MODE_LINEAR 0U
#define NDMA_ADDR_MODE_IO     1U

/* suniv DRQ values from the User Manual and RT-Thread drv_dma.h. */
#define NDMA_DRQ_SDRAM 0x11U
#define DDMA_DRQ_SDRAM 0x01U

#define NDMA_MAX_CHANNELS   4U
#define DDMA_MAX_CHANNELS   4U
#define DMA_MAX_CHANNELS    (NDMA_MAX_CHANNELS + DDMA_MAX_CHANNELS)
#define NDMA_MAX_BLOCK_SIZE (128U * 1024U)
#define DDMA_MAX_BLOCK_SIZE (16U * 1024U * 1024U)
#define DMA_MAX_DRQ         0x1fU
#define DMA_MAX_BLOCKS      CONFIG_DMA_SUNIV_MAX_BLOCKS

struct dma_suniv_config {
	uintptr_t base;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	struct reset_dt_spec reset;
	uint32_t channels;
};

struct dma_suniv_channel {
	struct dma_config cfg;
	struct dma_block_config blocks[DMA_MAX_BLOCKS];
	bool block_end[DMA_MAX_BLOCKS];
	uint32_t block_count;
	uint32_t block_index;
	uint32_t total_bytes;
	uint32_t done_bytes;
	uint32_t cfg_reg;
	bool configured;
	bool busy;
};

struct dma_suniv_data {
	struct k_spinlock lock;
	struct dma_suniv_channel channel[DMA_MAX_CHANNELS];
};

static inline uint32_t dma_suniv_rd(const struct dma_suniv_config *cfg, uint32_t off)
{
	return sys_read32(cfg->base + off);
}

static inline void dma_suniv_wr(const struct dma_suniv_config *cfg, uint32_t off, uint32_t value)
{
	sys_write32(value, cfg->base + off);
}

static inline bool dma_suniv_is_ddma(uint32_t channel)
{
	return channel >= NDMA_MAX_CHANNELS;
}

static inline uint32_t dma_suniv_channel_base(uint32_t channel)
{
	if (dma_suniv_is_ddma(channel)) {
		return DDMA_CHANNEL_BASE(channel - NDMA_MAX_CHANNELS);
	}

	return NDMA_CHANNEL_BASE(channel);
}

static inline uint32_t dma_suniv_memory_drq(uint32_t channel)
{
	return dma_suniv_is_ddma(channel) ? DDMA_DRQ_SDRAM : NDMA_DRQ_SDRAM;
}

static inline uint32_t dma_suniv_max_block(uint32_t channel)
{
	return dma_suniv_is_ddma(channel) ? DDMA_MAX_BLOCK_SIZE : NDMA_MAX_BLOCK_SIZE;
}

static inline uint32_t dma_suniv_half_bit(uint32_t channel)
{
	return dma_suniv_is_ddma(channel) ? BIT(16U + 2U * (channel - NDMA_MAX_CHANNELS))
					  : BIT(2U * channel);
}

static inline uint32_t dma_suniv_full_bit(uint32_t channel)
{
	return dma_suniv_is_ddma(channel) ? BIT(16U + 2U * (channel - NDMA_MAX_CHANNELS) + 1U)
					  : BIT(2U * channel + 1U);
}

static int dma_suniv_width(uint32_t bytes)
{
	switch (bytes) {
	case 1U:
		return 0;
	case 2U:
		return 1;
	case 4U:
		return 2;
	default:
		return -EINVAL;
	}
}

static int dma_suniv_burst(uint32_t bytes, uint32_t width)
{
	uint32_t beats;

	if (width == 0U || (bytes % width) != 0U) {
		return -EINVAL;
	}

	beats = bytes / width;
	if (beats == 0U || beats == 1U) {
		return 0;
	}
	if (beats == 4U) {
		return 1;
	}

	/* The suniv controller only encodes 1-beat and 4-beat bursts. */
	return -EINVAL;
}

static int dma_suniv_add_block(struct dma_suniv_channel *ch, uint32_t src, uint32_t dst,
			       uint32_t size, uint32_t src_adj, uint32_t dst_adj, bool end)
{
	struct dma_block_config *block;

	if (ch->block_count >= DMA_MAX_BLOCKS || size == 0U ||
	    ch->total_bytes > UINT32_MAX - size) {
		return -E2BIG;
	}

	block = &ch->blocks[ch->block_count];
	memset(block, 0, sizeof(*block));
	block->source_address = src;
	block->dest_address = dst;
	block->block_size = size;
	block->source_addr_adj = src_adj;
	block->dest_addr_adj = dst_adj;

	if (ch->block_count != 0U) {
		ch->blocks[ch->block_count - 1U].next_block = block;
	}

	ch->block_end[ch->block_count] = end;
	ch->block_count++;
	ch->total_bytes += size;

	return 0;
}

static int dma_suniv_build_blocks(struct dma_suniv_channel *ch, const struct dma_config *config,
				  uint32_t channel)
{
	const struct dma_block_config *block = config->head_block;
	uint32_t max_block = dma_suniv_max_block(channel);

	for (uint32_t i = 0U; i < config->block_count; i++) {
		uint32_t remaining;
		uint32_t offset = 0U;

		if (block == NULL || block->block_size == 0U) {
			return -EINVAL;
		}
		if (block->source_gather_en != 0U || block->dest_scatter_en != 0U ||
		    block->source_gather_interval != 0U ||
		    block->dest_scatter_interval != 0U ||
		    block->source_gather_count != 0U || block->dest_scatter_count != 0U ||
		    block->source_reload_en != 0U || block->dest_reload_en != 0U ||
		    block->fifo_mode_control != 0U || block->flow_control_mode != 0U) {
			return -ENOTSUP;
		}
		if (block->source_addr_adj > DMA_ADDR_ADJ_NO_CHANGE ||
		    block->dest_addr_adj > DMA_ADDR_ADJ_NO_CHANGE) {
			return -EINVAL;
		}
		if (i + 1U < config->block_count && block->next_block == NULL) {
			return -EINVAL;
		}
		if (i + 1U == config->block_count && block->next_block != NULL) {
			return -EINVAL;
		}

		remaining = block->block_size;
		while (remaining != 0U) {
			uint32_t part = MIN(remaining, max_block);
			uint32_t src = block->source_address;
			uint32_t dst = block->dest_address;
			bool last = (part == remaining);
			int ret;

			if ((part % config->source_data_size) != 0U ||
			    (part % config->dest_data_size) != 0U) {
				return -EINVAL;
			}

			if (block->source_addr_adj == DMA_ADDR_ADJ_INCREMENT) {
				src += offset;
			} else if (block->source_addr_adj == DMA_ADDR_ADJ_DECREMENT) {
				if (src < offset) {
					return -EINVAL;
				}
				src -= offset;
			}

			if (block->dest_addr_adj == DMA_ADDR_ADJ_INCREMENT) {
				dst += offset;
			} else if (block->dest_addr_adj == DMA_ADDR_ADJ_DECREMENT) {
				if (dst < offset) {
					return -EINVAL;
				}
				dst -= offset;
			}

			ret = dma_suniv_add_block(ch, src, dst, part, block->source_addr_adj,
						  block->dest_addr_adj, last);
			if (ret != 0) {
				return ret;
			}

			offset += part;
			remaining -= part;
		}

		block = block->next_block;
	}

	return 0;
}

static int dma_suniv_config(const struct device *dev, uint32_t channel, struct dma_config *config)
{
	const struct dma_suniv_config *cfg = dev->config;
	struct dma_suniv_data *data = dev->data;
	struct dma_suniv_channel *ch;
	int src_width;
	int dst_width;
	int src_burst;
	int dst_burst;
	uint32_t cfg_reg;
	uint32_t src_drq;
	uint32_t dst_drq;
	uint32_t src_mode;
	uint32_t dst_mode;
	bool is_ddma;
	int ret;

	if (channel >= cfg->channels || channel >= DMA_MAX_CHANNELS || config == NULL ||
	    config->head_block == NULL || config->block_count == 0U ||
	    config->dma_slot > DMA_MAX_DRQ || config->cyclic != 0U ||
	    config->half_complete_callback_en != 0U || config->source_chaining_en != 0U ||
	    config->dest_chaining_en != 0U || config->linked_channel != 0U ||
	    config->source_handshake != 0U || config->dest_handshake != 0U) {
		return -EINVAL;
	}
	is_ddma = dma_suniv_is_ddma(channel);

	src_width = dma_suniv_width(config->source_data_size);
	dst_width = dma_suniv_width(config->dest_data_size);
	src_burst = dma_suniv_burst(config->source_burst_length, config->source_data_size);
	dst_burst = dma_suniv_burst(config->dest_burst_length, config->dest_data_size);
	if (src_width < 0 || dst_width < 0 || src_burst < 0 || dst_burst < 0) {
		return -EINVAL;
	}

	switch (config->channel_direction) {
	case MEMORY_TO_PERIPHERAL:
		src_drq = dma_suniv_memory_drq(channel);
		src_mode = NDMA_ADDR_MODE_LINEAR;
		dst_drq = config->dma_slot;
		dst_mode = NDMA_ADDR_MODE_IO;
		break;
	case PERIPHERAL_TO_MEMORY:
		src_drq = config->dma_slot;
		src_mode = NDMA_ADDR_MODE_IO;
		dst_drq = dma_suniv_memory_drq(channel);
		dst_mode = NDMA_ADDR_MODE_LINEAR;
		break;
	case MEMORY_TO_MEMORY:
		src_drq = dma_suniv_memory_drq(channel);
		src_mode = NDMA_ADDR_MODE_LINEAR;
		dst_drq = dma_suniv_memory_drq(channel);
		dst_mode = NDMA_ADDR_MODE_LINEAR;
		break;
	default:
		return -ENOTSUP;
	}

	if (is_ddma) {
		cfg_reg = DDMA_CFG_BYTE_REMAIN | DDMA_CFG_SRC_DRQ(src_drq) |
			  DDMA_CFG_SRC_MODE(src_mode) | DDMA_CFG_SRC_BURST(src_burst) |
			  DDMA_CFG_SRC_WIDTH(src_width) | DDMA_CFG_DST_DRQ(dst_drq) |
			  DDMA_CFG_DST_MODE(dst_mode) | DDMA_CFG_DST_BURST(dst_burst) |
			  DDMA_CFG_DST_WIDTH(dst_width);
	} else {
		cfg_reg = NDMA_CFG_BYTE_REMAIN | NDMA_CFG_SRC_DRQ(src_drq) |
			  NDMA_CFG_SRC_MODE(src_mode) | NDMA_CFG_SRC_BURST(src_burst) |
			  NDMA_CFG_SRC_WIDTH(src_width) | NDMA_CFG_DST_DRQ(dst_drq) |
			  NDMA_CFG_DST_MODE(dst_mode) | NDMA_CFG_DST_BURST(dst_burst) |
			  NDMA_CFG_DST_WIDTH(dst_width);
	}

	ch = &data->channel[channel];
	K_SPINLOCK(&data->lock) {
		if (ch->busy) {
			ret = -EBUSY;
		} else {
			ch->configured = false;
			ch->block_count = 0U;
			ch->block_index = 0U;
			ch->total_bytes = 0U;
			ch->done_bytes = 0U;

			ret = dma_suniv_build_blocks(ch, config, channel);
			if (ret == 0) {
				ch->cfg = *config;
				ch->cfg.head_block = &ch->blocks[0];
				ch->cfg.block_count = ch->block_count;
				ch->cfg_reg = cfg_reg;
				ch->configured = true;
			}
		}
	}

	return ret;
}

static void dma_suniv_program_locked(const struct device *dev, uint32_t channel,
				     struct dma_suniv_channel *ch)
{
	const struct dma_suniv_config *cfg = dev->config;
	const struct dma_block_config *block = &ch->blocks[ch->block_index];
	uint32_t base = cfg->base + dma_suniv_channel_base(channel);
	uint32_t irq_bit = dma_suniv_full_bit(channel);

	dma_suniv_wr(cfg, DMA_IRQ_ENABLE_REG, dma_suniv_rd(cfg, DMA_IRQ_ENABLE_REG) & ~irq_bit);
	dma_suniv_wr(cfg, DMA_IRQ_STATUS_REG, irq_bit);

	sys_write32(block->dest_address, base + DMA_DST_REG);
	sys_write32(block->source_address, base + DMA_SRC_REG);
	sys_write32(block->block_size, base + DMA_CNT_REG);

	dma_suniv_wr(cfg, DMA_IRQ_ENABLE_REG, dma_suniv_rd(cfg, DMA_IRQ_ENABLE_REG) | irq_bit);
	sys_write32(ch->cfg_reg | NDMA_CFG_LOADING, base + DMA_CFG_REG);
}

static int dma_suniv_start(const struct device *dev, uint32_t channel)
{
	const struct dma_suniv_config *cfg = dev->config;
	struct dma_suniv_data *data = dev->data;
	struct dma_suniv_channel *ch;
	int ret = 0;

	if (channel >= cfg->channels || channel >= DMA_MAX_CHANNELS) {
		return -EINVAL;
	}

	ch = &data->channel[channel];
	K_SPINLOCK(&data->lock) {
		if (!ch->configured) {
			ret = -EINVAL;
		} else if (!ch->busy) {
			ch->block_index = 0U;
			ch->done_bytes = 0U;
			ch->busy = true;
			dma_suniv_program_locked(dev, channel, ch);
		}
	}

	return ret;
}

static int dma_suniv_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_suniv_config *cfg = dev->config;
	struct dma_suniv_data *data = dev->data;
	struct dma_suniv_channel *ch;
	uint32_t base;
	uint32_t irq_bit;

	if (channel >= cfg->channels || channel >= DMA_MAX_CHANNELS) {
		return -EINVAL;
	}

	ch = &data->channel[channel];
	K_SPINLOCK(&data->lock) {
		base = cfg->base + dma_suniv_channel_base(channel);
		irq_bit = dma_suniv_full_bit(channel);

		sys_write32(sys_read32(base + DMA_CFG_REG) & ~NDMA_CFG_LOADING,
			    base + DMA_CFG_REG);
		dma_suniv_wr(cfg, DMA_IRQ_ENABLE_REG,
			     dma_suniv_rd(cfg, DMA_IRQ_ENABLE_REG) & ~irq_bit);
		dma_suniv_wr(cfg, DMA_IRQ_STATUS_REG, irq_bit);
		ch->busy = false;
		ch->block_index = 0U;
	}

	return 0;
}

static int dma_suniv_get_status(const struct device *dev, uint32_t channel,
				struct dma_status *status)
{
	const struct dma_suniv_config *cfg = dev->config;
	struct dma_suniv_data *data = dev->data;
	struct dma_suniv_channel *ch;
	uint32_t pending = 0U;
	uint32_t total_copied;
	bool busy;
	enum dma_channel_direction dir;
	uint32_t total_bytes;

	if (channel >= cfg->channels || channel >= DMA_MAX_CHANNELS || status == NULL) {
		return -EINVAL;
	}

	ch = &data->channel[channel];
	K_SPINLOCK(&data->lock) {
		busy = ch->busy;
		dir = (enum dma_channel_direction)ch->cfg.channel_direction;
		total_bytes = ch->total_bytes;
		if (busy && ch->block_count != 0U) {
			pending = sys_read32(cfg->base + dma_suniv_channel_base(channel) +
					     DMA_CNT_REG);
			for (uint32_t i = ch->block_index + 1U; i < ch->block_count; i++) {
				pending += ch->blocks[i].block_size;
			}
			total_copied = total_bytes > pending ? total_bytes - pending : 0U;
		} else {
			total_copied = ch->done_bytes;
		}
	}

	status->busy = busy;
	status->dir = dir;
	status->pending_length = pending;
	status->free = 0U;
	status->write_position = 0U;
	status->read_position = 0U;
	status->total_copied = total_copied;

	return 0;
}

static void dma_suniv_isr(const struct device *dev)
{
	const struct dma_suniv_config *cfg = dev->config;
	struct dma_suniv_data *data = dev->data;
	uint32_t pending = dma_suniv_rd(cfg, DMA_IRQ_STATUS_REG);
	dma_callback_t callbacks[DMA_MAX_CHANNELS] = {0};
	void *user_data[DMA_MAX_CHANNELS] = {0};
	int cb_status[DMA_MAX_CHANNELS] = {0};

	for (uint32_t ch = 0U; ch < DMA_MAX_CHANNELS; ch++) {
		uint32_t half_bit = dma_suniv_half_bit(ch);
		uint32_t full_bit = dma_suniv_full_bit(ch);
		struct dma_suniv_channel *chan = &data->channel[ch];

		if ((pending & half_bit) != 0U) {
			dma_suniv_wr(cfg, DMA_IRQ_STATUS_REG, half_bit);
		}

		if ((pending & full_bit) != 0U) {
			dma_suniv_wr(cfg, DMA_IRQ_STATUS_REG, full_bit);

			K_SPINLOCK(&data->lock) {
				if (chan->busy) {
					bool user_end = chan->block_end[chan->block_index];
					bool last = (chan->block_index + 1U) >= chan->block_count;

					chan->done_bytes += chan->blocks[chan->block_index].block_size;

					if (!last) {
						chan->block_index++;
						dma_suniv_program_locked(dev, ch, chan);
						if (chan->cfg.complete_callback_en != 0U &&
						    user_end) {
							callbacks[ch] = chan->cfg.dma_callback;
							user_data[ch] = chan->cfg.user_data;
							cb_status[ch] = DMA_STATUS_BLOCK;
						}
					} else {
						chan->busy = false;
						dma_suniv_wr(cfg, DMA_IRQ_ENABLE_REG,
							     dma_suniv_rd(cfg,
									  DMA_IRQ_ENABLE_REG) &
								     ~full_bit);
						callbacks[ch] = chan->cfg.dma_callback;
						user_data[ch] = chan->cfg.user_data;
						cb_status[ch] = DMA_STATUS_COMPLETE;
					}
				}
			}
		}
	}

	for (uint32_t ch = 0U; ch < DMA_MAX_CHANNELS; ch++) {
		if (callbacks[ch] != NULL) {
			callbacks[ch](dev, user_data[ch], ch, cb_status[ch]);
		}
	}
}

static int dma_suniv_get_attribute(const struct device *dev, uint32_t type, uint32_t *value)
{
	ARG_UNUSED(dev);

	if (value == NULL) {
		return -EINVAL;
	}

	switch (type) {
	case DMA_ATTR_MAX_BLOCK_COUNT:
		*value = DMA_MAX_BLOCKS;
		return 0;
	case DMA_ATTR_BUFFER_SIZE_ALIGNMENT:
		*value = 32U;
		return 0;
	case DMA_ATTR_COPY_ALIGNMENT:
		*value = 4U;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int dma_suniv_init(const struct device *dev)
{
	const struct dma_suniv_config *cfg = dev->config;
	int ret;

	if (!device_is_ready(cfg->clock_dev)) {
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys);
	if (ret != 0 && ret != -EALREADY) {
		return ret;
	}

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		return ret;
	}

	/* NDMA priority count and AC320 priority count from the RT-Thread BSP. */
	dma_suniv_wr(cfg, DMA_PRIORITY_REG, (1U << 4) | (3U << 7));
	dma_suniv_wr(cfg, DMA_IRQ_ENABLE_REG, 0U);
	dma_suniv_wr(cfg, DMA_IRQ_STATUS_REG, 0xffffffffU);

	return 0;
}

static DEVICE_API(dma, dma_suniv_api) = {
	.config = dma_suniv_config,
	.start = dma_suniv_start,
	.stop = dma_suniv_stop,
	.get_status = dma_suniv_get_status,
	.get_attribute = dma_suniv_get_attribute,
};

#define DMA_SUNIV_INIT(n)                                                                          \
	static int dma_suniv_init_##n(const struct device *dev)                                    \
	{                                                                                          \
		int ret;                                                                           \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_suniv_isr,              \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		ret = dma_suniv_init(dev);                                                         \
		if (ret != 0) {                                                                    \
			return ret;                                                                \
		}                                                                                  \
		irq_enable(DT_INST_IRQN(n));                                                       \
		return 0;                                                                          \
	}                                                                                          \
	static const struct dma_suniv_config dma_suniv_config_##n = {                              \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_subsys = (clock_control_subsys_t)DT_INST_PHA(n, clocks, clkid),             \
		.reset = RESET_DT_SPEC_INST_GET(n),                                                \
		.channels = DT_INST_PROP(n, dma_channels),                                         \
	};                                                                                         \
	static struct dma_suniv_data dma_suniv_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, dma_suniv_init_##n, NULL, &dma_suniv_data_##n,                    \
			      &dma_suniv_config_##n, PRE_KERNEL_1, CONFIG_DMA_SUNIV_INIT_PRIORITY, \
			      &dma_suniv_api);

DT_INST_FOREACH_STATUS_OKAY(DMA_SUNIV_INIT)
