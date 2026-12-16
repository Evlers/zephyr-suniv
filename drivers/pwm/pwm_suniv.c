/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s/F1C200s) two-channel PWM driver.
 *
 * The controller is the older sun4i/sun5i PWM block, not the PWM-ng block
 * used by the F101.  Register layout and the prescaler table are taken from
 * mainline Linux pwm-sun4i.c and the F1C200s user manual.
 *
 * Safe start/stop: the special clock is gated while the prescaler and period
 * registers are changed.  A zero pulse keeps the channel enabled with zero
 * active cycles; this drives the inactive level instead of leaving the pin
 * at the active level when the channel is merely disabled.
 */

#define DT_DRV_COMPAT allwinner_suniv_pwm

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(pwm_suniv, CONFIG_PWM_LOG_LEVEL);

#define PWM_CTRL_REG		0x00U
#define PWM_CH_PERIOD_REG(ch)	(0x04U + 4U * (ch))

#define PWM_CH_STRIDE		15U
#define PWM_CH_SHIFT(ch)	((ch) * PWM_CH_STRIDE)
#define PWM_CH_MASK(mask, ch)	((uint32_t)(mask) << PWM_CH_SHIFT(ch))
#define PWM_PRESCAL_MASK	GENMASK(3, 0)
#define PWM_EN			BIT(4)
#define PWM_ACT_STATE		BIT(5)
#define PWM_CLK_GATING		BIT(6)
#define PWM_MODE		BIT(7)
#define PWM_PULSE		BIT(8)
#define PWM_BYPASS		BIT(9)
#define PWM_PRD_MASK		GENMASK(15, 0)
#define PWM_DTY_MASK		GENMASK(15, 0)
#define PWM_PRD(prd)		(((prd) - 1U) << 16)

#define PWM_SUNIV_REF_HZ	24000000ULL

struct suniv_pwm_config {
	uintptr_t base;
	uint32_t channels;
	const struct pinctrl_dev_config *pcfg;
};

struct suniv_pwm_data {
	struct k_spinlock lock;
};

static const uint32_t suniv_pwm_prescaler_table[] = {
	120U, 180U, 240U, 360U, 480U, 0U, 0U, 0U,
	12000U, 24000U, 36000U, 48000U, 72000U, 0U, 0U, 0U,
};

static inline uint32_t suniv_pwm_read(const struct device *dev, uint32_t offset)
{
	const struct suniv_pwm_config *cfg = dev->config;

	return sys_read32(cfg->base + offset);
}

static inline void suniv_pwm_write(const struct device *dev, uint32_t offset,
				   uint32_t value)
{
	const struct suniv_pwm_config *cfg = dev->config;

	sys_write32(value, cfg->base + offset);
}

