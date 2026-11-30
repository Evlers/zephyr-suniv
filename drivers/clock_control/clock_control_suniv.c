/*
 * Allwinner suniv CCU bus clock gate driver.
 *
 * The clock id encodes the CCU base index, the register offset and the gate
 * bit position (see allwinner-ccu.h). This driver implements the bus gates
 * used by the platform and reports the AHB/APB rates needed by the UART and
 * SPI drivers; PLL/AHB/APB bring-up still happens once in soc_clock_init()
 * because xfel hands the SoC over with a live clock tree.
 */

#define DT_DRV_COMPAT allwinner_suniv_cctl

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/allwinner-ccu.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define CCU_PLL_CPU_REG     0x000U
#define CCU_PLL_PERIPH_REG  0x028U
#define CCU_CPU_CLK_SRC_REG 0x050U
#define CCU_AHB_APB_CFG_REG 0x054U

#define CCU_AHB_MUX_MASK    (0x3U << 12)
#define CCU_AHB_MUX_SHIFT   12U
#define CCU_AHB_PREDIV_SHIFT 6U
#define CCU_AHB_DIV_SHIFT   4U
#define CCU_APB_DIV_SHIFT   8U

#define CCU_AHB_MUX_OSC32K 0U
#define CCU_AHB_MUX_HOSC   1U
#define CCU_AHB_MUX_CPU    2U
#define CCU_AHB_MUX_PERIPH 3U

#define CCU_CPU_MUX_OSC32K 0U
#define CCU_CPU_MUX_HOSC   1U
#define CCU_CPU_MUX_PLL    2U

struct ccu_cctl_config {
	const uint32_t *bases;
	uint32_t n_bases;
};

struct ccu_cctl_data {
	struct k_spinlock lock;
};

static bool ccu_cctl_is_cpu(uint32_t id)
{
	return ALLWINNER_CCU_ID_BIT(id) == 0xffU &&
	       ALLWINNER_CCU_ID_REG(id) == CCU_PLL_CPU_REG;
}

static int ccu_cctl_on(const struct device *dev, clock_control_subsys_t sys)
{
	const struct ccu_cctl_config *config = dev->config;
	struct ccu_cctl_data *data = dev->data;
	uint32_t id = (uint32_t)(uintptr_t)sys;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}
	if (ccu_cctl_is_cpu(id)) {
		return 0;
	}

	K_SPINLOCK(&data->lock) {
		sys_set_bit(config->bases[base_idx] + ALLWINNER_CCU_ID_REG(id),
			    ALLWINNER_CCU_ID_BIT(id));
	}

	return 0;
}

static int ccu_cctl_off(const struct device *dev, clock_control_subsys_t sys)
{
	const struct ccu_cctl_config *config = dev->config;
	struct ccu_cctl_data *data = dev->data;
	uint32_t id = (uint32_t)(uintptr_t)sys;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}
	if (ccu_cctl_is_cpu(id)) {
		return 0;
	}

	K_SPINLOCK(&data->lock) {
		sys_clear_bit(config->bases[base_idx] + ALLWINNER_CCU_ID_REG(id),
			      ALLWINNER_CCU_ID_BIT(id));
	}

	return 0;
}

static enum clock_control_status ccu_cctl_get_status(const struct device *dev,
						     clock_control_subsys_t sys)
{
	const struct ccu_cctl_config *config = dev->config;
	uint32_t id = (uint32_t)(uintptr_t)sys;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);

	if (base_idx >= config->n_bases) {
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}
	if (ccu_cctl_is_cpu(id)) {
		return CLOCK_CONTROL_STATUS_ON;
	}

	if (sys_test_bit(config->bases[base_idx] + ALLWINNER_CCU_ID_REG(id),
			 ALLWINNER_CCU_ID_BIT(id))) {
		return CLOCK_CONTROL_STATUS_ON;
	}

	return CLOCK_CONTROL_STATUS_OFF;
}

/* PLL_PERIPH = HOSC * (N + 1) * (K + 1), as defined by ccu_nk on suniv. */
static uint32_t ccu_cctl_pll_periph_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_PLL_PERIPH_REG);
	uint32_t n = FIELD_GET(GENMASK(12, 8), reg) + 1U;
	uint32_t k = FIELD_GET(GENMASK(5, 4), reg) + 1U;

	return (uint32_t)ALLWINNER_CCU_HOSC_RATE * n * k;
}

