/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv timer channels as Zephyr counter devices.
 *
 * Timer1 is owned by the system clock driver and exposed read-only as the
 * free-running clocksource. Timer2 is a general-purpose one-shot/periodic
 * counter with one alarm channel. Both channels share the IRQ enable/status
 * registers at the timer block base.
 */

#define DT_DRV_COMPAT allwinner_suniv_timer_channel

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define TIMER_IRQ_EN          0x00U
#define TIMER_IRQ_STA         0x04U
#define TIMER_CHANNEL_SPACING 0x10U
#define TIMER_CHANNEL_FIRST   0x10U

#define TIMER_CTRL 0x00U
#define TIMER_INTV 0x04U
#define TIMER_CUR  0x08U

#define TIMER_CTRL_ENABLE  BIT(0)
#define TIMER_CTRL_RELOAD  BIT(1)
#define TIMER_CTRL_24M     BIT(2)
#define TIMER_CTRL_DIV2    BIT(4)
#define TIMER_CTRL_ONESHOT BIT(7)

struct counter_suniv_config {
	struct counter_config_info info;
	uintptr_t base;
	uint8_t channel;
	bool read_only;
	void (*irq_config_func)(const struct device *dev);
};

struct counter_suniv_data {
	struct k_spinlock lock;
	counter_alarm_callback_t alarm_cb;
	void *alarm_user_data;
	counter_top_callback_t top_cb;
	void *top_user_data;
	uint32_t top;
	uint32_t alarm_ticks;
	bool running;
	bool alarm_active;
};

static inline uintptr_t counter_suniv_channel_base(const struct counter_suniv_config *cfg)
{
	return cfg->base + TIMER_CHANNEL_FIRST + cfg->channel * TIMER_CHANNEL_SPACING;
}

static void counter_suniv_irq_set(const struct counter_suniv_config *cfg, bool enable)
{
	uint32_t bit = BIT(cfg->channel);
	uint32_t reg = sys_read32(cfg->base + TIMER_IRQ_EN);

	if (enable) {
		reg |= bit;
	} else {
		reg &= ~bit;
	}

	sys_write32(reg, cfg->base + TIMER_IRQ_EN);
}

static void counter_suniv_hw_stop(const struct counter_suniv_config *cfg)
{
	uintptr_t base = counter_suniv_channel_base(cfg);

	sys_write32(sys_read32(base + TIMER_CTRL) & ~TIMER_CTRL_ENABLE, base + TIMER_CTRL);
	counter_suniv_irq_set(cfg, false);
	sys_write32(BIT(cfg->channel), cfg->base + TIMER_IRQ_STA);
}

static void counter_suniv_hw_start(const struct counter_suniv_config *cfg, uint32_t ticks,
				   bool periodic, bool irq)
{
	uintptr_t base = counter_suniv_channel_base(cfg);
	uint32_t ctrl = TIMER_CTRL_ENABLE | TIMER_CTRL_RELOAD | TIMER_CTRL_24M | TIMER_CTRL_DIV2;

	if (!periodic) {
		ctrl |= TIMER_CTRL_ONESHOT;
	}

	sys_write32(0U, base + TIMER_CTRL);
	sys_write32(ticks, base + TIMER_INTV);
	sys_write32(BIT(cfg->channel), cfg->base + TIMER_IRQ_STA);
	counter_suniv_irq_set(cfg, irq);
	sys_write32(ctrl, base + TIMER_CTRL);
}

static int counter_suniv_start(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	int ret = 0;

	if (cfg->read_only) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (data->running) {
			ret = -EALREADY;
		} else {
			data->alarm_active = false;
			counter_suniv_hw_start(cfg, data->top, true, data->top_cb != NULL);
			data->running = true;
		}
	}

	return ret;
}

static int counter_suniv_stop(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;

	if (cfg->read_only) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		counter_suniv_hw_stop(cfg);
		data->running = false;
		data->alarm_active = false;
	}

	return 0;
}

