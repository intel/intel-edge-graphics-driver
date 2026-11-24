/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Common Interrupt Register Definitions
 *
 * Display Interrupt Registers (GEN11+ / Xe-LP)
 *
 * GEN11_DISPLAY_INT_CTL (0x44200) is the display sub-system interrupt gate.
 * On DG1/PTL it is controlled via the DISPLAY_IRQ bit (bit 16) of
 * GFX_MSTR_IRQ; platforms with a different top-level gate still use this
 * same register and per-pipe block underneath it.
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

#ifndef _CMN_IRQ_REGS_H_
#define _CMN_IRQ_REGS_H_

#include "cmn_reg_defs.h"

/* Display interrupt control register (below the platform's top-level gate) */
#define GEN11_DISPLAY_INT_CTL 0x44200
#define GEN11_DISPLAY_IRQ_ENABLE REG_BIT(31)

/* GEN11_DISPLAY_INT_CTL pending bits */
#define GEN11_AUDIO_CODEC_IRQ REG_BIT(24)
#define GEN11_DE_PCH_IRQ REG_BIT(23)
#define GEN11_DE_MISC_IRQ REG_BIT(22)
#define GEN11_DE_HPD_IRQ REG_BIT(21)
#define GEN11_DE_PORT_IRQ REG_BIT(20)
#define GEN8_DE_PIPE_IRQ(pipe) REG_BIT(16 + (pipe))

/* Per-pipe interrupt register block */
#define GEN8_DE_PIPE_IMR(pipe) (0x44404 + (0x10 * (pipe)))
#define GEN8_DE_PIPE_IIR(pipe) (0x44408 + (0x10 * (pipe)))
#define GEN8_DE_PIPE_IER(pipe) (0x4440c + (0x10 * (pipe)))

/* Non-pipe display interrupt banks */
#define GEN11_DE_PORT_IMR 0x44444
#define GEN11_DE_PORT_IIR 0x44448
#define GEN11_DE_PORT_IER 0x4444c
#define GEN11_DE_HPD_IMR 0x44474
#define GEN11_DE_HPD_IIR 0x44478
#define GEN11_DE_HPD_IER 0x4447c
#define GEN11_DE_MISC_IMR 0x44464
#define GEN11_DE_MISC_IIR 0x44468
#define GEN11_DE_MISC_IER 0x4446c
#define GEN11_AUD_IMR 0x44484
#define GEN11_AUD_IIR 0x44488
#define GEN11_AUD_IER 0x4448c

/* PCH display interrupt bank */
#define GEN11_DE_PCH_IMR 0xc4004
#define GEN11_DE_PCH_IIR 0xc4008
#define GEN11_DE_PCH_IER 0xc400c

/* Shared Gen11 GT interrupt sources and engine interrupt banks */
#define DISPLAY_IRQ REG_BIT(16)
#define GT_DW_IRQ(x) REG_BIT(x)
#define GT_INTR_DW(x) XE_REG(0x190018 + ((x) * 4), XE_REG_OPTION_VF)
#define INTR_GUC REG_BIT(25)

#define RENDER_COPY_INTR_ENABLE XE_REG(0x190030, XE_REG_OPTION_VF)
#define GUC_SG_INTR_ENABLE XE_REG(0x190038, XE_REG_OPTION_VF)
#define ENGINE1_MASK REG_GENMASK(31, 16)
#define ENGINE0_MASK REG_GENMASK(15, 0)

#define INTR_IDENTITY_REG(x) XE_REG(0x190060 + ((x) * 4), XE_REG_OPTION_VF)
#define INTR_DATA_VALID REG_BIT(31)
#define INTR_ENGINE_CLASS(x) REG_FIELD_GET(GENMASK(18, 16), x)
#define INTR_ENGINE_INTR(x) REG_FIELD_GET(GENMASK(15, 0), x)
#define OTHER_KCR_INSTANCE 4

#define IIR_REG_SELECTOR(x) XE_REG(0x190070 + ((x) * 4), XE_REG_OPTION_VF)
#define RCS0_RSVD_INTR_MASK XE_REG(0x190090, XE_REG_OPTION_VF)
#define BCS_RSVD_INTR_MASK XE_REG(0x1900a0, XE_REG_OPTION_VF)
#define GUC_SG_INTR_MASK XE_REG(0x1900e8, XE_REG_OPTION_VF)
#define GT_RENDER_USER_INTERRUPT REG_BIT(0)

/* Per-pipe interrupt status bits */
#define GEN8_PIPE_VBLANK REG_BIT(0)
#define GEN8_PIPE_FIFO_UNDERRUN REG_BIT(31)

#if IEGD_ENABLE_PTL
#include "ptl_irq_regs.h"
#endif

#if IEGD_ENABLE_TGL
#include "tgl_irq_regs.h"
#endif

#endif /* _CMN_IRQ_REGS_H_ */
