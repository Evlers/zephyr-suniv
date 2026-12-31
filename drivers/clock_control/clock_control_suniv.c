/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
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
#define CCU_PLL_AUDIO_REG   0x008U
#define CCU_PLL_VIDEO_REG   0x010U
#define CCU_PLL_VE_REG      0x018U
#define CCU_PLL_PERIPH_REG  0x028U
#define CCU_VE_CLK_REG      0x13cU
#define CCU_DEBE_CLK_REG    0x104U
#define CCU_DEFE_CLK_REG    0x10cU
#define CCU_TCON_CLK_REG    0x118U
#define CCU_CSI_CLK_REG     0x134U
#define CCU_IR_CLK_REG      0x0b8U
#define CCU_CODEC_CLK_REG   0x140U
#define CCU_CPU_CLK_SRC_REG 0x050U
#define CCU_AHB_APB_CFG_REG 0x054U
#define CCU_SDMMC0_CLK_REG  0x088U
#define CCU_SDMMC1_CLK_REG  0x08cU

/*
 * CSI module clock at 0x134: parent table { PLL_VIDEO = 0, OSC24M = 5 },
 * divider [3:0], gate bit 15.  Upstream Linux used 0x120 here, but that is
 * the TVE clock register (tve-clk1 gate bit 15); the BSP patches the CSI
 * clock to 0x134.
 */
#define CCU_CSI_CLK_GATE		BIT(15)
#define CCU_CSI_CLK_MUX_MASK		GENMASK(10, 8)
#define CCU_CSI_CLK_MUX_PLL_VIDEO	0U
#define CCU_CSI_CLK_MUX_HOSC		5U
#define CCU_CSI_CLK_DIV_MASK		GENMASK(3, 0)
#define CCU_CSI_CLK_DIV_MAX		16U

/*
 * Sensor clock output (PE11 CLK_OUT) in the system controller window
 * (second ccu-bases entry).  The F1C200s manual does not document the
 * register; the layout matches the A20 out_clk block: gate bit 31, mux
 * [25:24], P divider [21:20], M divider [12:8].
 */
#define CCU_CLK_OUT_REG		0x0f0U
#define CCU_CLK_OUT_GATE	BIT(31)
#define CCU_CLK_OUT_MUX_MASK	GENMASK(25, 24)
#define CCU_CLK_OUT_MUX_LOSC	0U
#define CCU_CLK_OUT_MUX_OSC32K	1U
#define CCU_CLK_OUT_MUX_HOSC	2U
#define CCU_CLK_OUT_P_MASK	GENMASK(21, 20)
#define CCU_CLK_OUT_M_MASK	GENMASK(12, 8)

#define CCU_SDMMC_CLK_GATE		BIT(31)
#define CCU_SDMMC_CLK_SRC_MASK		GENMASK(25, 24)
#define CCU_SDMMC_CLK_SRC_HOSC		0U
#define CCU_SDMMC_CLK_SRC_PLL_PERIPH	1U
#define CCU_SDMMC_SAMPLE_DLY_SHIFT	20U
#define CCU_SDMMC_N_SHIFT		16U
#define CCU_SDMMC_OUTPUT_DLY_SHIFT	8U
#define CCU_SDMMC_M_MASK		GENMASK(3, 0)
#define CCU_SDMMC_MAX_RATE		50000000U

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

static bool ccu_cctl_is_sdmmc(uint32_t reg)
{
	return reg == CCU_SDMMC0_CLK_REG || reg == CCU_SDMMC1_CLK_REG;
}

static bool ccu_cctl_is_rate_only(uint32_t id)
{
	return ALLWINNER_CCU_ID_BIT(id) == ALLWINNER_CCU_BIT_RATE;
}

static uint32_t ccu_cctl_pll_audio_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_PLL_AUDIO_REG);
	uint32_t n = FIELD_GET(GENMASK(14, 8), reg) + 1U;
	uint32_t m = FIELD_GET(GENMASK(4, 0), reg) + 1U;

	return (uint32_t)((uint64_t)ALLWINNER_CCU_HOSC_RATE * n * 2U / m);
}

