/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "hw_engine.h"
#include "xe_irq_regs.h"
#include "xe_guc_regs.h"
#include "display/fb.h"
#include "guc_ct.h"
#include "buffer.h"

/* Interrupt Handling
 *
 * Implements DG1/PTL-style interrupt dispatch for IEGD (Panther Lake).
 *
 * Four-level interrupt hierarchy (top to bottom):
 *
 *   DG1_MSTR_TILE_INTR (0x190008)  ← actual PCIe MSI gate on PTL
 *     bit 31  – DG1_MSTR_IRQ: arm / pending
 *     bit 0   – DG1_MSTR_TILE(0): tile 0 pending
 *
 *   GFX_MSTR_IRQ (0x190010)        ← per-tile graphics master (W1C)
 *     bit 31  – MASTER_IRQ: GT/engine interrupts pending
 *     bit 16  – DISPLAY_IRQ: display sub-system pending
 *     bit 29  – GU_MISC_IRQ: GuC / GU misc pending
 *
 *   --- Display path (DISPLAY_IRQ) ---
 *   GEN11_DISPLAY_INT_CTL (0x44200)
 *     bit 31   – GEN11_DISPLAY_IRQ_ENABLE
 *     bits 18:16 – pipe C/B/A pending
 *   Per-pipe IIR (0x44400 + pipe*0x10): GEN8_PIPE_VBLANK, FIFO_UNDERRUN
 *
 *   --- GT / Command Streamer path (MASTER_IRQ) ---
 *   GT_INTR_DW0/DW1 (0x190018/0x19001c): per-engine pending bits
 *   (placeholder — not yet implemented)
 *
 *   --- GuC / GU_MISC path (GU_MISC_IRQ) ---
 *   GU_MISC_IIR: GuC CT, GSC events
 *   (placeholder — not yet implemented)
 *
 * Code structure:
 *   display_de_pipe_irq_handler() – per-pipe vblank / underrun dispatch
 *   display_irq_handler()         – display sub-system dispatch (DISPLAY_IRQ)
 *   display_irq_reset()           – mask/clear display pipe registers
 *   display_irq_postinstall()     – unmask vblank, enable GEN11_DISPLAY_INT_CTL
 *
 *   gt_irq_handler()              – GT/CS dispatch stub
 *   gt_irq_reset()                – GT reset stub
 *   gt_irq_postinstall()          – GT postinstall stub
 *
 *   guc_irq_handler()             – GuC dispatch stub
 *   guc_irq_reset()               – GuC reset stub
 *   guc_irq_postinstall()         – GuC postinstall stub
 *
 *   iegd_irq_handler()            – top-level MSI ISR: DG1_MSTR_TILE_INTR +
 *                                   GFX_MSTR_IRQ dispatch to subsystems
 *   irq_reset()                   – full top-down reset (all subsystems)
 *   irq_postinstall()             – full bottom-up enable (all subsystems)
 *
 *   interrupt_install()           – MSI alloc + request_irq + irq_postinstall
 *   interrupt_uninstall()         – irq_reset + free_irq
 */

/* Forward declarations for subsystem reset/postinstall called by the
 * top-level irq_reset() and irq_postinstall() aggregators below. */
static void gt_irq_reset(struct iegd_device *iegd_dev);
static void gt_irq_postinstall(struct iegd_device *iegd_dev);
static void guc_irq_reset(struct iegd_device *iegd_dev);
static void guc_irq_postinstall(struct iegd_device *iegd_dev);

/**
 * @brief Release the prev_fb buffer displaced by the most recent flip.
 * @param work Embedded work item; resolved to its enclosing iegd_flip_state.
 *
 * Queued from display_vblank_flip_complete() once hardware has switched
 * scanout to the new buffer, so prev_fb is no longer being fetched and is
 * safe to free.  Runs in process context because free_buffer() may sleep.
 *
 * If pending is true on entry, display_page_flip() raced in between
 * vblank-complete and this worker; it has already freed any pre-existing
 * prev_fb inline, so we skip and the next vblank-complete will requeue us.
 */
