/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner suniv (F1C100s / F1C200s) register bases used by the minimal port.
 */

#ifndef ZEPHYR_SOC_ALLWINNER_SUNIV_SOC_H_
#define ZEPHYR_SOC_ALLWINNER_SUNIV_SOC_H_

#define INTC_BASE   0x01C20400U
#define TIMER0_BASE 0x01C20C00U
#define WDOG_CTRL   0x01C20CB0U
#define WDOG_CFG    0x01C20CB4U
#define WDOG_MODE   0x01C20CB8U
#define WDOG_RESET_KEY ((0x0A57U << 1) | 1U)
#define CCU_BASE    0x01C20000U

#define UART1_IRQ  2
#define TIMER0_IRQ 13

/*
 * CCU PLL / bus clock registers. The bootloader in the RT-Thread BSP leaves
 * the chip at PLL_PERIPH = 600 MHz, AHB = 200 MHz and APB = 100 MHz, which is
 * what the UART divisor (54) and the devicetree clock-frequency assume.
 */
#define CCU_PLL_CPU_CTRL     0x000U
#define CCU_PLL_PERIPH_CTRL  0x028U
#define CCU_CPU_CLK_SRC      0x050U
#define CCU_AHB_APB_CFG      0x054U
#define CCU_PLL_STABLE_TIME0 0x200U
#define CCU_PLL_STABLE_TIME1 0x204U

#define PLL_ENABLE (1U << 31)
#define PLL_STABLE (1U << 28)

#define CPU_CLK_SRC_OSC24M 1U
#define CPU_CLK_SRC_PLL    2U
#define AHB_CLK_SRC_PRE_DIV 3U

/* PLL_PERIPH = 24 MHz * (N+1) = 600 MHz. */
#define PLL_PERIPH_600M (PLL_ENABLE | (1U << 18) | (24U << 8))
/* AHB = PLL_PERIPH / 3, APB = AHB / 2. */
#define AHB_APB_200_100M 0x00003180U
/* PLL_CPU = 24 MHz * (N+1) = 408 MHz, the bootloader frequency. */
#define PLL_CPU_408M (PLL_ENABLE | (16U << 8))

/*
 * PLL configuration fields. PLL_PERIPH's output is 24 MHz * N * K; its M
 * field only affects the plltest back-door clock, so it is not compared.
 */
#define PLL_PERIPH_CFG_MASK 0x00041f30U
#define PLL_CPU_CFG_MASK    0x00031f33U
/* AHB source / pre-divider / divider and APB ratio fields. */
#define AHB_APB_CFG_MASK    0x000033f0U

#endif /* ZEPHYR_SOC_ALLWINNER_SUNIV_SOC_H_ */
