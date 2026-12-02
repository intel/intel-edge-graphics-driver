/* SPDX-License-Identifier: MIT */

/*
 * Copyright © 2025 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 */

#include "telemetry.h"
#include <iegd.h>
#include <oal.h>
#include "regs/cmn_gt_regs.h"
#include "regs/cmn_display_regs.h"
#include "hal.h"
#include "device_platform.h"
#include "guc_pc.h"
#include "guc_pc_platform.h"

/**
 * telemetry_cache_statics - Read fuse-static caps and topology once.
 * @dev: IEGD device structure
 *
 * RP0/RPn/RPe/RPa frequency caps and the DSS/EU geometry fuses are fixed at
 * boot and never change.  They are read a single time under one force-wake and
 * cached on the device, so the per-snapshot path does not re-issue force-wake
 * MMIO on every GET_TELEMETRY call.  The RP0 cap also seeds the CAGF over-cap
 * clamp used by iegd_telemetry_read_frequency().
 *
 * Reference values on PTL (0xb0b0): DSS_ENABLE=0x2d (4 DSS),
 * EU_ENABLE=0xff (8 EU/DSS) => 32 EUs.  Single-slice iGPU: the unsteered MCR
 * target is the only populated slice, so a direct read returns its fuse.
 *
 * Return: 0 on success (including an invalid zero RP0 read, which leaves
 * tel_statics_valid clear so the next reader retries), or a negative error
 * code if GT forcewake could not be acquired.
 */
static int telemetry_cache_statics(struct iegd_device *dev)
{
	unsigned long flags = 0;
	struct iegd_gt_freq_caps caps = {0};
	u32 dss_mask = 0, eu_reg = 0;
	u32 num_dss = 0, eus_per_dss = 0;
	int ret = 0;

	/* RP0/RPn/RPe/RPa are read through the platform-aware caps helper so TGL
	 * (Gen12) uses GEN6_RP_STATE_CAP instead of the MTL registers (which read
	 * 0 on Gen12).  The topology fuses still need a force-wake read. */
	iegd_guc_pc_get_freq_caps(dev, &caps);

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		return ret;
	}
	dss_mask = mmio_read32(dev->mmio_base, XELP_GT_GEOMETRY_DSS_ENABLE);
	eu_reg = mmio_read32(dev->mmio_base, XELP_EU_ENABLE);
	force_wake_put(dev, XE_GT_TYPE_MAIN);

	/*
	 * XELP_GT_GEOMETRY_DSS_ENABLE is a per-DSS enable bitmask spanning the
	 * whole register, so its popcount is the DSS count and no field mask
	 * applies.  The EU fuse differs by platform: on Gen12/TGL the field is
	 * EU_DISABLE (inverted) and SIMD8 (one bit = 2 EUs); on Xe2+ it is
	 * EU_ENABLE and SIMD16 (one bit = 1 EU).
	 */
	num_dss = hweight32(dss_mask);
	eus_per_dss = dev->platform_desc->gt_pm_ops->eus_per_dss(eu_reg);

	/*
	 * Publish every cached field under freq_lock before setting
	 * tel_statics_valid, so a concurrent GET_TELEMETRY reader that observes
	 * the valid flag never sees a partially-populated cache.
	 */
	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	dev->tel_freq_max_mhz = caps.rp0;
	dev->tel_freq_min_mhz = caps.rpn;
	dev->tel_freq_rpe_mhz = caps.rpe;
	dev->tel_freq_rpa_mhz = caps.rpa;
	dev->tel_num_dss = num_dss;
	dev->tel_eus_per_dss = eus_per_dss;
	dev->tel_total_eus = num_dss * eus_per_dss;
	/*
	 * A zero RP0 is an invalid cap read; the valid flag stays clear so the
	 * next reader re-caches.  Publish it last so the lock-free readers below
	 * see one clean store.
	 */
	if (caps.rp0) {
		oal_write_once(dev->tel_statics_valid, true);
	}
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);
	return 0;
}

/**
 * iegd_telemetry_init - Initialize telemetry subsystem
 * @dev: IEGD device structure
 *
 * Returns: 0 on success, negative error code on failure
 *
 */
int iegd_telemetry_init(struct iegd_device *dev)
{
	if (!dev) {
		return -EINVAL;
	}

	INFO("HAL: Telemetry platform: %s (0x%04x)\n", dev->platform_desc->name, dev->pdev->device);

	/* Cache fuse-static caps and topology once; snapshot reads them cold. */
	return telemetry_cache_statics(dev);
}