static void flip_put_work_fn(oal_work_t *work)
{
	struct iegd_flip_state *flip = oal_container_of(work, struct iegd_flip_state, put_work);
	struct iegd_buffer *buffer = NULL;
	unsigned long flags = 0;

	oal_spin_lock_irqsave(&flip->lock, flags);
	if (!flip->pending) {
		buffer = flip->prev_fb;
		flip->prev_fb = NULL;
	}
	oal_spin_unlock_irqrestore(&flip->lock, flags);

	if (buffer) {
		free_buffer(buffer);
	}
}

/* ====================================================================
 * Display interrupt handling
 * ==================================================================== */

/*
 * display_de_pipe_irq_handler - handle one display-engine pipe interrupt
 * @iegd_dev: device
 * @pipe:     pipe index (0=A, 1=B, 2=C)
 * @iir:      snapshot of GEN8_DE_PIPE_IIR already cleared in hardware
 */
static void display_de_pipe_irq_handler(struct iegd_device *iegd_dev, u8 pipe, u32 iir)
{
	if (iir & GEN8_PIPE_VBLANK) {
		display_vblank_flip_complete(iegd_dev, pipe);
	}

	if (iir & GEN8_PIPE_FIFO_UNDERRUN) {
		ERR("iegd: FIFO underrun on pipe %c\n", 'A' + pipe);
	}
}

/*
 * display_irq_handler - dispatch display sub-system interrupts
 * @iegd_dev:   device
 * @master_ctl: snapshot of GFX_MSTR_IRQ already acked
 *
 * Called from iegd_irq_handler() when DISPLAY_IRQ is set in GFX_MSTR_IRQ.
 * Mirrors xe_display_irq_handler() from the Xe driver.
 */
static void display_irq_handler(struct iegd_device *iegd_dev, u32 master_ctl)
{
	u32 disp_ctl = 0;
	u32 iir = 0;
	u8 pipe = 0;

	if (!(master_ctl & DISPLAY_IRQ)) {
		return;
	}

	hal_read_reg(GEN11_DISPLAY_INT_CTL, &disp_ctl);
	hal_write_reg(GEN11_DISPLAY_INT_CTL, 0);

	for (pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		if (!(disp_ctl & GEN8_DE_PIPE_IRQ(pipe))) {
			continue;
		}

		hal_read_reg(GEN8_DE_PIPE_IIR(pipe), &iir);
		if (!iir) {
			continue;
		}

		hal_write_reg(GEN8_DE_PIPE_IIR(pipe), iir);
		display_de_pipe_irq_handler(iegd_dev, pipe, iir);
	}

	hal_write_reg(GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
}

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
 * Called from iegd_irq_handler() when MASTER_IRQ (bit 31) is set.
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
 * gt_irq_reset - mask and disable all GT engine interrupts
 */
static void gt_irq_reset(struct iegd_device *iegd_dev)
{
	/* Disable per-engine class interrupt enable */
	mmio_write32(iegd_dev->mmio_base, RENDER_COPY_INTR_ENABLE, 0);

	/* Mask all per-engine interrupts */
	mmio_write32(iegd_dev->mmio_base, RCS0_RSVD_INTR_MASK, ~0u);
	mmio_write32(iegd_dev->mmio_base, BCS_RSVD_INTR_MASK, ~0u);

	/* Clear any pending GT interrupts */
	mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(0), ~0u);
	mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(1), ~0u);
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
}

static void guc_irq_reset(struct iegd_device *iegd_dev)
{
	/* Disable GuC SG interrupt delivery and mask all bits */
	mmio_write32(iegd_dev->mmio_base, GUC_SG_INTR_ENABLE, 0);
	mmio_write32(iegd_dev->mmio_base, GUC_SG_INTR_MASK, ~0u);
}

