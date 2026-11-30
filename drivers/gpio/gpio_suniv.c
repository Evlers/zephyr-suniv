/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Allwinner suniv PIO GPIO driver.
 *
 * The upstream allwinner,sunxi-gpio driver uses the same per-bank model but
 * requires every bank to have an interrupt. On suniv only PD/PE/PF are wired
 * to the interrupt controller, so PA/PB/PC must be described without
 * 'interrupts'. The register layout and GPIO API follow the F101 sunxi driver
 * and Zephyr's allwinner GPIO driver.
 */

#define DT_DRV_COMPAT allwinner_suniv_gpio

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define PINS_PER_BANK 32U

/* Allwinner PIO muxsel values. */
#define MUX_INPUT   0U
#define MUX_OUTPUT  1U
#define MUX_IRQ     6U
#define MUX_DISABLE 7U

#define DATA_OFFSET 0x10U
#define PULL_OFFSET 0x1cU

/* Bank interrupt registers, only present for PD/PE/PF on suniv. */
#define IRQ_OFFSET       0x200U
#define IRQ_BANK_STRIDE  0x20U
#define IRQ_CFG_OFFSET   0x00U
#define IRQ_CTL_OFFSET   0x10U
#define IRQ_STA_OFFSET   0x14U
#define IRQ_DEB_OFFSET   0x18U
#define IRQ_DEB_HOSC24M  0U

/* PIO interrupt trigger encoding. */
#define IRQ_EDGE_RISING  0U
#define IRQ_EDGE_FALLING 1U
#define IRQ_LEVEL_HIGH   2U
#define IRQ_LEVEL_LOW    3U
#define IRQ_EDGE_BOTH    4U

struct gpio_suniv_config {
	struct gpio_driver_config common;
	uint32_t base;
	uint32_t pio_base;
	uint8_t bank;
	bool has_irq;
};

struct gpio_suniv_data {
	struct gpio_driver_data common;
	struct k_spinlock lock;
	sys_slist_t callbacks;
	uint8_t prev_mux[PINS_PER_BANK];
};

static inline uint32_t gpio_suniv_mux_reg(const struct gpio_suniv_config *config,
					  gpio_pin_t pin)
{
	return config->base + (pin / 8U) * 4U;
}

static inline uint32_t gpio_suniv_pull_reg(const struct gpio_suniv_config *config,
					   gpio_pin_t pin)
{
	return config->base + PULL_OFFSET + (pin / 16U) * 4U;
}

static inline uint32_t gpio_suniv_irq_base(const struct gpio_suniv_config *config)
{
	/* PD/PE/PF use IRQ banks 0/1/2 at 0x200, 0x220 and 0x240. */
	return config->pio_base + IRQ_OFFSET +
	       (config->bank - 3U) * IRQ_BANK_STRIDE;
}

static int gpio_suniv_pin_configure(const struct device *dev, gpio_pin_t pin,
				    gpio_flags_t flags)
{
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t mux;
	uint32_t pull = 0U;
	uint32_t reg;
	uint32_t shift;
	bool output_high = false;
	bool set_output = false;

	if (pin >= PINS_PER_BANK) {
		return -EINVAL;
	}

	if ((flags & GPIO_SINGLE_ENDED) != 0U) {
		return -ENOTSUP;
	}

	if ((flags & (GPIO_PULL_UP | GPIO_PULL_DOWN)) ==
	    (GPIO_PULL_UP | GPIO_PULL_DOWN)) {
		return -EINVAL;
	}

	if ((flags & GPIO_OUTPUT) != 0U) {
		mux = MUX_OUTPUT;
		if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0U) {
			output_high = true;
			set_output = true;
		} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0U) {
			output_high = false;
			set_output = true;
		}

		if (set_output && (flags & GPIO_OUTPUT_INIT_LOGICAL) != 0U &&
		    (flags & GPIO_ACTIVE_LOW) != 0U) {
			output_high = !output_high;
		}
	} else if ((flags & GPIO_INPUT) != 0U) {
		mux = MUX_INPUT;
	} else {
		mux = MUX_DISABLE;
	}

	if ((flags & GPIO_PULL_UP) != 0U) {
		pull = 1U;
	} else if ((flags & GPIO_PULL_DOWN) != 0U) {
		pull = 2U;
	}

	key = k_spin_lock(&data->lock);

	if (set_output) {
		if (output_high) {
			sys_set_bit(config->base + DATA_OFFSET, pin);
		} else {
			sys_clear_bit(config->base + DATA_OFFSET, pin);
		}
	}

	shift = (pin % 8U) * 4U;
	reg = sys_read32(gpio_suniv_mux_reg(config, pin));
	reg = (reg & ~(0xfU << shift)) | (mux << shift);
	sys_write32(reg, gpio_suniv_mux_reg(config, pin));
	data->prev_mux[pin] = mux;

	shift = (pin % 16U) * 2U;
	reg = sys_read32(gpio_suniv_pull_reg(config, pin));
	reg = (reg & ~(0x3U << shift)) | (pull << shift);
	sys_write32(reg, gpio_suniv_pull_reg(config, pin));

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_suniv_port_get_raw(const struct device *dev,
				   gpio_port_value_t *value)
{
	const struct gpio_suniv_config *config = dev->config;

	*value = sys_read32(config->base + DATA_OFFSET);

	return 0;
}

