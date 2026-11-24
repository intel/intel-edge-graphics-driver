/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * HW Engine initialization for GuC submission.
 * Mirrors xe_hw_engine.h in the upstream xe driver.
 */

#ifndef _IEGD_HW_ENGINE_H_
#define _IEGD_HW_ENGINE_H_

#include "oal.h"
#include "iegd_ioctl.h"
#include "hw_fence.h"

struct iegd_device;
struct iegd_buffer_object;

/**
 * struct iegd_hw_engine - Per-engine hardware state
 * @dev: Owning device
 * @class: Engine class handled by this instance
 * @mmio_base: Engine MMIO base offset
 * @hwsp: Per-engine hardware status page buffer
 * @fence_irq: IRQ-driven fence signaling context
 */
struct iegd_hw_engine
{
	struct iegd_device *dev;
	enum iegd_engine_class class;
	u32 mmio_base;
	struct iegd_buffer_object *hwsp;

	/* IRQ-driven fence signaling for this engine class */
	struct iegd_hw_fence_irq fence_irq;
};

int iegd_hw_engines_init(struct iegd_device *dev);
void iegd_hw_engines_fini(struct iegd_device *dev);
int iegd_hw_engines_restart(struct iegd_device *dev);
int iegd_engine_reset(struct iegd_device *dev, u32 engine_mmio_base, u32 gdrst_domain);
int iegd_gt_reset(struct iegd_device *dev);

#endif /* _IEGD_HW_ENGINE_H_ */