static void guc_irq_postinstall(struct iegd_device *iegd_dev)
{
	/*
	 * GuC G2H interrupt enable is deferred until after the microkernel boots:
	 * guc_enable_irq() is called from iegd_guc_init() just before CT enable,
	 * using RMW so other GuC interrupt bits are left intact.  Nothing to do
	 * here — guc_irq_reset() has already zeroed ENABLE and masked all bits.
	 */
	(void)iegd_dev;
}

/* ====================================================================
 * Top-level DG1/PTL interrupt dispatch
 * ==================================================================== */

/*
 * iegd_irq_handler - top-level MSI interrupt service routine
 *
 * Mirrors dg1_irq_handler() from the Xe driver (xe_irq.c).
 * Handles the DG1_MSTR_TILE_INTR / GFX_MSTR_IRQ protocol and
 * dispatches to per-subsystem handlers.  Both WCL (single-tile) and
 * PTL (multi-tile) use this same path: TILE_INTR bit 0 is set when tile
 * 0 has a pending interrupt, and MSIs only fire when the gate (bit 31) is
 * armed.  Writing 0 disables the gate but leaves tile pending bits intact.
 */
static oal_irqreturn_t iegd_irq_handler(int irq, void *arg)
{
	struct iegd_device *iegd_dev = arg;
	u32 master_tile_ctl = 0;
	u32 master_ctl = 0;

	/* Step 1: disable MSI gate and read pending tile bits. */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, 0);
	hal_read_reg(DG1_MSTR_TILE_INTR.addr, &master_tile_ctl);

	if (!master_tile_ctl) {
		hal_write_reg(DG1_MSTR_TILE_INTR.addr, DG1_MSTR_IRQ);
		return IRQ_NONE;
	}

	/* Step 2: W1C-ack tile 0. */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, master_tile_ctl);

	/* Step 3: read and W1C-ack GFX_MSTR_IRQ. */
	hal_read_reg(GFX_MSTR_IRQ.addr, &master_ctl);
	hal_write_reg(GFX_MSTR_IRQ.addr, master_ctl);

	/* Step 4: dispatch to each sub-system based on GFX_MSTR_IRQ bits */
	display_irq_handler(iegd_dev, master_ctl); /* bit 16 */
	gt_irq_handler(iegd_dev, master_ctl);	   /* bit 31 — stub */
	guc_irq_handler(iegd_dev, master_ctl);	   /* bit 29 — stub */

	/* Step 5: re-arm the top-level MSI gate */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, DG1_MSTR_IRQ);

	return IRQ_HANDLED;
}

/*
 * display_irq_reset - mask and clear display pipe interrupt registers
 * @iegd_dev: device
 *
 * Resets only the display-specific registers (GEN11_DISPLAY_INT_CTL
 * and GEN8_DE_PIPE_*).  The top-level gates (DG1_MSTR_TILE_INTR and
 * GFX_MSTR_IRQ) are handled by irq_reset().
 */
static void display_irq_reset(struct iegd_device *iegd_dev)
{
	u8 pipe = 0;
	u32 iir = 0;

	hal_write_reg(GEN11_DISPLAY_INT_CTL, 0);

	for (pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		hal_write_reg(GEN8_DE_PIPE_IMR(pipe), 0xffffffff);
		hal_write_reg(GEN8_DE_PIPE_IER(pipe), 0);
		hal_read_reg(GEN8_DE_PIPE_IIR(pipe), &iir);
		if (iir) {
			hal_write_reg(GEN8_DE_PIPE_IIR(pipe), iir);
		}

		iegd_dev->irq.de_pipe_imr[pipe] = 0xffffffff;
	}
}

/*
 * irq_enable_pipe_vblank - unmask the vblank IRQ for one pipe
 * @iegd_dev: device
 * @pipe: pipe index (0=A, 1=B, 2=C)
 *
 * Clears the GEN8_PIPE_VBLANK bit in the pipe IMR so the vblank interrupt
 * can fire.  Must be called under irq.flip[pipe].lock (oal_spin_lock_irqsave);
 * safe from both process and interrupt context.
 */
