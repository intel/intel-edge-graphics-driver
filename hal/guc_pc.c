// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 *
 * GT frequency management (HAL layer) for the IEGD driver.
 *
 * Mirrors the frequency I/O paths from xe_guc_pc.c in the Xe reference
 * driver, adapted for IEGD's non-DRM architecture.
 *
 * Frequency read paths:
 *   act_freq - MMIO CAGF field (Gen12/TGL: GEN12_RPSTAT1; MTL/Xe2: MTL_MIRROR_TARGET_WP1)
 *   cur_freq - MMIO RPNSWREQ (REQ_RATIO_MASK field)
 *   rp0/rpn  - MMIO fused caps (Gen12/TGL: GEN6_RP_STATE_CAP; MTL/Xe2: MTL_RP_STATE_CAP)
 *   rpe      - MMIO MTL_GT_RPE_FREQUENCY (MTL/Xe2); GEN10_FREQ_INFO_REC (Gen12/TGL)
 *
 * Frequency write paths (min/max policy):
 *   SLPC H2G PARAMETER_SET action, params 6 (min) and 7 (max)
 *
 * Ratio encoding: MHz = raw * 50 / 3 for the 16.67 MHz "hw unit" fields (CAGF,
 * RPNSWREQ, MTL caps). Gen12/TGL RP_STATE_CAP fields are in 50 MHz units and
 * are scaled by GT_FREQUENCY_SCALER before decode so the result is field * 50.
 */

#include "oal.h"
#include "hal.h"
#include "guc_ct.h"
#include "buffer.h"
#include "iegd.h"
#include "guc_pc.h"
#include "guc_pc_platform.h"
#include "regs/cmn_gt_regs.h"
#include "regs/cmn_display_regs.h"

/* -------------------------------------------------------------------------
 * Frequency encoding (matches Xe xe_guc_pc.c)
 * -------------------------------------------------------------------------
 */
#define GT_FREQUENCY_MULTIPLIER 50
#define GT_FREQUENCY_SCALER 3

u32 iegd_guc_pc_decode_freq(u32 raw) { return DIV_ROUND_CLOSEST(raw * GT_FREQUENCY_MULTIPLIER, GT_FREQUENCY_SCALER); }

/* -------------------------------------------------------------------------
 * SLPC H2G constants (from Xe abi/guc_actions_slpc_abi.h)
 * -------------------------------------------------------------------------
 */
#define IEGD_GUC_ACTION_SLPC_REQUEST 0x3003

/* event_id in bits [15:8], argc in bits [7:0] */
#define IEGD_SLPC_EVENT(id, count) (((id) << 8) | (count))
#define IEGD_SLPC_EVENT_QUERY_TASK_STATE 5
#define IEGD_SLPC_EVENT_PARAMETER_SET 6

#define SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ 6
#define SLPC_PARAM_GLOBAL_MAX_GT_UNSLICE_FREQ_MHZ 7
#define SLPC_PARAM_POWER_PROFILE 27
#define SLPC_PARAM_IGNORE_EFFICIENT_FREQUENCY 28

/*
 * Offset of task_state_data.freq in the SLPC shared data buffer:
 *   [0..63]   header            (slpc_shared_data_header + 52-byte pad)
 *   [64..127] platform_info_pad (64 bytes)
 *   [128]     task_state_data.status (u32)
 *   [132]     task_state_data.freq   (u32)  <-- read this
 */
#define SLPC_TASK_STATE_FREQ_OFFSET 132

/* Freq subfields of task_state_data.freq */
#define SLPC_MAX_UNSLICE_FREQ_MASK REG_GENMASK(7, 0)
#define SLPC_MIN_UNSLICE_FREQ_MASK REG_GENMASK(15, 8)

/* -------------------------------------------------------------------------
 * Public: MMIO frequency reads
 * -------------------------------------------------------------------------
 */

/**
 * iegd_guc_pc_get_act_freq() - Actual frequency reported by pcode.
 *
 * Reads the CAGF field. Returns 0 when GT is in RC6. The register and CAGF
 * field differ by platform: Gen12/TGL uses GEN12_RPSTAT1, MTL/Xe2 uses
 * MTL_MIRROR_TARGET_WP1.
 */
u32 iegd_guc_pc_get_act_freq(struct iegd_device *dev) { return dev->platform_desc->gt_pm_ops->get_act_freq(dev); }

/**
 * iegd_guc_pc_get_cur_freq() - SLPC-requested GT frequency (force-wake read).
 *
 * Reads RPNSWREQ (REQ_RATIO_MASK field) with force-wake held.  Force-wake
 * keeps the GT awake for the read, so the value reflects the operating-point
 * request of an active GT.  Used by the sysfs cur_freq node.
 *
 * Return: requested frequency in MHz.
 */
