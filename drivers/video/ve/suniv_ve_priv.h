/*
 * Copyright (c) 2026 Evlers
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal definitions shared between the suniv video engine bring-up
 * (suniv_ve.c) and the JPEG and H.264 decode front ends.
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_PRIV_H_
#define ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_PRIV_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

struct suniv_ve_config {
	uintptr_t base;
	uintptr_t sysctrl;
	const struct device *clock_dev;
	clock_control_subsys_t clk_bus;
	clock_control_subsys_t clk_mod;
	clock_control_subsys_t clk_ram;
	clock_control_subsys_t clk_pll;
	struct reset_dt_spec reset;
	uint32_t clock_rate;
	unsigned int irq;
};

struct suniv_ve_data {
	uint32_t version;
	atomic_t irq_count;
	/* Only a successful explicit reset can clear a recovery failure. */
	bool faulted;
	struct k_mutex lock;
	struct k_sem irq_sem;
	uint32_t irq_status;
};

/**
 * @brief Reset the engine and discard pending completions.
 *
 * The caller must hold the engine mutex. A failed reset leaves IRQs disabled.
 *
 * @param dev Suniv VE device.
 *
 * @retval 0 Engine ready.
 * @return Negative reset or version check error on failure.
 */
int suniv_ve_reset_hw(const struct device *dev);

/* VE registers (offsets from the VE base, F1C200s memory map). */
#define VE_MODE_REG			0x00U
#define VE_MODE_REC_WR_MODE_2MB		BIT(20)
#define VE_MODE_DDR_MODE_BW_128		(0x03U << 16)
#define VE_MODE_DEC_H264		(0x01U << 0)
#define VE_MODE_DEC_MPEG		(0x00U << 0)
#define VE_MODE_PIC_WIDTH_MORE_2048	BIT(21)
#define VE_MODE_PIC_WIDTH_IS_4096	BIT(22)

/* Output format registers (shared with the H.264 front end). */
#define VE_CHROMA_BUF_LEN		0xe8U
#define VE_SECONDARY_OUT_FMT_TILED_32_NV12 (0x00U << 30)
#define VE_PRIMARY_OUT_FMT		0xecU
#define VE_PRIMARY_OUT_FMT_TILED_32_NV12 (0x00U << 4)
#define VE_VERSION_REG			0xf0U
#define VE_VERSION_SHIFT		16U

/* The shared interrupt uses a different register bank in AVC mode. */
#define VE_AVC_CTRL			0x220U
#define VE_AVC_STATUS			0x228U
#define VE_AVC_DONE			BIT(0)
#define VE_AVC_ERROR			BIT(1)
#define VE_AVC_STARVED			BIT(2)
#define VE_AVC_IRQ_MASK			(VE_AVC_DONE | VE_AVC_ERROR | VE_AVC_STARVED)

/* MPEG/JPEG decode engine registers (base 0x100, mainline cedrus layout). */
#define VE_DEC_MPEG_CTRL		(0x100U + 0x14U)
#define VE_DEC_MPEG_CTRL_FINISH_IRQ_EN	BIT(3)
#define VE_DEC_MPEG_CTRL_ERROR_IRQ_EN	BIT(4)
#define VE_DEC_MPEG_CTRL_VLD_DATA_REQ_IRQ_EN BIT(5)
#define VE_DEC_MPEG_CTRL_IRQ_MASK \
	(VE_DEC_MPEG_CTRL_FINISH_IRQ_EN | VE_DEC_MPEG_CTRL_ERROR_IRQ_EN | \
	 VE_DEC_MPEG_CTRL_VLD_DATA_REQ_IRQ_EN)
#define VE_DEC_MPEG_CTRL_JPEG_FORCE_420	BIT(18)