static uint32_t ccu_cctl_pll_video_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_PLL_VIDEO_REG);
	uint32_t n = FIELD_GET(GENMASK(14, 8), reg) + 1U;
	uint32_t m = FIELD_GET(GENMASK(3, 0), reg) + 1U;

	return (uint32_t)ALLWINNER_CCU_HOSC_RATE * n / m;
}

/*
 * PLL_VE: integer mode (bit 24) gives 24 MHz * N / M; the fractional mode
 * (bit 24 clear) has two fixed outputs selected by FRAC_CLK_OUT (bit 25),
 * per manual 3.2.5.4.
 */
static uint32_t ccu_cctl_pll_ve_rate(uint32_t base)
{
	uint32_t reg = sys_read32(base + CCU_PLL_VE_REG);

	if ((reg & BIT(24)) != 0U) {
		uint32_t n = FIELD_GET(GENMASK(14, 8), reg) + 1U;
		uint32_t m = FIELD_GET(GENMASK(3, 0), reg) + 1U;

		return (uint32_t)ALLWINNER_CCU_HOSC_RATE * n / m;
	}

	return (reg & BIT(25)) != 0U ? 297000000U : 270000000U;
}

static int ccu_cctl_set_pll(uint32_t base, uint32_t reg_off, uint32_t rate,
			    bool audio)
{
	uint32_t best_n = 0U, best_m = 0U;
	uint64_t best_err = UINT64_MAX;
	uint32_t max_n = audio ? 128U : 128U;
	uint32_t max_m = audio ? 32U : 16U;

	if (rate == 0U) {
		sys_clear_bit(base + reg_off, 31);
		return 0;
	}

	for (uint32_t n = 1U; n <= max_n; n++) {
		for (uint32_t m = 1U; m <= max_m; m++) {
			uint64_t out = audio ?
				((uint64_t)ALLWINNER_CCU_HOSC_RATE * n * 2U) / m :
				((uint64_t)ALLWINNER_CCU_HOSC_RATE * n) / m;
			uint64_t err = out > rate ? out - rate : rate - out;

			if (err < best_err) {
				best_err = err;
				best_n = n;
				best_m = m;
			}
		}
	}
	if (best_n == 0U) {
		return -EINVAL;
	}

	sys_clear_bit(base + reg_off, 31);
	if (audio) {
		sys_write32(BIT(31) | ((best_n - 1U) << 8) | (best_m - 1U),
			    base + reg_off);
	} else {
		sys_write32(BIT(31) | BIT(24) | ((best_n - 1U) << 8) |
			    (best_m - 1U), base + reg_off);
	}

	for (uint32_t i = 0U; i < 1000U; i++) {
		if ((sys_read32(base + reg_off) & BIT(28)) != 0U) {
			return 0;
		}
		k_busy_wait(10);
	}
	return -ETIMEDOUT;
}

static uint32_t ccu_cctl_csi_rate(uint32_t base)
{
	uint32_t value = sys_read32(base + CCU_CSI_CLK_REG);
	uint32_t mux = FIELD_GET(CCU_CSI_CLK_MUX_MASK, value);
	uint32_t div = FIELD_GET(CCU_CSI_CLK_DIV_MASK, value) + 1U;
	uint32_t parent = (mux == CCU_CSI_CLK_MUX_HOSC) ?
			  ALLWINNER_CCU_HOSC_RATE :
			  ccu_cctl_pll_video_rate(base);

	return parent / div;
}