u32 iegd_guc_pc_get_cur_freq(struct iegd_device *dev)
{
	u32 val = 0;

	if (force_wake_get(dev, XE_GT_TYPE_MAIN)) {
		oal_warn("iegd: cur_freq forcewake failed\n");
		return 0;
	}
	val = mmio_read32(dev->mmio_base, RPNSWREQ);
	force_wake_put(dev, XE_GT_TYPE_MAIN);

	return iegd_guc_pc_decode_freq(REG_FIELD_GET(REQ_RATIO_MASK, val));
}

/**
 * iegd_guc_pc_get_cur_freq_cold() - SLPC-requested GT frequency (cold read).
 *
 * Reads the same RPNSWREQ (REQ_RATIO_MASK field) as iegd_guc_pc_get_cur_freq()
 * without force-wake.  Force-wake wakes the GT and raises the SLPC request, so
 * a cold read is required to observe the request at the GT's current power
 * state.  Used by the telemetry snapshot, where this field must be consistent
 * with the other cold samples (CAGF, RC6, C-state) taken for the same instant.
 *
 * Return: requested frequency in MHz.
 */
u32 iegd_guc_pc_get_cur_freq_cold(struct iegd_device *dev)
{
	u32 val = mmio_read32(dev->mmio_base, RPNSWREQ);

	return iegd_guc_pc_decode_freq(REG_FIELD_GET(REQ_RATIO_MASK, val));
}

/**
 * iegd_guc_pc_get_throttle_reasons() - Decode why pcode caps the GT frequency.
 *
 * Reads GT0_PERF_LIMIT_REASONS (status bits) under force-wake and maps the
 * hardware bits to the stable IEGD_THROTTLE_* flags. Returns 0 on success and
 * writes the mask to @reasons, or returns a negative errno on failure.
 */
int iegd_guc_pc_get_throttle_reasons(struct iegd_device *dev, u32 *reasons)
{
	u32 raw = 0;
	u32 out = 0;
	const struct iegd_gt_pm_ops *ops = dev->platform_desc->gt_pm_ops;
	u32 reason_mask = GT0_PERF_LIMIT_REASONS_MASK | ops->extra_throttle_mask();
	int ret = 0;

	if (!reasons) {
		return -EINVAL;
	}
	*reasons = 0;
	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		oal_warn("iegd: throttle_reasons forcewake failed\n");
		return ret;
	}
	raw = mmio_read32(dev->mmio_base, GT0_PERF_LIMIT_REASONS) & reason_mask;
	force_wake_put(dev, XE_GT_TYPE_MAIN);

	if (raw & PERF_LIMIT_PROCHOT_MASK) {
		out |= IEGD_THROTTLE_PROCHOT;
	}
	if (raw & PERF_LIMIT_THERMAL_MASK) {
		out |= IEGD_THROTTLE_THERMAL;
	}
	if (raw & PERF_LIMIT_RATL_MASK) {
		out |= IEGD_THROTTLE_RATL;
	}
	if (raw & PERF_LIMIT_VR_THERMAL_MASK) {
		out |= IEGD_THROTTLE_VR_THERMAL;
	}
	if (raw & PERF_LIMIT_VR_TDC_MASK) {
		out |= IEGD_THROTTLE_VR_TDC;
	}
	if (raw & PERF_LIMIT_PL1_MASK) {
		out |= IEGD_THROTTLE_PL1;
	}
	if (raw & PERF_LIMIT_PL2_MASK) {
		out |= IEGD_THROTTLE_PL2;
	}
	if (raw & PERF_LIMIT_PL4_MASK) {
		out |= IEGD_THROTTLE_PL4;
	}
	out |= ops->extra_throttle_reasons(raw);
	*reasons = out;
	return 0;
}

/*
 * struct iegd_gt_freq_caps is defined in guc_pc.h (public).
 *
 * iegd_guc_pc_get_freq_caps() - Read all hardware frequency caps.
 * RP0/RPn/RPa come from the fused cap register; RPe is the pcode-resolved
 * efficient frequency in GEN10_FREQ_INFO_REC (Gen12/TGL).
 */
void iegd_guc_pc_get_freq_caps(struct iegd_device *dev, struct iegd_gt_freq_caps *caps)
{
	dev->platform_desc->gt_pm_ops->get_freq_caps(dev, caps);
}

/* -------------------------------------------------------------------------
 * Static helpers: SLPC H2G actions
 * -------------------------------------------------------------------------
 */

