/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s / F1C200s) CIR receiver driver.
 *
 * The CIR block samples the demodulated IR input at ir_clk / 64 and stores
 * run-length coded pulse/space durations in a 64-byte RX FIFO.  The ISR
 * drains the FIFO into a software message queue; the system work queue
 * merges split runs, decodes NEC/NECX/NEC32 frames and reports scancodes
 * and optional key events through the Zephyr input subsystem.
 *
 * Register layout follows the F1C200s user manual chapter 7.6 and mainline
 * Linux drivers/media/rc/sunxi-cir.c.  The NEC state machine mirrors Linux
 * drivers/media/rc/ir-nec-decoder.c with the same timing tolerances.
 */

#define DT_DRV_COMPAT allwinner_suniv_cir

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/input/suniv_cir.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/input/input.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(cir_suniv, CONFIG_CIR_SUNIV_LOG_LEVEL);

/* Register map (manual 7.6.4). */
#define CIR_CTRL_REG		0x00U
#define CIR_RXCTL_REG		0x10U
#define CIR_RXFIFO_REG		0x20U
#define CIR_RXINT_REG		0x2cU
#define CIR_RXSTA_REG		0x30U
#define CIR_CFG_REG		0x34U

/* CIR_CTRL_REG */
#define CIR_CTRL_GEN		BIT(0)
#define CIR_CTRL_RXEN		BIT(1)
#define CIR_CTRL_MODE		(BIT(4) | BIT(5))

/* CIR_RXCTL_REG */
#define CIR_RXCTL_RPPI		BIT(2)

/* CIR_RXINT_REG */
#define CIR_RXINT_ROI_EN	BIT(0)
#define CIR_RXINT_RPEI_EN	BIT(1)
#define CIR_RXINT_RAI_EN	BIT(4)
#define CIR_RXINT_DRQ_EN	BIT(5)
#define CIR_RXINT_RAL_MASK	GENMASK(13, 8)

/* CIR_RXSTA_REG */
#define CIR_RXSTA_ROI		BIT(0)
#define CIR_RXSTA_RPE		BIT(1)
#define CIR_RXSTA_RA		BIT(4)
#define CIR_RXSTA_RAC_MASK	GENMASK(14, 8)
#define CIR_RXSTA_INT_MASK	(CIR_RXSTA_ROI | CIR_RXSTA_RPE | CIR_RXSTA_RA)

/* CIR_CFG_REG (sample clock select fixed to ir_clk / 64, SCS = 0). */
#define CIR_CFG_NTHR_MASK	GENMASK(7, 2)
#define CIR_CFG_ITHR_MASK	GENMASK(15, 8)

#define CIR_FIFO_DEPTH		64U
/* Interrupt when half of the FIFO is full (RAL = trigger - 1). */
#define CIR_RXINT_TRIGGER	(CIR_FIFO_DEPTH / 2U)
#define CIR_NOISE_MAX		61U
#define CIR_ITHR_MAX		255U

/* Software queue used between the ISR and the decoder work item. */
#define CIR_QUEUE_VALUE_MASK	0xffU
#define CIR_QUEUE_FLAG_RPE	BIT(8)
#define CIR_QUEUE_FLAG_ROI	BIT(9)

/* NEC timing in microseconds (Linux drivers/media/rc/ir-nec-decoder.c). */
#define NEC_UNIT_US		563U
#define NEC_HEADER_PULSE_US	(16U * NEC_UNIT_US)
#define NECX_HEADER_PULSE_US	(8U * NEC_UNIT_US)
#define NEC_HEADER_SPACE_US	(8U * NEC_UNIT_US)
#define NEC_REPEAT_SPACE_US	(4U * NEC_UNIT_US)
#define NEC_BIT_PULSE_US	(1U * NEC_UNIT_US)
#define NEC_BIT_0_SPACE_US	(1U * NEC_UNIT_US)
#define NEC_BIT_1_SPACE_US	(3U * NEC_UNIT_US)
#define NEC_TRAILER_PULSE_US	(1U * NEC_UNIT_US)
#define NEC_TRAILER_SPACE_US	(10U * NEC_UNIT_US)
#define NEC_NBITS		32U
#define NECX_REPEAT_BITS	1U
#define NEC_MAX_RUN_US		1000000U

