// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 *
 * IEGD sysfs interface (IAL layer).
 *
 * Exposes GT frequency nodes under /sys/class/iegd/iegd/gt_freq/:
 *
 *   act_freq  (RO) - actual hardware frequency (from pcode, via MMIO)
 *   cur_freq  (RO) - current frequency SLPC is requesting from pcode
 *   rp0_freq  (RO) - maximum (boost) frequency fused in hardware
 *   rpn_freq  (RO) - minimum frequency fused in hardware
 *   rpe_freq  (RO) - efficient frequency recommended by hardware
 *   rpa_freq  (RO) - media-aware frequency hint from hardware
 *   min_freq  (RW) - minimum frequency allowed by SLPC policy
 *   max_freq  (RW) - maximum frequency allowed by SLPC policy
 *   power_profile (RW) - SLPC power profile ("base" or "power_saving")
 *   throttle_reasons (RO) - why pcode caps actual below requested frequency
 *
 * All values are in MHz. The read-only nodes mirror the Xe sysfs nodes
 * at tile0/gt0/freq0/ in the reference driver. The RW nodes send SLPC
 * H2G PARAMETER_SET actions via guc_pc.c.
 */

#include "oal.h"
#include "iegd.h"
#include "device_platform.h"
#include "guc_pc.h"
#include "iegd_sysfs.h"

/* -------------------------------------------------------------------------
 * gt_freq group: show/store callbacks
 * -------------------------------------------------------------------------
 */

static ssize_t act_freq_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)
{
	struct iegd_device *dev = dev_get_drvdata(d);

	return sysfs_emit(buf, "%u\n", iegd_guc_pc_get_act_freq(dev));
}

static ssize_t cur_freq_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)
{
	struct iegd_device *dev = dev_get_drvdata(d);

	return sysfs_emit(buf, "%u\n", iegd_guc_pc_get_cur_freq(dev));
}

/*
 * The four fused/pcode cap nodes (rp0, rpn, rpe, rpa) all read the same
 * iegd_gt_freq_caps snapshot and emit a single field. Generate their show
 * callbacks with a macro to avoid four near-identical function bodies.
 */
#define DEFINE_FREQ_CAP_SHOW(name, field)                                                                              \
	static ssize_t name##_freq_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)                 \
	{                                                                                                                  \
		struct iegd_gt_freq_caps caps;                                                                                 \
                                                                                                                       \
		iegd_guc_pc_get_freq_caps(dev_get_drvdata(d), &caps);                                                          \
		return sysfs_emit(buf, "%u\n", caps.field);                                                                    \
	}

DEFINE_FREQ_CAP_SHOW(rp0, rp0)
DEFINE_FREQ_CAP_SHOW(rpn, rpn)
DEFINE_FREQ_CAP_SHOW(rpe, rpe)
DEFINE_FREQ_CAP_SHOW(rpa, rpa)

/* Common show helper for SLPC policy freq nodes (min_freq, max_freq). */
typedef int (*freq_get_fn)(struct iegd_device *dev, u32 *freq_mhz);

static ssize_t policy_freq_show(struct device *d, char *buf, freq_get_fn get_fn)
{
	u32 freq = 0;
	int ret = get_fn(dev_get_drvdata(d), &freq);

	return ret ? ret : sysfs_emit(buf, "%u\n", freq);
}

/* Common store helper: parse MHz value from buf and call set_fn. */
typedef int (*freq_set_fn)(struct iegd_device *dev, u32 freq_mhz);

static ssize_t freq_store(struct device *d, const char *buf, size_t count, freq_set_fn set_fn)
{
	struct iegd_device *dev = dev_get_drvdata(d);
	u32 freq = 0;
	int ret = kstrtou32(buf, 0, &freq);

	if (ret) {
		return ret;
	}

	ret = set_fn(dev, freq);
	return ret ? ret : (ssize_t)count;
}

static ssize_t min_freq_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)
{
	return policy_freq_show(d, buf, iegd_guc_pc_get_min_freq);
}

static ssize_t min_freq_store(struct device *d, UNUSED struct device_attribute *attr, const char *buf, size_t count)
{
	return freq_store(d, buf, count, iegd_guc_pc_set_min_freq);
}

static ssize_t max_freq_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)
{
	return policy_freq_show(d, buf, iegd_guc_pc_get_max_freq);
}

static ssize_t max_freq_store(struct device *d, UNUSED struct device_attribute *attr, const char *buf, size_t count)
{
	return freq_store(d, buf, count, iegd_guc_pc_set_max_freq);
}

/*
 * power_profile (RW) selects the SLPC power profile: "base" or
 * "power_saving". Unlike the freq nodes this exchanges a string, so it
 * does not use the freq helpers above.
 */
