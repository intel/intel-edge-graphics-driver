/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_display_caps.h"
#include "hal.h"
#include "ggtt.h"
#include "guc.h"
#include "exec_queue.h"
#include "hw_engine.h"
#include "display/init.h"
#include "hangcheck.h"
#include "telemetry.h"
#include "pmu/pmu.h"
#include "mocs.h"
#include "regs/xe_gt_regs.h"

static const struct xe_pat_table_entry xe2_pat_table[] = {
	[0] = XE2_PAT(0, 0, 0, 0, 3, 0),
	[1] = XE2_PAT(0, 0, 0, 0, 3, 2),
	[2] = XE2_PAT(0, 0, 0, 0, 3, 3),
	[3] = XE2_PAT(0, 0, 0, 3, 3, 0),
	[4] = XE2_PAT(0, 0, 0, 3, 0, 2),
	[5] = XE2_PAT(0, 0, 0, 3, 3, 2),
	[6] = XE2_PAT(1, 0, 0, 1, 3, 0),
	[7] = XE2_PAT(0, 0, 0, 3, 0, 3),
	[8] = XE2_PAT(0, 0, 0, 3, 0, 0),
	[9] = XE2_PAT(0, 1, 0, 0, 3, 0),
	[10] = XE2_PAT(0, 1, 0, 3, 0, 0),
	[11] = XE2_PAT(1, 1, 0, 1, 3, 0),
	[12] = XE2_PAT(0, 1, 0, 3, 3, 0),
	[13] = XE2_PAT(0, 0, 0, 0, 0, 0),
	[14] = XE2_PAT(0, 1, 0, 0, 0, 0),
	[15] = XE2_PAT(1, 1, 0, 1, 1, 0),
	/* 16..19 are reserved; leave set to all 0's */
	[20] = XE2_PAT(0, 0, 1, 0, 3, 0),
	[21] = XE2_PAT(0, 1, 1, 0, 3, 0),
	[22] = XE2_PAT(0, 0, 1, 0, 3, 2),
	[23] = XE2_PAT(0, 0, 1, 0, 3, 3),
	[24] = XE2_PAT(0, 0, 2, 0, 3, 0),
	[25] = XE2_PAT(0, 1, 2, 0, 3, 0),
	[26] = XE2_PAT(0, 0, 2, 0, 3, 2),
	[27] = XE2_PAT(0, 0, 2, 0, 3, 3),
	[28] = XE2_PAT(0, 0, 3, 0, 3, 0),
	[29] = XE2_PAT(0, 1, 3, 0, 3, 0),
	[30] = XE2_PAT(0, 0, 3, 0, 3, 2),
	[31] = XE2_PAT(0, 0, 3, 0, 3, 3),
};
static const struct xe_pat_table_entry xe2_pat_ats = XE2_PAT(0, 0, 0, 0, 3, 3);

/**
 * @brief Force wake the specified GT.
 *
 * Force-wake acquisition:
 *   1. Write masked-bit request to FORCEWAKE_GT:
 *      upper 16 bits = mask = BIT(16), lower 16 bits = value = BIT(0)
 *      -> value = 0x10001
 *   2. Poll FORCEWAKE_ACK_GT_MTL (0xdfc) for bit 0 = 1, timeout 50ms.
 *
 * @param iegd_dev Pointer to the iegd_device structure.
 * @param gt_type The type of GT to wake (main or media).
 */
void force_wake_get(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	oal_ktime_t deadline = 0;
	u32 ack = 0;

	oal_mutex_lock(&iegd_dev->fw_lock);

	/* Nested get: the domain is already awake, just take a reference. */
	if (iegd_dev->fw_refcount[gt_type]++ > 0) {
		oal_mutex_unlock(&iegd_dev->fw_lock);
		return;
	}

	deadline = oal_ktime_add_ms(oal_ktime_get(), 50);

	/* Masked write: upper 16 bits = write-enable mask, lower 16 bits = value.
	 * Use ADJUSTED_REG for media GT offset.
	 */
	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FW_GT_MASK | XE_FW_GT);

	/* Poll FORCEWAKE_ACK_GT_MTL for bit 0 up to 50ms. */
	do {
		ack = mmio_read32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_ACK_GT_MTL));
		if (ack & XE_FW_GT) {
			oal_mutex_unlock(&iegd_dev->fw_lock);
			return;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	oal_err("iegd: force_wake_get GT ACK timeout "
			"(FORCEWAKE_ACK_GT_MTL=0x%08x)\n",
			ack);

	/* Fallback: xe-style forcewake write for recovery on cold boot */
	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FORCEWAKE_ALL | XE_FW_GT);

	oal_mutex_unlock(&iegd_dev->fw_lock);
}

/**
 * @brief Release force wake for the specified GT.
 *
 * @param iegd_dev Pointer to the iegd_device structure.
 * @param gt_type The type of GT to release wake for (main or media).
 */