/**
 * iegd_telemetry_fini - Clean up telemetry subsystem
 * @dev: IEGD device structure
 *
 */
void iegd_telemetry_fini(struct iegd_device *dev)
{
	(void)dev;
	/* Nothing to clean up currently */
}

/**
 * iegd_telemetry_read_frequency - Read actual GT frequency in MHz
 * @dev: IEGD device structure
 * @actual_mhz: Output actual (current) frequency in MHz
 *
 * Returns: 0 on success, negative error code on failure
 *
 * Reads the live frequency (CAGF) via iegd_guc_pc_get_act_freq(), which is
 * platform-aware (Gen12/TGL: GEN12_RPSTAT1; MTL/Xe2: MTL_MIRROR_TARGET_WP1).
 * The read is cold (no force-wake): force-wake spins the GT up to its last
 * active frequency and would report a busy frequency while the GT is idle.
 * CAGF reads 0 in RC6, reported as 0 MHz.
 *
 * The RP0 cap is cached at init (telemetry_cache_statics).  A reading above
 * RP0 is a transient all-ones read during an RC6 transition and is rejected in
 * favour of the last valid sample.
 *
 */
int iegd_telemetry_read_frequency(struct iegd_device *dev, u32 *actual_mhz)
{
	unsigned long flags = 0;
	u32 act_mhz = 0, max_mhz = 0;

	if (!dev || !actual_mhz) {
		return -EINVAL;
	}

	act_mhz = iegd_guc_pc_get_act_freq(dev);

	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	max_mhz = dev->tel_freq_max_mhz;
	/* Reject a transient over-cap (all-ones) read; keep the last valid one. */
	if (max_mhz && act_mhz > max_mhz) {
		act_mhz = dev->freq_last_act_mhz;
	} else {
		dev->freq_last_act_mhz = act_mhz;
	}
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);

	*actual_mhz = act_mhz;

	return 0;
}

/* RC6 residency counter tick period: 1.28 us => ms = ticks * 1280 / 1e6. */
#define IEGD_RC6_TICK_NS 1280

/**
 * iegd_telemetry_read_rc6 - Read accumulated GT RC6 (deep-idle) residency
 * @dev: IEGD device structure
 * @residency_ms: Output total RC6 residency since driver load, in ms
 * @cstate: Output current GT C-state (0 = C0/active, 3 = C6/idle)
 * @actual_freq_mhz: Filtered cold CAGF sample for platform C-state detection
 *
 * Returns: 0 on success, negative error code on failure
 *
 * GT_GFX_RC6 is a free-running 32-bit counter (1.28us/tick) that advances
 * while the GT is power-gated and freezes when it is busy; it wraps roughly
 * every 91 min.  Each call folds the raw delta into a monotonic 64-bit tick
 * total (wrap-safe via 32-bit subtraction), so userspace can difference two
 * snapshots to get a residency percentage over any interval.
 *
 * Read COLD (no force-wake): force-wake wakes the GT, which both stops RC6 from
 * accruing and drives the C-state to C0, defeating the measurement.  The
 * C-state comes from MTL_MIRROR_TARGET_WP1 (also read cold for CAGF).
 *
 */
int iegd_telemetry_read_rc6(struct iegd_device *dev, u64 *residency_ms, u32 *cstate, u32 actual_freq_mhz)
{
	unsigned long flags = 0;
	u32 raw = 0;
	u64 ticks = 0;

	if (!dev || !residency_ms || !cstate) {
		return -EINVAL;
	}

	raw = mmio_read32(dev->mmio_base, GT_GFX_RC6);

	oal_spin_lock_irqsave(&dev->rc6_lock, flags);
	if (!dev->rc6_seeded) {
		dev->rc6_prev_raw = raw;
		dev->rc6_seeded = true;
	}
	dev->rc6_ticks_total += raw - dev->rc6_prev_raw; /* u32 subtraction wraps mod 2^32 */
	dev->rc6_prev_raw = raw;
	ticks = dev->rc6_ticks_total;
	oal_spin_unlock_irqrestore(&dev->rc6_lock, flags);

	*residency_ms = ticks * IEGD_RC6_TICK_NS / 1000000ull;

	*cstate = dev->platform_desc->gt_pm_ops->read_cstate(dev, actual_freq_mhz);

	return 0;
}