static int slpc_set_param(struct iegd_device *dev, u8 id, u32 value)
{
	u32 action[] = {
		IEGD_GUC_ACTION_SLPC_REQUEST,
		IEGD_SLPC_EVENT(IEGD_SLPC_EVENT_PARAMETER_SET, 2),
		id,
		value,
	};
	int ret = iegd_ct_send_recv(dev, action, ARRAY_SIZE(action));

	/* iegd_ct_send_recv returns DATA0 (>= 0) on success; normalize to 0. */
	return ret < 0 ? ret : 0;
}

/*
 * slpc_query_task_state() - Ask GuC to refresh task_state_data in shared buffer.
 *
 * Mirrors xe's pc_action_query_task_state(): must be called before reading
 * min_freq / max_freq from the SLPC shared data, otherwise the fields are 0.
 */
static int slpc_query_task_state(struct iegd_device *dev)
{
	u32 action[] = {
		IEGD_GUC_ACTION_SLPC_REQUEST,
		IEGD_SLPC_EVENT(IEGD_SLPC_EVENT_QUERY_TASK_STATE, 2),
		dev->guc.slpc_ggtt_addr,
		0,
	};
	int ret = iegd_ct_send_recv(dev, action, ARRAY_SIZE(action));

	/* iegd_ct_send_recv returns DATA0 (>= 0) on success; normalize to 0. */
	return ret < 0 ? ret : 0;
}

/* -------------------------------------------------------------------------
 * Public: SLPC shared-data frequency reads
 * -------------------------------------------------------------------------
 */

/*
 * Common helper: query SLPC task state and read one freq field from shared data.
 */
static int slpc_get_policy_freq(struct iegd_device *dev, u32 mask, u32 *freq_mhz)
{
	const u8 *base = NULL;
	u32 val = 0;
	int ret = 0;

	if (!dev->guc.slpc_buf) {
		return -ENODEV;
	}

	ret = slpc_query_task_state(dev);
	if (ret) {
		return ret;
	}

	base = (const u8 *)BUFFER_VIRT_ADDR(dev->guc.slpc_buf);
	val = READ_ONCE(*(const u32 *)(base + SLPC_TASK_STATE_FREQ_OFFSET));
	*freq_mhz = iegd_guc_pc_decode_freq(REG_FIELD_GET(mask, val));
	return 0;
}

/**
 * iegd_guc_pc_get_min_freq() - Minimum frequency currently set in SLPC policy.
 * @dev: the iegd device
 * @freq_mhz: output, set to current SLPC minimum in MHz
 *
 * Returns 0 on success, -ENODEV if SLPC shared data is not allocated.
 */
int iegd_guc_pc_get_min_freq(struct iegd_device *dev, u32 *freq_mhz)
{
	return slpc_get_policy_freq(dev, SLPC_MIN_UNSLICE_FREQ_MASK, freq_mhz);
}

/**
 * iegd_guc_pc_get_max_freq() - Maximum frequency currently set in SLPC policy.
 * @dev: the iegd device
 * @freq_mhz: output, set to current SLPC maximum in MHz
 *
 * Returns 0 on success, -ENODEV if SLPC shared data is not allocated,
 * negative errno on CT error.
 */
int iegd_guc_pc_get_max_freq(struct iegd_device *dev, u32 *freq_mhz)
{
	return slpc_get_policy_freq(dev, SLPC_MAX_UNSLICE_FREQ_MASK, freq_mhz);
}

/* -------------------------------------------------------------------------
 * Public: SLPC H2G frequency writes
 * -------------------------------------------------------------------------
 */

/**
 * iegd_guc_pc_set_min_freq() - Set SLPC minimum frequency policy.
 * @dev: the iegd device
 * @freq_mhz: requested minimum in MHz; must be in [rpn, rp0]
 *
 * Also controls SLPC_PARAM_IGNORE_EFFICIENT_FREQUENCY: when min < RPe,
 * SLPC is told not to auto-elevate to the efficient frequency (mirrors Xe).
 *
 * Returns 0 on success, -EINVAL if out of range, negative errno on CT error.
 */
int iegd_guc_pc_set_min_freq(struct iegd_device *dev, u32 freq_mhz)
{
	struct iegd_gt_freq_caps caps;
	int ret = 0;

	iegd_guc_pc_get_freq_caps(dev, &caps);

	if (freq_mhz < caps.rpn || freq_mhz > caps.rp0) {
		return -EINVAL;
	}

	ret = slpc_set_param(dev, SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ, freq_mhz);
	if (ret) {
		return ret;
	}

	return slpc_set_param(dev, SLPC_PARAM_IGNORE_EFFICIENT_FREQUENCY, freq_mhz < caps.rpe ? 1 : 0);
}