static int ccu_cctl_set_csi_clk(uint32_t base, uint32_t rate)
{
	uint32_t pll, src, mux, div, value;

	if (rate == 0U) {
		return -EINVAL;
	}

	/*
	 * Prefer OSC24M when it divides exactly: it is always running and
	 * changing PLL_VIDEO would also disturb the display clock.
	 */
	pll = ccu_cctl_pll_video_rate(base);
	if (rate <= ALLWINNER_CCU_HOSC_RATE &&
	    (ALLWINNER_CCU_HOSC_RATE % rate) == 0U) {
		src = ALLWINNER_CCU_HOSC_RATE;
		mux = CCU_CSI_CLK_MUX_HOSC;
	} else {
		/* Do not select PLL_VIDEO while it is powered down. */
		if (pll == 0U ||
		    (sys_read32(base + CCU_PLL_VIDEO_REG) & BIT(31)) == 0U) {
			return -EINVAL;
		}
		src = pll;
		mux = CCU_CSI_CLK_MUX_PLL_VIDEO;
	}

	div = DIV_ROUND_CLOSEST(src, rate);
	div = CLAMP(div, 1U, CCU_CSI_CLK_DIV_MAX);

	value = sys_read32(base + CCU_CSI_CLK_REG) & ~CCU_CSI_CLK_GATE;
	sys_write32(value, base + CCU_CSI_CLK_REG);

	value &= ~(CCU_CSI_CLK_MUX_MASK | CCU_CSI_CLK_DIV_MASK);
	value |= FIELD_PREP(CCU_CSI_CLK_MUX_MASK, mux) |
		 FIELD_PREP(CCU_CSI_CLK_DIV_MASK, div - 1U) |
		 CCU_CSI_CLK_GATE;
	sys_write32(value, base + CCU_CSI_CLK_REG);

	return 0;
}

static uint32_t ccu_cctl_ir_rate(uint32_t base)
{
	uint32_t value = sys_read32(base + CCU_IR_CLK_REG);
	uint32_t src = FIELD_GET(GENMASK(25, 24), value);
	uint32_t n = FIELD_GET(GENMASK(17, 16), value);
	uint32_t m = FIELD_GET(GENMASK(3, 0), value) + 1U;
	uint32_t parent = (src == 1U) ? ALLWINNER_CCU_HOSC_RATE :
					ALLWINNER_CCU_CLK32K_RATE;

	return parent / (m << n);
}

static int ccu_cctl_set_ir_clk(uint32_t base, uint32_t rate)
{
	uint32_t best_n = 0U;
	uint32_t best_m = 0U;
	uint64_t best_err = UINT64_MAX;
	uint32_t value;

	if (rate == 0U || rate > ALLWINNER_CCU_HOSC_RATE) {
		return -EINVAL;
	}

	/*
	 * The CIR clock parent is LOSC (32.768 kHz) or OSC24M.  Always use
	 * OSC24M and pick the N pre-divider (2^N) and M divider (M + 1)
	 * pair closest to the requested rate.
	 */
	for (uint32_t n = 0U; n <= 3U; n++) {
		for (uint32_t m = 0U; m <= 15U; m++) {
			uint64_t out = ALLWINNER_CCU_HOSC_RATE /
				       ((uint64_t)(m + 1U) << n);
			uint64_t err = out > rate ? out - rate : rate - out;

			if (err < best_err) {
				best_err = err;
				best_n = n;
				best_m = m;
			}
		}
	}

	/* Gate the clock while changing the parent and dividers. */
	value = sys_read32(base + CCU_IR_CLK_REG) & ~BIT(31);
	sys_write32(value, base + CCU_IR_CLK_REG);
	sys_write32(BIT(31) | FIELD_PREP(GENMASK(25, 24), 1U) |
		    FIELD_PREP(GENMASK(17, 16), best_n) |
		    FIELD_PREP(GENMASK(3, 0), best_m),
		    base + CCU_IR_CLK_REG);

	return 0;
}

static uint32_t ccu_cctl_clk_out_parent(uint32_t mux)
{
	switch (mux) {
	case CCU_CLK_OUT_MUX_HOSC:
		return ALLWINNER_CCU_HOSC_RATE;
	case CCU_CLK_OUT_MUX_OSC32K:
	default:
		/* LOSC is the internal 32 kHz oscillator as well. */
		return ALLWINNER_CCU_CLK32K_RATE;
	}
}

static uint32_t ccu_cctl_clk_out_rate(uint32_t base)
{
	uint32_t value = sys_read32(base + CCU_CLK_OUT_REG);
	uint32_t parent = ccu_cctl_clk_out_parent(
		FIELD_GET(CCU_CLK_OUT_MUX_MASK, value));
	uint32_t div_m = FIELD_GET(CCU_CLK_OUT_M_MASK, value) + 1U;
	uint32_t div_p = FIELD_GET(CCU_CLK_OUT_P_MASK, value);

	return (parent >> div_p) / div_m;
}

