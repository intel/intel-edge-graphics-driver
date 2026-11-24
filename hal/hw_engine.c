/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * HW Engine initialization for GuC submission.
 * Mirrors xe_hw_engine.c in the upstream xe driver.
 *
 * Allocates per-engine HWSP buffers, binds them into GGTT, and programs
 * the engine MMIO registers required for GuC submission mode.
 */

#include "oal.h"
#include <debug.h>
#include "hal.h"
#include "ggtt.h"
#include "file_priv.h"
#include "buffer.h"
#include "hw_engine.h"
#include "hw_fence.h"
#include "iegd.h"
#include "regs/cmn_engine_regs.h"
#include "regs/cmn_guc_regs.h"
#include "regs/cmn_irq_regs.h"

#ifndef _MASKED_BIT_ENABLE
#define MASKED_BIT_ENABLE(x) (((x) << 16) | (x))
#endif
#ifndef _MASKED_BIT_DISABLE
#define MASKED_BIT_DISABLE(x) (((x) << 16) | 0)
#endif

/* engine_mmio_base() - Return the MMIO base address for a given engine class */
static u32 engine_mmio_base(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return RENDER_RING_BASE;
	case IEGD_ENGINE_CLASS_BLITTER:
		return BLT_RING_BASE;
	default:
		return 0;
	}
}

/*
 * Program engine MMIO registers required for GuC submission.
 * Mirrors xe_hw_engine_enable_ring() in the xe driver.
 *
 * Without these writes the engine stays in legacy execlist mode
 * and silently ignores GuC scheduling commands.
 */
static void iegd_hw_engine_enable_ring(struct iegd_device *dev, struct iegd_hw_engine *hwe)
{
	u32 base = hwe->mmio_base;
	u32 cmd_cctl = 0;
	u32 hwsp = 0;
	u32 rmode = 0;
	u32 mimode = 0;

	/*
	 * RING_HWSTAM — HW status mask.  Bit 0 is MI_USER_INTERRUPT.
	 * Set bit = masked (no interrupt).  Unmask bit 0 so the engine
	 * fires an interrupt when the ring emits MI_USER_INTERRUPT.
	 */
	mmio_write32(dev->mmio_base, XE_REG(base + 0x98), /* RING_HWSTAM */
				 ~(u32)GT_RENDER_USER_INTERRUPT);

	/* Point the HW status page at our GGTT-pinned HWSP buffer */
	mmio_write32(dev->mmio_base, XE_REG(base + 0x80), /* RING_HWS_PGA */
				 (u32)BUFFER_GGTT_ADDR(hwe->hwsp));

	/* Disable legacy execlist mode -> enable GuC submission */
	mmio_write32(dev->mmio_base, XE_REG(base + 0x29c), /* RING_MODE */
				 MASKED_BIT_ENABLE(GFX_DISABLE_LEGACY_MODE));

	/* Program command streamer MOCS -- UC (index 3) for read and write */
	cmd_cctl = REG_FIELD_PREP(CMD_CCTL_WRITE_OVERRIDE_MASK, 3) | REG_FIELD_PREP(CMD_CCTL_READ_OVERRIDE_MASK, 3);
	mmio_write32(dev->mmio_base, XE_REG(base + 0xc4), /* RING_CMD_CCTL */
				 cmd_cctl | (cmd_cctl << 16));

	/* Clear STOP_RING so the engine can execute */
	mmio_write32(dev->mmio_base, XE_REG(base + 0x9c), /* RING_MI_MODE */
				 MASKED_BIT_DISABLE(STOP_RING));

	/* Readback to ensure the writes have landed */
	mmio_read32(dev->mmio_base, XE_REG(base + 0x9c));

	hwsp = mmio_read32(dev->mmio_base, XE_REG(base + 0x80));
	rmode = mmio_read32(dev->mmio_base, XE_REG(base + 0x29c));
	mimode = mmio_read32(dev->mmio_base, XE_REG(base + 0x9c));

	oal_info("HWE: %s (base=0x%05x) enabled: HWSP_GGTT=0x%08x "
			 "RING_MODE=0x%08x MI_MODE=0x%08x\n",
			 hwe->class == IEGD_ENGINE_CLASS_RENDER ? "RCS0" : "BCS0", base, hwsp, rmode, mimode);
}

/**
 * iegd_hw_engine_create() - Allocate, pin, and program one HW engine
 *
 * @param dev the iegd device
 * @param class engine class to create (render or blitter)
 *
 * Allocates a per-engine HWSP buffer, binds it into GGTT, and programs
 * the engine MMIO registers for GuC submission mode.
 *
 * @return pointer to the new iegd_hw_engine, or NULL on failure.
 */