enum nec_state {
	NEC_STATE_INACTIVE,
	NEC_STATE_HEADER_SPACE,
	NEC_STATE_BIT_PULSE,
	NEC_STATE_BIT_SPACE,
	NEC_STATE_TRAILER_PULSE,
	NEC_STATE_TRAILER_SPACE,
};

enum nec_result {
	NEC_RESULT_NONE = 0,
	NEC_RESULT_DATA,
	NEC_RESULT_REPEAT,
	NEC_RESULT_ERROR,
};

struct nec_decoder {
	enum nec_state state;
	uint8_t bytes[4];
	uint8_t count;
	bool is_nec_x;
	bool necx_repeat;
};

struct cir_suniv_config {
	uintptr_t base;
	const struct device *clock_dev;
	clock_control_subsys_t bus_clk;
	clock_control_subsys_t mod_clk;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	void (*irq_config)(void);
	const uint32_t *keymap;
	size_t keymap_len;
	uint32_t clock_frequency;
	uint32_t idle_timeout_us;
	uint32_t key_release_ms;
	uint8_t noise_threshold;
	bool rx_active_high;
};

struct cir_suniv_data {
	const struct device *dev;
	struct k_msgq msgq;
	uint32_t queue[CONFIG_CIR_SUNIV_QUEUE_DEPTH];
	struct k_work work;
	struct k_work_delayable release_work;
	atomic_t raw_bytes;
	atomic_t packets;
	atomic_t frames;
	atomic_t repeats;
	atomic_t errors;
	atomic_t overflows;
	atomic_t drops;
	atomic_t queue_lost;
	uint32_t clock_hz;
	/* Decoder state is owned by the system work queue. */
	struct nec_decoder nec;
	bool have_run;
	bool run_pulse;
	uint32_t run_us;
	bool last_scancode_valid;
	uint32_t last_scancode;
	bool key_held;
	uint16_t held_code;
};

#if defined(CONFIG_CIR_SUNIV_TRACE)
#define CIR_TRACE(...) LOG_INF(__VA_ARGS__)
#else
#define CIR_TRACE(...) do { } while (0)
#endif

#if defined(CONFIG_CIR_SUNIV_STATS)
#define CIR_STAT_INC(data, field) atomic_inc(&(data)->field)
#define CIR_STAT_ADD(data, field, value) atomic_add(&(data)->field, (value))
#else
#define CIR_STAT_INC(data, field) ((void)0)
#define CIR_STAT_ADD(data, field, value) ((void)0)
#endif

int suniv_cir_get_stats(const struct device *dev, struct suniv_cir_stats *stats)
{
#if defined(CONFIG_CIR_SUNIV_STATS)
	const struct cir_suniv_data *data;

	if (dev == NULL || dev->data == NULL || stats == NULL) {
		return -EINVAL;
	}

	data = dev->data;
	stats->raw_bytes = (uint32_t)atomic_get(&data->raw_bytes);
	stats->packets = (uint32_t)atomic_get(&data->packets);
	stats->frames = (uint32_t)atomic_get(&data->frames);
	stats->repeats = (uint32_t)atomic_get(&data->repeats);
	stats->errors = (uint32_t)atomic_get(&data->errors);
	stats->overflows = (uint32_t)atomic_get(&data->overflows);
	stats->drops = (uint32_t)atomic_get(&data->drops);
	stats->last_scancode = data->last_scancode;

	return 0;
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(stats);

	return -ENOTSUP;
#endif
}

static uint16_t cir_lookup_key(const struct cir_suniv_config *cfg, uint32_t scancode)
{
	for (size_t i = 0U; i + 1U < cfg->keymap_len; i += 2U) {
		if (cfg->keymap[i] == scancode) {
			return (uint16_t)cfg->keymap[i + 1U];
		}
	}

	return 0U;
}

static void cir_report_event(const struct device *dev, uint8_t type, uint16_t code,
			     int32_t value, bool sync)
{
	int ret = input_report(dev, type, code, value, sync, K_FOREVER);

	if (ret < 0) {
		LOG_WRN("input event type %u code %u dropped (%d)", type, code, ret);
	}
}