void irq_enable_pipe_vblank(struct iegd_device *iegd_dev, u8 pipe)
{
	u32 imr = iegd_dev->irq.de_pipe_imr[pipe] & ~GEN8_PIPE_VBLANK;

	/*
	 * Flush any stale IIR bits before opening the vblank gate.
	 * On WCL an uncleared IIR bit (e.g. FIFO_UNDERRUN) blocks subsequent
	 * latches: vblank never appears in IIR while bit 31 is stuck.
	 * W1C the full register unconditionally so the next rising edge latches
	 * cleanly as bit 0.
	 */
	hal_write_reg(GEN8_DE_PIPE_IIR(pipe), 0xffffffff); /* W1C flush */

	hal_write_reg(GEN8_DE_PIPE_IMR(pipe), imr);
	iegd_dev->irq.de_pipe_imr[pipe] = imr;
}

/*
 * irq_disable_pipe_vblank - mask the vblank IRQ for one pipe
 * @iegd_dev: device
 * @pipe: pipe index (0=A, 1=B, 2=C)
 *
 * Sets the GEN8_PIPE_VBLANK bit in the pipe IMR so no further vblank
 * interrupts are delivered until the next flip is queued.  Must be called
 * under irq.flip[pipe].lock (oal_spin_lock_irqsave); safe from both process
 * and interrupt context.
 */
void irq_disable_pipe_vblank(struct iegd_device *iegd_dev, u8 pipe)
{
	u32 imr = iegd_dev->irq.de_pipe_imr[pipe] | GEN8_PIPE_VBLANK;

	hal_write_reg(GEN8_DE_PIPE_IMR(pipe), imr);
	iegd_dev->irq.de_pipe_imr[pipe] = imr;
}

/*
 * display_irq_postinstall - enable display pipe interrupts
 * @iegd_dev: device
 *
 * Programs only the display-specific registers.  The top-level MSI gate
 * (DG1_MSTR_TILE_INTR) is armed last by irq_postinstall().
 * Mirrors gen11_de_irq_postinstall() from i915 / xe_display_irq_postinstall().
 *
 * Vblank is left MASKED in IMR at this point; irq_enable_pipe_vblank() will
 * unmask it on demand when a flip is queued.
 * IER enables both VBLANK and FIFO_UNDERRUN so delivery propagates once
 * IMR is opened and underrun status can be serviced/cleared.
 */
