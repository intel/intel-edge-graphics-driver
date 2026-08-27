// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2023 Intel Corporation
 */

#ifndef _XE_GT_REGS_H_
#define _XE_GT_REGS_H_

#include "xe_reg_defs.h"

/*
 * The GSI register range [0x0 - 0x40000) is replicated at a higher offset
 * for the media GT.  xe_mmio and xe_gt_mcr functions will automatically
 * translate offsets by MEDIA_GT_GSI_OFFSET when operating on the media GT.
 */
#define MEDIA_GT_GSI_OFFSET				0x380000
#define FORCEWAKE_ACK_GT_MTL			XE_REG(0xdfc)

#define GDRST					XE_REG(0x941c)
#define   GRDOM_GUC				REG_BIT(3)
#define   GRDOM_FULL				REG_BIT(0)
#define PMINTRMSK				XE_REG(0xa168)
#define   ARAT_EXPIRED_INTRMSK			REG_BIT(9)
#define FORCEWAKE_GT				XE_REG(0xa188)

/*
 * RC6 (deep GT idle) control.  Programming RC_CONTROL is what actually lets
 * the GT power-gate at idle; GuC SLPC GUCRC handoff alone is not sufficient.
 * Requires force-wake held during the write.
 */
#define RC_CONTROL				XE_REG(0xa090)
#define   RC_CTL_HW_ENABLE			REG_BIT(31)
#define   RC_CTL_TO_MODE			REG_BIT(28)
#define   RC_CTL_RC6_ENABLE			REG_BIT(18)
#define RC_STATE				XE_REG(0xa094)
#define RC_IDLE_HYSTERESIS			XE_REG(0xa0ac)

/* GT frequency registers (MTL/PTL) */
#define MTL_MIRROR_TARGET_WP1			XE_REG(0xc60)
#define   MTL_CAGF_MASK				REG_GENMASK(8, 0)
#define   MTL_CC_MASK				REG_GENMASK(12, 9)	/* GT C-state: 0=C0, 3=C6 */

/*
 * RC6 (GT deep-idle) residency counter.  Free-running 32-bit counter that
 * increments at 1.28us per tick while the GT is power-gated and freezes when
 * the GT is busy.  Read without force-wake: force-wake wakes the GT and stops
 * it accruing residency.  Available on the integrated GPU.
 */
#define GT_GFX_RC6				XE_REG(0x138108)

#define RPNSWREQ				XE_REG(0xa008)
#define   REQ_RATIO_MASK			REG_GENMASK(31, 23)

/* MTL/PTL RP state capability and efficient-frequency registers */
#define MTL_RP_STATE_CAP			XE_REG(0x138000)
#define   MTL_RPN_CAP_MASK			REG_GENMASK(24, 16)
#define   MTL_RP0_CAP_MASK			REG_GENMASK(8, 0)

#define MTL_GT_RPA_FREQUENCY			XE_REG(0x138008)
#define   MTL_RPA_MASK				REG_GENMASK(8, 0)

#define MTL_GT_RPE_FREQUENCY			XE_REG(0x13800c)
#define   MTL_RPE_MASK				REG_GENMASK(8, 0)

/*
 * GLOBAL_MOCS[i] table (Xe2+).
 *
 * The hardware register file supports up to 64 entries at 0x4000+i*4,
 * but Xe2/Xe3 (PTL/LNL/BMG) only programs the first 16.
 */
#define XELP_GLOBAL_MOCS(i)			XE_REG(0x4000 + (i) * 4)
#define   MOCS_IG_PAT				REG_BIT(8)
#define   MOCS_L3_CLOS_MASK			REG_GENMASK(7, 6)
#define   MOCS_L3_POLICY_MASK			REG_GENMASK(5, 4)
#define   MOCS_L4_POLICY_MASK			REG_GENMASK(3, 2)
#define   MOCS_XE2_L3_0_WB			(0u << 4)
#define   MOCS_XE2_L3_1_XD			(1u << 4)
#define   MOCS_XE2_L3_3_UC			(3u << 4)
#define   MOCS_L4_0_WB				(0u << 2)
#define   MOCS_L4_1_WT				(1u << 2)
#define   MOCS_L4_3_UC				(3u << 2)

#define XE2_NUM_MOCS_ENTRIES			16

/*
 * Xe2 flat-CCS enable bit.
 *
 * On Xe2 the flat-CCS metadata region is a BIOS carveout in stolen memory.
 * The kernel driver only reads bit 0 of XE2_FLAT_CCS_BASE_RANGE_LOWER to
 * detect whether BIOS enabled it; writes are not performed.
 *
 * This is a multicast (MCR) register.  On single-slice iGPUs (WCL/PTL) a
 * plain mmio_read32 returns the correct value because there is only one L3
 * node; multi-slice parts would require steered reads via MCFG_MCR_SELECTOR.
 */
#define XE2_FLAT_CCS_BASE_RANGE_LOWER		XE_REG(0x8800)
#define   XE2_FLAT_CCS_ENABLE			REG_BIT(0)

/*
 * GT throttle reasons.  GT-BAR register, requires forcewake.
 * Mask selects the architecturally-defined reason bits.
 */
#define GT0_PERF_LIMIT_REASONS			XE_REG(0x1381a8)
#define   GT0_PERF_LIMIT_REASONS_MASK		0xde3

/*
 * GT geometry topology fuses (main-GT GSI range).  All plain MMIO reads: on a
 * single-slice iGPU the unsteered default MCR target is the only populated
 * slice, so a direct read returns that slice's fuse.  Force-wake must be held
 * during the read.  Reference decode on PTL (0xb0b0): DSS_ENABLE=0x2d (4 DSS),
 * EU_ENABLE=0xff (8 EU/DSS).
 *
 * XELP_GT_GEOMETRY_DSS_ENABLE: per-DSS (Xe-core) enable bitmask; hweight is the
 * enabled DSS count.  XELP_EU_ENABLE: per-DSS EU enable mask (EU_ENA_MASK wide);
 * hweight is EUs enabled per DSS.
 */
#define XELP_GT_GEOMETRY_DSS_ENABLE		XE_REG(0x913c)
#define XELP_EU_ENABLE				XE_REG(0x9134)
#define   XELP_EU_ENA_MASK			REG_GENMASK(7, 0)

#endif
