// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2024 Intel Corporation
 */
#ifndef _XE_IRQ_REGS_H_
#define _XE_IRQ_REGS_H_

#include "xe_reg_defs.h"

#define DG1_MSTR_TILE_INTR			XE_REG(0x190008)
#define   DG1_MSTR_IRQ				REG_BIT(31)
#define   DG1_MSTR_TILE(t)			REG_BIT(t)

#define GFX_MSTR_IRQ				XE_REG(0x190010, XE_REG_OPTION_VF)
#define   MASTER_IRQ				REG_BIT(31)
#define   GU_MISC_IRQ				REG_BIT(29)
#define   DISPLAY_IRQ				REG_BIT(16)
#define   GT_DW_IRQ(x)				REG_BIT(x)

/*
 * Note: Interrupt registers 1900xx are VF accessible only until version 12.50.
 *       On newer platforms, VFs are using memory-based interrupts instead.
 *       However, for simplicity we keep this XE_REG_OPTION_VF tag intact.
 */

#define GT_INTR_DW(x)				XE_REG(0x190018 + ((x) * 4), XE_REG_OPTION_VF)
#define   INTR_GUC				REG_BIT(25)

#define RENDER_COPY_INTR_ENABLE			XE_REG(0x190030, XE_REG_OPTION_VF)
#define GUC_SG_INTR_ENABLE			XE_REG(0x190038, XE_REG_OPTION_VF)
#define   ENGINE1_MASK				REG_GENMASK(31, 16)
#define   ENGINE0_MASK				REG_GENMASK(15, 0)

#define INTR_IDENTITY_REG(x)			XE_REG(0x190060 + ((x) * 4), XE_REG_OPTION_VF)
#define   INTR_DATA_VALID			REG_BIT(31)
#define   INTR_ENGINE_CLASS(x)			REG_FIELD_GET(GENMASK(18, 16), x)
#define   INTR_ENGINE_INTR(x)			REG_FIELD_GET(GENMASK(15, 0), x)
#define   OTHER_KCR_INSTANCE			4

#define IIR_REG_SELECTOR(x)			XE_REG(0x190070 + ((x) * 4), XE_REG_OPTION_VF)
#define RCS0_RSVD_INTR_MASK			XE_REG(0x190090, XE_REG_OPTION_VF)
#define BCS_RSVD_INTR_MASK			XE_REG(0x1900a0, XE_REG_OPTION_VF)
#define GUC_SG_INTR_MASK			XE_REG(0x1900e8, XE_REG_OPTION_VF)
#define   GT_RENDER_USER_INTERRUPT		REG_BIT(0)

/* irqs for OTHER_KCR_INSTANCE */

/*
 * Display Interrupt Registers (GEN11+ / Xe-LP)
 *
 * GEN11_DISPLAY_INT_CTL (0x44200) is the display sub-system interrupt gate,
 * controlled via the DISPLAY_IRQ bit (bit 16) of GFX_MSTR_IRQ.
 *
 *  GEN11_DISPLAY_INT_CTL (0x44200)
 *    bit 31  : GEN11_DISPLAY_IRQ_ENABLE
 *    bit 22  : DE_MISC
 *    bit 20  : DE_PORT
 *    bit 18  : DE_PIPE_C
 *    bit 17  : DE_PIPE_B
 *    bit 16  : DE_PIPE_A
 *
 *  Per-pipe register block (stride 0x10, starting at 0x44400):
 *    ISR  0x44400 + pipe*0x10
 *    IMR  0x44404 + pipe*0x10  (1 = masked/disabled)
 *    IIR  0x44408 + pipe*0x10  (write-1-to-clear)
 *    IER  0x4440c + pipe*0x10  (1 = enabled)
 */

/* Display interrupt control register (below GFX_MSTR_IRQ) */
#define GEN11_DISPLAY_INT_CTL			0x44200
#define   GEN11_DISPLAY_IRQ_ENABLE		REG_BIT(31)

/* GEN11_DISPLAY_INT_CTL pending bits */
#define   GEN8_DE_PIPE_IRQ(pipe)		REG_BIT(16 + (pipe))

/* Per-pipe interrupt register block */
#define GEN8_DE_PIPE_IMR(pipe)			(0x44404 + (0x10 * (pipe)))
#define GEN8_DE_PIPE_IIR(pipe)			(0x44408 + (0x10 * (pipe)))
#define GEN8_DE_PIPE_IER(pipe)			(0x4440c + (0x10 * (pipe)))

/* Per-pipe interrupt status bits */
#define   GEN8_PIPE_VBLANK			REG_BIT(0)
#define   GEN8_PIPE_FIFO_UNDERRUN		REG_BIT(31)

#endif
