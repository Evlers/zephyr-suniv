/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * suniv timer0 as the Zephyr system tick.
 *
 * The RT-Thread BSP uses this exact block:
 *   base   0x01C20C00
 *   IRQ    13
 *   clock  24 MHz, divided by 2 inside the timer
 *   tick   1000 Hz (reload 12 MHz / 1000)
 *
 * The Zephyr configuration uses 100 Hz, so the reload is 12 MHz / 100.
 * The timer counts down from INTV, so INTV - CUR is the free-running
 * cycle count used by k_cycle_get_32().
 */

#define DT_DRV_COMPAT allwinner_suniv_timer

#include <zephyr/init.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/sys_io.h>

#define TIMER_BASE DT_INST_REG_ADDR(0)

/*
 * The suniv timer block contains three identical timers, each spanning
 * 0x10 bytes starting at 0x10: timer 0 at 0x10, timer 1 at 0x20 and timer 2
 * at 0x30. Timer 0 is the periodic tick; timer 1 is left free running as the
 * cycle counter (the same split the RT-Thread BSP uses).
 *
 * The interrupt enable/status registers at 0x00/0x04 are shared by all three
 * timers, so they must stay relative to TIMER_BASE.
 */
#define TIMER1_NODE            DT_NODELABEL(timer1)
#define TIMER1_CHANNEL         DT_REG_ADDR(TIMER1_NODE)
#define TIMER_CHANNEL_BASE(ch) (TIMER_BASE + 0x10U * ((ch) + 1U))

BUILD_ASSERT(DT_NODE_HAS_STATUS(TIMER1_NODE, okay),
	     "timer1 must be enabled as the system clocksource");
BUILD_ASSERT(TIMER1_CHANNEL == 1, "timer1 must use channel 1");

#define TIMER1_CTRL (TIMER_CHANNEL_BASE(TIMER1_CHANNEL) + 0x00)
#define TIMER1_INTV (TIMER_CHANNEL_BASE(TIMER1_CHANNEL) + 0x04)
#define TIMER1_CUR  (TIMER_CHANNEL_BASE(TIMER1_CHANNEL) + 0x08)

#define TIMER_IRQ_EN  0x00
#define TIMER_IRQ_STA 0x04
#define TIMER_CTRL    0x10
#define TIMER_INTV    0x14
#define TIMER_CUR     0x18

#define TIMER_CTRL_ENABLE BIT(0)
#define TIMER_CTRL_RELOAD BIT(1)
#define TIMER_CTRL_24M    BIT(2)
#define TIMER_CTRL_DIV2   BIT(4)

#define CYCLES_PER_TICK (sys_clock_hw_cycles_per_sec() / CONFIG_SYS_CLOCK_TICKS_PER_SEC)

BUILD_ASSERT(DT_INST_PROP(0, clock_frequency) == 24000000,
	     "suniv timer input clock must be 24 MHz");
BUILD_ASSERT((DT_INST_PROP(0, clock_frequency) / 2) == CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC,
	     "timer /2 must match CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC");

static struct k_spinlock lock;
static uint32_t last_tick_cycle;

static inline uint32_t free_running_cycles(void)
{
	/*
	 * Timer 1 counts down from 0xffffffff. The Zephyr clock API expects
	 * a monotonically increasing counter, so invert the raw value.
	 */
	return ~sys_read32(TIMER1_CUR);
}

static void timer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	k_spinlock_key_t key = k_spin_lock(&lock);

	if ((sys_read32(TIMER_BASE + TIMER_IRQ_STA) & BIT(0)) == 0U) {
		k_spin_unlock(&lock, key);
		return;
	}

	sys_write32(BIT(0), TIMER_BASE + TIMER_IRQ_STA);

	uint32_t elapsed = free_running_cycles() - last_tick_cycle;
	uint32_t ticks = elapsed / CYCLES_PER_TICK;

	last_tick_cycle += ticks * CYCLES_PER_TICK;

	k_spin_unlock(&lock, key);

	if (ticks != 0U) {
		sys_clock_announce((int32_t)ticks);
	}
}

void sys_clock_set_timeout(uint32_t ticks, bool idle)
{
	ARG_UNUSED(ticks);
	ARG_UNUSED(idle);

	/* Tickful timer: the periodic interrupt always fires once per tick. */
}

uint32_t sys_clock_elapsed(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint32_t elapsed = free_running_cycles() - last_tick_cycle;

	k_spin_unlock(&lock, key);

	return elapsed / CYCLES_PER_TICK;
}

uint32_t sys_clock_cycle_get_32(void)
{
	return free_running_cycles();
}

static int timer_suniv_init(void)
{
	/* Timer 1: free-running cycle counter, no interrupt. */
	sys_write32(0U, TIMER1_CTRL);
	sys_write32(0U, TIMER_BASE + TIMER_IRQ_EN);
	sys_write32(0xffffffffU, TIMER1_INTV);
	sys_write32(TIMER_CTRL_ENABLE | TIMER_CTRL_24M | TIMER_CTRL_DIV2 | TIMER_CTRL_RELOAD,
		    TIMER1_CTRL);

	/* Timer 0: periodic tick. */
	sys_write32(0U, TIMER_BASE + TIMER_CTRL);
	sys_write32(BIT(0), TIMER_BASE + TIMER_IRQ_STA);
	sys_write32(0U, TIMER_BASE + TIMER_IRQ_EN);
	sys_write32(0U, TIMER_BASE + TIMER_CUR);

	/* Continuous, /2, 24 MHz input, reload from INTV. */
	sys_write32(CYCLES_PER_TICK, TIMER_BASE + TIMER_INTV);
	sys_write32(TIMER_CTRL_ENABLE | TIMER_CTRL_24M | TIMER_CTRL_DIV2, TIMER_BASE + TIMER_CTRL);

	last_tick_cycle = free_running_cycles();

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), timer_isr, NULL, 0);
	irq_enable(DT_INST_IRQN(0));

	sys_write32(BIT(0), TIMER_BASE + TIMER_IRQ_EN);

	return 0;
}

SYS_INIT(timer_suniv_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