static void cir_report_frame(const struct device *dev, uint32_t scancode)
{
	const struct cir_suniv_config *cfg = dev->config;
	struct cir_suniv_data *data = dev->data;
	uint16_t code = cir_lookup_key(cfg, scancode);

	if (data->key_held && (code == 0U || data->held_code != code)) {
		cir_report_event(dev, INPUT_EV_KEY, data->held_code, 0, true);
		data->key_held = false;
		(void)k_work_cancel_delayable(&data->release_work);
	}

	data->last_scancode = scancode;
	data->last_scancode_valid = true;

	CIR_TRACE("frame scancode 0x%08x key %u", scancode, code);
	cir_report_event(dev, INPUT_EV_MSC, INPUT_MSC_SCAN, (int32_t)scancode,
			 code == 0U);

	if (code != 0U) {
		cir_report_event(dev, INPUT_EV_KEY, code, 1, true);
		data->held_code = code;
		data->key_held = true;
		(void)k_work_schedule(&data->release_work,
				      K_MSEC(cfg->key_release_ms));
	}
}

static void cir_report_repeat(const struct device *dev)
{
	const struct cir_suniv_config *cfg = dev->config;
	struct cir_suniv_data *data = dev->data;

	if (!data->last_scancode_valid) {
		CIR_TRACE("orphan repeat frame ignored");
		return;
	}

	CIR_TRACE("repeat scancode 0x%08x", data->last_scancode);
	cir_report_event(dev, INPUT_EV_MSC, INPUT_MSC_SCAN,
			 (int32_t)data->last_scancode, !data->key_held);

	if (data->key_held) {
		cir_report_event(dev, INPUT_EV_KEY, data->held_code, 1, true);
		(void)k_work_schedule(&data->release_work,
				      K_MSEC(cfg->key_release_ms));
	}
}

static void cir_suniv_release_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct cir_suniv_data *data = CONTAINER_OF(dwork, struct cir_suniv_data,
						   release_work);

	if (!data->key_held) {
		return;
	}

	cir_report_event(data->dev, INPUT_EV_KEY, data->held_code, 0, true);
	data->key_held = false;
}

static void nec_reset(struct nec_decoder *dec)
{
	dec->state = NEC_STATE_INACTIVE;
	dec->count = 0U;
	dec->is_nec_x = false;
	dec->necx_repeat = false;
}

static bool nec_in_margin(uint32_t duration_us, uint32_t nominal_us, uint32_t margin_us)
{
	return duration_us > (nominal_us - margin_us) &&
	       duration_us < (nominal_us + margin_us);
}

static bool nec_geq_margin(uint32_t duration_us, uint32_t nominal_us, uint32_t margin_us)
{
	return duration_us > (nominal_us - margin_us);
}

/*
 * Feed one pulse or space event to the NEC state machine.  Returns
 * NEC_RESULT_DATA with *scancode set (rc-core encoding), NEC_RESULT_REPEAT
 * for a repeat frame, NEC_RESULT_ERROR for a framing violation or
 * NEC_RESULT_NONE while a frame is still in progress.
 */
