// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2022 Intel Corporation
 */

#ifndef _XE_GUC_REGS_H_
#define _XE_GUC_REGS_H_

#include "oal.h"

#include "xe_reg_defs.h"

/* Definitions of GuC H/W registers, bits, etc */

/* Graphics Domain Reset (xe_gt_regs.h: XE_REG(0x941c)) */
#define GDRST					XE_REG(0x941c)
#define   GRDOM_FULL				REG_BIT(0)
#define   GRDOM_GUC				REG_BIT(3)

/* Per-engine reset control (base + 0xd0) */
#define RING_RESET_CTL(base)			((base) + 0xd0)
#define   RESET_CTL_REQUEST_RESET		REG_BIT(0)
#define   RESET_CTL_READY_TO_RESET		REG_BIT(1)
#define   RESET_CTL_CAT_ERROR			REG_BIT(2)

#define DIST_DBS_POPULATED			XE_REG(0xd08)
#define   DOORBELLS_PER_SQIDI_MASK		REG_GENMASK(23, 16)

#define GUC_STATUS				XE_REG(0xc000)
#define   GS_AUTH_STATUS_MASK			REG_GENMASK(31, 30)
#define   GS_MIA_MASK				REG_GENMASK(18, 16)
#define   GS_UKERNEL_MASK			REG_GENMASK(15, 8)
#define   GS_BOOTROM_MASK			REG_GENMASK(7, 1)
#define   GS_MIA_IN_RESET			REG_BIT(0)

/* Bootrom ukernel hash-check result; valid bit set once ukernel authenticated */
#define BOOT_HASH_CHK				XE_REG(0xc010)
#define   GUC_BOOT_UKERNEL_VALID		REG_BIT(31)

#define GUC_HEADER_INFO				XE_REG(0xc014)

#define GUC_WOPCM_SIZE				XE_REG(0xc050)
#define   GUC_WOPCM_SIZE_MASK			REG_GENMASK(31, 12)
#define   GUC_WOPCM_SIZE_LOCKED			REG_BIT(0)

#define GUC_SHIM_CONTROL			XE_REG(0xc064)
#define   GUC_MOCS_INDEX_MASK			REG_GENMASK(27, 24)
#define   GUC_ENABLE_MIA_CLOCK_GATING		REG_BIT(15)
#define   GUC_ENABLE_READ_CACHE_FOR_WOPCM_DATA	REG_BIT(10)
#define   GUC_ENABLE_READ_CACHE_FOR_SRAM_DATA	REG_BIT(9)
#define   GUC_ENABLE_READ_CACHE_LOGIC		REG_BIT(1)

#define SOFT_SCRATCH(n)				XE_REG(0xc180 + (n) * 4)
#define SOFT_SCRATCH_COUNT			16

#define UOS_RSA_SCRATCH(i)			XE_REG(0xc200 + (i) * 4)
#define UOS_RSA_SCRATCH_COUNT			64

#define DMA_ADDR_0_LOW				XE_REG(0xc300)
#define DMA_ADDR_0_HIGH				XE_REG(0xc304)
#define DMA_ADDR_1_LOW				XE_REG(0xc308)
#define DMA_ADDR_1_HIGH				XE_REG(0xc30c)
#define   DMA_ADDR_SPACE_MASK			REG_GENMASK(20, 16)
#define   DMA_ADDRESS_SPACE_WOPCM		REG_FIELD_PREP(DMA_ADDR_SPACE_MASK, 7)
#define   DMA_ADDRESS_SPACE_GGTT		REG_FIELD_PREP(DMA_ADDR_SPACE_MASK, 8)
#define DMA_COPY_SIZE				XE_REG(0xc310)
#define DMA_CTRL				XE_REG(0xc314)
#define   UOS_MOVE				REG_BIT(4)
#define   START_DMA				REG_BIT(0)
#define DMA_GUC_WOPCM_OFFSET			XE_REG(0xc340)
#define   GUC_WOPCM_OFFSET_SHIFT		14
#define   GUC_WOPCM_OFFSET_MASK			REG_GENMASK(31, GUC_WOPCM_OFFSET_SHIFT)
#define   GUC_WOPCM_OFFSET_VALID		REG_BIT(0)
#define GUC_SRAM_STATUS				XE_REG(0xc398)
#define   GUC_SRAM_HANDLING_MASK		REG_GENMASK(8, 7)
#define GUC_MAX_IDLE_COUNT			XE_REG(0xc3e4)
#define   GUC_IDLE_FLOW_DISABLE			REG_BIT(31)
#define GUC_PMTIMESTAMP_LO			XE_REG(0xc3e8)
#define GUC_PMTIMESTAMP_HI			XE_REG(0xc3ec)

#define GUC_SEND_INTERRUPT			XE_REG(0xc4c8)
#define   GUC_SEND_TRIGGER			REG_BIT(0)

#define GUC_BCS_RCS_IER				XE_REG(0xc550)
#define GUC_VCS2_VCS1_IER			XE_REG(0xc554)
#define GUC_WD_VECS_IER				XE_REG(0xc558)
#define GUC_PM_P24C_IER				XE_REG(0xc55c)

#define GUC_TLB_INV_CR				XE_REG(0xcee8)
#define   GUC_TLB_INV_CR_INVALIDATE		REG_BIT(0)

/* Xe2+ (graphics IP version >= 20, e.g. PTL) GGTT TLB invalidate path.
 * The legacy GUC_TLB_INV_CR above is a silent no-op on this generation;
 * software must use this descriptor pair instead.  Sequence: write
 * DESC1.INVALIDATE first, then DESC0.VALID; HW clears DESC0.VALID when
 * the invalidation is complete.
 *
 * Use feature/role-based names rather than a product-specific prefix
 * to clarify this applies to any Xe2+ generation that exposes the
 * descriptor interface.
 */
#define GUC_GGTT_TLB_INV_DESC0			XE_REG(0xcf7c)
#define   GUC_GGTT_TLB_INV_DESC0_VALID		REG_BIT(0)
#define GUC_GGTT_TLB_INV_DESC1			XE_REG(0xcf80)
#define   GUC_GGTT_TLB_INV_DESC1_INVALIDATE	REG_BIT(6)

#define GT_PM_CONFIG				XE_REG(0x13816c)
#define   GT_DOORBELL_ENABLE			REG_BIT(0)

#define GUC_HOST_INTERRUPT			XE_REG(0x1901f0, XE_REG_OPTION_VF)

#define VF_SW_FLAG(n)				XE_REG(0x190240 + (n) * 4, XE_REG_OPTION_VF)
#define VF_SW_FLAG_COUNT			4

/* GuC Interrupt Vector */
#define GUC_INTR_GUC2HOST			REG_BIT(15)

/**
 * struct guc_doorbell_info - HW-monitored GuC doorbell cacheline layout
 * @db_status: Doorbell status word
 * @cookie: Driver cookie associated with the doorbell
 * @reserved: Reserved cacheline words
 */
struct guc_doorbell_info {
	u32 db_status;

	u32 cookie;
	u32 reserved[14];
} __packed;

#endif
