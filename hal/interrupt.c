/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "hal.h"
#include "cmn_irq_regs.h"
#include "display/fb.h"
#include "buffer.h"

/* Interrupt Handling
 *
 * Common display and GT/GuC interrupt code for IEGD.  The top-level MSI
 * service routine, reset, and postinstall sequences are platform-specific and
 * reached through &iegd_interrupt_ops (hal/interrupt_<platform>.c).
 *
 * Interrupt hierarchy (top to bottom).  DG1_MSTR_TILE_INTR exists only on
 * tile-wrapper platforms such as PTL; elsewhere the graphics master register
 * is the top-level gate.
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
 *   GT_INTR_DW0/DW1 (0x190018/0x19001c): per-engine pending bits and the
 *   GuC G2H notification (INTR_GUC)
 *   (handled in hal/gt_irq.c, render-enabled devices only)
 *
 *   --- GU_MISC path (GU_MISC_IRQ) ---
 *   GU_MISC_IIR: HECI/GSC events
 *   (placeholder — not yet implemented; guc_irq_handler() in hal/gt_irq.c is a
 *   TODO stub.  GuC CT interrupts arrive through the GT path above, not here)
 *
 * Code structure:
 *   display_de_pipe_irq_handler() – per-pipe vblank / underrun dispatch
 *   display_irq_handler()         – display sub-system dispatch (DISPLAY_IRQ)
 *   display_irq_reset()           – mask/clear display pipe registers
 *   interrupt_display_postinstall() – program per-pipe IMR/IER; vblank stays
 *                                   masked until a flip is queued
 *                                   (irq_enable_pipe_vblank())
 *
 *   gt_irq_handler(), guc_irq_handler() and their postinstall
 *   counterparts – GT/GuC dispatch; render-only, live in hal/gt_irq.c
 *   and are reached via IEGD_RENDER_IRQ_DISPATCH/POSTINSTALL.
 *   gt_guc_irq_reset() masks/clears the same GT/GuC registers but is
 *   common code, since a display-only build still must not leave a
 *   stale GT/GuC source unmasked when the top-level MSI gate is armed.
 *
 *   iegd_dev->platform_desc->interrupt_ops->handler
 *                                 – platform top-level MSI ISR: samples the
 *                                   master gate(s) and dispatches to subsystems
 *   irq_reset()                   – platform full reset (all subsystems)
 *   irq_postinstall()             – platform full enable (all subsystems)
 *
 *   interrupt_install()           – MSI alloc + request_irq + irq_postinstall
 *   interrupt_uninstall()         – irq_reset + free_irq
 */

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
	struct iegd_buffer_object *bo = NULL;
	unsigned long flags = 0;

	oal_spin_lock_irqsave(&flip->lock, flags);
	if (!flip->pending) {
		bo = flip->prev_fb;
		flip->prev_fb = NULL;
	}
	oal_spin_unlock_irqrestore(&flip->lock, flags);

	if (bo) {
		free_buffer(bo);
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

/**
 * display_irq_handler - dispatch display sub-system interrupts
 * @iegd_dev:   device
 * @master_ctl: snapshot of GFX_MSTR_IRQ already acked
 *
 * Called from the platform MSI handler when DISPLAY_IRQ is set in GFX_MSTR_IRQ.
 * Mirrors xe_display_irq_handler() from the Xe driver.
 */
void display_irq_handler(struct iegd_device *iegd_dev, u32 master_ctl)
{
	const struct iegd_interrupt_ops *ops = iegd_dev->platform_desc->interrupt_ops;
	u32 disp_ctl = 0;
	u32 iir = 0;
	int pipe = 0;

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

	if (ops->display_ack_sources) {
		ops->display_ack_sources(iegd_dev, disp_ctl);
	}

	if (!ops->display_gate_until_flip) {
		hal_write_reg(GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
		return;
	}

	/* Keep the display gate closed while no page flip is pending. */
	for (pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		if (!(iegd_dev->irq.de_pipe_imr[pipe] & GEN8_PIPE_VBLANK)) {
			hal_write_reg(GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
			break;
		}
	}
}

/**
 * display_irq_reset - mask and clear display pipe interrupt registers
 * @iegd_dev: device
 *
 * Resets only the display-specific registers (GEN11_DISPLAY_INT_CTL,
 * GEN8_DE_PIPE_* and any platform-specific display sources reset through
 * &iegd_interrupt_ops.display_reset_sources).  The top-level gates are handled
 * by the platform reset callback invoked through irq_reset().
 *
 * Pipe registers are skipped while the pipe's power well is off: they are
 * inaccessible then, and the hardware resets them when the well powers down.
 * This makes the reset safe at probe, before display power is initialized,
 * and at uninstall, after display power has been released.
 */
void display_irq_reset(struct iegd_device *iegd_dev)
{
	int pipe = 0;

	hal_write_reg(GEN11_DISPLAY_INT_CTL, 0);

	for (pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		iegd_dev->irq.de_pipe_imr[pipe] = 0xffffffff;
		if (!power_is_pipe_enabled(iegd_dev, (u8)pipe)) {
			continue;
		}
		hal_write_reg(GEN8_DE_PIPE_IMR(pipe), 0xffffffff);
		hal_write_reg(GEN8_DE_PIPE_IER(pipe), 0);
		hal_write_reg(GEN8_DE_PIPE_IIR(pipe), 0xffffffff);
	}

	if (iegd_dev->platform_desc->interrupt_ops->display_reset_sources) {
		iegd_dev->platform_desc->interrupt_ops->display_reset_sources(iegd_dev);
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
	if (iegd_dev->platform_desc->interrupt_ops->display_gate_until_flip) {
		hal_write_reg(GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
	}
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
 * interrupt_display_postinstall - enable display pipe interrupts
 * @iegd_dev: device
 *
 * Programs only the display-specific registers.  The top-level MSI gate
 * (DG1_MSTR_TILE_INTR) is armed last by irq_postinstall().
 * Mirrors gen11_de_irq_postinstall() from i915 / xe_display_irq_postinstall().
 *
 * Vblank is left MASKED in IMR at this point; irq_enable_pipe_vblank() will
 * unmask it on demand when a flip is queued.
 *
 * When the platform reports FIFO underrun (&iegd_interrupt_ops.display_report_underrun),
 * IMR unmasks it and IER enables both VBLANK and FIFO_UNDERRUN so delivery
 * propagates once IMR is opened and underrun status can be serviced/cleared.
 * Otherwise all pipe events stay masked and IER enables vblank only.
 */
void interrupt_display_postinstall(struct iegd_device *iegd_dev)
{
	const struct iegd_interrupt_ops *ops = iegd_dev->platform_desc->interrupt_ops;
	u8 pipe = 0;
	u32 imr = 0;
	u32 ier = 0;
	u32 readback = 0;

	/*
	 * IMR bit = 1 means masked; 0 means unmasked.  IER bit = 1 enables
	 * IIR propagation to DISPLAY_INT_CTL (required for MSI delivery).
	 *
	 * With underrun reporting:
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
	 *
	 * Without underrun reporting, all events stay masked and only vblank
	 * is enabled in IER, which avoids delivering a persistent underrun
	 * condition before the display has framebuffer/watermark programming.
	 */
	if (ops->display_report_underrun) {
		imr = (u32)~GEN8_PIPE_FIFO_UNDERRUN;
		ier = GEN8_PIPE_VBLANK | GEN8_PIPE_FIFO_UNDERRUN;
	} else {
		imr = 0xffffffff;
		ier = GEN8_PIPE_VBLANK;
	}

	for (int port = 0; port < MAX_DDI_PORTS; port++) {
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
			INFO("iegd: pipe %c underrun %s, vblank gated — IER readback=0x%x\n", 'A' + pipe,
				 ops->display_report_underrun ? "enabled" : "masked", readback);

			iegd_dev->irq.de_pipe_imr[pipe] = imr;
		}
	}

	if (ops->display_ack_sources) {
		ops->display_ack_sources(iegd_dev, 0xffffffff);
	}

	if (ops->display_gate_until_flip) {
		INFO("iegd: display irq configured; DISPLAY_INT_CTL gated off until first flip\n");
		return;
	}

	hal_write_reg(GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
}

/**
 * gt_guc_irq_reset - mask, disable, and clear GT/GuC interrupt sources
 * @iegd_dev: device
 *
 * Common code (not gated behind IEGD_ENABLE_RENDER): a display-only
 * build never calls into hal/gt_irq.c, so without this the GT/GuC
 * interrupt-enable and mask registers would be left in whatever state
 * firmware or a previous driver instance left them.  irq_postinstall()
 * still arms the top-level MSI gate, so an unmasked stale GT/GuC source
 * would otherwise generate interrupts the display-only dispatch path
 * never acknowledges.
 */
void gt_guc_irq_reset(struct iegd_device *iegd_dev)
{
	/* Disable per-engine class interrupt enable */
	mmio_write32(iegd_dev->mmio_base, RENDER_COPY_INTR_ENABLE, 0);

	/* Mask all per-engine interrupts */
	mmio_write32(iegd_dev->mmio_base, RCS0_RSVD_INTR_MASK, ~0u);
	mmio_write32(iegd_dev->mmio_base, BCS_RSVD_INTR_MASK, ~0u);

	/* Clear any pending GT interrupts */
	mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(0), ~0u);
	mmio_write32(iegd_dev->mmio_base, GT_INTR_DW(1), ~0u);

	/* Disable GuC SG interrupt delivery and mask all bits */
	mmio_write32(iegd_dev->mmio_base, GUC_SG_INTR_ENABLE, 0);
	mmio_write32(iegd_dev->mmio_base, GUC_SG_INTR_MASK, ~0u);
}

/**
 * interrupt_init - initialize interrupt state (called at driver load)
 * @iegd_dev: IEGD device structure
 *
 * Does not touch hardware — call interrupt_install() after MMIO is mapped.
 */
void interrupt_init(struct iegd_device *iegd_dev)
{
	int pipe = 0;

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
	ret = oal_request_irq(irq, iegd_dev->platform_desc->interrupt_ops->handler, 0, DRIVER_NAME, iegd_dev);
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

/**
 * irq_postinstall - Install subsystem interrupts and enable the platform gate
 * @iegd_dev: Device providing the platform interrupt backend
 */
void irq_postinstall(struct iegd_device *iegd_dev) { iegd_dev->platform_desc->interrupt_ops->postinstall(iegd_dev); }

/**
 * irq_reset - Reset interrupt sources through the platform backend
 * @iegd_dev: Device whose interrupt sources and master gate are reset
 */
void irq_reset(struct iegd_device *iegd_dev) { iegd_dev->platform_desc->interrupt_ops->reset(iegd_dev); }
