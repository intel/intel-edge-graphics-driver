// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2023 Intel Corporation
 */

#ifndef _PTL_GT_REGS_H_
#define _PTL_GT_REGS_H_

#include "cmn_reg_defs.h"

/*
 * PTL/WCL-only GT registers.  Registers used by the platform-independent
 * code live in cmn_gt_regs.h, which includes this file when PTL support is
 * built.
 */
#define FORCEWAKE_ACK_GT_MTL			XE_REG(0xdfc)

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

#endif