static int ccu_cctl_set_clk_out(uint32_t base, uint32_t rate)
{
	uint32_t div, div_p, div_m;

	if (rate == 0U || rate > ALLWINNER_CCU_HOSC_RATE) {
		return -EINVAL;
	}

	/* The sensor clock only needs OSC24M divided down. */
	div = DIV_ROUND_UP(ALLWINNER_CCU_HOSC_RATE, rate);
	if (div < 32U) {
		div_p = 0U;
	} else if (div / 2U < 32U) {
		div_p = 1U;
	} else if (div / 4U < 32U) {
		div_p = 2U;
	} else {
		div_p = 3U;
	}
	div_m = DIV_ROUND_UP(div, 1U << div_p);
	if (div_m > 32U) {
		return -EINVAL;
	}

	sys_clear_bit(base + CCU_CLK_OUT_REG, 31);
	sys_write32(CCU_CLK_OUT_GATE |
		    FIELD_PREP(CCU_CLK_OUT_MUX_MASK, CCU_CLK_OUT_MUX_HOSC) |
		    FIELD_PREP(CCU_CLK_OUT_P_MASK, div_p) |
		    FIELD_PREP(CCU_CLK_OUT_M_MASK, div_m - 1U),
		    base + CCU_CLK_OUT_REG);

	return 0;
}