static int counter_suniv_get_value(const struct device *dev, uint32_t *ticks)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	uint32_t raw;
	uint32_t value;

	if (ticks == NULL) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		raw = sys_read32(counter_suniv_channel_base(cfg) + TIMER_CUR);

		if (cfg->read_only) {
			value = ~raw;
		} else if (data->alarm_active) {
			value = data->alarm_ticks - raw;
		} else if (data->running) {
			value = data->top - raw;
		} else {
			value = 0U;
		}
	}

	*ticks = value;

	return 0;
}

static int counter_suniv_set_top_value(const struct device *dev, const struct counter_top_cfg *cfg)
{
	const struct counter_suniv_config *dev_cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	bool was_running;
	bool update_only;
	int ret = 0;

	if (dev_cfg->read_only) {
		return -ENOTSUP;
	}
	if (cfg->ticks == 0U) {
		return -EINVAL;
	}
	if ((cfg->flags & ~(COUNTER_TOP_CFG_DONT_RESET | COUNTER_TOP_CFG_RESET_WHEN_LATE)) != 0U) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (data->alarm_active) {
			ret = -EBUSY;
		} else {
			was_running = data->running;
			update_only =
				was_running && (cfg->flags & COUNTER_TOP_CFG_DONT_RESET) != 0U;

			if (update_only) {
				uint32_t now =
					data->top -
					sys_read32(counter_suniv_channel_base(dev_cfg) + TIMER_CUR);

				if (now > cfg->ticks) {
					if ((cfg->flags & COUNTER_TOP_CFG_RESET_WHEN_LATE) != 0U) {
						counter_suniv_hw_stop(dev_cfg);
						data->top = cfg->ticks;
						data->top_cb = cfg->callback;
						data->top_user_data = cfg->user_data;
						counter_suniv_hw_start(dev_cfg, data->top, true,
								       data->top_cb != NULL);
					} else {
						ret = -ETIME;
					}
				} else {
					data->top = cfg->ticks;
					data->top_cb = cfg->callback;
					data->top_user_data = cfg->user_data;
					sys_write32(cfg->ticks,
						    counter_suniv_channel_base(dev_cfg) +
							    TIMER_INTV);
					counter_suniv_irq_set(dev_cfg, cfg->callback != NULL);
				}
			} else {
				counter_suniv_hw_stop(dev_cfg);
				data->top = cfg->ticks;
				data->top_cb = cfg->callback;
				data->top_user_data = cfg->user_data;
				if (was_running) {
					counter_suniv_hw_start(dev_cfg, data->top, true,
							       data->top_cb != NULL);
				}
			}
		}
	}

	return ret;
}

static int counter_suniv_set_channel_alarm(const struct device *dev, uint8_t chan_id,
					   const struct counter_alarm_cfg *alarm_cfg)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	int ret = 0;

	if (cfg->read_only || chan_id != 0U) {
		return -ENOTSUP;
	}
	if (alarm_cfg == NULL || alarm_cfg->callback == NULL || alarm_cfg->ticks == 0U) {
		return -EINVAL;
	}
	if ((alarm_cfg->flags & COUNTER_ALARM_CFG_ABSOLUTE) != 0U) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (data->alarm_active) {
			ret = -EBUSY;
		} else {
			counter_suniv_hw_stop(cfg);
			data->top_cb = NULL;
			data->top_user_data = NULL;
			data->alarm_cb = alarm_cfg->callback;
			data->alarm_user_data = alarm_cfg->user_data;
			data->alarm_ticks = alarm_cfg->ticks;
			data->alarm_active = true;
			data->running = true;
			counter_suniv_hw_start(cfg, alarm_cfg->ticks, false, true);
		}
	}

	return ret;
}

static int counter_suniv_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	int ret = 0;

	if (cfg->read_only || chan_id != 0U) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if (!data->alarm_active) {
			ret = -ENOTSUP;
		} else {
			counter_suniv_hw_stop(cfg);
			data->alarm_active = false;
			data->running = false;
		}
	}

	return ret;
}

static uint32_t counter_suniv_get_pending_int(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;

	return (sys_read32(cfg->base + TIMER_IRQ_STA) & BIT(cfg->channel)) != 0U ? 1U : 0U;
}

