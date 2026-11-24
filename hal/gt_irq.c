/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "hw_engine.h"
#include "cmn_irq_regs.h"
#include "cmn_guc_regs.h"
#include "guc_ct.h"

/* ====================================================================
 * GT / Command Streamer interrupt handling
 *
 * Handles MI_USER_INTERRUPT from GPU engines to wake job completion
 * waiters.  Mirrors the GT IRQ path in xe_irq.c:
 *   GT_INTR_DW(bank) → IIR_REG_SELECTOR → INTR_IDENTITY_REG →
 *   per-engine dispatch via xe_hw_engine_handle_irq().
 *
 * For iegd we only need bank 0 (RCS0 + BCS0) and the USER_INTERRUPT
 * bit to trigger iegd_hw_fence_irq_run(), which signals pending fences
 * and drives IEGD_IOCTL_WAIT_SEQNO completion.
 * ==================================================================== */

/*
 * gt_engine_identity - Read the engine interrupt identity register
 *
 * Writes IIR_REG_SELECTOR to latch the identity, spins using
 * oal_local_clock() for up to 100µs until INTR_DATA_VALID is set, acks
 * by writing back, and returns the raw identity word.  Uses
 * oal_local_clock() rather than udelay() because this runs in hard IRQ
 * context where sleeping or spin-delay helpers are unsafe.
 */
static u32 gt_engine_identity(struct iegd_device *dev, u32 bank, u32 bit)
{
	u32 ident = 0;
	u64 start = oal_local_clock();

	mmio_write32(dev->mmio_base, IIR_REG_SELECTOR(bank), BIT(bit));

	do {
		ident = mmio_read32(dev->mmio_base, INTR_IDENTITY_REG(bank));
		if (ident & INTR_DATA_VALID) {
			break;
		}
	} while (oal_local_clock() - start < 100 * 1000ULL); /* 100µs in ns */

	if (!(ident & INTR_DATA_VALID)) {
		return 0;
	}

	/* Ack the identity register */
	mmio_write32(dev->mmio_base, INTR_IDENTITY_REG(bank), ident);

	return ident;
}

/*
 * gt_irq_handler - dispatch GT / engine interrupts
 *
 * Called from iegd_render_irq_dispatch() when MASTER_IRQ (bit 31) is set.
 * Reads GT_INTR_DW(0) to identify which engine fired, resolves the
 * identity to get the interrupt vector, and wakes job completion
 * waiters on the matching engine.
 */
static void gt_irq_handler(struct iegd_device *iegd_dev, u32 master_ctl)
{
	u32 intr_dw = 0;
	u32 acked_dw = 0;
	u32 identity = 0;
	u16 intr_vec = 0;
	u8 engine_class = 0;
	unsigned long tmp = 0;
	int bit = 0;
	struct iegd_hw_engine *hwe = NULL;

	/*
	 * Check GT_DW_IRQ(0) — bit 0 in GFX_MSTR_IRQ for GT bank 0.
	 * Bank 0 contains RCS0 (bit 0) and BCS0 (bit 15) and GUC (bit 25).
	 */
	if (!(master_ctl & GT_DW_IRQ(0))) {
		return;
	}

	intr_dw = mmio_read32(iegd_dev->mmio_base, GT_INTR_DW(0));

	if (!intr_dw) {
		return;
	}

	tmp = intr_dw;
	for_each_set_bit(bit, &tmp, 32)
	{
		identity = gt_engine_identity(iegd_dev, 0, bit);
		if (!identity) {
			/*
			 * INTR_DATA_VALID did not assert within the 100µs spin.
			 * Do NOT include this bit in acked_dw so GT_INTR_DW(0)
			 * retains it; the polling fallback in iegd_fence_wait()
			 * will recover if the GPU already wrote the seqno.
			 */
			WARN_ONCE(1, "iegd: gt_irq_handler: identity timeout bank 0 bit %d\n", bit);
			continue;
		}

		engine_class = (identity >> 16) & 0x7; /* INTR_ENGINE_CLASS */
		intr_vec = identity & 0xFFFF;		   /* INTR_ENGINE_INTR */

		/*
		 * INTR_GUC (bit 25) — GuC G2H notification.
		 * Wake ct->g2h_wq waiters and queue g2h_worker to drain the
		 * G2H ring.  Must be handled before the engine-class dispatch
		 * below since GuC has no IEGD engine-class mapping.
		 */
		if (BIT(bit) & INTR_GUC) {
			if (intr_vec & GUC_INTR_GUC2HOST) {
				iegd_guc_ct_irq_handler(iegd_dev);
			}
			acked_dw |= BIT(bit);
			continue;
		}

		/* Map GT engine class to iegd engine class.
		 * HW identity classes: 0=Render, 1=Video, 2=VideoEnhance, 3=Copy, 4=Compute
		 */
		if (engine_class == 0) { /* RENDER */
			hwe = iegd_dev->hw_engines[IEGD_ENGINE_CLASS_RENDER];
		} else if (engine_class == 3) { /* COPY / BLITTER */
			hwe = iegd_dev->hw_engines[IEGD_ENGINE_CLASS_BLITTER];
		} else {
			hwe = NULL;
		}

		if (hwe && (intr_vec & GT_RENDER_USER_INTERRUPT)) {
			iegd_hw_fence_irq_run(&hwe->fence_irq);
		}
		acked_dw |= BIT(bit);
	}

	/*
	 * W1C-ack only the bits we successfully processed.  Bits for which
	 * gt_engine_identity() timed out are intentionally left set so the
	 * hardware retains them; iegd_fence_wait()'s polling fallback will
	 * catch the completion if the interrupt is not re-delivered.
	 */
	if (acked_dw) {
		mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(0), acked_dw);
	}
}

