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
#include <xe_gt_regs.h>
#include "regs/xe_display_regs.h"
#include "hal.h"
#include "guc_pc.h"

/* Frequency ratio step: MHz = DIV_ROUND_CLOSEST(ratio * 50, 3) (16.67 MHz/step). */
#define IEGD_FREQ_RATIO_NUM 50
#define IEGD_FREQ_RATIO_DEN 3

/*
 * iegd_ratio_to_mhz - Convert a raw hardware frequency ratio to MHz.
 *
 * Uses the same round-to-nearest conversion as decode_freq() in guc_pc.c so
 * every frequency the driver reports (actual, requested, caps) is consistent.
 */
static u32 iegd_ratio_to_mhz(u32 ratio) { return DIV_ROUND_CLOSEST(ratio * IEGD_FREQ_RATIO_NUM, IEGD_FREQ_RATIO_DEN); }

/*
 * iegd_platform_name - Human-readable name for the bound platform.
 *
 * The driver only binds Panther Lake and Wildcat Lake (see hal/pciids.h);
 * both are a single render GT plus a media GT, so num_gts is always 2.
 * Platform identity is established at PCI probe and read from dev->platform.
 */
static const char *iegd_platform_name(const struct iegd_device *dev)
{
	return dev->platform == IEGD_PLATFORM_WCL ? "Wildcat Lake" : "Panther Lake";
}

/*
 * telemetry_cache_statics - Read fuse-static caps and topology once.
 *
 * RP0/RPn/RPe/RPa frequency caps and the DSS/EU geometry fuses are fixed at
 * boot and never change.  They are read a single time under one force-wake and
 * cached on the device, so the per-snapshot path does not re-issue force-wake
 * MMIO on every GET_TELEMETRY call.  The RP0 ratio also seeds the CAGF
 * over-cap clamp used by iegd_telemetry_read_frequency().
 *
 * Reference values on PTL (0xb0b0): DSS_ENABLE=0x2d (4 DSS),
 * EU_ENABLE=0xff (8 EU/DSS) => 32 EUs.  Single-slice iGPU: the unsteered MCR
 * target is the only populated slice, so a direct read returns its fuse.
 */
static void telemetry_cache_statics(struct iegd_device *dev)
{
	unsigned long flags = 0;
	u32 cap = 0, rpe = 0, rpa = 0, dss_mask = 0, eu_mask = 0, rp0_ratio = 0;
	u32 num_dss = 0, eus_per_dss = 0;

	force_wake_get(dev, XE_GT_TYPE_MAIN);
	cap = mmio_read32(dev->mmio_base, MTL_RP_STATE_CAP);
	rpe = mmio_read32(dev->mmio_base, MTL_GT_RPE_FREQUENCY);
	rpa = mmio_read32(dev->mmio_base, MTL_GT_RPA_FREQUENCY);
	dss_mask = mmio_read32(dev->mmio_base, XELP_GT_GEOMETRY_DSS_ENABLE);
	eu_mask = mmio_read32(dev->mmio_base, XELP_EU_ENABLE) & XELP_EU_ENA_MASK;
	force_wake_put(dev, XE_GT_TYPE_MAIN);

	rp0_ratio = REG_FIELD_GET(MTL_RP0_CAP_MASK, cap);

	/*
	 * XELP_GT_GEOMETRY_DSS_ENABLE is a per-DSS enable bitmask spanning the
	 * whole register, so its popcount is the DSS count and no field mask
	 * applies.  XELP_EU_ENABLE carries the EU enable in XELP_EU_ENA_MASK only;
	 * that field is masked before its popcount.
	 */
	num_dss = hweight32(dss_mask);
	eus_per_dss = hweight32(eu_mask);

	/*
	 * Publish every cached field under freq_lock before setting
	 * tel_statics_valid, so a concurrent GET_TELEMETRY reader that observes
	 * the valid flag never sees a partially-populated cache.
	 */
	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	dev->tel_freq_max_mhz = iegd_ratio_to_mhz(rp0_ratio);
	dev->tel_freq_min_mhz = iegd_ratio_to_mhz(REG_FIELD_GET(MTL_RPN_CAP_MASK, cap));
	dev->tel_freq_rpe_mhz = iegd_ratio_to_mhz(REG_FIELD_GET(MTL_RPE_MASK, rpe));
	dev->tel_freq_rpa_mhz = iegd_ratio_to_mhz(REG_FIELD_GET(MTL_RPA_MASK, rpa));
	dev->tel_num_dss = num_dss;
	dev->tel_eus_per_dss = eus_per_dss;
	dev->tel_total_eus = num_dss * eus_per_dss;
	if (!dev->freq_rp0_ratio) {
		dev->freq_rp0_ratio = rp0_ratio;
	}
	/*
	 * A zero RP0 ratio is an invalid fuse read; the valid flag stays clear so
	 * the next reader re-caches.  Publish it last, marked so the lock-free
	 * readers below see one clean store.
	 */
	if (rp0_ratio) {
		oal_write_once(dev->tel_statics_valid, true);
	}
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);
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

	INFO("HAL: Telemetry platform: %s (0x%04x)\n", iegd_platform_name(dev), dev->pdev->device);

	/* Cache fuse-static caps and topology once; snapshot reads them cold. */
	telemetry_cache_statics(dev);

	return 0;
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
 * Reads the live frequency (CAGF) from MTL_MIRROR_TARGET_WP1; MHz = ratio*50/3.
 * The register is read WITHOUT force-wake: force-wake spins the GT up to its
 * last active frequency and would report a busy frequency while the GT is
 * idle.  CAGF reads 0 in RC6, reported as 0 MHz.
 *
 * The RP0 clamp ratio is cached at init (telemetry_cache_statics).  A CAGF
 * value above RP0 is a transient all-ones read during an RC6 transition and is
 * rejected in favour of the last valid sample.
 *
 */