static enum nec_result nec_feed(struct nec_decoder *dec, bool pulse,
				uint32_t duration_us, uint32_t *scancode)
{
	uint8_t address;
	uint8_t not_address;
	uint8_t command;
	uint8_t not_command;

	switch (dec->state) {
	case NEC_STATE_INACTIVE:
		if (!pulse) {
			return NEC_RESULT_NONE;
		}
		if (nec_in_margin(duration_us, NEC_HEADER_PULSE_US, NEC_UNIT_US * 2U)) {
			dec->is_nec_x = false;
			dec->necx_repeat = false;
		} else if (nec_in_margin(duration_us, NECX_HEADER_PULSE_US,
					 NEC_UNIT_US / 2U)) {
			dec->is_nec_x = true;
		} else {
			return NEC_RESULT_NONE;
		}
		dec->count = 0U;
		dec->bytes[0] = 0U;
		dec->bytes[1] = 0U;
		dec->bytes[2] = 0U;
		dec->bytes[3] = 0U;
		dec->state = NEC_STATE_HEADER_SPACE;
		return NEC_RESULT_NONE;

	case NEC_STATE_HEADER_SPACE:
		if (pulse) {
			break;
		}
		if (nec_in_margin(duration_us, NEC_HEADER_SPACE_US, NEC_UNIT_US)) {
			dec->state = NEC_STATE_BIT_PULSE;
			return NEC_RESULT_NONE;
		}
		if (nec_in_margin(duration_us, NEC_REPEAT_SPACE_US, NEC_UNIT_US / 2U)) {
			dec->state = NEC_STATE_TRAILER_PULSE;
			return NEC_RESULT_NONE;
		}
		break;

	case NEC_STATE_BIT_PULSE:
		if (!pulse ||
		    !nec_in_margin(duration_us, NEC_BIT_PULSE_US, NEC_UNIT_US / 2U)) {
			break;
		}
		dec->state = NEC_STATE_BIT_SPACE;
		return NEC_RESULT_NONE;

	case NEC_STATE_BIT_SPACE:
		if (pulse) {
			break;
		}
		if (dec->necx_repeat && dec->count == NECX_REPEAT_BITS &&
		    nec_geq_margin(duration_us, NEC_TRAILER_SPACE_US,
				   NEC_UNIT_US / 2U)) {
			dec->state = NEC_STATE_INACTIVE;
			return NEC_RESULT_REPEAT;
		}
		if (dec->count > NECX_REPEAT_BITS) {
			dec->necx_repeat = false;
		}
		if (nec_in_margin(duration_us, NEC_BIT_1_SPACE_US, NEC_UNIT_US / 2U)) {
			dec->bytes[dec->count >> 3] |= BIT(dec->count & 7U);
		} else if (!nec_in_margin(duration_us, NEC_BIT_0_SPACE_US,
					  NEC_UNIT_US / 2U)) {
			break;
		}
		dec->count++;
		dec->state = (dec->count == NEC_NBITS) ? NEC_STATE_TRAILER_PULSE :
							 NEC_STATE_BIT_PULSE;
		return NEC_RESULT_NONE;

	case NEC_STATE_TRAILER_PULSE:
		if (!pulse ||
		    !nec_in_margin(duration_us, NEC_TRAILER_PULSE_US,
				   NEC_UNIT_US / 2U)) {
			break;
		}
		dec->state = NEC_STATE_TRAILER_SPACE;
		return NEC_RESULT_NONE;

	case NEC_STATE_TRAILER_SPACE:
		if (pulse ||
		    !nec_geq_margin(duration_us, NEC_TRAILER_SPACE_US,
				    NEC_UNIT_US / 2U)) {
			break;
		}
		dec->state = NEC_STATE_INACTIVE;
		if (dec->count != NEC_NBITS) {
			return (dec->count == 0U) ? NEC_RESULT_REPEAT :
						    NEC_RESULT_ERROR;
		}
		address = dec->bytes[0];
		not_address = dec->bytes[1];
		command = dec->bytes[2];
		not_command = dec->bytes[3];
		if (dec->is_nec_x) {
			dec->necx_repeat = true;
		}
		if ((uint8_t)(command ^ not_command) != 0xffU) {
			/* NEC transport with modified (NEC32) encoding. */
			*scancode = ((uint32_t)not_address << 24) |
				    ((uint32_t)address << 16) |
				    ((uint32_t)not_command << 8) | command;
		} else if ((uint8_t)(address ^ not_address) != 0xffU) {
			/* Extended NEC: 16-bit address, 8-bit command. */
			*scancode = ((uint32_t)address << 16) |
				    ((uint32_t)not_address << 8) | command;
		} else {
			*scancode = ((uint32_t)address << 8) | command;
		}
		return NEC_RESULT_DATA;

	default:
		break;
	}

	dec->state = NEC_STATE_INACTIVE;
	return NEC_RESULT_ERROR;
}

