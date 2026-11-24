/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "iegd_render.h"
#include "interrupt_platform.h"
#include "device_platform.h"
#include "regs/cmn_irq_regs.h"

/**
 * interrupt_tgl_handler - Dispatch TGL display and optional render interrupts
 * @irq: IRQ number; unused by this handler
 * @arg: IEGD device registered with the IRQ
 *
 * Disables the level-style graphics master gate while sampling and
 * servicing sources, then rearms it without a PTL tile-wrapper W1C ACK.
 *
 * Return: IRQ_NONE if no source is pending, IRQ_HANDLED otherwise.
 */
static oal_irqreturn_t interrupt_tgl_handler(int irq, void *arg)
{
	struct iegd_device *iegd_dev = arg;
	u32 master_ctl = 0;

	(void)irq;
	/*
	 * TGL uses the Gen11 level-style graphics master interrupt register.
	 * Disable it before sampling the pending sources; writing the sampled
	 * value back here treats the register like the DG1 W1C tile wrapper and
	 * leaves the display indication asserted.
	 */
	hal_write_reg(GEN12_GFX_MSTR_INTR.addr, 0);
	hal_read_reg(GEN12_GFX_MSTR_INTR.addr, &master_ctl);
	if (!master_ctl) {
		hal_write_reg(GEN12_GFX_MSTR_INTR.addr, GEN12_MASTER_IRQ);
		return IRQ_NONE;
	}

	display_irq_handler(iegd_dev, master_ctl); /* bit 16 */
	IEGD_RENDER_IRQ_DISPATCH(iegd_dev, master_ctl);

	hal_write_reg(GEN12_GFX_MSTR_INTR.addr, GEN12_MASTER_IRQ);
	return IRQ_HANDLED;
}

/**
 * interrupt_tgl_reset - Reset TGL display and GT interrupt state
 * @iegd_dev: Device whose interrupt sources are reset
 *
 * Disables the Gen12 level-style master gate first so no source can raise the
 * ISR mid-reset, then resets the subsystem sources and leaves the gate
 * disabled. TGL does not use the DG1/PTL tile-wrapper reset sequence.
 */
static void interrupt_tgl_reset(struct iegd_device *iegd_dev)
{
	hal_write_reg(GEN12_GFX_MSTR_INTR.addr, 0);

	display_irq_reset(iegd_dev);
	gt_guc_irq_reset(iegd_dev);
}

/**
 * interrupt_tgl_postinstall - Enable TGL interrupt delivery after reset
 * @iegd_dev: Device whose optional render interrupts are installed
 *
 * Arms the graphics master gate after subsystem setup. Display source
 * installation is performed separately during display initialization.
 */
static void interrupt_tgl_postinstall(struct iegd_device *iegd_dev)
{
	IEGD_RENDER_IRQ_POSTINSTALL(iegd_dev);
	hal_write_reg(GEN12_GFX_MSTR_INTR.addr, GEN12_MASTER_IRQ);
}

/**
 * interrupt_tgl_display_reset_sources - Mask and clear TGL non-pipe display sources
 * @iegd_dev: Device whose display interrupt sources are reset; unused
 *
 * Masks, disables and clears the DE port, HPD, misc, audio and PCH sources so
 * no stale non-pipe event keeps GEN11_DISPLAY_INT_CTL asserted.
 */
static void interrupt_tgl_display_reset_sources(struct iegd_device *iegd_dev)
{
	(void)iegd_dev;

	hal_write_reg(GEN11_DE_PORT_IMR, 0xffffffff);
	hal_write_reg(GEN11_DE_PORT_IER, 0);
	hal_write_reg(GEN11_DE_PORT_IIR, 0xffffffff);
	hal_write_reg(GEN11_DE_HPD_IMR, 0xffffffff);
	hal_write_reg(GEN11_DE_HPD_IER, 0);
	hal_write_reg(GEN11_DE_HPD_IIR, 0xffffffff);
	hal_write_reg(GEN11_DE_MISC_IMR, 0xffffffff);
	hal_write_reg(GEN11_DE_MISC_IER, 0);
	hal_write_reg(GEN11_DE_MISC_IIR, 0xffffffff);
	hal_write_reg(GEN11_AUD_IMR, 0xffffffff);
	hal_write_reg(GEN11_AUD_IER, 0);
	hal_write_reg(GEN11_AUD_IIR, 0xffffffff);
	hal_write_reg(GEN11_DE_PCH_IMR, 0xffffffff);
	hal_write_reg(GEN11_DE_PCH_IER, 0);
	hal_write_reg(GEN11_DE_PCH_IIR, 0xffffffff);
}

/**
 * interrupt_tgl_display_ack_sources - Acknowledge TGL non-pipe display sources
 * @iegd_dev: Device whose display interrupt sources are acknowledged; unused
 * @disp_ctl: GEN11_DISPLAY_INT_CTL snapshot selecting the sources to clear
 */
static void interrupt_tgl_display_ack_sources(struct iegd_device *iegd_dev, u32 disp_ctl)
{
	(void)iegd_dev;

	if (disp_ctl & GEN11_DE_PORT_IRQ) {
		hal_write_reg(GEN11_DE_PORT_IIR, 0xffffffff);
	}
	if (disp_ctl & GEN11_DE_HPD_IRQ) {
		hal_write_reg(GEN11_DE_HPD_IIR, 0xffffffff);
	}
	if (disp_ctl & GEN11_DE_MISC_IRQ) {
		hal_write_reg(GEN11_DE_MISC_IIR, 0xffffffff);
	}
	if (disp_ctl & GEN11_DE_PCH_IRQ) {
		hal_write_reg(GEN11_DE_PCH_IIR, 0xffffffff);
	}
	if (disp_ctl & GEN11_AUDIO_CODEC_IRQ) {
		hal_write_reg(GEN11_AUD_IIR, 0xffffffff);
	}
}

const struct iegd_interrupt_ops iegd_interrupt_tgl_ops = {
	.handler = interrupt_tgl_handler,
	.reset = interrupt_tgl_reset,
	.postinstall = interrupt_tgl_postinstall,
	.display_reset_sources = interrupt_tgl_display_reset_sources,
	.display_ack_sources = interrupt_tgl_display_ack_sources,
	/* No FB/watermarks are programmed yet; avoid a persistent underrun storm. */
	.display_gate_until_flip = true,
	.display_report_underrun = false,
};