static struct iegd_hw_engine *iegd_hw_engine_create(struct iegd_device *dev, enum iegd_engine_class class)
{
	struct iegd_hw_engine *hwe = NULL;
	u32 base = 0;

	base = engine_mmio_base(class);
	if (!base) {
		ERR("HWE: unsupported engine class %u\n", class);
		return NULL;
	}

	hwe = oal_zalloc(sizeof(*hwe));
	if (!hwe) {
		return NULL;
	}

	hwe->dev = dev;
	hwe->class = class;
	hwe->mmio_base = base;

	/* Allocate and GGTT-pin the HW status page */
	hwe->hwsp = alloc_buffer(dev, SZ_4K, PAGE_SIZE, false);
	if (oal_is_err(hwe->hwsp)) {
		goto err_free;
	}

	if (!vmap_buffer(hwe->hwsp)) {
		ERR("HWE: failed to vmap HWSP\n");
		goto err_buf;
	}

	if (!bind_buffer_to_ggtt(&dev->ggtt, hwe->hwsp)) {
		ERR("HWE: failed to bind HWSP to GGTT\n");
		goto err_buf;
	}

	iegd_hw_fence_irq_init(&hwe->fence_irq);

	/* Program engine MMIO registers for GuC submission */
	iegd_hw_engine_enable_ring(dev, hwe);

	return hwe;

err_buf:
	free_buffer(hwe->hwsp);
	hwe->hwsp = NULL;
err_free:
	oal_free(hwe);
	return NULL;
}

/* iegd_hw_engine_destroy() - Free an engine's HWSP buffer and struct */
static void iegd_hw_engine_destroy(struct iegd_device *dev, struct iegd_hw_engine *hwe)
{
	if (!hwe) {
		return;
	}
	iegd_hw_fence_irq_finish(&hwe->fence_irq);
	if (hwe->hwsp) {
		unbind_buffer_from_ggtt(&dev->ggtt, hwe->hwsp);
		free_buffer(hwe->hwsp);
	}
	oal_free(hwe);
}

/*
 * Eagerly init all HW engines at device probe time, before GuC boot.
 * Mirrors xe's gt_fw_domain_init() -> xe_hw_engines_init().
 */
int iegd_hw_engines_init(struct iegd_device *dev)
{
	static const enum iegd_engine_class engine_classes[] = {
		IEGD_ENGINE_CLASS_RENDER,
		IEGD_ENGINE_CLASS_BLITTER,
	};
	int i = 0;
	int ret = 0;

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		ERR("HWE: failed to acquire forcewake\n");
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(engine_classes); i++) {
		dev->hw_engines[engine_classes[i]] = iegd_hw_engine_create(dev, engine_classes[i]);
		if (!dev->hw_engines[engine_classes[i]]) {
			ERR("HWE: failed to init engine class %u\n", engine_classes[i]);
			force_wake_put(dev, XE_GT_TYPE_MAIN);
			return -ENOMEM;
		}
	}

	force_wake_put(dev, XE_GT_TYPE_MAIN);
	return 0;
}

/* iegd_hw_engines_fini() - Destroy all HW engines and free resources */
void iegd_hw_engines_fini(struct iegd_device *dev)
{
	int i = 0;

	for (i = 0; i < IEGD_ENGINE_CLASS_MAX; i++) {
		iegd_hw_engine_destroy(dev, dev->hw_engines[i]);
		dev->hw_engines[i] = NULL;
	}
}

/**
 * iegd_hw_engines_restart - Reprogram engine MMIO registers after a GT reset
 * @dev: device
 *
 * After a GT reset the per-engine registers (RING_HWSTAM, RING_HWS_PGA,
 * RING_MODE, RING_CMD_CCTL, RING_MI_MODE) are wiped.  GuC will fail to
 * communicate with the engines until they are reprogrammed.  Call this
 * during the reset recovery path AFTER iegd_gt_reset() and BEFORE
 * iegd_guc_reload(), with the existing HWSP buffers preserved.
 *
 * Unlike iegd_hw_engines_init(), this does NOT allocate or rebind any
 * memory — it only re-issues the MMIO programming.
 *
 * Return: 0 on success, or a negative error code if GT forcewake could not
 * be acquired.
 */
int iegd_hw_engines_restart(struct iegd_device *dev)
{
	int i = 0;
	int ret = 0;

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		ERR("HWE: failed to acquire forcewake for restart\n");
		return ret;
	}

	for (i = 0; i < IEGD_ENGINE_CLASS_MAX; i++) {
		if (dev->hw_engines[i]) {
			iegd_hw_engine_enable_ring(dev, dev->hw_engines[i]);
		}
	}

	force_wake_put(dev, XE_GT_TYPE_MAIN);
	return 0;
}

