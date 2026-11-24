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

/* Gen12/TGL PAT table: 8 entries at stride 4. */
#define GEN12_PAT_INDEX(n)                      XE_REG(0x4800 + ((n) * 4))
#define   GEN12_PAT_UC                          0u
#define   GEN12_PAT_WC                          1u
#define   GEN12_PAT_WT                          2u
#define   GEN12_PAT_WB                          3u

#endif /* _TGL_GT_REGS_H_ */