static int gpio_suniv_port_set_masked_raw(const struct device *dev,
					  gpio_port_pins_t mask,
					  gpio_port_value_t value)
{
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t reg;

	key = k_spin_lock(&data->lock);
	reg = sys_read32(config->base + DATA_OFFSET);
	reg = (reg & ~mask) | (value & mask);
	sys_write32(reg, config->base + DATA_OFFSET);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_suniv_port_set_bits_raw(const struct device *dev,
					gpio_port_pins_t pins)
{
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t reg;

	key = k_spin_lock(&data->lock);
	reg = sys_read32(config->base + DATA_OFFSET);
	reg |= pins;
	sys_write32(reg, config->base + DATA_OFFSET);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_suniv_port_clear_bits_raw(const struct device *dev,
					  gpio_port_pins_t pins)
{
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t reg;

	key = k_spin_lock(&data->lock);
	reg = sys_read32(config->base + DATA_OFFSET);
	reg &= ~pins;
	sys_write32(reg, config->base + DATA_OFFSET);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_suniv_port_toggle_bits(const struct device *dev,
				       gpio_port_pins_t pins)
{
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t reg;

	key = k_spin_lock(&data->lock);
	reg = sys_read32(config->base + DATA_OFFSET);
	reg ^= pins;
	sys_write32(reg, config->base + DATA_OFFSET);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_suniv_pin_interrupt_configure(const struct device *dev,
					      gpio_pin_t pin,
					      enum gpio_int_mode mode,
					      enum gpio_int_trig trig)
{
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t irq_base;
	uint32_t irq_cfg;
	uint32_t mux_reg;
	uint32_t trig_val;
	uint32_t reg;
	uint32_t shift;

	if (pin >= PINS_PER_BANK) {
		return -EINVAL;
	}

	if (!config->has_irq) {
		return (mode == GPIO_INT_MODE_DISABLED) ? 0 : -ENOTSUP;
	}

	irq_base = gpio_suniv_irq_base(config);
	mux_reg = gpio_suniv_mux_reg(config, pin);
	shift = (pin % 8U) * 4U;

	if (mode == GPIO_INT_MODE_DISABLED) {
		key = k_spin_lock(&data->lock);
		sys_clear_bit(irq_base + IRQ_CTL_OFFSET, pin);

		reg = sys_read32(mux_reg);
		if (((reg >> shift) & 0xfU) == MUX_IRQ) {
			reg = (reg & ~(0xfU << shift)) |
			      ((uint32_t)data->prev_mux[pin] << shift);
			sys_write32(reg, mux_reg);
		}
		k_spin_unlock(&data->lock, key);

		return 0;
	}

	if ((trig & GPIO_INT_WAKEUP) != 0U) {
		return -ENOTSUP;
	}

	if (mode == GPIO_INT_MODE_LEVEL) {
		if (trig == GPIO_INT_TRIG_HIGH) {
			trig_val = IRQ_LEVEL_HIGH;
		} else if (trig == GPIO_INT_TRIG_LOW) {
			trig_val = IRQ_LEVEL_LOW;
		} else {
			return -ENOTSUP;
		}
	} else if (mode == GPIO_INT_MODE_EDGE) {
		if (trig == GPIO_INT_TRIG_HIGH) {
			trig_val = IRQ_EDGE_RISING;
		} else if (trig == GPIO_INT_TRIG_LOW) {
			trig_val = IRQ_EDGE_FALLING;
		} else if (trig == GPIO_INT_TRIG_BOTH) {
			trig_val = IRQ_EDGE_BOTH;
		} else {
			return -ENOTSUP;
		}
	} else {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	reg = sys_read32(mux_reg);
	if (((reg >> shift) & 0xfU) != MUX_IRQ) {
		data->prev_mux[pin] = (uint8_t)((reg >> shift) & 0xfU);
	}

	irq_cfg = irq_base + IRQ_CFG_OFFSET + (pin / 8U) * 4U;
	reg = sys_read32(irq_cfg);
	reg = (reg & ~(0xfU << shift)) | (trig_val << shift);
	sys_write32(reg, irq_cfg);

	reg = sys_read32(mux_reg);
	reg = (reg & ~(0xfU << shift)) | (MUX_IRQ << shift);
	sys_write32(reg, mux_reg);

	/* Clear stale status, select the 24 MHz IRQ clock and enable. */
	sys_write32(BIT(pin), irq_base + IRQ_STA_OFFSET);
	sys_set_bit(irq_base + IRQ_DEB_OFFSET, IRQ_DEB_HOSC24M);
	sys_set_bit(irq_base + IRQ_CTL_OFFSET, pin);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_suniv_manage_callback(const struct device *dev,
				      struct gpio_callback *callback, bool set)
{
	struct gpio_suniv_data *data = dev->data;

	return gpio_manage_callback(&data->callbacks, callback, set);
}

static uint32_t gpio_suniv_get_pending_int(const struct device *dev)
{
	const struct gpio_suniv_config *config = dev->config;

	if (!config->has_irq) {
		return 0U;
	}

	return sys_read32(gpio_suniv_irq_base(config) + IRQ_STA_OFFSET);
}

static void gpio_suniv_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct gpio_suniv_config *config = dev->config;
	struct gpio_suniv_data *data = dev->data;
	uint32_t irq_base = gpio_suniv_irq_base(config);
	uint32_t status;

	status = sys_read32(irq_base + IRQ_STA_OFFSET);
	if (status != 0U) {
		sys_write32(status, irq_base + IRQ_STA_OFFSET);
		gpio_fire_callbacks(&data->callbacks, dev, status);
	}
}

static DEVICE_API(gpio, gpio_suniv_driver_api) = {
	.pin_configure = gpio_suniv_pin_configure,
	.port_get_raw = gpio_suniv_port_get_raw,
	.port_set_masked_raw = gpio_suniv_port_set_masked_raw,
	.port_set_bits_raw = gpio_suniv_port_set_bits_raw,
	.port_clear_bits_raw = gpio_suniv_port_clear_bits_raw,
	.port_toggle_bits = gpio_suniv_port_toggle_bits,
	.pin_interrupt_configure = gpio_suniv_pin_interrupt_configure,
	.manage_callback = gpio_suniv_manage_callback,
	.get_pending_int = gpio_suniv_get_pending_int,
};

#define GPIO_SUNIV_IRQ_INIT(n)							\
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, interrupts),			\
		(IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),		\
			     gpio_suniv_isr, DEVICE_DT_INST_GET(n), 0);		\
		 irq_enable(DT_INST_IRQN(n));),					\
		())

#define GPIO_SUNIV_INIT(n)							\
	static int gpio_suniv_init_##n(const struct device *dev)			\
	{									\
		const struct device *clock =					\
			DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n));			\
		int ret;							\
										\
		if (!device_is_ready(clock)) {					\
			return -ENODEV;						\
		}								\
										\
		ret = clock_control_on(clock,					\
			(clock_control_subsys_t)DT_INST_PHA(n, clocks, clkid));	\
		if (ret != 0 && ret != -EALREADY && ret != -ENOSYS) {		\
			return ret;						\
		}								\
										\
		GPIO_SUNIV_IRQ_INIT(n);						\
		return 0;							\
	}									\
										\
	static const struct gpio_suniv_config gpio_suniv_config_##n = {		\
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(n),			\
		.base = DT_INST_REG_ADDR_BY_NAME(n, reg_base),			\
		.pio_base = DT_INST_REG_ADDR_BY_NAME(n, pio_base),		\
		.bank = DT_INST_PROP(n, allwinner_bank),				\
		.has_irq = DT_INST_NODE_HAS_PROP(n, interrupts),			\
	};									\
										\
	static struct gpio_suniv_data gpio_suniv_data_##n;			\
										\
	DEVICE_DT_INST_DEFINE(n, gpio_suniv_init_##n, NULL,			\
			      &gpio_suniv_data_##n, &gpio_suniv_config_##n,	\
			      POST_KERNEL, CONFIG_GPIO_INIT_PRIORITY,		\
			      &gpio_suniv_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_SUNIV_INIT)
