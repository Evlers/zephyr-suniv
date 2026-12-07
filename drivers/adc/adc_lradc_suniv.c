/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv LRADC (low-resolution ADC) driver.
 *
 * The LRADC runs in continue mode at 250 Hz and LRADC_DATA0 always holds the
 * latest 6-bit result.  The data-ready IRQ is not used.
 */

#define DT_DRV_COMPAT allwinner_suniv_lradc

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define LRADC_TIMEOUT_MS 30U

#define ADC_CONTEXT_USES_KERNEL_TIMER
#define ADC_CONTEXT_WAIT_FOR_COMPLETION_TIMEOUT K_MSEC(LRADC_TIMEOUT_MS)
#include "adc_context.h"

#define LRADC_CTRL			0x00U
#define LRADC_INTC			0x04U
#define LRADC_INTS			0x08U
#define LRADC_DATA0			0x0cU

#define LRADC_CTRL_FIRST_CONVERT_DELAY	GENMASK(31, 24)
#define LRADC_CTRL_CHAN_SELECT		GENMASK(23, 22)
#define LRADC_CTRL_CONTINUE_TIME_SEL	GENMASK(19, 16)
#define LRADC_CTRL_KEY_MODE_SEL		GENMASK(13, 12)
#define LRADC_CTRL_LEVELA_B_CNT		GENMASK(11, 8)
#define LRADC_CTRL_HOLD_KEY_EN		BIT(7)
#define LRADC_CTRL_HOLD_EN		BIT(6)
#define LRADC_CTRL_LEVELB_VOL		GENMASK(5, 4)
#define LRADC_CTRL_SAMPLE_RATE		GENMASK(3, 2)
#define LRADC_CTRL_ENABLE		BIT(0)

/*
 * Continue mode, channel 0, 250 Hz, hold enabled.  DATA0 is updated
 * continuously and is read directly instead of waiting for a data-ready
 * interrupt.
 */
#define LRADC_CTRL_CONTINUE_MODE					\
	(FIELD_PREP(LRADC_CTRL_FIRST_CONVERT_DELAY, 1U) |		\
	 FIELD_PREP(LRADC_CTRL_KEY_MODE_SEL, 2U) |			\
	 FIELD_PREP(LRADC_CTRL_LEVELA_B_CNT, 1U) |			\
	 LRADC_CTRL_HOLD_EN | LRADC_CTRL_ENABLE)

#define LRADC_IRQ_ALL			GENMASK(4, 0)

#define LRADC_RESULT_MASK		GENMASK(5, 0)
#define LRADC_RESOLUTION		6U
#define LRADC_REFERENCE_MV		2000U

struct lradc_suniv_config {
	uintptr_t base;
};

struct lradc_suniv_data {
	struct adc_context ctx;
	const struct device *dev;
	uint16_t *buffer;
	uint16_t *repeat_buffer;
};

static void adc_context_start_sampling(struct adc_context *ctx)
{
	ARG_UNUSED(ctx);

	/* Continue mode is enabled once in init and keeps converting. */
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx,
					      bool repeat_sampling)
{
	struct lradc_suniv_data *data =
		CONTAINER_OF(ctx, struct lradc_suniv_data, ctx);

	if (repeat_sampling) {
		data->buffer = data->repeat_buffer;
	} else {
		data->buffer++;
	}
}

static int lradc_suniv_channel_setup(const struct device *dev,
				     const struct adc_channel_cfg *cfg)
{
	ARG_UNUSED(dev);

	if (cfg->channel_id != 0U) {
		return -ENOTSUP;
	}

	if (cfg->gain != ADC_GAIN_1 || cfg->reference != ADC_REF_INTERNAL ||
	    cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT || cfg->differential) {
		return -ENOTSUP;
	}

	return 0;
}

static int lradc_suniv_start_read(const struct device *dev,
				  const struct adc_sequence *sequence)
{
	const struct lradc_suniv_config *config = dev->config;
	struct lradc_suniv_data *data = dev->data;
	const struct adc_sequence_options *options = sequence->options;
	int ret;

	if (sequence->channels != BIT(0)) {
		return -EINVAL;
	}

	if (sequence->resolution != LRADC_RESOLUTION) {
		return -ENOTSUP;
	}

	if (sequence->buffer == NULL || !IS_ALIGNED(sequence->buffer, sizeof(uint16_t))) {
		return -EINVAL;
	}

	if (sequence->buffer_size < sizeof(uint16_t)) {
		return -ENOMEM;
	}

	if (sequence->oversampling != 0U ||
	    (options != NULL && (options->extra_samplings != 0U ||
				 options->interval_us != 0U ||
				 options->callback != NULL))) {
		return -ENOTSUP;
	}

	data->buffer = sequence->buffer;
	data->repeat_buffer = data->buffer;

	adc_context_start_read(&data->ctx, sequence);
	*data->buffer = sys_read32(config->base + LRADC_DATA0) & LRADC_RESULT_MASK;
	adc_context_on_sampling_done(&data->ctx, dev);

	ret = adc_context_wait_for_completion(&data->ctx);
	if (ret == -EAGAIN) {
		return -ETIMEDOUT;
	}

	return ret;
}

static int lradc_suniv_read(const struct device *dev,
			    const struct adc_sequence *sequence)
{
	struct lradc_suniv_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, false, NULL);
	ret = lradc_suniv_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}

#ifdef CONFIG_ADC_ASYNC
static int lradc_suniv_read_async(const struct device *dev,
				  const struct adc_sequence *sequence,
				  struct k_poll_signal *signal)
{
	struct lradc_suniv_data *data = dev->data;
	int ret;

	adc_context_lock(&data->ctx, true, signal);
	ret = lradc_suniv_start_read(dev, sequence);
	adc_context_release(&data->ctx, ret);

	return ret;
}
#endif /* CONFIG_ADC_ASYNC */

static int lradc_suniv_init(const struct device *dev)
{
	const struct lradc_suniv_config *config = dev->config;
	struct lradc_suniv_data *data = dev->data;

	data->dev = dev;
	adc_context_init(&data->ctx);

	/*
	 * adc_context_init() leaves the context lock taken.  Release it so
	 * the first adc_read() can acquire it.
	 */
	adc_context_unlock_unconditionally(&data->ctx);

	sys_write32(0, config->base + LRADC_CTRL);
	sys_write32(0, config->base + LRADC_INTC);
	sys_write32(LRADC_IRQ_ALL, config->base + LRADC_INTS);
	sys_write32(LRADC_CTRL_CONTINUE_MODE, config->base + LRADC_CTRL);

	return 0;
}

static DEVICE_API(adc, lradc_suniv_api) = {
	.channel_setup = lradc_suniv_channel_setup,
	.read = lradc_suniv_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = lradc_suniv_read_async,
#endif
	.ref_internal = LRADC_REFERENCE_MV,
};

#define LRADC_SUNIV_DEFINE(inst)						\
	static const struct lradc_suniv_config lradc_suniv_config_##inst = {	\
		.base = DT_INST_REG_ADDR(inst),					\
	};									\
	static struct lradc_suniv_data lradc_suniv_data_##inst;			\
	DEVICE_DT_INST_DEFINE(inst, lradc_suniv_init, NULL,			\
			      &lradc_suniv_data_##inst, &lradc_suniv_config_##inst, \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY,		\
			      &lradc_suniv_api);

DT_INST_FOREACH_STATUS_OKAY(LRADC_SUNIV_DEFINE)
