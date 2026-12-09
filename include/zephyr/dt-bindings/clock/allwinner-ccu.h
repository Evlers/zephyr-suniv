/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Allwinner sunxi CCU clock and reset ID encoding.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_ALLWINNER_CCU_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_ALLWINNER_CCU_H_

/*
 * Allwinner sunxi CCU family clock/reset id encoding.
 *
 *   id = (base_index << 20) | (reg_offset << 8) | bit
 *
 * base_index selects one of the bases listed in the 'ccu-bases' property of
 * the CCU node; reg_offset is the register offset within that CCU (low 12
 * bits); bit is the gate/reset bit in the register.
 */

#define ALLWINNER_CCU_MAIN		0
#define ALLWINNER_CCU_R		1
#define ALLWINNER_CCU_RTC		2

#define ALLWINNER_CCU_ID(base, reg, bit)	(((base) << 20) | ((reg) << 8) | (bit))

#define ALLWINNER_CCU_ID_BASE(id)		((id) >> 20)
#define ALLWINNER_CCU_ID_REG(id)		(((id) >> 8) & 0xfff)
#define ALLWINNER_CCU_ID_BIT(id)		((id) & 0xff)

/*
 * A clock id whose bit field is ALLWINNER_CCU_BIT_RATE is not a gate: it
 * names a rate-only clock (for example CLK_CPU) in the register of the id.
 * clock_control_on()/off() do nothing for such a clock.
 */
#define ALLWINNER_CCU_BIT_RATE			0xff

/* Crystal oscillator and 32k clock rates shared by the sunxi family */
#define ALLWINNER_CCU_HOSC_RATE		24000000
#define ALLWINNER_CCU_CLK32K_RATE	32768

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_ALLWINNER_CCU_H_ */
