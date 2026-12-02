/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv TWI (I2C) controller driver.
 *
 * The controller is interrupt driven: each START, address and data byte
 * raises INT_FLAG and holds SCL low until software writes the next action and
 * clears INT_FLAG (write 0 on suniv). The driver keeps one transfer engine
 * shared by the synchronous and callback APIs; the ISR only performs short
 * register actions, while bus recovery and timeout handling run from the
 * system work queue.
 */

#define DT_DRV_COMPAT allwinner_suniv_twi

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define TWI_ADDR     0x00U
#define TWI_XADDR    0x04U
#define TWI_DATA     0x08U
#define TWI_CTL      0x0cU
#define TWI_STATUS   0x10U
#define TWI_CLK      0x14U
#define TWI_SRST     0x18U
#define TWI_EFR      0x1cU
#define TWI_LCR      0x20U

#define CTL_ACK      BIT(2)
#define CTL_IF       BIT(3)
#define CTL_STOP     BIT(4)
#define CTL_START    BIT(5)
#define CTL_EN       BIT(6)
#define CTL_INT_EN   BIT(7)

#define LCR_SDA_EN    BIT(0)
#define LCR_SDA_CTL   BIT(1)
#define LCR_SCL_EN    BIT(2)
#define LCR_SCL_CTL   BIT(3)
#define LCR_SDA_STATE BIT(4)
#define LCR_SCL_STATE BIT(5)

#define STATUS_BUS_ERROR   0x00U
#define STATUS_START       0x08U
#define STATUS_RESTART     0x10U
#define STATUS_ADDR_W      0x18U
#define STATUS_ADDR_W_NAK  0x20U
#define STATUS_DATA_W      0x28U
#define STATUS_DATA_W_NAK  0x30U
#define STATUS_ARB_LOST    0x38U
#define STATUS_ADDR_R      0x40U
#define STATUS_ADDR_R_NAK  0x48U
#define STATUS_DATA_R      0x50U
#define STATUS_DATA_R_NAK  0x58U

#define TWI_RECOVERY_CLOCKS 9U

struct suniv_i2c_config {
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	struct reset_dt_spec reset;
	uintptr_t base;
	uint32_t bitrate;
};

struct suniv_i2c_data {
	struct k_spinlock lock;
	struct k_sem ownership;
	struct k_sem sync_done;
	struct k_work_delayable timeout_work;
	struct k_work abort_work;
	const struct device *dev;
	struct i2c_msg *msgs;
	i2c_callback_t callback;
	void *userdata;
	uint32_t last_progress_cycles;
	uint32_t input_hz;
	uint32_t speed_hz;
	uint32_t timeout_ms;
	uint16_t addr;
	int result;
	int abort_result;
	uint8_t num_msgs;
	uint8_t msg_index;
	size_t byte_index;
	bool busy;
	bool done;
	bool aborting;
	bool recovery_started;
	bool async;
};

static inline uint32_t suniv_i2c_read(const struct device *dev, uint32_t reg)
{
	const struct suniv_i2c_config *cfg = dev->config;

	return sys_read32(cfg->base + reg);
}

static inline void suniv_i2c_write(const struct device *dev, uint32_t reg,
				   uint32_t value)
{
	const struct suniv_i2c_config *cfg = dev->config;

	sys_write32(value, cfg->base + reg);
}

static bool suniv_i2c_lines_idle(const struct device *dev)
{
	uint32_t lcr = suniv_i2c_read(dev, TWI_LCR);

	return (lcr & (LCR_SDA_STATE | LCR_SCL_STATE)) ==
	       (LCR_SDA_STATE | LCR_SCL_STATE);
}

static int suniv_i2c_status_error(uint8_t status)
{
	switch (status) {
	case STATUS_ADDR_W_NAK:
	case STATUS_DATA_W_NAK:
	case STATUS_ADDR_R_NAK:
		return -EIO;
	case STATUS_ARB_LOST:
		return -EAGAIN;
	default:
		return -EIO;
	}
}

