// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2022 Intel Corporation
 */

#ifndef _PTL_GUC_REGS_H_
#define _PTL_GUC_REGS_H_

#include "cmn_reg_defs.h"

/*
 * PTL/WCL (Xe2+) GuC registers.  Registers used by the platform-independent
 * code live in cmn_guc_regs.h, which includes this file when PTL support is
 * built.
 */

/* Xe2+ (graphics IP version >= 20, e.g. PTL) GGTT TLB invalidate path.
 * The legacy GUC_TLB_INV_CR (cmn_guc_regs.h) is a silent no-op on this generation;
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

#endif