static uint32_t counter_suniv_get_top_value(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	uint32_t top;

	if (cfg->read_only) {
		return UINT32_MAX;
	}

	K_SPINLOCK(&data->lock) {
		top = data->top;
	}

	return top;
}

static uint32_t counter_suniv_get_freq(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;

	return cfg->info.freq;
}

static void counter_suniv_isr(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;
	uint32_t bit = BIT(cfg->channel);
	counter_alarm_callback_t alarm_cb = NULL;
	counter_top_callback_t top_cb = NULL;
	void *user_data = NULL;
	uint32_t ticks = 0U;

	if ((sys_read32(cfg->base + TIMER_IRQ_STA) & bit) == 0U) {
		return;
	}

	sys_write32(bit, cfg->base + TIMER_IRQ_STA);

	K_SPINLOCK(&data->lock) {
		if (data->alarm_active) {
			counter_suniv_hw_stop(cfg);
			data->alarm_active = false;
			data->running = false;
			alarm_cb = data->alarm_cb;
			user_data = data->alarm_user_data;
			ticks = data->alarm_ticks;
		} else if (data->top_cb != NULL) {
			top_cb = data->top_cb;
			user_data = data->top_user_data;
		}
	}

	if (alarm_cb != NULL) {
		alarm_cb(dev, 0U, ticks, user_data);
	} else if (top_cb != NULL) {
		top_cb(dev, user_data);
	}
}

static int counter_suniv_init(const struct device *dev)
{
	const struct counter_suniv_config *cfg = dev->config;
	struct counter_suniv_data *data = dev->data;

	if (!cfg->read_only) {
		data->top = cfg->info.max_top_value;
		counter_suniv_hw_stop(cfg);
		cfg->irq_config_func(dev);
	}

	return 0;
}

static DEVICE_API(counter, counter_suniv_api) = {
	.start = counter_suniv_start,
	.stop = counter_suniv_stop,
	.get_value = counter_suniv_get_value,
	.set_alarm = counter_suniv_set_channel_alarm,
	.cancel_alarm = counter_suniv_cancel_alarm,
	.set_top_value = counter_suniv_set_top_value,
	.get_pending_int = counter_suniv_get_pending_int,
	.get_top_value = counter_suniv_get_top_value,
	.get_freq = counter_suniv_get_freq,
};

#define COUNTER_SUNIV_INIT(n)                                                                      \
	BUILD_ASSERT(DT_INST_REG_ADDR(n) == 1U || DT_INST_REG_ADDR(n) == 2U,                       \
		     "timer channel must be 1 or 2");                                              \
                                                                                                   \
	static void counter_suniv_irq_config_##n(const struct device *dev)                         \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), counter_suniv_isr,          \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static struct counter_suniv_data counter_suniv_data_##n;                                   \
                                                                                                   \
	static const struct counter_suniv_config counter_suniv_config_##n = {                      \
		.info =                                                                            \
			{                                                                          \
				.max_top_value = UINT32_MAX,                                       \
				.channels =                                                        \
					DT_INST_PROP_OR(n, allwinner_read_only, false) ? 0U : 1U,  \
				.freq = DT_PROP(DT_PARENT(DT_DRV_INST(n)), clock_frequency) / 2U,  \
				.flags = COUNTER_CONFIG_INFO_COUNT_UP,                             \
			},                                                                         \
		.base = DT_REG_ADDR(DT_PARENT(DT_DRV_INST(n))),                                    \
		.channel = DT_INST_REG_ADDR(n),                                                    \
		.read_only = DT_INST_PROP_OR(n, allwinner_read_only, false),                       \
		.irq_config_func = counter_suniv_irq_config_##n,                                   \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, counter_suniv_init, NULL, &counter_suniv_data_##n,                \
			      &counter_suniv_config_##n, POST_KERNEL,                              \
			      CONFIG_COUNTER_INIT_PRIORITY, &counter_suniv_api);

DT_INST_FOREACH_STATUS_OKAY(COUNTER_SUNIV_INIT)
