/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test-only fault injection for the suniv display driver.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_TEST_H_
#define ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_TEST_H_

#include <zephyr/device.h>

#if defined(CONFIG_DISPLAY_SUNIV_TEST_HOOKS)
/**
 * @brief Force the next DEBE load wait to time out.
 *
 * Arm immediately before a test operation that waits for a load.
 * The fault is consumed once. Recovery uses its normal timeout.
 */
void suniv_display_debug_fail_next_load(const struct device *dev);
#endif

#endif /* ZEPHYR_DRIVERS_DISPLAY_SUNIV_DISPLAY_TEST_H_ */