static int suniv_i2c_clock_divider(uint32_t input_hz, uint32_t target_hz,
				   uint8_t *m, uint8_t *n)
{
	uint32_t best_delta = UINT32_MAX;
	uint8_t best_m = 0U;
	uint8_t best_n = 0U;

	for (uint8_t candidate_n = 0U; candidate_n <= 7U; candidate_n++) {
		uint32_t divisor = BIT(candidate_n);

		for (uint8_t candidate_m = 0U; candidate_m <= 15U;
		     candidate_m++) {
			uint32_t rate = input_hz /
					(10U * (candidate_m + 1U) * divisor);
			uint32_t delta;

			if (rate == 0U || rate > target_hz) {
				continue;
			}
			delta = target_hz - rate;
			if (delta < best_delta) {
				best_delta = delta;
				best_m = candidate_m;
				best_n = candidate_n;
			}
		}
	}

	if (best_delta == UINT32_MAX) {
		return -ERANGE;
	}

	*m = best_m;
	*n = best_n;
	return 0;
}

static int suniv_i2c_reset(const struct device *dev)
{
	suniv_i2c_write(dev, TWI_SRST, 1U);

	for (uint32_t elapsed = 0; elapsed < CONFIG_I2C_SUNIV_TIMEOUT_MS;
	     elapsed++) {
		if ((suniv_i2c_read(dev, TWI_SRST) & 1U) == 0U) {
			return 0;
		}
		k_busy_wait(1000);
	}

	return -ETIMEDOUT;
}

/* Thread context only: uses k_busy_wait and is called with ownership held. */
static int suniv_i2c_program_speed(const struct device *dev, uint32_t hz)
{
	struct suniv_i2c_data *data = dev->data;
	uint8_t m;
	uint8_t n;
	int ret;

	if (hz != 100000U && hz != 400000U) {
		return -ENOTSUP;
	}

	ret = suniv_i2c_clock_divider(data->input_hz, hz, &m, &n);
	if (ret != 0) {
		return ret;
	}

	ret = suniv_i2c_reset(dev);
	if (ret != 0) {
		return ret;
	}

	suniv_i2c_write(dev, TWI_EFR, 0U);
	suniv_i2c_write(dev, TWI_CLK, ((uint32_t)m << 3) | n);
	suniv_i2c_write(dev, TWI_ADDR, 0U);
	suniv_i2c_write(dev, TWI_XADDR, 0U);
	/* Park the controller with a STOP; the first START clears M_STP. */
	suniv_i2c_write(dev, TWI_CTL, CTL_EN | CTL_STOP);
	k_busy_wait(1000);
	data->speed_hz = hz;

	return 0;
}

/* Thread context only: bit-bangs the recovery clocks and reinitializes. */
static int suniv_i2c_recover_hw(const struct device *dev)
{
	struct suniv_i2c_data *data = dev->data;
	uint32_t lcr;
	bool scl_released = true;
	int ret;

	/* Disconnect the state machine and take software control of both lines. */
	suniv_i2c_write(dev, TWI_CTL, 0U);
	lcr = suniv_i2c_read(dev, TWI_LCR);
	lcr &= ~(LCR_SDA_EN | LCR_SCL_EN);
	lcr |= LCR_SDA_CTL | LCR_SCL_CTL;
	suniv_i2c_write(dev, TWI_LCR, lcr);

	lcr |= LCR_SCL_EN | LCR_SCL_CTL;
	suniv_i2c_write(dev, TWI_LCR, lcr);
	k_busy_wait(1000);

	if ((suniv_i2c_read(dev, TWI_LCR) & LCR_SCL_STATE) == 0U) {
		scl_released = false;
	} else {
		for (uint32_t clock = 0U;
		     clock < TWI_RECOVERY_CLOCKS &&
		     (suniv_i2c_read(dev, TWI_LCR) & LCR_SDA_STATE) == 0U;
		     clock++) {
			lcr &= ~LCR_SCL_CTL;
			suniv_i2c_write(dev, TWI_LCR, lcr);
			k_busy_wait(1000);
			lcr |= LCR_SCL_CTL;
			suniv_i2c_write(dev, TWI_LCR, lcr);
			k_busy_wait(1000);

			if ((suniv_i2c_read(dev, TWI_LCR) &
			     LCR_SCL_STATE) == 0U) {
				scl_released = false;
				break;
			}
		}
	}

	if (scl_released &&
	    (suniv_i2c_read(dev, TWI_LCR) & LCR_SDA_STATE) != 0U) {
		/* Generate a STOP: SDA low, SCL high, then release SDA. */
		lcr |= LCR_SDA_EN;
		lcr &= ~(LCR_SDA_CTL | LCR_SCL_CTL);
		suniv_i2c_write(dev, TWI_LCR, lcr);
		k_busy_wait(1000);
		lcr |= LCR_SCL_CTL;
		suniv_i2c_write(dev, TWI_LCR, lcr);
		k_busy_wait(1000);
		lcr |= LCR_SDA_CTL;
		suniv_i2c_write(dev, TWI_LCR, lcr);
		k_busy_wait(1000);
	}

	lcr &= ~(LCR_SDA_EN | LCR_SCL_EN);
	lcr |= LCR_SDA_CTL | LCR_SCL_CTL;
	suniv_i2c_write(dev, TWI_LCR, lcr);
	k_busy_wait(1000);

	ret = suniv_i2c_program_speed(dev, data->speed_hz);
	if (ret != 0) {
		return ret;
	}

	return suniv_i2c_lines_idle(dev) ? 0 : -EIO;
}