static void cir_feed_run(struct cir_suniv_data *data, bool pulse, uint32_t duration_us)
{
	uint32_t scancode = 0U;
	enum nec_result result;

	CIR_TRACE("%s %u us", pulse ? "pulse" : "space", duration_us);
	result = nec_feed(&data->nec, pulse, duration_us, &scancode);

	switch (result) {
	case NEC_RESULT_NONE:
		break;
	case NEC_RESULT_DATA:
		CIR_STAT_INC(data, frames);
		cir_report_frame(data->dev, scancode);
		break;
	case NEC_RESULT_REPEAT:
		CIR_STAT_INC(data, repeats);
		cir_report_repeat(data->dev);
		break;
	case NEC_RESULT_ERROR:
		CIR_STAT_INC(data, errors);
		CIR_TRACE("decode error, resynchronizing");
		break;
	}
}

static void cir_flush_run(struct cir_suniv_data *data)
{
	if (!data->have_run) {
		return;
	}

	data->have_run = false;
	cir_feed_run(data, data->run_pulse, data->run_us);
}

static void cir_decode_reset(struct cir_suniv_data *data)
{
	data->have_run = false;
	nec_reset(&data->nec);
}

static void cir_end_of_packet(struct cir_suniv_data *data)
{
	cir_flush_run(data);
	if (data->nec.state != NEC_STATE_INACTIVE) {
		CIR_STAT_INC(data, errors);
		CIR_TRACE("truncated frame at RPE");
		nec_reset(&data->nec);
	}
}

static void cir_decode_byte(struct cir_suniv_data *data, uint8_t value)
{
	bool pulse = (value & 0x80U) != 0U;
	uint32_t samples = (uint32_t)(value & 0x7fU) + 1U;
	uint64_t scaled = (uint64_t)samples * 64U * USEC_PER_SEC;
	uint32_t duration_us = (uint32_t)((scaled + data->clock_hz / 2U) /
					  data->clock_hz);

	if (!data->have_run) {
		data->have_run = true;
		data->run_pulse = pulse;
		data->run_us = duration_us;
		return;
	}

	if (data->run_pulse == pulse) {
		if (data->run_us > NEC_MAX_RUN_US - duration_us) {
			data->run_us = NEC_MAX_RUN_US;
		} else {
			data->run_us += duration_us;
		}
		return;
	}

	{
		bool run_pulse = data->run_pulse;
		uint32_t run_us = data->run_us;

		data->run_pulse = pulse;
		data->run_us = duration_us;
		cir_feed_run(data, run_pulse, run_us);
	}
}

static void cir_suniv_work(struct k_work *work)
{
	struct cir_suniv_data *data = CONTAINER_OF(work, struct cir_suniv_data, work);
	uint32_t item;

	while (k_msgq_get(&data->msgq, &item, K_NO_WAIT) == 0) {
		if ((item & CIR_QUEUE_FLAG_ROI) != 0U) {
			CIR_TRACE("FIFO overrun, decoder reset");
			cir_decode_reset(data);
		} else if ((item & CIR_QUEUE_FLAG_RPE) != 0U) {
			cir_end_of_packet(data);
		} else {
			cir_decode_byte(data, (uint8_t)(item & CIR_QUEUE_VALUE_MASK));
		}
	}

	if (atomic_cas(&data->queue_lost, 1, 0)) {
		CIR_TRACE("software queue overflow, decoder reset");
		cir_decode_reset(data);
	}
}

static void cir_queue_put(struct cir_suniv_data *data, uint32_t item)
{
	if (k_msgq_put(&data->msgq, &item, K_NO_WAIT) != 0) {
		CIR_STAT_INC(data, drops);
		atomic_set(&data->queue_lost, 1);
	}
}