#define VE_DEC_MPEG_TRIGGER		(0x100U + 0x18U)
#define VE_DEC_MPEG_TRIGGER_CHROMA_FMT_420 (0x00U << 27)
#define VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422 (0x02U << 27)
#define VE_DEC_MPEG_TRIGGER_CHROMA_FMT_444 (0x03U << 27)
#define VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422T (0x04U << 27)
#define VE_DEC_MPEG_TRIGGER_JPEG	(0x03U << 24)
#define VE_DEC_MPEG_TRIGGER_HW_JPEG_VLD	(0x0eU << 0)

#define VE_DEC_MPEG_STATUS		(0x100U + 0x1cU)
#define VE_DEC_MPEG_STATUS_SUCCESS	BIT(0)
#define VE_DEC_MPEG_STATUS_ERROR	BIT(1)
#define VE_DEC_MPEG_STATUS_VLD_DATA_REQ	BIT(2)
#define VE_DEC_MPEG_STATUS_CHECK_MASK \
	(VE_DEC_MPEG_STATUS_SUCCESS | VE_DEC_MPEG_STATUS_ERROR | \
	 VE_DEC_MPEG_STATUS_VLD_DATA_REQ)
#define VE_DEC_MPEG_STATUS_CHECK_ERROR \
	(VE_DEC_MPEG_STATUS_ERROR | VE_DEC_MPEG_STATUS_VLD_DATA_REQ)

#define VE_DEC_MPEG_VLD_ADDR		(0x100U + 0x28U)
#define VE_DEC_MPEG_VLD_ADDR_FIRST_PIC_DATA BIT(30)
#define VE_DEC_MPEG_VLD_ADDR_LAST_PIC_DATA BIT(29)
#define VE_DEC_MPEG_VLD_ADDR_VALID_PIC_DATA BIT(28)
/* Address bits 27:4 are stored in place, bits 31:28 move to bits 3:0; the
 * low four address bits are dropped so the buffer must be 16-byte aligned. */
#define VE_DEC_MPEG_VLD_ADDR_BASE(a) \
	(((uint32_t)(a) & GENMASK(27, 4)) | \
	 (((uint32_t)(a) >> 28) & GENMASK(3, 0)))
#define VE_DEC_MPEG_VLD_OFFSET		(0x100U + 0x2cU)
#define VE_DEC_MPEG_VLD_LEN		(0x100U + 0x30U)
#define VE_DEC_MPEG_VLD_END_ADDR	(0x100U + 0x34U)

#define VE_DEC_MPEG_IQMINPUT		(0x100U + 0x80U)
#define VE_DEC_MPEG_IQMINPUT_FLAG_INTRA (0x01U << 14)
#define VE_DEC_MPEG_IQMINPUT_FLAG_NON_INTRA (0x00U << 14)
#define VE_DEC_MPEG_IQMINPUT_WEIGHT(i, v) \
	((((uint32_t)(i) & 0x3fU) << 8) | ((uint32_t)(v) & 0xffU))

#define VE_DEC_MPEG_JPEG_SIZE		(0x100U + 0xb8U)
#define VE_DEC_MPEG_JPEG_SIZE_WIDTH(w) \
	((((uint32_t)(w) - 1U) & 0x7ffU) << 0)
#define VE_DEC_MPEG_JPEG_SIZE_HEIGHT(h) \
	((((uint32_t)(h) - 1U) & 0x7ffU) << 16)
#define VE_DEC_MPEG_JPEG_RES_INT	(0x100U + 0xc0U)
#define VE_DEC_MPEG_ROT_LUMA		(0x100U + 0xccU)
#define VE_DEC_MPEG_ROT_CHROMA		(0x100U + 0xd0U)
#define VE_DEC_MPEG_SD_ROT_DBLK_CTL	(0x100U + 0xd4U)
#define VE_DEC_MPEG_SRAM_RW_OFFSET	(0x100U + 0xe0U)
#define VE_DEC_MPEG_SRAM_RW_DATA	(0x100U + 0xe4U)

#endif /* ZEPHYR_DRIVERS_VIDEO_SUNIV_VE_PRIV_H_ */