static int suniv_pwm_set_cycles(const struct device *dev, uint32_t channel,
				uint32_t period_cycles, uint32_t pulse_cycles,
				pwm_flags_t flags)
{
	const struct suniv_pwm_config *cfg = dev->config;
	struct suniv_pwm_data *data = dev->data;
	uint32_t prescaler = 1U;
	uint32_t prescaler_code = 0xfU;
	uint32_t period_count;
	uint32_t active_count;
	uint32_t ctrl;

	if (channel >= cfg->channels || channel >= 2U) {
		return -EINVAL;
	}
	if (period_cycles == 0U || pulse_cycles > period_cycles) {
		return -EINVAL;
	}
	if ((flags & ~PWM_POLARITY_MASK) != 0U) {
		return -ENOTSUP;
	}

	/* PERIOD stores count-1, DUTY stores the actual count. A rounded
	 * full-duty value of 65536 would wrap to zero. Pick another divider.
	 */
	if (period_cycles <= 0x10000U && pulse_cycles <= PWM_DTY_MASK) {
		period_count = period_cycles;
	} else {
		for (uint32_t i = 0U; i < ARRAY_SIZE(suniv_pwm_prescaler_table); i++) {
			uint64_t count;

			if (suniv_pwm_prescaler_table[i] == 0U) {
				continue;
			}
			count = DIV_ROUND_UP((uint64_t)period_cycles,
					     suniv_pwm_prescaler_table[i]);
			if (count <= 0x10000U &&
			    (count * pulse_cycles + period_cycles / 2U) / period_cycles <=
				    PWM_DTY_MASK) {
				prescaler = suniv_pwm_prescaler_table[i];
				prescaler_code = i;
				break;
			}
		}
		if (prescaler == 1U) {
			return -ERANGE;
		}
		period_count = DIV_ROUND_UP((uint64_t)period_cycles, prescaler);
	}

	if (period_count == 0U || period_count > 0x10000U) {
		return -ERANGE;
	}

	active_count = (uint32_t)(((uint64_t)period_count * pulse_cycles +
				   (period_cycles / 2U)) / period_cycles);
	if (pulse_cycles != 0U && active_count == 0U) {
		active_count = 1U;
	}
	if (active_count > period_count) {
		active_count = period_count;
	}

	K_SPINLOCK(&data->lock) {
		ctrl = suniv_pwm_read(dev, PWM_CTRL_REG);

		/* Freeze only this channel while its prescaler/period are changed.
		 * The shift must be applied before the mask is inverted; otherwise
		 * a channel 1 update would clear channel 0's low control bits.
		 */
		ctrl &= ~PWM_CH_MASK(PWM_CLK_GATING | PWM_EN, channel);
		suniv_pwm_write(dev, PWM_CTRL_REG, ctrl);

		ctrl &= ~PWM_CH_MASK(PWM_PRESCAL_MASK, channel);
		ctrl |= prescaler_code << PWM_CH_SHIFT(channel);
		if ((flags & PWM_POLARITY_MASK) == PWM_POLARITY_NORMAL) {
			ctrl |= PWM_CH_MASK(PWM_ACT_STATE, channel);
		} else {
			ctrl &= ~PWM_CH_MASK(PWM_ACT_STATE, channel);
		}
		suniv_pwm_write(dev, PWM_CTRL_REG, ctrl);

		suniv_pwm_write(dev, PWM_CH_PERIOD_REG(channel),
				PWM_PRD(period_count) | (active_count & PWM_DTY_MASK));

		/* Keep the channel enabled even for a zero pulse.  Disabling it
		 * leaves the pin at the active level on this controller, which
		 * keeps an active-high backlight on. */
		ctrl |= PWM_CH_MASK(PWM_CLK_GATING, channel);
		ctrl |= PWM_CH_MASK(PWM_EN, channel);
		suniv_pwm_write(dev, PWM_CTRL_REG, ctrl);
	}

	return 0;
}

static int suniv_pwm_get_cycles_per_sec(const struct device *dev,
					uint32_t channel, uint64_t *cycles)
{
	const struct suniv_pwm_config *cfg = dev->config;

	if (channel >= cfg->channels || channel >= 2U || cycles == NULL) {
		return -EINVAL;
	}

	*cycles = PWM_SUNIV_REF_HZ;
	return 0;
}

static int suniv_pwm_init(const struct device *dev)
{
	const struct suniv_pwm_config *cfg = dev->config;
	int ret;

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}

	/* Leave both outputs gated and disabled after reset. */
	suniv_pwm_write(dev, PWM_CTRL_REG, 0U);
	for (uint32_t channel = 0U; channel < cfg->channels; channel++) {
		suniv_pwm_write(dev, PWM_CH_PERIOD_REG(channel), 0U);
	}

	return 0;
}

static DEVICE_API(pwm, suniv_pwm_api) = {
	.set_cycles = suniv_pwm_set_cycles,
	.get_cycles_per_sec = suniv_pwm_get_cycles_per_sec,
};

#define SUNIV_PWM_INIT(inst)						\
	PINCTRL_DT_INST_DEFINE(inst);					\
	static const struct suniv_pwm_config suniv_pwm_cfg_##inst = {	\
		.base = DT_INST_REG_ADDR(inst),				\
		.channels = DT_INST_PROP(inst, channels),		\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),		\
	};								\
	static struct suniv_pwm_data suniv_pwm_data_##inst;		\
	DEVICE_DT_INST_DEFINE(inst, suniv_pwm_init, NULL,		\
			      &suniv_pwm_data_##inst,			\
			      &suniv_pwm_cfg_##inst, POST_KERNEL,	\
			      CONFIG_PWM_SUNIV_INIT_PRIORITY,		\
			      &suniv_pwm_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_PWM_INIT)