static void suniv_i2c_complete(const struct device *dev, int result)
{
	struct suniv_i2c_data *data = dev->data;
	k_spinlock_key_t key;
	i2c_callback_t callback;
	void *userdata;
	bool async;

	key = k_spin_lock(&data->lock);
	if (!data->busy || data->done) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	data->done = true;
	data->busy = false;
	data->result = result;
	data->aborting = false;
	callback = data->callback;
	userdata = data->userdata;
	async = data->async;
	data->callback = NULL;
	data->userdata = NULL;
	data->msgs = NULL;
	k_spin_unlock(&data->lock, key);

	(void)k_work_cancel_delayable(&data->timeout_work);

	if (!async) {
		/* The synchronous caller keeps ownership until it has read the
		 * result, so configure/recover cannot race with the return.
		 */
		k_sem_give(&data->sync_done);
		return;
	}

	k_sem_give(&data->ownership);
	if (callback != NULL) {
		callback(dev, result, userdata);
	}
}

static enum {
	SUNIV_FLOW_CONTINUE,
	SUNIV_FLOW_DONE,
} suniv_i2c_next_message(const struct device *dev)
{
	struct suniv_i2c_data *data = dev->data;
	const struct i2c_msg *previous = &data->msgs[data->msg_index];
	uint32_t ctl;

	data->msg_index++;
	data->byte_index = 0U;

	if (data->msg_index >= data->num_msgs) {
		suniv_i2c_write(dev, TWI_CTL, CTL_EN | CTL_STOP);
		return SUNIV_FLOW_DONE;
	}

	ctl = CTL_EN | CTL_INT_EN | CTL_ACK | CTL_START;
	if (i2c_is_stop_op(previous)) {
		/* The controller sends the STOP first, then the START. */
		ctl |= CTL_STOP;
	}
	suniv_i2c_write(dev, TWI_CTL, ctl);

	return SUNIV_FLOW_CONTINUE;
}

static void suniv_i2c_send_address(const struct device *dev)
{
	struct suniv_i2c_data *data = dev->data;
	const struct i2c_msg *msg = &data->msgs[data->msg_index];
	uint32_t value = ((uint32_t)data->addr << 1) |
			 (i2c_is_read_op(msg) ? 1U : 0U);

	suniv_i2c_write(dev, TWI_DATA, value);
	/* Clear INT_FLAG (write 0) and release SCL for the address byte. */
	suniv_i2c_write(dev, TWI_CTL, CTL_EN | CTL_INT_EN | CTL_ACK);
}

static void suniv_i2c_timeout_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct suniv_i2c_data *data =
		CONTAINER_OF(dwork, struct suniv_i2c_data, timeout_work);
	const struct device *dev = data->dev;
	k_spinlock_key_t key;
	uint32_t elapsed_cycles;
	uint32_t timeout_cycles;
	uint32_t remaining_ms;

	key = k_spin_lock(&data->lock);
	if (!data->busy || data->done || data->aborting) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	elapsed_cycles = k_cycle_get_32() - data->last_progress_cycles;
	timeout_cycles = k_ms_to_cyc_ceil32(data->timeout_ms);
	if (elapsed_cycles < timeout_cycles) {
		remaining_ms = k_cyc_to_ms_ceil32(timeout_cycles -
						 elapsed_cycles);
		if (remaining_ms == 0U) {
			remaining_ms = 1U;
		}
		k_spin_unlock(&data->lock, key);
		(void)k_work_reschedule(dwork, K_MSEC(remaining_ms));
		return;
	}

	data->aborting = true;
	data->recovery_started = true;
	data->abort_result = -ETIMEDOUT;
	/* Disconnect the controller; recovery runs below in thread context. */
	suniv_i2c_write(dev, TWI_CTL, 0U);
	k_spin_unlock(&data->lock, key);

	(void)suniv_i2c_recover_hw(dev);
	suniv_i2c_complete(dev, -ETIMEDOUT);
}