static void cir_suniv_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct cir_suniv_config *cfg = dev->config;
	struct cir_suniv_data *data = dev->data;
	bool activity = false;

	/* Bound the drain loop against a stuck status level. */
	for (uint32_t iter = 0U; iter < 16U; iter++) {
		uint32_t status = sys_read32(cfg->base + CIR_RXSTA_REG);
		uint32_t flags = status & CIR_RXSTA_INT_MASK;
		uint32_t count = FIELD_GET(CIR_RXSTA_RAC_MASK, status);

		if (flags == 0U && count == 0U) {
			break;
		}

		if (flags != 0U) {
			sys_write32(flags, cfg->base + CIR_RXSTA_REG);
		}

		if (count > CIR_FIFO_DEPTH) {
			count = CIR_FIFO_DEPTH;
		}
		for (uint32_t i = 0U; i < count; i++) {
			uint8_t value = sys_read8(cfg->base + CIR_RXFIFO_REG);

			cir_queue_put(data, (uint32_t)value);
			activity = true;
		}
		if (count != 0U) {
			CIR_STAT_ADD(data, raw_bytes, (int32_t)count);
		}

		if ((flags & CIR_RXSTA_RPE) != 0U) {
			cir_queue_put(data, CIR_QUEUE_FLAG_RPE);
			CIR_STAT_INC(data, packets);
			activity = true;
		}
		if ((flags & CIR_RXSTA_ROI) != 0U) {
			cir_queue_put(data, CIR_QUEUE_FLAG_ROI);
			CIR_STAT_INC(data, overflows);
			activity = true;
		}
	}

	if (activity) {
		(void)k_work_submit(&data->work);
	}
}

static int cir_suniv_calc_ithr(uint32_t rate_hz, uint32_t timeout_us, uint32_t *ithr)
{
	/* ITHR unit is 128 sample clocks; one sample clock is ir_clk / 64. */
	const uint64_t unit_den = 128ULL * 64ULL * USEC_PER_SEC;
	uint64_t units = ((uint64_t)timeout_us * rate_hz + unit_den - 1U) / unit_den;

	if (units == 0U) {
		return -EINVAL;
	}
	if (units > (uint64_t)CIR_ITHR_MAX + 1U) {
		return -ERANGE;
	}

	*ithr = (uint32_t)units - 1U;
	return 0;
}

static int cir_suniv_init(const struct device *dev)
{
	const struct cir_suniv_config *cfg = dev->config;
	struct cir_suniv_data *data = dev->data;
	uint32_t rate_hz = 0U;
	uint32_t ithr = 0U;
	uint32_t rxint;
	int ret;

	data->dev = dev;
	nec_reset(&data->nec);
	k_msgq_init(&data->msgq, (char *)data->queue, sizeof(data->queue[0]),
		    ARRAY_SIZE(data->queue));
	k_work_init(&data->work, cir_suniv_work);
	k_work_init_delayable(&data->release_work, cir_suniv_release_work);

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock controller is not ready");
		return -ENODEV;
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("pinctrl setup failed (%d)", ret);
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->bus_clk);
	if (ret != 0) {
		LOG_ERR("bus clock enable failed (%d)", ret);
		return ret;
	}

	ret = clock_control_set_rate(cfg->clock_dev, cfg->mod_clk,
				     (clock_control_subsys_rate_t)cfg->clock_frequency);
	if (ret != 0) {
		LOG_ERR("module clock %u Hz not set (%d)", cfg->clock_frequency, ret);
		goto err_bus;
	}

	ret = clock_control_get_rate(cfg->clock_dev, cfg->mod_clk, &rate_hz);
	if (ret != 0 || rate_hz == 0U) {
		LOG_ERR("module clock rate read failed (%d)", ret);
		ret = (ret != 0) ? ret : -EIO;
		goto err_mod;
	}
	data->clock_hz = rate_hz;

	ret = cir_suniv_calc_ithr(rate_hz, cfg->idle_timeout_us, &ithr);
	if (ret != 0) {
		LOG_ERR("idle timeout %u us out of range at %u Hz (%d)",
			cfg->idle_timeout_us, rate_hz, ret);
		goto err_mod;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->mod_clk);
	if (ret != 0) {
		LOG_ERR("module clock enable failed (%d)", ret);
		goto err_mod;
	}

	ret = reset_line_toggle_dt(&cfg->reset);
	if (ret != 0) {
		LOG_ERR("reset release failed (%d)", ret);
		goto err_mod;
	}

	/* Keep the block disabled while programming the receive path. */
	sys_write32(CIR_CTRL_MODE, cfg->base + CIR_CTRL_REG);
	sys_write32(cfg->rx_active_high ? 0U : CIR_RXCTL_RPPI,
		    cfg->base + CIR_RXCTL_REG);
	sys_write32(FIELD_PREP(CIR_CFG_NTHR_MASK, cfg->noise_threshold) |
		    FIELD_PREP(CIR_CFG_ITHR_MASK, ithr),
		    cfg->base + CIR_CFG_REG);
	sys_write32(CIR_RXSTA_INT_MASK, cfg->base + CIR_RXSTA_REG);

	rxint = CIR_RXINT_ROI_EN | CIR_RXINT_RPEI_EN | CIR_RXINT_RAI_EN |
		FIELD_PREP(CIR_RXINT_RAL_MASK, CIR_RXINT_TRIGGER - 1U);
	sys_write32(rxint, cfg->base + CIR_RXINT_REG);

	cfg->irq_config();
	sys_write32(CIR_CTRL_MODE | CIR_CTRL_GEN | CIR_CTRL_RXEN,
		    cfg->base + CIR_CTRL_REG);

	LOG_INF("ready: ir_clk %u Hz, sample %u ns, timeout %u us (ITHR %u), %s",
		rate_hz, (uint32_t)(64ULL * NSEC_PER_SEC / rate_hz),
		(uint32_t)((uint64_t)(ithr + 1U) * 128ULL * 64ULL * USEC_PER_SEC /
			   rate_hz),
		ithr, cfg->rx_active_high ? "active-high" : "active-low");

	return 0;

