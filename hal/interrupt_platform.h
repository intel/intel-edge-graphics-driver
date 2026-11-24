/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _IEGD_INTERRUPT_PLATFORM_H_
#define _IEGD_INTERRUPT_PLATFORM_H_

#include "iegd.h"

typedef oal_irqreturn_t (*irq_handler_t)(int irq, void *arg);

/**
 * struct iegd_interrupt_ops - Platform interrupt backend
 * @handler: Top-level MSI interrupt service routine
 * @reset: Reset all interrupt sources and leave the master gate disabled
 * @postinstall: Enable non-display sources and arm the master gate
 * @display_reset_sources: Optional; mask and clear platform-specific display
 *	sources (port, HPD, misc, ...) in addition to the common pipe sources
 * @display_ack_sources: Optional; acknowledge platform-specific display
 *	sources flagged in the given GEN11_DISPLAY_INT_CTL snapshot
 * @display_gate_until_flip: Keep GEN11_DISPLAY_INT_CTL disabled unless a pipe
 *	has vblank unmasked for a pending page flip
 * @display_report_underrun: Deliver pipe FIFO underrun interrupts
 */
struct iegd_interrupt_ops
{
	irq_handler_t handler;
	void (*reset)(struct iegd_device *iegd_dev);
	void (*postinstall)(struct iegd_device *iegd_dev);
	void (*display_reset_sources)(struct iegd_device *iegd_dev);
	void (*display_ack_sources)(struct iegd_device *iegd_dev, u32 disp_ctl);
	bool display_gate_until_flip;
	bool display_report_underrun;
};

#if IEGD_ENABLE_PTL
extern const struct iegd_interrupt_ops iegd_interrupt_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_interrupt_ops iegd_interrupt_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

void display_irq_handler(struct iegd_device *iegd_dev, u32 master_ctl);
void display_irq_reset(struct iegd_device *iegd_dev);
void gt_guc_irq_reset(struct iegd_device *iegd_dev);

#endif /* _IEGD_INTERRUPT_PLATFORM_H_ */