static void suniv_i2c_abort_work(struct k_work *work)
{
	struct suniv_i2c_data *data =
		CONTAINER_OF(work, struct suniv_i2c_data, abort_work);
	const struct device *dev = data->dev;
	k_spinlock_key_t key;
	int result;

	key = k_spin_lock(&data->lock);
	if (!data->busy || data->done || !data->aborting ||
	    data->recovery_started) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	data->recovery_started = true;
	result = data->abort_result;
	k_spin_unlock(&data->lock, key);

	(void)suniv_i2c_recover_hw(dev);
	suniv_i2c_complete(dev, result);
}

static void suniv_i2c_isr(const void *arg)
{
	const struct device *dev = arg;
	struct suniv_i2c_data *data = dev->data;
	const struct i2c_msg *msg;
	k_spinlock_key_t key;
	uint32_t ctl;
	uint8_t status;
	int result = 0;
	bool done = false;
	bool abort = false;

	key = k_spin_lock(&data->lock);

	ctl = suniv_i2c_read(dev, TWI_CTL);
	if ((ctl & CTL_IF) == 0U) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	if (!data->busy || data->done || data->aborting) {
		/* No active transfer (or an abort owns the controller). */
		suniv_i2c_write(dev, TWI_CTL, 0U);
		k_spin_unlock(&data->lock, key);
		return;
	}

	if (data->msg_index >= data->num_msgs) {
		/* Defensive guard; completion should already have run. */
		suniv_i2c_write(dev, TWI_CTL, CTL_EN | CTL_STOP);
		k_spin_unlock(&data->lock, key);
		suniv_i2c_complete(dev, -EIO);
		return;
	}

	status = (uint8_t)suniv_i2c_read(dev, TWI_STATUS);
	data->last_progress_cycles = k_cycle_get_32();
	msg = &data->msgs[data->msg_index];

	switch (status) {
	case STATUS_START:
	case STATUS_RESTART:
		suniv_i2c_send_address(dev);
		break;

	case STATUS_ADDR_W:
		if (msg->len == 0U) {
			if (suniv_i2c_next_message(dev) == SUNIV_FLOW_DONE) {
				done = true;
			}
			break;
		}
		suniv_i2c_write(dev, TWI_DATA, msg->buf[0]);
		data->byte_index = 1U;
		suniv_i2c_write(dev, TWI_CTL,
				CTL_EN | CTL_INT_EN | CTL_ACK);
		break;

	case STATUS_DATA_W:
		if (data->byte_index < msg->len) {
			suniv_i2c_write(dev, TWI_DATA,
					msg->buf[data->byte_index++]);
			suniv_i2c_write(dev, TWI_CTL,
					CTL_EN | CTL_INT_EN | CTL_ACK);
		} else if (suniv_i2c_next_message(dev) ==
			   SUNIV_FLOW_DONE) {
			done = true;
		}
		break;

	case STATUS_ADDR_R:
		if (msg->len == 0U) {
			if (suniv_i2c_next_message(dev) == SUNIV_FLOW_DONE) {
				done = true;
			}
			break;
		}
		data->byte_index = 0U;
		ctl = CTL_EN | CTL_INT_EN;
		if (msg->len > 1U) {
			ctl |= CTL_ACK;
		}
		suniv_i2c_write(dev, TWI_CTL, ctl);
		break;

	case STATUS_DATA_R:
		if (data->byte_index < msg->len) {
			msg->buf[data->byte_index++] =
				(uint8_t)suniv_i2c_read(dev, TWI_DATA);
		}
		if (data->byte_index >= msg->len) {
			if (suniv_i2c_next_message(dev) == SUNIV_FLOW_DONE) {
				done = true;
			}
			break;
		}
		ctl = CTL_EN | CTL_INT_EN;
		if (data->byte_index + 1U < msg->len) {
			ctl |= CTL_ACK;
		}
		suniv_i2c_write(dev, TWI_CTL, ctl);
		break;

	case STATUS_DATA_R_NAK:
		if (data->byte_index < msg->len) {
			msg->buf[data->byte_index++] =
				(uint8_t)suniv_i2c_read(dev, TWI_DATA);
		}
		if (suniv_i2c_next_message(dev) == SUNIV_FLOW_DONE) {
			done = true;
		}
		break;

	case STATUS_ADDR_W_NAK:
	case STATUS_DATA_W_NAK:
	case STATUS_ADDR_R_NAK:
		suniv_i2c_write(dev, TWI_CTL, CTL_EN | CTL_STOP);
		done = true;
		result = suniv_i2c_status_error(status);
		break;

	case STATUS_ARB_LOST:
	case STATUS_BUS_ERROR:
	default:
		abort = true;
		result = suniv_i2c_status_error(status);
		data->aborting = true;
		data->abort_result = result;
		suniv_i2c_write(dev, TWI_CTL, 0U);
		break;
	}

	k_spin_unlock(&data->lock, key);

	if (done) {
		suniv_i2c_complete(dev, result);
	} else if (abort) {
		if (k_work_submit(&data->abort_work) < 0) {
			/* The bus is already disconnected; report rather than hang.
			 * The next transfer can run its own recovery.
			 */
			suniv_i2c_complete(dev, result);
		}
	}
}