void interrupt_display_postinstall(struct iegd_device *iegd_dev)
{
	u8 pipe = 0;
	u32 imr = 0;
	u32 ier = 0;
	u32 readback = 0;

	/*
	 * IMR bit = 1 means masked; 0 means unmasked.  IER bit = 1 enables
	 * IIR propagation to DISPLAY_INT_CTL (required for MSI delivery).
	 *
	 * IMR: unmask FIFO_UNDERRUN (bit 31) so the handler can clear stale
	 * IIR bits and prevent them from blocking vblank latching.  Vblank
	 * (bit 0) stays masked here; irq_enable_pipe_vblank() opens it per-flip.
	 *
	 * IER: enable both VBLANK (bit 0) and FIFO_UNDERRUN (bit 31).
	 * Without IER bit 0, DISPLAY_INT_CTL bit 16 never asserts and no
	 * MSI fires for display events.  FIFO_UNDERRUN must also be enabled
	 * in IER so the handler can W1C-clear IIR bit 31; if bit 31 is
	 * unmasked in IMR but not enabled in IER, it latches but is never
	 * cleared and blocks vblank from latching.
	 */
	imr = (u32)~GEN8_PIPE_FIFO_UNDERRUN;
	ier = GEN8_PIPE_VBLANK | GEN8_PIPE_FIFO_UNDERRUN;

	for (u8 port = 0; port < MAX_DDI_PORTS; port++) {
		if (!iegd_dev->port_configs[port].initialized) {
			continue;
		}

		pipe = (u8)iegd_dev->port_configs[port].pipe;

		if (pipe < MAX_NUM_PIPES) {
			/*
			 * Clear any IIR bits that accumulated between irq_reset()
			 * (called at interrupt install time) and now.  In the GOP
			 * handover path the pipe is still running during display
			 * init, so vblank events accumulate in the IIR.  If those
			 * stale bits are not flushed before IER is enabled they
			 * fire immediately as spurious interrupts and consume the
			 * first vblank event the flip-wait depends on, causing the
			 * splash page-flip to time out (-ETIMEDOUT / -110).
			 * Write 0xffffffff (not just the set bits) to guarantee
			 * a full W1C clear in case the hardware re-latches between
			 * the read and write.
			 */
			hal_write_reg(GEN8_DE_PIPE_IIR(pipe), 0xffffffff); /* W1C all */

			hal_write_reg(GEN8_DE_PIPE_IMR(pipe), imr);
			hal_write_reg(GEN8_DE_PIPE_IER(pipe), ier);

			hal_read_reg(GEN8_DE_PIPE_IER(pipe), &readback);
			INFO("iegd: pipe %c underrun enabled, vblank gated — IER readback=0x%x\n", 'A' + pipe, readback);

			iegd_dev->irq.de_pipe_imr[pipe] = imr;
		}
	}

	hal_write_reg(GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
}

/*
 * irq_reset - full top-down interrupt reset across all subsystems
 * @iegd_dev: device
 *
 * Mirrors the DG1/PTL reset sequence from Xe (xe_irq_reset):
 *   1. dg1_intr_disable: write 0, read-back + ack pending tile bits.
 *      Required so tile 0 is not left set across rmmod/insmod — if it
 *      remains set hardware treats it as "in service" and will NOT
 *      re-assert the MSI edge on the next insmod.
 *   2. dg1_irq_reset per subsystem (display, GT, GuC).
 *   3. dg1_irq_reset_mstr: write ~0 to GFX_MSTR_IRQ (W1C) to clear
 *      all stale pending bits LAST.
 */
static void irq_reset(struct iegd_device *iegd_dev)
{
	u32 pending = 0;

	/* Step 1: disable MSI gate and ack any pending tile bits */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, 0);
	hal_read_reg(DG1_MSTR_TILE_INTR.addr, &pending);
	if (pending) {
		hal_write_reg(DG1_MSTR_TILE_INTR.addr, pending);
	}

	/* Step 2: reset each sub-system */
	display_irq_reset(iegd_dev);
	gt_irq_reset(iegd_dev);
	guc_irq_reset(iegd_dev);

	/* Step 3: W1C-clear all pending bits in GFX_MSTR_IRQ last */
	hal_write_reg(GFX_MSTR_IRQ.addr, ~0u);
}

/*
 * irq_postinstall - full bottom-up interrupt enable across all subsystems
 * @iegd_dev: device
 *
 * Mirrors xe_irq_postinstall() for GRAPHICS_VERx100 >= 1210:
 *   1. Enable sub-system registers (display pipes, GT engines, GuC).
 *   2. Arm DG1_MSTR_TILE_INTR LAST — this is the only top-level write
 *      for DG1/PTL.  GFX_MSTR_IRQ is W1C and must NOT be written here
 *      (that is the xelp path only).
 *   3. Stall readback to flush the PCI write before returning.
 */
static void irq_postinstall(struct iegd_device *iegd_dev)
{
	u32 rb_tile = 0;

	/* Program non-display sub-system interrupt registers bottom-up.
	 * Display IRQ postinstall is run from display_hw_init() after ports are
	 * initialized and pipes are known.
	 */
	gt_irq_postinstall(iegd_dev);
	guc_irq_postinstall(iegd_dev);

	/*
	 * Arm the top-level MSI gate last — mirrors dg1_intr_enable(stall=true).
	 */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, DG1_MSTR_IRQ);
	hal_read_reg(DG1_MSTR_TILE_INTR.addr, &rb_tile); /* stall / flush */
	INFO("iegd: MSI gate armed — TILE_INTR readback=0x%x\n", rb_tile);
}

