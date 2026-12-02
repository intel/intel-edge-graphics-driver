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

#ifndef _IEGD_TELEMETRY_H_
#define _IEGD_TELEMETRY_H_

#include <oal.h>

struct iegd_device;

/*
 * Telemetry snapshot - kernel-provided metrics with a reliable hardware
 * source on Xe2 iGPU.
 *
 * Power and temperature have no GPU-die source; userspace reads them from
 * RAPL (/sys/class/powercap) and x86_pkg_temp (/sys/class/thermal).
 */
struct iegd_telemetry_snapshot
{
	/* Platform info */
	char platform_name[32];
	u16 device_id;
	u8 num_gts;

	/* GT frequency: live actual (CAGF) + requested + static caps, all MHz */
	u32 freq_actual_mhz;
	u32 freq_requested_mhz; /* RPNSWREQ (SLPC-requested), cold read */
	u32 freq_max_mhz;		/* RP0 */
	u32 freq_min_mhz;		/* RPn */
	u32 freq_rpe_mhz;		/* RPe efficient point */
	u32 freq_rpa_mhz;		/* RPa pcode-approved achievable max */
	u32 freq_min_op_mhz;	/* current SLPC policy minimum */
	u32 freq_max_op_mhz;	/* current SLPC policy maximum */

	/* GT idle: RC6 deep-idle residency and current C-state */
	u64 rc6_residency_ms; /* accumulated RC6 residency since driver load */
	u32 gt_cstate;		  /* current GT C-state (0 = C0/active, 3 = C6) */

	/* GT geometry topology (fuse-derived, static) */
	u32 num_dss;	 /* enabled Dual-Sub-Slices (Xe-cores) */
	u32 eus_per_dss; /* EUs enabled per DSS */
	u32 total_eus;	 /* num_dss * eus_per_dss */

	/* Throttle reasons (GT0_PERF_LIMIT_REASONS - reliable on iGPU) */
	u32 throttle_reasons;

	/* Timestamp */
	u64 timestamp_ns; /* Timestamp in nanoseconds */
};

/* Telemetry API */
int iegd_telemetry_init(struct iegd_device *dev);
void iegd_telemetry_fini(struct iegd_device *dev);

/* Read individual metrics (reliable hardware sources only) */
int iegd_telemetry_read_frequency(struct iegd_device *dev, u32 *actual_mhz);
int iegd_telemetry_read_freq_caps(struct iegd_device *dev, u32 *max_mhz, u32 *min_mhz, u32 *rpe_mhz);
int iegd_telemetry_read_rc6(struct iegd_device *dev, u64 *residency_ms, u32 *cstate, u32 actual_freq_mhz);
int iegd_telemetry_read_topology(struct iegd_device *dev, u32 *num_dss, u32 *eus_per_dss, u32 *total_eus);
int iegd_telemetry_read_throttle_reasons(struct iegd_device *dev, u32 *reasons);

/* Get complete snapshot */
int iegd_telemetry_get_snapshot(struct iegd_device *dev, struct iegd_telemetry_snapshot *snapshot);

#endif /* _IEGD_TELEMETRY_H_ */