/**
 * iegd_guc_pc_set_max_freq() - Set SLPC maximum frequency policy.
 * @dev: the iegd device
 * @freq_mhz: requested maximum in MHz; must be in [rpn, rp0]
 *
 * Returns 0 on success, -EINVAL if out of range, negative errno on CT error.
 */
int iegd_guc_pc_set_max_freq(struct iegd_device *dev, u32 freq_mhz)
{
	struct iegd_gt_freq_caps caps;

	iegd_guc_pc_get_freq_caps(dev, &caps);

	if (freq_mhz < caps.rpn || freq_mhz > caps.rp0) {
		return -EINVAL;
	}

	return slpc_set_param(dev, SLPC_PARAM_GLOBAL_MAX_GT_UNSLICE_FREQ_MHZ, freq_mhz);
}

/**
 * iegd_guc_pc_adjust_freq_bounds() - Clamp SLPC policy max/min down to fused RP0.
 *
 * GuC initializes SLPC's shared-data policy max to 0xFF (saturated 8-bit
 * field, decodes to 4250 MHz), which on most SKUs is above the fused RP0
 * and is not actually achievable.  Similarly on server parts the default
 * policy min can end up above RP0.  Mirror xe's pc_adjust_freq_bounds()
 * (drivers/gpu/drm/xe/xe_guc_pc.c) and clamp both bounds to the fused
 * RP0 so sysfs values reflect reality and SLPC stops asking pcode for
 * ratios it will never grant.
 *
 * Must be called after slpc_start() succeeds.
 */
int iegd_guc_pc_adjust_freq_bounds(struct iegd_device *dev)
{
	struct iegd_gt_freq_caps caps;
	u32 rp0 = 0;
	u32 cur_max = 0, cur_min = 0;
	int ret = 0;

	iegd_guc_pc_get_freq_caps(dev, &caps);
	rp0 = caps.rp0;

	ret = iegd_guc_pc_get_max_freq(dev, &cur_max);
	if (ret) {
		return ret;
	}

	if (cur_max > rp0) {
		INFO("SLPC: clamping policy max %u -> fused RP0 %u MHz\n", cur_max, rp0);
		ret = slpc_set_param(dev, SLPC_PARAM_GLOBAL_MAX_GT_UNSLICE_FREQ_MHZ, rp0);
		if (ret) {
			return ret;
		}
	}

	ret = iegd_guc_pc_get_min_freq(dev, &cur_min);
	if (ret) {
		return ret;
	}

	if (cur_min > rp0) {
		INFO("SLPC: clamping policy min %u -> fused RP0 %u MHz\n", cur_min, rp0);
		ret = slpc_set_param(dev, SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ, rp0);
		if (ret) {
			return ret;
		}
	}

	return 0;
}

/* -------------------------------------------------------------------------
 * Public: SLPC power profile
 * -------------------------------------------------------------------------
 */

/**
 * iegd_guc_pc_get_power_profile() - Emit the cached SLPC power profile.
 * @dev: the iegd device
 * @buf: output buffer, filled with the sysfs-style selectable list
 *
 * Mirrors xe_guc_pc_get_power_profile(): the currently active profile is
 * shown in brackets, e.g. "[base]    power_saving".
 */
ssize_t iegd_guc_pc_get_power_profile(struct iegd_device *dev, char *buf)
{
	u32 power_profile = READ_ONCE(dev->guc.power_profile);

	switch (power_profile) {
	case IEGD_POWER_PROFILE_BASE:
		return sysfs_emit(buf, "[%s]    %s\n", "base", "power_saving");
	case IEGD_POWER_PROFILE_POWER_SAVING:
		return sysfs_emit(buf, "%s    [%s]\n", "base", "power_saving");
	default:
		return sysfs_emit(buf, "invalid\n");
	}
}

/**
 * iegd_guc_pc_set_power_profile() - Set the SLPC power profile.
 * @dev: the iegd device
 * @buf: requested profile string ("base" or "power_saving")
 *
 * Sends SLPC_PARAM_POWER_PROFILE via H2G and caches the value on success.
 *
 * Returns 0 on success, -EINVAL for an unknown profile, negative errno on
 * CT error.
 */
int iegd_guc_pc_set_power_profile(struct iegd_device *dev, const char *buf)
{
	u32 val = 0;
	int ret = 0;

	if (sysfs_streq(buf, "base")) {
		val = IEGD_POWER_PROFILE_BASE;
	} else if (sysfs_streq(buf, "power_saving")) {
		val = IEGD_POWER_PROFILE_POWER_SAVING;
	} else {
		return -EINVAL;
	}

	ret = slpc_set_param(dev, SLPC_PARAM_POWER_PROFILE, val);
	if (ret) {
		return ret;
	}

	WRITE_ONCE(dev->guc.power_profile, val);
	return 0;
}
