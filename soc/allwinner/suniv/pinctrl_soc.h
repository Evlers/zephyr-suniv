/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv pinctrl SoC definitions.
 */

#ifndef ZEPHYR_SOC_ALLWINNER_SUNIV_PINCTRL_SOC_H_
#define ZEPHYR_SOC_ALLWINNER_SUNIV_PINCTRL_SOC_H_

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/pinctrl/allwinner-pinctrl.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pinctrl_soc_pin_t {
	uint32_t pinmux;
	uint8_t pull;
	/* drive level 0..3, ALLWINNER_PIO_DRIVE_KEEP leaves the reset value */
	uint8_t drive;
} pinctrl_soc_pin_t;

#define ALLWINNER_PIO_DRIVE_KEEP	0xff
#define ALLWINNER_PIO_PULL_KEEP		0xff

#define ALLWINNER_PIO_PULL_NONE		0
#define ALLWINNER_PIO_PULL_UP		1
#define ALLWINNER_PIO_PULL_DOWN		2

#define ALLWINNER_DT_PULL(node_id)						\
	(DT_PROP(node_id, bias_pull_up) ?					\
		ALLWINNER_PIO_PULL_UP :						\
	 (DT_PROP(node_id, bias_pull_down) ?					\
		ALLWINNER_PIO_PULL_DOWN :					\
	  (DT_PROP(node_id, bias_disable) ?					\
		ALLWINNER_PIO_PULL_NONE : ALLWINNER_PIO_PULL_KEEP)))

#define Z_PINCTRL_STATE_PIN_INIT(node_id, prop, idx)				\
	{									\
		.pinmux = DT_PROP_BY_IDX(node_id, prop, idx),			\
		.pull = ALLWINNER_DT_PULL(node_id),				\
		.drive = DT_PROP_OR(node_id, allwinner_drive_level,		\
				    ALLWINNER_PIO_DRIVE_KEEP)			\
	},

/*
 * A pinctrl state (pinctrl-0, ...) is a phandle-array of pin group nodes;
 * every group lists its pins in child nodes with a pinmux property.
 */
#define Z_PINCTRL_STATE_GROUP_PINS(node_id, prop, idx)				\
	DT_FOREACH_CHILD_VARGS(DT_PHANDLE_BY_IDX(node_id, prop, idx),		\
			       DT_FOREACH_PROP_ELEM, pinmux,			\
			       Z_PINCTRL_STATE_PIN_INIT)

/*
 * Invoke the per-node group iterator directly: calling DT_FOREACH_PROP_ELEM
 * here would be suppressed inside its own expansion, because this macro is
 * itself expanded from the state loop in pinctrl.h.
 */
#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)				\
	{ DT_CAT4(node_id, _P_, prop, _FOREACH_PROP_ELEM)(			\
		  Z_PINCTRL_STATE_GROUP_PINS) }

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SOC_ALLWINNER_SUNIV_PINCTRL_SOC_H_ */