int iegd_telemetry_read_frequency(struct iegd_device *dev, u32 *actual_mhz)
{
	unsigned long flags = 0;
	u32 act_ratio = 0, rp0_ratio = 0;

	if (!dev || !actual_mhz) {
		return -EINVAL;
	}

	act_ratio = REG_FIELD_GET(MTL_CAGF_MASK, mmio_read32(dev->mmio_base, MTL_MIRROR_TARGET_WP1));

	oal_spin_lock_irqsave(&dev->freq_lock, flags);
	rp0_ratio = dev->freq_rp0_ratio;
	/* Reject a transient over-cap (all-ones) read; keep the last valid one. */
	if (rp0_ratio && act_ratio > rp0_ratio) {
		act_ratio = dev->freq_last_act_ratio;
	} else {
		dev->freq_last_act_ratio = act_ratio;
	}
	oal_spin_unlock_irqrestore(&dev->freq_lock, flags);

	*actual_mhz = iegd_ratio_to_mhz(act_ratio);

	return 0;
}

/* RC6 residency counter tick period: 1.28 us => ms = ticks * 1280 / 1e6. */
#define IEGD_RC6_TICK_NS 1280

/**
 * iegd_telemetry_read_rc6 - Read accumulated GT RC6 (deep-idle) residency
 * @dev: IEGD device structure
 * @residency_ms: Output total RC6 residency since driver load, in ms
 * @cstate: Output current GT C-state (0 = C0/active, 3 = C6/idle)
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
int iegd_telemetry_read_rc6(struct iegd_device *dev, u64 *residency_ms, u32 *cstate)
{
	unsigned long flags = 0;
	u32 raw = 0, wp1 = 0;
	u64 ticks = 0;

	if (!dev || !residency_ms || !cstate) {
		return -EINVAL;
	}

	raw = mmio_read32(dev->mmio_base, GT_GFX_RC6);
	wp1 = mmio_read32(dev->mmio_base, MTL_MIRROR_TARGET_WP1);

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
	*cstate = (wp1 & MTL_CC_MASK) >> 9;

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
		telemetry_cache_statics(dev);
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
		telemetry_cache_statics(dev);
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

	if (!dev || !reasons) {
		return -EINVAL;
	}

	force_wake_get(dev, XE_GT_TYPE_MAIN);
	v = mmio_read32(dev->mmio_base, GT0_PERF_LIMIT_REASONS);
	force_wake_put(dev, XE_GT_TYPE_MAIN);

	*reasons = v & GT0_PERF_LIMIT_REASONS_MASK;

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

	/* Platform identity (established at PCI probe; single render + media GT) */
	strscpy(snapshot->platform_name, iegd_platform_name(dev), sizeof(snapshot->platform_name));
	snapshot->device_id = dev->pdev->device;
	snapshot->num_gts = 2;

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
	ret = iegd_telemetry_read_rc6(dev, &snapshot->rc6_residency_ms, &snapshot->gt_cstate);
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