/**
 * @brief Reset a specific engine domain via GDRST.
 * @param dev IEGD device.
 * @param engine_mmio_base MMIO base of the engine to reset.
 * @param gdrst_domain GDRST domain bit(s) covering the engine.
 *
 * Holds GT forcewake and uses the three-step sequence:
 * 1. Request engine ready-to-reset via RING_RESET_CTL (warns if not ready)
 * 2. Trigger the domain reset via GDRST and wait for HW to ack
 * 3. Clear the reset request
 *
 * @return 0 on success, a forcewake error, or -EIO if GDRST does not ack.
 */
int iegd_engine_reset(struct iegd_device *dev, u32 engine_mmio_base, u32 gdrst_domain)
{
	oal_ktime_t deadline = 0;
	u32 val = 0;
	int ret = 0;

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		return ret;
	}

	/* Step 1: Request ready-to-reset */
	val = mmio_read32(dev->mmio_base, XE_REG(RING_RESET_CTL(engine_mmio_base)));
	if (!(val & RESET_CTL_CAT_ERROR) && !(val & RESET_CTL_READY_TO_RESET)) {
		mmio_write32(dev->mmio_base, XE_REG(RING_RESET_CTL(engine_mmio_base)),
					 MASKED_BIT_ENABLE(RESET_CTL_REQUEST_RESET));

		deadline = oal_ktime_add_us(oal_ktime_get(), 700);
		do {
			val = mmio_read32(dev->mmio_base, XE_REG(RING_RESET_CTL(engine_mmio_base)));
			if (val & RESET_CTL_READY_TO_RESET) {
				break;
			}
			oal_udelay(5);
		} while (oal_ktime_before(oal_ktime_get(), deadline));

		if (!(val & RESET_CTL_READY_TO_RESET)) {
			oal_warn("iegd: engine 0x%x not ready for reset (CTL=0x%x)\n", engine_mmio_base, val);
		}
	}

	/* Step 2: Trigger domain reset via GDRST */
	mmio_write32(dev->mmio_base, GDRST, gdrst_domain);

	deadline = oal_ktime_add_ms(oal_ktime_get(), 5);
	do {
		val = mmio_read32(dev->mmio_base, GDRST);
		if (!(val & gdrst_domain)) {
			break;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	if (val & gdrst_domain) {
		oal_err("iegd: engine reset timed out (GDRST=0x%x)\n", val);
		ret = -EIO;
		goto put_fw;
	}

	oal_udelay(50); /* engine state volatile briefly after ack */

	/* Step 3: Clear the reset request */
	mmio_write32(dev->mmio_base, XE_REG(RING_RESET_CTL(engine_mmio_base)), MASKED_BIT_DISABLE(RESET_CTL_REQUEST_RESET));

	oal_info("iegd: engine 0x%x reset complete\n", engine_mmio_base);

put_fw:
	force_wake_put(dev, XE_GT_TYPE_MAIN);
	return ret;
}

/**
 * @brief Full GT reset via GDRST.
 * @param dev IEGD device.
 *
 * Resets the entire GT including all engines. Used on render teardown
 * (module unload) to leave clean HW state for the next driver load, and by
 * the GT-reset and wedge-recovery workers to re-establish a known GT baseline
 * before bring-up.
 *
 * @return 0 on success, a forcewake error, or -EIO if GDRST does not ack.
 */
int iegd_gt_reset(struct iegd_device *dev)
{
	oal_ktime_t deadline = 0;
	u32 val = 0;
	int ret = 0;

	oal_info("iegd: issuing full GT reset\n");

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		return ret;
	}

	mmio_write32(dev->mmio_base, GDRST, GRDOM_FULL);

	deadline = oal_ktime_add_ms(oal_ktime_get(), 50);
	do {
		val = mmio_read32(dev->mmio_base, GDRST);
		if (!(val & GRDOM_FULL)) {
			break;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	if (val & GRDOM_FULL) {
		oal_err("iegd: full GT reset timed out (GDRST=0x%x)\n", val);
		ret = -EIO;
		goto put_fw;
	}

	oal_udelay(100); /* GT state volatile briefly after reset ack */

	oal_atomic_inc(&dev->gt_reset_count);
	oal_info("iegd: full GT reset complete\n");

put_fw:
	force_wake_put(dev, XE_GT_TYPE_MAIN);
	return ret;
}