void force_wake_put(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	oal_mutex_lock(&iegd_dev->fw_lock);

	if (iegd_dev->fw_refcount[gt_type] == 0) {
		oal_mutex_unlock(&iegd_dev->fw_lock);
		oal_warn("iegd: force_wake_put with no grip held on GT %d\n", gt_type);
		return;
	}

	/* Only release the hardware once the last holder drops its grip. */
	if (--iegd_dev->fw_refcount[gt_type] == 0) {
		/* Masked write: mask set, value 0 → release.
		 * Matches the masked-write protocol used in force_wake_get().
		 */
		mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FW_GT_MASK);
	}

	oal_mutex_unlock(&iegd_dev->fw_lock);
}

/**
 * @brief Initialize the PAT entries for the specified GT.
 *
 * @param iegd_dev Pointer to the iegd_device structure.
 * @param gt_type The type of GT to initialize PAT for (main or media).
 */
void pat_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	for (u32 i = 0; i < ARRAY_SIZE(xe2_pat_table); i++) {
		struct xe_reg reg = XE_REG(_PAT_INDEX(i));
		mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, reg), xe2_pat_table[i].value);
	}

	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, XE_REG(_PAT_ATS)), xe2_pat_ats.value);
}

/**
 * @brief Detect whether BIOS enabled the Xe2 flat-CCS metadata carveout.
 *
 * On Xe2 the flat-CCS metadata region is a BIOS-managed carveout in
 * system DRAM; the driver cannot enable it at runtime, only observe the
 * state.  Reads
 * bit 0 of XE2_FLAT_CCS_BASE_RANGE_LOWER and downgrades
 * iegd_dev->has_flat_ccs from its optimistic default (true) to false if
 * BIOS did not carve the region out.  Mirrors xe's probe_has_flat_ccs().
 *
 * The register is multicast (MCR).  iegd has no MCR steered-read helper
 * yet; on single-slice iGPUs (WCL/PTL) a plain mmio_read32 returns the
 * correct value because there is only one L3 node.
 *
 * No writes are performed — safe on all platforms.
 */
void flat_ccs_probe(struct iegd_device *iegd_dev)
{
	u32 lo = mmio_read32(iegd_dev->mmio_base, XE2_FLAT_CCS_BASE_RANGE_LOWER);

	if (!(lo & XE2_FLAT_CCS_ENABLE)) {
		iegd_dev->has_flat_ccs = false;
		INFO("iegd: flat-CCS disabled in BIOS -- rendering will be uncompressed\n");
		return;
	}

	INFO("iegd: flat-CCS enabled in BIOS\n");
}

/**
 * @brief Initialize the HAL device management subsystem.
 *
 * @return 0 on success, negative value on failure.
 */
