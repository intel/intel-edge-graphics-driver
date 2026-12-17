// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 Intel Corporation
 */

#ifndef _TGL_GT_REGS_H_
#define _TGL_GT_REGS_H_

#include "cmn_reg_defs.h"

/*
 * Gen12/TGL GT register definitions.
 *
 * TGL-only register addresses are collected in this platform header;
 * registers proven identical across platforms live in cmn_gt_regs.h
 * instead (prunable together with cmn_gt_regs.h when only one platform
 * is kept).
 */

/* Gen12/TGL forcewake ACK register; the request register is FORCEWAKE_GT
 * in cmn_gt_regs.h, shared with the other platforms. */
#define GEN12_FORCEWAKE_ACK                     XE_REG(0x130044)
#define   GEN12_FORCEWAKE_ACK_BIT               REG_BIT(0)

/*
 * Gen12/TGL GT frequency registers. Unlike MTL/Xe2, the fused caps live in
 * GEN6_RP_STATE_CAP (MCHBAR mirror 0x140000 + 0x5998) with fields in units of
 * 50 MHz, and the actual (CAGF) frequency is in GEN12_RPSTAT1, in the 16.67 MHz
 * "hw unit". The MTL_* freq registers read 0 on Gen12.
 */
#define GEN6_RP_STATE_CAP                       XE_REG(0x145998)
#define   GEN12_RP0_CAP_MASK                    REG_GENMASK(7, 0)
#define   GEN12_RPN_CAP_MASK                    REG_GENMASK(23, 16)

/* Efficient frequency (RPe) is pcode-resolved and lives in a separate register
 * on Gen10+, not in the RP_STATE_CAP RP1 field (field [15:8], 50 MHz units). */
#define GEN10_FREQ_INFO_REC                     XE_REG(0x145ef0)
#define   GEN12_RPE_MASK                        REG_GENMASK(15, 8)

#define GEN12_RPSTAT1                           XE_REG(0x1381b4)
#define   GEN12_CAGF_MASK                       REG_GENMASK(19, 11)

/* TGL pcode frequency-efficiency throttle reason (not part of the common mask). */
#define TGL_PERF_LIMIT_INEFFICIENT_MASK         REG_BIT(13)

/* Gen12/TGL PAT table: 8 entries at stride 4. */
#define GEN12_PAT_INDEX(n)                      XE_REG(0x4800 + ((n) * 4))
#define   GEN12_PAT_UC                          0u
#define   GEN12_PAT_WC                          1u
#define   GEN12_PAT_WT                          2u
#define   GEN12_PAT_WB                          3u
#define GEN12_PAT_TABLE_SIZE                    8
extern const u32 gen12_pat_table[GEN12_PAT_TABLE_SIZE];

/*
 * Gen12 MOCS. The control bank is the shared GLOBAL_MOCS at 0x4000
 * (GLOBAL_MOCS, defined in cmn_gt_regs.h), but Gen12 ALSO requires the L3
 * bank LNCFCMOCS at 0xb020 (two 16-bit entries per register) that Xe2 folds
 * into GLOBAL_MOCS. RING_CMD_CCTL carries a table index into these. TGL
 * (GRAPHICS_VERx100 < 1250) is non-MCR, so direct MMIO writes are correct.
 */
#define XELP_LNCFCMOCS(i)                       XE_REG(0xb020 + ((i) * 4))
#define GEN12_NUM_MOCS_ENTRIES                  64

/* GLOBAL_MOCS control-value fields (bit positions per bspec). */
#define LE_CACHEABILITY(v)                      ((v) << 0)
#define LE_TGT_CACHE(v)                         ((v) << 2)
#define LE_LRUM(v)                              ((v) << 4)
#define LE_AOM(v)                               ((v) << 6)
#define LE_RSC(v)                               ((v) << 7)
#define LE_SCC(v)                               ((v) << 8)
#define LE_SSE(v)                               ((v) << 17)
/* LE_0_PAGETABLE only defers to the PTE up to Gen11; on Gen12 it means the same as LE_1_UC. */
#define LE_0_PAGETABLE                          LE_CACHEABILITY(0)
#define LE_1_UC                                 LE_CACHEABILITY(1)
#define LE_3_WB                                 LE_CACHEABILITY(3)
#define LE_TC_0_PAGETABLE                       LE_TGT_CACHE(0)
#define LE_TC_1_LLC                             LE_TGT_CACHE(1)

/* LNCFCMOCS L3-value fields. */
#define L3_CACHEABILITY(v)                      ((v) << 4)
#define L3_1_UC                                 L3_CACHEABILITY(1)
#define L3_3_WB                                 L3_CACHEABILITY(3)

#endif /* _TGL_GT_REGS_H_ */