static int ccu_cctl_set_display_clk(uint32_t base, uint32_t reg_off,
				    uint32_t rate)
{
	uint32_t pll;
	uint32_t div;
	uint32_t reg;

	if (rate == 0U) {
		return -EINVAL;
	}
	pll = ccu_cctl_pll_video_rate(base);
	div = DIV_ROUND_CLOSEST(pll, rate);
	if (div == 0U || div > 16U) {
		return -EINVAL;
	}
	reg = sys_read32(base + reg_off);
	reg &= ~BIT(31);
	sys_write32(reg, base + reg_off);
	reg &= ~(GENMASK(26, 24) | GENMASK(3, 0));
	reg |= FIELD_PREP(GENMASK(3, 0), div - 1U);
	reg |= BIT(31);
	sys_write32(reg, base + reg_off);
	return 0;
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
	if (ccu_cctl_is_cpu(id) || ccu_cctl_is_rate_only(id)) {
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
	if (ccu_cctl_is_cpu(id) || ccu_cctl_is_rate_only(id)) {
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
	if (ccu_cctl_is_cpu(id) || ccu_cctl_is_rate_only(id)) {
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

	if (ccu_cctl_is_sdmmc(reg)) {
		uint32_t base = config->bases[base_idx];
		uint32_t value = sys_read32(base + reg);
		uint32_t src = (value & CCU_SDMMC_CLK_SRC_MASK) ==
				       (CCU_SDMMC_CLK_SRC_PLL_PERIPH << 24) ?
				       ccu_cctl_pll_periph_rate(base) :
				       ALLWINNER_CCU_HOSC_RATE;
		uint32_t m = (value & CCU_SDMMC_M_MASK) + 1U;
		uint32_t n = FIELD_GET(GENMASK(17, 16), value);

		*rate = src / (m << n);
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
	if (reg == CCU_PLL_AUDIO_REG) {
		*rate = ccu_cctl_pll_audio_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_PLL_VIDEO_REG) {
		*rate = ccu_cctl_pll_video_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_PLL_VE_REG || reg == CCU_VE_CLK_REG) {
		*rate = ccu_cctl_pll_ve_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_DEBE_CLK_REG || reg == CCU_DEFE_CLK_REG) {
		uint32_t base = config->bases[base_idx];
		uint32_t value = sys_read32(base + reg);
		uint32_t div = FIELD_GET(GENMASK(3, 0), value) + 1U;

		*rate = ccu_cctl_pll_video_rate(base) / div;
		return 0;
	}
	if (reg == CCU_TCON_CLK_REG) {
		*rate = ccu_cctl_pll_video_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_CSI_CLK_REG) {
		*rate = ccu_cctl_csi_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_IR_CLK_REG) {
		*rate = ccu_cctl_ir_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_CLK_OUT_REG) {
		*rate = ccu_cctl_clk_out_rate(config->bases[base_idx]);
		return 0;
	}
	if (reg == CCU_CODEC_CLK_REG) {
		*rate = ccu_cctl_pll_audio_rate(config->bases[base_idx]);
		return 0;
	}

	return -ENOTSUP;
}

static int ccu_cctl_set_rate(const struct device *dev,
			     clock_control_subsys_t sys,
			     clock_control_subsys_rate_t rate)
{
	const struct ccu_cctl_config *config = dev->config;
	struct ccu_cctl_data *data = dev->data;
	uint32_t id = (uint32_t)(uintptr_t)sys;
	uint32_t base_idx = ALLWINNER_CCU_ID_BASE(id);
	uint32_t reg = ALLWINNER_CCU_ID_REG(id);
	uint32_t hz = (uint32_t)(uintptr_t)rate;
	uint32_t src_hz, src_sel, div, n, out_dly, sample_dly;

	if (base_idx >= config->n_bases) {
		return -EINVAL;
	}
	if (reg == CCU_PLL_AUDIO_REG) {
		return ccu_cctl_set_pll(config->bases[base_idx], reg, hz, true);
	}
	if (reg == CCU_PLL_VIDEO_REG || reg == CCU_PLL_VE_REG) {
		return ccu_cctl_set_pll(config->bases[base_idx], reg, hz, false);
	}
	if (reg == CCU_DEBE_CLK_REG || reg == CCU_DEFE_CLK_REG) {
		return ccu_cctl_set_display_clk(config->bases[base_idx], reg, hz);
	}
	if (reg == CCU_TCON_CLK_REG) {
		K_SPINLOCK(&data->lock) {
			uint32_t base = config->bases[base_idx];
			uint32_t value = sys_read32(base + reg);

			value &= ~GENMASK(26, 24);
			value |= BIT(31);
			sys_write32(value, base + reg);
		}
		return 0;
	}
	if (reg == CCU_CSI_CLK_REG) {
		int ret;

		K_SPINLOCK(&data->lock) {
			ret = ccu_cctl_set_csi_clk(config->bases[base_idx], hz);
		}
		return ret;
	}
	if (reg == CCU_IR_CLK_REG) {
		int ret;

		K_SPINLOCK(&data->lock) {
			ret = ccu_cctl_set_ir_clk(config->bases[base_idx], hz);
		}
		return ret;
	}
	if (reg == CCU_CLK_OUT_REG) {
		int ret;

		K_SPINLOCK(&data->lock) {
			ret = ccu_cctl_set_clk_out(config->bases[base_idx], hz);
		}
		return ret;
	}
	if (!ccu_cctl_is_sdmmc(reg)) {
		return -ENOTSUP;
	}
	if (hz == 0U || hz > CCU_SDMMC_MAX_RATE) {
		return -EINVAL;
	}

	if (hz <= ALLWINNER_CCU_HOSC_RATE) {
		src_hz = ALLWINNER_CCU_HOSC_RATE;
		src_sel = CCU_SDMMC_CLK_SRC_HOSC;
	} else {
		src_hz = ccu_cctl_pll_periph_rate(config->bases[base_idx]);
		src_sel = CCU_SDMMC_CLK_SRC_PLL_PERIPH;
	}

	div = DIV_ROUND_UP(src_hz, hz);
	for (n = 0; div > 16U; n++) {
		div = DIV_ROUND_UP(div, 2U);
	}
	if (n > 3U) {
		return -EINVAL;
	}

	if (hz <= 400000U) {
		out_dly = 0;
		sample_dly = 0;
	} else if (hz <= 25000000U) {
		out_dly = 0;
		sample_dly = 5;
	} else {
		out_dly = 3;
		sample_dly = 4;
	}

	K_SPINLOCK(&data->lock) {
		uint32_t base = config->bases[base_idx];
		uint32_t value = sys_read32(base + reg) & CCU_SDMMC_CLK_GATE;

		value |= (src_sel << 24) |
			 (sample_dly << CCU_SDMMC_SAMPLE_DLY_SHIFT) |
			 (n << CCU_SDMMC_N_SHIFT) |
			 (out_dly << CCU_SDMMC_OUTPUT_DLY_SHIFT) | (div - 1U);
		sys_write32(value, base + reg);
	}

	return 0;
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