static int suniv_i2c_start_transfer(const struct device *dev,
				    struct i2c_msg *msgs, uint8_t num_msgs,
				    uint16_t addr, bool async,
				    i2c_callback_t callback, void *userdata)
{
	struct suniv_i2c_data *data = dev->data;
	k_spinlock_key_t key;

	if (msgs == NULL || num_msgs == 0U || addr > 0x7fU) {
		return -EINVAL;
	}

	for (uint8_t i = 0U; i < num_msgs; i++) {
		if ((msgs[i].flags & I2C_MSG_ADDR_10_BITS) != 0U) {
			return -ENOTSUP;
		}
		if (msgs[i].len > 0U && msgs[i].buf == NULL) {
			return -EINVAL;
		}
	}

	key = k_spin_lock(&data->lock);
	data->msgs = msgs;
	data->num_msgs = num_msgs;
	data->msg_index = 0U;
	data->byte_index = 0U;
	data->addr = addr;
	data->callback = callback;
	data->userdata = userdata;
	data->result = 0;
	data->abort_result = 0;
	data->timeout_ms = CONFIG_I2C_SUNIV_TIMEOUT_MS;
	data->last_progress_cycles = k_cycle_get_32();
	data->done = false;
	data->busy = true;
	data->aborting = false;
	data->recovery_started = false;
	data->async = async;
	k_spin_unlock(&data->lock, key);

	/* Re-arm the idle detector and issue the initial START. */
	(void)k_work_reschedule(&data->timeout_work,
				K_MSEC(data->timeout_ms));

	if (!k_is_in_isr()) {
		/* Let a previous STOP finish before the next transaction. */
		for (uint32_t i = 0U;
		     i < 10U && !suniv_i2c_lines_idle(dev); i++) {
			k_busy_wait(1000);
		}
	}

	suniv_i2c_write(dev, TWI_CTL,
			CTL_EN | CTL_INT_EN | CTL_ACK | CTL_START);

	return 0;
}

