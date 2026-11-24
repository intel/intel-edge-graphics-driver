/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "iegd_render.h"
#include "interrupt_platform.h"
#include "regs/cmn_irq_regs.h"

/**
 * irq_handler_ptl - Acknowledge and dispatch PTL tile interrupt sources
 * @irq: IRQ number; unused by this handler
 * @arg: IEGD device registered with the IRQ
 *
 * Disables the MSI gate, acknowledges tile and graphics master status,
 * dispatches subsystem sources, and rearms the gate.
 *
 * Return: IRQ_NONE if no tile source is pending, IRQ_HANDLED otherwise.
 */
static oal_irqreturn_t irq_handler_ptl(int irq, void *arg)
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
	IEGD_RENDER_IRQ_DISPATCH(iegd_dev, master_ctl);

	/* Step 5: re-arm the top-level MSI gate */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, DG1_MSTR_IRQ);

	return IRQ_HANDLED;
}

/**
 * irq_reset_ptl - Full top-down interrupt reset across all subsystems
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
static void irq_reset_ptl(struct iegd_device *iegd_dev)
{
	u32 pending = 0;

	/* Step 1: disable MSI gate and ack any pending tile bits */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, 0);
	hal_read_reg(DG1_MSTR_TILE_INTR.addr, &pending);
	if (pending) {
		hal_write_reg(DG1_MSTR_TILE_INTR.addr, pending);
	}

	/* Step 2: reset each sub-system and clear pending master bits. */
	display_irq_reset(iegd_dev);
	gt_guc_irq_reset(iegd_dev);

	/* GFX_MSTR_IRQ is W1C on the DG1/PTL tile path. */
	hal_write_reg(GFX_MSTR_IRQ.addr, ~0u);
}

/**
 * irq_postinstall_ptl - Install PTL subsystem interrupts and arm the MSI gate
 * @iegd_dev: Device whose optional render interrupts are installed
 *
 * Display source installation is performed separately during display
 * initialization. Flushes the final tile-gate write with a readback.
 */
static void irq_postinstall_ptl(struct iegd_device *iegd_dev)
{
	u32 rb_tile = 0;

	/* Program non-display sub-system interrupt registers bottom-up.
	 * Display IRQ postinstall is run from display_hw_init() after ports are
	 * initialized and pipes are known.
	 */
	IEGD_RENDER_IRQ_POSTINSTALL(iegd_dev);

	/*
	 * Arm the top-level MSI gate last — mirrors dg1_intr_enable(stall=true).
	 */
	hal_write_reg(DG1_MSTR_TILE_INTR.addr, DG1_MSTR_IRQ);
	hal_read_reg(DG1_MSTR_TILE_INTR.addr, &rb_tile); /* stall / flush */
	INFO("iegd: MSI gate armed — TILE_INTR readback=0x%x\n", rb_tile);
}

const struct iegd_interrupt_ops iegd_interrupt_ptl_ops = {
	.handler = irq_handler_ptl,
	.reset = irq_reset_ptl,
	.postinstall = irq_postinstall_ptl,
	.display_reset_sources = NULL,
	.display_ack_sources = NULL,
	.display_gate_until_flip = false,
	.display_report_underrun = true,
};