/*
 * gt_irq_postinstall - unmask and enable GT engine interrupts
 *
 * Programs the per-class enable registers and per-engine masks
 * so MI_USER_INTERRUPT from RCS0 and BCS0 can reach the CPU.
 *
 * Register hierarchy (DG1/PTL with GuC):
 *   RENDER_COPY_INTR_ENABLE — per-class enable (ENGINE1=RCS, ENGINE0=BCS)
 *   RCS0_RSVD_INTR_MASK    — per-instance mask (active-low, ENGINE1 field)
 *   BCS_RSVD_INTR_MASK     — per-instance mask (active-low, ENGINE1 field)
 */
static void gt_irq_postinstall(struct iegd_device *iegd_dev)
{
	u32 unmask = GT_RENDER_USER_INTERRUPT;
	u32 val = 0;
	u32 stale = 0;
	unsigned long tmp = 0;
	int bit = 0;

	/*
	 * Drain stale GT_INTR_DW bits via the identity register protocol.
	 *
	 * Between irq_reset() and now, the GuC and engines may have
	 * generated interrupts that set GT_INTR_DW bits.  These bits
	 * must be consumed through the IIR_REG_SELECTOR / INTR_IDENTITY_REG
	 * handshake before the hardware will propagate NEW interrupts up
	 * through GFX_MSTR_IRQ → DG1_MSTR_TILE_INTR → MSI.
	 */
	stale = mmio_read32(iegd_dev->mmio_base, GT_INTR_DW(0));
	if (stale) {
		tmp = stale;
		for_each_set_bit(bit, &tmp, 32) gt_engine_identity(iegd_dev, 0, bit);
		mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(0), stale);
		DBG("iegd: gt_irq_postinstall: drained stale GT_INTR_DW(0)=0x%x\n", stale);
	}

	stale = mmio_read32(iegd_dev->mmio_base, GT_INTR_DW(1));
	if (stale) {
		tmp = stale;
		for_each_set_bit(bit, &tmp, 32) gt_engine_identity(iegd_dev, 1, bit);
		mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(1), stale);
	}

	/* Enable MI_USER_INTERRUPT for RCS (ENGINE1) and BCS (ENGINE0) */
	mmio_write32(iegd_dev->mmio_base, RENDER_COPY_INTR_ENABLE,
				 REG_FIELD_PREP(ENGINE1_MASK, unmask) | REG_FIELD_PREP(ENGINE0_MASK, unmask));

	/* Unmask RCS0 — ENGINE1 field, active-low */
	val = ~REG_FIELD_PREP(ENGINE1_MASK, unmask);
	mmio_write32(iegd_dev->mmio_base, RCS0_RSVD_INTR_MASK, val);

	/* Unmask BCS0 — ENGINE1 field, active-low */
	val = ~REG_FIELD_PREP(ENGINE1_MASK, unmask);
	mmio_write32(iegd_dev->mmio_base, BCS_RSVD_INTR_MASK, val);

	DBG("iegd: GT interrupts enabled (MI_USER_INTERRUPT for RCS0 + BCS0)\n");
}

/* ====================================================================
 * GuC / GU_MISC interrupt handling
 *
 * TODO: read GU_MISC_IIR when GU_MISC_IRQ (bit 29) is set in
 * GFX_MSTR_IRQ and dispatch GuC CT response / GSC events.
 * ==================================================================== */

static void guc_irq_handler(struct iegd_device *iegd_dev, u32 master_ctl)
{
	/* TODO: handle GU_MISC_IRQ (bit 29) path for HECI/GSC events.
	 * GuC G2H CT interrupts are handled in gt_irq_handler via INTR_GUC
	 * (bit 25 of GT_INTR_DW(0)), not through the GU_MISC path.
	 */
	(void)iegd_dev;
	(void)master_ctl;
}

/**
 * guc_irq_postinstall - Post-install hook for GuC interrupts
 * @iegd_dev: IEGD device; unused
 *
 * Intentionally empty: GuC interrupts are enabled later by guc_enable_irq().
 */
static void guc_irq_postinstall(struct iegd_device *iegd_dev)
{
	/*
	 * GuC G2H interrupt enable is deferred until after the microkernel boots:
	 * guc_enable_irq() is called from iegd_guc_init() just before CT enable,
	 * using RMW so other GuC interrupt bits are left intact.  Nothing to do
	 * here — the common gt_guc_irq_reset() (hal/interrupt.c) has already
	 * zeroed ENABLE and masked all bits.
	 */
	(void)iegd_dev;
}

/**
 * iegd_render_irq_dispatch - dispatch GT and GuC interrupts
 * @dev: device
 * @master_ctl: snapshot of GFX_MSTR_IRQ already acked
 *
 * Called from the platform MSI handler (hal/interrupt_<platform>.c) for the
 * non-display portion of GFX_MSTR_IRQ.
 */
void iegd_render_irq_dispatch(struct iegd_device *dev, u32 master_ctl)
{
	gt_irq_handler(dev, master_ctl);
	guc_irq_handler(dev, master_ctl);
}

/**
 * iegd_render_irq_postinstall - unmask and enable GT/GuC interrupts
 * @dev: device
 */
void iegd_render_irq_postinstall(struct iegd_device *dev)
{
	gt_irq_postinstall(dev);
	guc_irq_postinstall(dev);
}
