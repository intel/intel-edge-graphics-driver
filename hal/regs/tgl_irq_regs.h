// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 Intel Corporation
 */

#ifndef _TGL_IRQ_REGS_H_
#define _TGL_IRQ_REGS_H_

#include "cmn_reg_defs.h"

/*
 * Gen12/TGL interrupt register definitions.
 *
 * TGL uses GFX_MSTR_INTR directly, without the DG1/PTL tile-wrapper gate.
 * Same address as GFX_MSTR_IRQ in ptl_irq_regs.h, but different read/write
 * protocol (level-style vs. DG1's W1C-wrapped tile gate), so it is kept as
 * a separate, TGL-named register rather than merged into cmn_irq_regs.h.
 */

#define GEN12_GFX_MSTR_INTR                     XE_REG(0x190010)
#define   GEN12_MASTER_IRQ                      REG_BIT(31)

/* Uses cmn GEN11_DISPLAY_INT_CTL/GEN11_DISPLAY_IRQ_ENABLE/GEN8_DE_PIPE_IRQ. */

/*
 * TGL uses the GEN8 per-pipe DE interrupt register layout:
 * ISR/IMR/IIR/IER at +0/+4/+8/+c from pipe base 0x44400 + pipe * 0x10.
 */

#endif /* _TGL_IRQ_REGS_H_ */