/**
 * iegd_telemetry_read_freq_caps - Read static GT frequency caps in MHz
 * @dev: IEGD device structure
 * @max_mhz: Output RP0 (maximum) frequency
 * @min_mhz: Output RPn (minimum) frequency
 * @rpe_mhz: Output RPe (efficient operating point) frequency
 *
 * Returns: 0 on success, negative error code on failure
 *
 * Returns the fuse-derived caps cached at init (telemetry_cache_statics).
 * These are static, so no MMIO or force-wake is issued per call.
 *
 */
int iegd_telemetry_read_freq_caps(struct iegd_device *dev, u32 *max_mhz, u32 *min_mhz, u32 *rpe_mhz)
{
	unsigned long flags = 0;

	if (!dev || !max_mhz || !min_mhz || !rpe_mhz) {
		return -EINVAL;
	}

	if (!oal_read_once(dev->tel_statics_valid)) {
		int ret = telemetry_cache_statics(dev);

		if (ret) {
			return ret;
		}
	}

	/* Read under freq_lock, the lock the cache is published under. */
	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	*max_mhz = dev->tel_freq_max_mhz;
	*min_mhz = dev->tel_freq_min_mhz;
	*rpe_mhz = dev->tel_freq_rpe_mhz;
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);

	return 0;
}

/**
 * iegd_telemetry_read_topology - Read static GT geometry (DSS / EU counts)
 * @dev: IEGD device structure
 * @num_dss: Output enabled Dual-Sub-Slice (Xe-core) count
 * @eus_per_dss: Output EUs enabled per DSS
 * @total_eus: Output total enabled EUs (num_dss * eus_per_dss)
 *
 * Returns: 0 on success, negative error code on failure
 *
 * Returns the fuse-derived geometry cached at init (telemetry_cache_statics).
 * These are static, so no MMIO or force-wake is issued per call.
 *
 */
int iegd_telemetry_read_topology(struct iegd_device *dev, u32 *num_dss, u32 *eus_per_dss, u32 *total_eus)
{
	unsigned long flags = 0;

	if (!dev || !num_dss || !eus_per_dss || !total_eus) {
		return -EINVAL;
	}

	if (!oal_read_once(dev->tel_statics_valid)) {
		int ret = telemetry_cache_statics(dev);

		if (ret) {
			return ret;
		}
	}

	/* Read under freq_lock, the lock the cache is published under. */
	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	*num_dss = dev->tel_num_dss;
	*eus_per_dss = dev->tel_eus_per_dss;
	*total_eus = dev->tel_total_eus;
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);

	return 0;
}

/**
 * iegd_telemetry_read_throttle_reasons - Read GT throttle reason flags
 * @dev: IEGD device structure
 * @reasons: Output throttle reason bitmask (GT0_PERF_LIMIT_REASONS_MASK bits)
 *
 * Returns: 0 on success, negative error code on failure
 *
 * Reads GT0_PERF_LIMIT_REASONS (GT-BAR) under force-wake and masks the
 * architecturally-defined reason bits.  Reliable on Xe2 iGPU.
 *
 */
int iegd_telemetry_read_throttle_reasons(struct iegd_device *dev, u32 *reasons)
{
	u32 v = 0;
	u32 reason_mask = GT0_PERF_LIMIT_REASONS_MASK;
	int ret = 0;

	if (!dev || !reasons) {
		return -EINVAL;
	}

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		return ret;
	}
#if IEGD_ENABLE_TGL
	reason_mask |= dev->platform_desc->gt_pm_ops->extra_throttle_mask();
#endif
	v = mmio_read32(dev->mmio_base, GT0_PERF_LIMIT_REASONS);
	force_wake_put(dev, XE_GT_TYPE_MAIN);

	*reasons = v & reason_mask;

	return 0;
}

/**
 * iegd_telemetry_get_snapshot - Get complete telemetry snapshot
 * @dev: IEGD device structure
 * @snapshot: Output snapshot structure
 *
 * Returns: 0 on success, negative error code on failure
 *
 * Retrieves the kernel-provided telemetry metrics that have a reliable
 * hardware source on Xe2 iGPU: platform identity, GT frequency (actual +
 * requested + range), RC6 residency / C-state, topology, and throttle reasons.
 * Power (RAPL) and package temperature (x86_pkg_temp) are read by userspace
 * from sysfs.
 *
 * Dynamic state (CAGF, RPNSWREQ, RC6, C-state) is read COLD before the
 * force-wake throttle read below.  Force-wake wakes the GT out of RC6, which
 * makes the idle state read as C0/active and freezes RC6 accrual, so all
 * dynamic GT state is sampled while the GT is cold.  Static caps and topology
 * are served from the init-time cache and issue no force-wake here.
 *
 */