static int suniv_i2c_configure(const struct device *dev, uint32_t dev_config)
{
	struct suniv_i2c_data *data = dev->data;
	uint32_t hz;
	int ret;

	if ((dev_config & I2C_MODE_CONTROLLER) == 0U ||
	    (dev_config & I2C_ADDR_10_BITS) != 0U) {
		return -ENOTSUP;
	}

	switch (I2C_SPEED_GET(dev_config)) {
	case I2C_SPEED_STANDARD:
		hz = 100000U;
		break;
	case I2C_SPEED_FAST:
		hz = 400000U;
		break;
	default:
		return -ENOTSUP;
	}

	if (k_sem_take(&data->ownership, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	ret = suniv_i2c_program_speed(dev, hz);
	k_sem_give(&data->ownership);

	return ret;
}

static int suniv_i2c_transfer(const struct device *dev, struct i2c_msg *msgs,
			      uint8_t num_msgs, uint16_t addr)
{
	struct suniv_i2c_data *data = dev->data;
	int ret;

	if (k_sem_take(&data->ownership, K_FOREVER) != 0) {
		return -EBUSY;
	}

	k_sem_reset(&data->sync_done);
	ret = suniv_i2c_start_transfer(dev, msgs, num_msgs, addr, false,
				       NULL, NULL);
	if (ret != 0) {
		k_sem_give(&data->ownership);
		return ret;
	}

	(void)k_sem_take(&data->sync_done, K_FOREVER);
	ret = data->result;
	k_sem_give(&data->ownership);

	return ret;
}

#if defined(CONFIG_I2C_CALLBACK)
static int suniv_i2c_transfer_cb(const struct device *dev,
				 struct i2c_msg *msgs, uint8_t num_msgs,
				 uint16_t addr, i2c_callback_t callback,
				 void *userdata)
{
	struct suniv_i2c_data *data = dev->data;
	int ret;

	if (callback == NULL) {
		return -EINVAL;
	}

	if (k_sem_take(&data->ownership, K_NO_WAIT) != 0) {
		return -EWOULDBLOCK;
	}

	ret = suniv_i2c_start_transfer(dev, msgs, num_msgs, addr, true,
				       callback, userdata);
	if (ret != 0) {
		k_sem_give(&data->ownership);
	}

	return ret;
}
#endif

static int suniv_i2c_recover_bus(const struct device *dev)
{
	struct suniv_i2c_data *data = dev->data;
	int ret;

	if (k_sem_take(&data->ownership, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	ret = suniv_i2c_recover_hw(dev);
	k_sem_give(&data->ownership);

	return ret;
}

static DEVICE_API(i2c, suniv_i2c_api) = {
	.configure = suniv_i2c_configure,
	.transfer = suniv_i2c_transfer,
#if defined(CONFIG_I2C_CALLBACK)
	.transfer_cb = suniv_i2c_transfer_cb,
#endif
	.recover_bus = suniv_i2c_recover_bus,
#if defined(CONFIG_I2C_RTIO)
	.iodev_submit = i2c_iodev_submit_fallback,
#endif
};

#define SUNIV_I2C_INIT(inst)						\
	static int suniv_i2c_init_##inst(const struct device *dev)	\
	{								\
		const struct suniv_i2c_config *cfg = dev->config;	\
		struct suniv_i2c_data *data = dev->data;		\
		int ret;						\
									\
		k_sem_init(&data->ownership, 1U, 1U);			\
		k_sem_init(&data->sync_done, 0U, 1U);			\
		k_work_init_delayable(&data->timeout_work,		\
				      suniv_i2c_timeout_work);		\
		k_work_init(&data->abort_work, suniv_i2c_abort_work);	\
		data->dev = dev;					\
									\
		ret = clock_control_on(cfg->clock_dev, cfg->clock_subsys); \
		if (ret != 0) {						\
			return ret;					\
		}							\
		ret = reset_line_toggle_dt(&cfg->reset);		\
		if (ret != 0) {						\
			return ret;					\
		}							\
		ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT); \
		if (ret != 0) {						\
			return ret;					\
		}							\
									\
		ret = clock_control_get_rate(cfg->clock_dev,		\
					     cfg->clock_subsys,		\
					     &data->input_hz);		\
		if (ret != 0) {						\
			return ret;					\
		}							\
		data->speed_hz = cfg->bitrate;				\
		ret = suniv_i2c_program_speed(dev, cfg->bitrate);	\
		if (ret != 0) {						\
			return ret;					\
		}							\
									\
		IRQ_CONNECT(DT_INST_IRQN(inst),				\
			    DT_INST_IRQ(inst, priority),		\
			    suniv_i2c_isr,				\
			    DEVICE_DT_INST_GET(inst), 0);		\
		irq_enable(DT_INST_IRQN(inst));				\
									\
		return 0;						\
	}								\
									\
	PINCTRL_DT_INST_DEFINE(inst);					\
	static const struct suniv_i2c_config suniv_i2c_cfg_##inst = {	\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),		\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),	\
		.clock_subsys = (clock_control_subsys_t)		\
			DT_INST_CLOCKS_CELL(inst, clkid),		\
		.reset = RESET_DT_SPEC_INST_GET(inst),			\
		.base = DT_INST_REG_ADDR(inst),				\
		.bitrate = DT_INST_PROP(inst, clock_frequency),		\
	};								\
	static struct suniv_i2c_data suniv_i2c_data_##inst;		\
	I2C_DEVICE_DT_INST_DEFINE(inst, suniv_i2c_init_##inst, NULL,	\
				  &suniv_i2c_data_##inst,		\
				  &suniv_i2c_cfg_##inst,		\
				  POST_KERNEL,				\
				  CONFIG_I2C_SUNIV_INIT_PRIORITY,	\
				  &suniv_i2c_api);

DT_INST_FOREACH_STATUS_OKAY(SUNIV_I2C_INIT)