err_mod:
	(void)clock_control_off(cfg->clock_dev, cfg->mod_clk);
err_bus:
	(void)clock_control_off(cfg->clock_dev, cfg->bus_clk);
	return ret;
}

#define CIR_SUNIV_IRQ_CONFIG(inst)						\
	static void cir_irq_config_##inst(void)					\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority),	\
			    cir_suniv_isr, DEVICE_DT_INST_GET(inst), 0);	\
		irq_enable(DT_INST_IRQN(inst));					\
	}

#define CIR_SUNIV_DEFINE(inst)							\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, keymap),				\
		   (static const uint32_t cir_keymap_##inst[] =			\
			DT_INST_PROP(inst, keymap);))				\
	CIR_SUNIV_IRQ_CONFIG(inst)						\
	PINCTRL_DT_INST_DEFINE(inst);						\
	BUILD_ASSERT((DT_INST_PROP_LEN_OR(inst, keymap, 0) % 2U) == 0U,		\
		     "CIR keymap must contain scancode/keycode pairs");		\
	BUILD_ASSERT(DT_INST_PROP(inst, allwinner_noise_threshold) <= CIR_NOISE_MAX, \
		     "CIR noise threshold must be 0..61 sample clocks");	\
	static const struct cir_suniv_config cir_config_##inst = {		\
		.base = DT_INST_REG_ADDR(inst),					\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(inst, bus)), \
		.bus_clk = (clock_control_subsys_t)				\
			DT_INST_CLOCKS_CELL_BY_NAME(inst, bus, clkid),		\
		.mod_clk = (clock_control_subsys_t)				\
			DT_INST_CLOCKS_CELL_BY_NAME(inst, mod, clkid),		\
		.reset = RESET_DT_SPEC_INST_GET(inst),				\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),			\
		.irq_config = cir_irq_config_##inst,				\
		.keymap = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, keymap),	\
				      (cir_keymap_##inst), (NULL)),		\
		.keymap_len = DT_INST_PROP_LEN_OR(inst, keymap, 0),		\
		.clock_frequency = DT_INST_PROP(inst, clock_frequency),		\
		.idle_timeout_us = DT_INST_PROP(inst, allwinner_idle_timeout_us), \
		.key_release_ms = DT_INST_PROP(inst, allwinner_key_release_ms),	\
		.noise_threshold = DT_INST_PROP(inst, allwinner_noise_threshold), \
		.rx_active_high = DT_INST_PROP(inst, allwinner_rx_active_high),	\
	};									\
	static struct cir_suniv_data cir_data_##inst;				\
	DEVICE_DT_INST_DEFINE(inst, cir_suniv_init, NULL,			\
			      &cir_data_##inst, &cir_config_##inst,		\
			      POST_KERNEL, CONFIG_CIR_SUNIV_INIT_PRIORITY,	\
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(CIR_SUNIV_DEFINE)