/**
 * interrupt_init - initialize interrupt state (called at driver load)
 * @iegd_dev: IEGD device structure
 *
 * Does not touch hardware — call interrupt_install() after MMIO is mapped.
 */
void interrupt_init(struct iegd_device *iegd_dev)
{
	u8 pipe = 0;

	for (pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		oal_spin_lock_init(&iegd_dev->irq.flip[pipe].lock);
		oal_init_waitqueue_head(&iegd_dev->irq.flip[pipe].wq);
		iegd_dev->irq.flip[pipe].pending = false;
		iegd_dev->irq.flip[pipe].scanout_fb = NULL;
		iegd_dev->irq.flip[pipe].prev_fb = NULL;
		iegd_dev->irq.flip[pipe].completed_seq = 0;
		oal_init_work(&iegd_dev->irq.flip[pipe].put_work, flip_put_work_fn);
	}

	DBG("iegd: interrupt state initialized\n");
}

/**
 * interrupt_install - allocate MSI, reset all IRQ state, register handler
 * @iegd_dev: IEGD device structure
 *
 * Mirrors xe_irq_install() / xe_irq_msi_request_irqs() from the Xe driver.
 * Must be called after MMIO is mapped and hal_set_mmio_base() has been called.
 *
 * Return: 0 on success, negative errno on failure.
 */
int interrupt_install(struct iegd_device *iegd_dev)
{
	oal_pci_dev_t *pdev = iegd_dev->pdev;
	int irq = 0;
	int ret = 0;

	/*
	 * Try MSI-X first (PTL/Xe2 only advertises MSI-X), then fall back to
	 * plain MSI.  Do NOT use IRQF_SHARED — MSI/MSI-X vectors are exclusive
	 * to the device; mixing IRQF_SHARED with MSI causes request_irq() to
	 * return -EINVAL on kernels >= 5.0, meaning the handler is never
	 * registered at all.
	 */
	ret = oal_pci_alloc_irq_vectors(pdev, 1, 1, OAL_PCI_IRQ_MSIX | OAL_PCI_IRQ_MSI);
	if (ret < 0) {
		ERR("iegd: Failed to allocate MSI/MSI-X vector: %d\n", ret);
		return ret;
	}

	irq = oal_pci_irq_vector(pdev, 0);
	INFO("iegd: Allocated IRQ vector %d (%s)\n", irq, oal_pci_msix_enabled(pdev) ? "MSI-X" : "MSI");

	/* Reset all interrupt state before registering the handler */
	irq_reset(iegd_dev);

	/* Flags must be 0 for MSI/MSI-X — no sharing, no threading */
	ret = oal_request_irq(irq, iegd_irq_handler, 0, DRIVER_NAME, iegd_dev);
	if (ret) {
		ERR("iegd: Failed to request IRQ %d: %d\n", irq, ret);
		oal_pci_free_irq_vectors(pdev);
		return ret;
	}

	INFO("iegd: IRQ %d handler registered successfully\n", irq);

	/* Enable all sub-system interrupts and arm the MSI gate */
	irq_postinstall(iegd_dev);

	INFO("iegd: Interrupts installed (IRQ %d)\n", irq);
	return 0;
}

/**
 * interrupt_uninstall - mask all interrupts and release IRQ/MSI
 * @iegd_dev: IEGD device structure
 */
void interrupt_uninstall(struct iegd_device *iegd_dev)
{
	oal_pci_dev_t *pdev = iegd_dev->pdev;
	int irq = oal_pci_irq_vector(pdev, 0);
	int pipe = 0;

	/* Mask everything first so the handler won't fire after free_irq */
	irq_reset(iegd_dev);

	oal_free_irq(irq, iegd_dev);
	oal_pci_free_irq_vectors(pdev);

	/* Drain any pending prev_fb release workers now that the IRQ is gone. */
	for (pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		oal_cancel_work_sync(&iegd_dev->irq.flip[pipe].put_work);
	}

	INFO("iegd: Interrupts uninstalled\n");
}
