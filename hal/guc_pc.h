/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 *
 * GT frequency read/write interface (HAL layer) for the IEGD driver.
 *
 * All frequencies are in MHz. Read functions return values directly;
 * write functions send SLPC H2G parameter-set actions and return 0
 * on success or a negative errno.
 */

#ifndef _IEGD_GUC_PC_H_
#define _IEGD_GUC_PC_H_

struct iegd_device;

/* --- Hardware frequency capability snapshot ------------------------------ */

/**
 * struct iegd_gt_freq_caps - All hardware frequency limits in one snapshot.
 * @rp0: maximum (boost) frequency fused in hardware (MTL_RP_STATE_CAP)
 * @rpn: minimum frequency fused in hardware (MTL_RP_STATE_CAP)
 * @rpe: efficient frequency recommended by hardware (MTL_GT_RPE_FREQUENCY)
 * @rpa: actual achievable maximum approved by pcode (MTL_GT_RPA_FREQUENCY)
 *
 * All values are in MHz.  Populated by iegd_guc_pc_get_freq_caps().
 */
struct iegd_gt_freq_caps
{
	u32 rp0;
	u32 rpn;
	u32 rpe;
	u32 rpa;
};

/**
 * iegd_guc_pc_get_freq_caps() - Read all hardware frequency caps in one call.
 * @dev:  the iegd device
 * @caps: output struct to fill (3 MMIO reads total, not GT-gated)
 */
void iegd_guc_pc_get_freq_caps(struct iegd_device *dev, struct iegd_gt_freq_caps *caps);

/* --- Read-only frequency queries (MMIO) ---------------------------------- */

u32 iegd_guc_pc_get_act_freq(struct iegd_device *dev);
/* SLPC-requested frequency (RPNSWREQ): force-wake read for sysfs, */
/* cold read for the telemetry snapshot. */
u32 iegd_guc_pc_get_cur_freq(struct iegd_device *dev);
u32 iegd_guc_pc_get_cur_freq_cold(struct iegd_device *dev);

/* --- GT throttle (performance-limit) reasons ----------------------------- */

/* Why pcode is holding the actual GT frequency below the requested one. */
#define IEGD_THROTTLE_PROCHOT (1u << 0)
#define IEGD_THROTTLE_THERMAL (1u << 1)
#define IEGD_THROTTLE_RATL (1u << 2) /* running-average thermal limit */
#define IEGD_THROTTLE_VR_THERMAL (1u << 3)
#define IEGD_THROTTLE_VR_TDC (1u << 4)
#define IEGD_THROTTLE_PL1 (1u << 5) /* package power limit (TDP) */
#define IEGD_THROTTLE_PL2 (1u << 6)
#define IEGD_THROTTLE_PL4 (1u << 7)
#define IEGD_THROTTLE_INEFFICIENT (1u << 8) /* pcode efficiency cap (not thermal/power) */

/* Returns 0 on success and writes a bitmask of IEGD_THROTTLE_* reasons to
 * @reasons (0 = not throttled); returns a negative errno on read failure. */
int iegd_guc_pc_get_throttle_reasons(struct iegd_device *dev, u32 *reasons);

/* --- Policy frequency queries (SLPC shared data) ------------------------- */

int iegd_guc_pc_get_min_freq(struct iegd_device *dev, u32 *freq_mhz);
int iegd_guc_pc_get_max_freq(struct iegd_device *dev, u32 *freq_mhz);

/* --- Power profile (SLPC) ------------------------------------------------ */

#define IEGD_POWER_PROFILE_BASE 0
#define IEGD_POWER_PROFILE_POWER_SAVING 1

ssize_t iegd_guc_pc_get_power_profile(struct iegd_device *dev, char *buf);
int iegd_guc_pc_set_power_profile(struct iegd_device *dev, const char *buf);

/* --- Policy frequency updates (SLPC H2G) --------------------------------- */

int iegd_guc_pc_set_min_freq(struct iegd_device *dev, u32 freq_mhz);
int iegd_guc_pc_set_max_freq(struct iegd_device *dev, u32 freq_mhz);

/* --- Post-SLPC-start bounds adjustment ----------------------------------- */

int iegd_guc_pc_adjust_freq_bounds(struct iegd_device *dev);

#endif /* _IEGD_GUC_PC_H_ */