int iegd_telemetry_get_snapshot(struct iegd_device *dev, struct iegd_telemetry_snapshot *snapshot)
{
	unsigned long flags = 0;
	int ret = 0;

	if (!dev || !snapshot) {
		return -EINVAL;
	}

	memset(snapshot, 0, sizeof(*snapshot));

	/* Platform identity and GT count (from the platform's cache domains). */
	strscpy(snapshot->platform_name, dev->platform_desc->name, sizeof(snapshot->platform_name));
	snapshot->device_id = dev->pdev->device;
	snapshot->num_gts = dev->platform_desc->device_ops->cache_gt_count;

	/* Actual GT frequency (CAGF, cold read). */
	ret = iegd_telemetry_read_frequency(dev, &snapshot->freq_actual_mhz);
	if (ret < 0) {
		DBG("Failed to read frequency: %d\n", ret);
		snapshot->freq_actual_mhz = 0;
	}

	/*
	 * Requested (SLPC-commanded) frequency from RPNSWREQ, read COLD like CAGF.
	 * Force-wake wakes the GT and raises the SLPC request, so a cold read is
	 * required to observe the request at the GT's current power state.  The
	 * sysfs cur_freq node reads the same register under force-wake for the
	 * live awake request (iegd_guc_pc_get_cur_freq).
	 */
	snapshot->freq_requested_mhz = iegd_guc_pc_get_cur_freq_cold(dev);

	/* RC6 deep-idle residency + current GT C-state (cold reads). */
	ret = iegd_telemetry_read_rc6(dev, &snapshot->rc6_residency_ms, &snapshot->gt_cstate, snapshot->freq_actual_mhz);
	if (ret < 0) {
		DBG("Failed to read RC6 residency: %d\n", ret);
		snapshot->rc6_residency_ms = 0;
		snapshot->gt_cstate = 0;
	}

	/* Static GT frequency caps (RP0/RPn/RPe) from the init-time cache. */
	ret = iegd_telemetry_read_freq_caps(dev, &snapshot->freq_max_mhz, &snapshot->freq_min_mhz, &snapshot->freq_rpe_mhz);
	if (ret < 0) {
		DBG("Failed to read frequency caps: %d\n", ret);
		snapshot->freq_max_mhz = 0;
		snapshot->freq_min_mhz = 0;
		snapshot->freq_rpe_mhz = 0;
	}

	/* RPa (pcode-approved achievable max) from the init-time cache. */
	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	snapshot->freq_rpa_mhz = dev->tel_freq_rpa_mhz;
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);

	/* Current SLPC operating min/max policy (best-effort; SLPC H2G query). */
	if (iegd_guc_pc_get_min_freq(dev, &snapshot->freq_min_op_mhz) < 0) {
		snapshot->freq_min_op_mhz = 0;
	}
	if (iegd_guc_pc_get_max_freq(dev, &snapshot->freq_max_op_mhz) < 0) {
		snapshot->freq_max_op_mhz = 0;
	}

	/* GT geometry topology (static fuse-derived DSS / EU counts) from cache. */
	ret = iegd_telemetry_read_topology(dev, &snapshot->num_dss, &snapshot->eus_per_dss, &snapshot->total_eus);
	if (ret < 0) {
		DBG("Failed to read topology: %d\n", ret);
		snapshot->num_dss = 0;
		snapshot->eus_per_dss = 0;
		snapshot->total_eus = 0;
	}

	/*
	 * Sample time of the cold dynamic reads (CAGF/RPNSWREQ/RC6/C-state),
	 * stamped before the force-wake throttle read below.  Userspace pairs
	 * @timestamp_ns with the residency/frequency state for delta math (RC6 %),
	 * so it marks the instant that state was sampled.
	 */
	snapshot->timestamp_ns = ktime_get_ns();

	/* Throttle reasons (GT0_PERF_LIMIT_REASONS, reliable on iGPU). */
	ret = iegd_telemetry_read_throttle_reasons(dev, &snapshot->throttle_reasons);
	if (ret < 0) {
		DBG("Failed to read throttle reasons: %d\n", ret);
		snapshot->throttle_reasons = 0;
	}

	return 0;
}