/* PLL_CPU = HOSC * (N + 1) * (K + 1) / ((M + 1) * (1 << P)). */
static uint32_t ccu_cctl_pll_cpu_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_PLL_CPU_REG);
	uint32_t n = FIELD_GET(GENMASK(12, 8), reg) + 1U;
	uint32_t k = FIELD_GET(GENMASK(5, 4), reg) + 1U;
	uint32_t m = FIELD_GET(GENMASK(1, 0), reg) + 1U;
	uint32_t p = 1U << FIELD_GET(GENMASK(17, 16), reg);

	return (uint32_t)ALLWINNER_CCU_HOSC_RATE * n * k / (m * p);
}

static uint32_t ccu_cctl_cpu_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_CPU_CLK_SRC_REG);
	uint32_t mux = FIELD_GET(GENMASK(17, 16), reg);

	switch (mux) {
	case CCU_CPU_MUX_OSC32K:
		return ALLWINNER_CCU_CLK32K_RATE;
	case CCU_CPU_MUX_HOSC:
		return ALLWINNER_CCU_HOSC_RATE;
	case CCU_CPU_MUX_PLL:
	default:
		return ccu_cctl_pll_cpu_rate(base);
	}
}

static uint32_t ccu_cctl_ahb_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_AHB_APB_CFG_REG);
	uint32_t mux = FIELD_GET(GENMASK(13, 12), reg);
	uint32_t parent;
	uint32_t div;

	switch (mux) {
	case CCU_AHB_MUX_OSC32K:
		parent = ALLWINNER_CCU_CLK32K_RATE;
		break;
	case CCU_AHB_MUX_HOSC:
		parent = ALLWINNER_CCU_HOSC_RATE;
		break;
	case CCU_AHB_MUX_CPU:
		parent = ccu_cctl_cpu_rate(base);
		break;
	case CCU_AHB_MUX_PERIPH:
	default:
		parent = ccu_cctl_pll_periph_rate(base) /
			 (FIELD_GET(GENMASK(7, 6), reg) + 1U);
		break;
	}

	div = 1U << FIELD_GET(GENMASK(5, 4), reg);

	return parent / div;
}

static uint32_t ccu_cctl_apb_rate(uint32_t base)
{
	static const uint8_t apb_div[] = {2U, 2U, 4U, 8U};
	uint32_t reg = sys_read32(base + CCU_AHB_APB_CFG_REG);

	return ccu_cctl_ahb_rate(base) / apb_div[FIELD_GET(GENMASK(9, 8), reg)];
}

static int ccu_cctl_get_rate(const struct device *dev,
			     clock_control_subsys_t sys, uint32_t *rate)
{
	const struct ccu_cctl_config *config = dev->config;
	uint32_t id = (uint32_t)(uintptr_t)sys;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);
	uint32_t reg = ALLWINNER_CCU_ID_REG(id);

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}

	if (ccu_cctl_is_cpu(id)) {
		*rate = ccu_cctl_cpu_rate(config->bases[base_idx]);
		return 0;
	}

	if (reg == 0x068U) {
		/* APB bus gate, including the UART bus clocks. */
		*rate = ccu_cctl_apb_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == 0x060U || reg == 0x064U) {
		/* AHB bus gate, including the SPI bus clock. */
		*rate = ccu_cctl_ahb_rate(config->bases[base_idx]);
		return 0;
	}

	return -ENOTSUP;
}

static int ccu_cctl_set_rate(const struct device *dev,
			     clock_control_subsys_t sys,
			     clock_control_subsys_rate_t rate)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(sys);
	ARG_UNUSED(rate);

	return -ENOTSUP;
}

static DEVICE_API(clock_control, ccu_cctl_driver_api) = {
	.on = ccu_cctl_on,
	.off = ccu_cctl_off,
	.get_status = ccu_cctl_get_status,
	.get_rate = ccu_cctl_get_rate,
	.set_rate = ccu_cctl_set_rate,
};

#define CCU_CCTL_INIT(n)							\
	static const uint32_t ccu_bases_##n[] =				\
		DT_PROP(DT_INST_PARENT(n), ccu_bases);			\
	static const struct ccu_cctl_config ccu_cctl_config_##n = {		\
		.bases = ccu_bases_##n,					\
		.n_bases = DT_PROP_LEN(DT_INST_PARENT(n), ccu_bases),	\
	};									\
	static struct ccu_cctl_data ccu_cctl_data_##n;				\
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &ccu_cctl_data_##n,		\
			      &ccu_cctl_config_##n, PRE_KERNEL_1,		\
			      CONFIG_CLOCK_CONTROL_INIT_PRIORITY,		\
			      &ccu_cctl_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CCU_CCTL_INIT)