static ssize_t power_profile_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)
{
	struct iegd_device *dev = dev_get_drvdata(d);

	return iegd_guc_pc_get_power_profile(dev, buf);
}

static ssize_t power_profile_store(struct device *d, UNUSED struct device_attribute *attr, const char *buf,
								   size_t count)
{
	struct iegd_device *dev = dev_get_drvdata(d);
	int ret = iegd_guc_pc_set_power_profile(dev, buf);

	return ret ? ret : (ssize_t)count;
}

/*
 * throttle_reasons (RO) reports why pcode is holding the actual GT frequency
 * below the SLPC-requested one: "none", or the hex mask plus space-separated
 * reason names (e.g. "0x20 pl1").
 */
static ssize_t throttle_reasons_show(struct device *d, UNUSED struct device_attribute *attr, char *buf)
{
	u32 r = 0;
	int n = 0;
	int ret = iegd_guc_pc_get_throttle_reasons(dev_get_drvdata(d), &r);

	if (ret) {
		return ret;
	}

	if (!r) {
		return sysfs_emit(buf, "none\n");
	}
	n += sysfs_emit_at(buf, n, "0x%02x", r);
	if (r & IEGD_THROTTLE_PL1) {
		n += sysfs_emit_at(buf, n, " pl1");
	}
	if (r & IEGD_THROTTLE_PL2) {
		n += sysfs_emit_at(buf, n, " pl2");
	}
	if (r & IEGD_THROTTLE_PL4) {
		n += sysfs_emit_at(buf, n, " pl4");
	}
	if (r & IEGD_THROTTLE_THERMAL) {
		n += sysfs_emit_at(buf, n, " thermal");
	}
	if (r & IEGD_THROTTLE_PROCHOT) {
		n += sysfs_emit_at(buf, n, " prochot");
	}
	if (r & IEGD_THROTTLE_RATL) {
		n += sysfs_emit_at(buf, n, " ratl");
	}
	if (r & IEGD_THROTTLE_VR_THERMAL) {
		n += sysfs_emit_at(buf, n, " vr_thermal");
	}
	if (r & IEGD_THROTTLE_VR_TDC) {
		n += sysfs_emit_at(buf, n, " vr_tdc");
	}
	if (r & IEGD_THROTTLE_INEFFICIENT) {
		n += sysfs_emit_at(buf, n, " inefficient");
	}
	return n + sysfs_emit_at(buf, n, "\n");
}

/* -------------------------------------------------------------------------
 * Attribute declarations and group
 * -------------------------------------------------------------------------
 */

static DEVICE_ATTR_RO(act_freq);
static DEVICE_ATTR_RO(cur_freq);
static DEVICE_ATTR_RO(rp0_freq);
static DEVICE_ATTR_RO(rpn_freq);
static DEVICE_ATTR_RO(rpe_freq);
static DEVICE_ATTR_RO(rpa_freq);
static DEVICE_ATTR_RW(min_freq);
static DEVICE_ATTR_RW(max_freq);
static DEVICE_ATTR_RW(power_profile);
static DEVICE_ATTR_RO(throttle_reasons);

static struct attribute *gt_freq_attrs[] = {
	&dev_attr_act_freq.attr,
	&dev_attr_cur_freq.attr,
	&dev_attr_rp0_freq.attr,
	&dev_attr_rpn_freq.attr,
	&dev_attr_rpe_freq.attr,
	&dev_attr_rpa_freq.attr,
	&dev_attr_min_freq.attr,
	&dev_attr_max_freq.attr,
	&dev_attr_power_profile.attr,
	&dev_attr_throttle_reasons.attr,
	NULL,
};

static const struct attribute_group gt_freq_group = {
	.name = "gt_freq",
	.attrs = gt_freq_attrs,
};

/* -------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------
 */

/**
 * iegd_sysfs_init() - Create all sysfs attribute groups for the device.
 * @dev: the iegd device
 *
 * Currently creates the gt_freq group containing act_freq, cur_freq,
 * rp0_freq, rpn_freq, rpe_freq, rpa_freq (RO) and min_freq,
 * max_freq, power_profile (RW).
 *
 * Returns 0 on success, negative errno on failure.
 */
int iegd_sysfs_init(struct iegd_device *dev)
{
	int ret = 0;

	if (!dev->render_enabled) {
		return 0;
	}

	ret = sysfs_create_group(&dev->device->kobj, &gt_freq_group);
	if (ret) {
		ERR("iegd: failed to create gt_freq sysfs group: %d\n", ret);
	}

	return ret;
}

/**
 * iegd_sysfs_fini() - Remove all sysfs attribute groups.
 * @dev: the iegd device
 */
void iegd_sysfs_fini(struct iegd_device *dev)
{
	if (dev->render_enabled) {
		sysfs_remove_group(&dev->device->kobj, &gt_freq_group);
	}
}