s32 device_init(struct iegd_device *iegd_dev)
{
	int ret = 0;

	DBG("HAL: Device management initialized\n");

	/* Set global MMIO base for display register access */
	hal_set_mmio_base(iegd_dev->mmio_base);

	/* NOTE: WOPCM init (iegd_wopcm_init) is called from the GuC bootstrap
	 * sequence after the firmware has been fetched, because WOPCM
	 * partitioning requires knowing the GuC firmware size.
	 */

	/* Step 6.5: Initialize display hardware (using module parameters) */
	INFO("iegd: Initializing display hardware: %ux%u@%u on DDI-%c/Pipe-%u...\n", iegd_width, iegd_height, iegd_refresh,
		 'A' + iegd_port, iegd_pipe);
	/*
	 * Tear down all GOP-initialized display outputs before we program our own
	 * configuration.  This ensures planes, transcoders, DDI buffers, PHYs,
	 * and power wells left active by GOP are cleanly quiesced regardless of
	 * which pipe/port the user requests.  Doing this as a single up-front
	 * sweep (rather than per-display inside display_hw_init) is also correct
	 * for future multi-display support: display N's init will never
	 * accidentally quiesce display N-1 that was just started.
	 */
	display_gop_teardown_all(iegd_dev);
	/* Default to HDMI; override with proto=1 (DP) or proto=2 (DP/USBC) at insmod */
	if (iegd_proto > IEGD_PROTO_MAX) {
		ERR("iegd: Invalid proto=%u (max %u), defaulting to %s\n", iegd_proto, IEGD_PROTO_MAX,
			iegd_proto_name(iegd_default_display_proto()));
		iegd_proto = iegd_default_display_proto();
	} else if (!iegd_proto_supported((enum iegd_display_proto)iegd_proto)) {
		ERR("iegd: proto=%u (%s) is disabled in this build, defaulting to %s\n", iegd_proto,
			iegd_proto_name((enum iegd_display_proto)iegd_proto), iegd_proto_name(iegd_default_display_proto()));
		iegd_proto = iegd_default_display_proto();
	}
	/* Validate refresh rate: must be one of the values the mode table
	 * actually contains.  Warn and reset to the default on any violation
	 * so init can still proceed. */
	if (iegd_refresh != 30 && iegd_refresh != 60) {
		ERR("iegd: refresh=%u is not a supported rate (supported: 30, 60); resetting to 60\n", iegd_refresh);
		iegd_refresh = 60;
	}
	ret = display_hw_init(iegd_dev, iegd_width, iegd_height, iegd_port, iegd_pipe, (enum iegd_display_proto)iegd_proto,
						  iegd_refresh);
	if (ret) {
		ERR("iegd: Display initialization failed: %d\n", ret);
		ERR("iegd: Continuing without display - driver will still load\n");
		/* Non-fatal - driver can still function without display */
	}

	/*
	 * Program the surface-caching tables (PAT + MOCS) on both GTs. Both feed
	 * every GPU memory transaction, so they must be in place before engines
	 * run or GuC loads. Both banks are cleared by GDRST, so any future GT-reset
	 * recovery path must re-invoke pat_init() and mocs_init() before releasing
	 * engines back to workloads.
	 */
	for (enum xe_gt_type gt_type = XE_GT_TYPE_MAIN; gt_type <= XE_GT_TYPE_MEDIA; gt_type++) {
		force_wake_get(iegd_dev, gt_type);
		pat_init(iegd_dev, gt_type);
		mocs_init(iegd_dev, gt_type);
		force_wake_put(iegd_dev, gt_type);
	}

	/* Detect BIOS flat-CCS enablement so subsequent IEGD_ALLOC_COMPRESSED
	 * requests can be rejected when the metadata carveout is absent. */
	force_wake_get(iegd_dev, XE_GT_TYPE_MAIN);
	flat_ccs_probe(iegd_dev);
	force_wake_put(iegd_dev, XE_GT_TYPE_MAIN);

	/* Step 2: Init HW engines (HWSP + GGTT bind + ring enable) BEFORE GuC.
	 * Mirrors xe's gt_fw_domain_init() -> xe_hw_engines_init().
	 */
	ret = iegd_hw_engines_init(iegd_dev);
	if (ret) {
		ERR("iegd: HW engine init failed: %d\n", ret);
		return ret;
	}

	/* Step 3: GuC firmware fetch + WOPCM partition + DMA upload + boot */
	ret = iegd_guc_init(iegd_dev);
	if (ret) {
		ERR("iegd: GuC init failed: %d\n", ret);
		/* Non-fatal for now: log but do not abort driver load */
		INFO("iegd: Continuing without GuC -- CT/scheduling unavailable\n");
	} else {
		ret = iegd_guc_submit_init(&iegd_dev->guc);
		if (ret) {
			ERR("iegd: GuC submission init failed: %d\n", ret);
			INFO("iegd: Continuing without GuC\n");
			iegd_guc_fini(iegd_dev);
		}
	}

	/* Initialize wedged state and GT reset worker */
	oal_atomic_set(&iegd_dev->wedged.flag, 0);
	oal_atomic_set(&iegd_dev->wedged.reset_in_progress, 0);
	oal_atomic_set(&iegd_dev->wedged.recovering, 0);
	oal_atomic_set(&iegd_dev->gt_reset_count, 0);
	atomic64_set(&iegd_dev->mem_committed_bytes, 0);
	iegd_dev->wedged.mode = IEGD_WEDGE_MODE_DEFAULT;
	oal_init_waitqueue_head(&iegd_dev->wedged.submit_wq);
	iegd_gt_reset_worker_init(iegd_dev);
	iegd_wedge_recovery_worker_init(iegd_dev);

	/* Telemetry and PMU init are non-fatal; the driver runs without them. */
	ret = iegd_telemetry_init(iegd_dev);
	if (ret < 0) {
		INFO("iegd: Telemetry init failed (error %d) - continuing without frequency/throttle monitoring\n", ret);
	}

	ret = iegd_pmu_init(iegd_dev);
	if (ret < 0) {
		INFO("iegd: PMU init failed (error %d) - continuing without engine utilization\n", ret);
	}

	return 0;
}

/**
 * @brief De-Initialize the HAL device management subsystem.
 *
 * @return 0 on success, negative value on failure.
 */
s32 device_deinit(struct iegd_device *iegd_dev)
{
	DBG("HAL: Device management deinit\n");

	/* Tear down PMU then telemetry (reverse of init order; no dependencies) */
	iegd_pmu_fini(iegd_dev);
	iegd_telemetry_fini(iegd_dev);

	/*
	 * Signal any pending fences first.  iegd_hw_fence_irq_finish()
	 * (called from iegd_hw_engine_destroy) forcibly signals every fence
	 * that is still on the pending list, which fires job_fence_cb() and
	 * enqueues handle_job_completed() work items onto job_cleanup_wq.
	 * The subsequent oal_destroy_workqueue() inside iegd_guc_submit_fini()
	 * then drains those items before tearing down the submission state.
	 * If the order were reversed, job_fence_cb() would dereference a
	 * NULL job_cleanup_wq and crash.
	 */
	iegd_hw_engines_fini(iegd_dev);

	iegd_guc_submit_fini(&iegd_dev->guc);

	/* Release GuC firmware buffer */
	iegd_guc_fini(iegd_dev);

	/* Full GT reset to leave HW in clean state for next load */
	iegd_gt_reset(iegd_dev);

	/* Cleanup display hardware */
	display_hw_cleanup(iegd_dev);

	return 0;
}
