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

#ifndef _IEGD_PMU_H_
#define _IEGD_PMU_H_

#include <oal.h>

struct iegd_device;

/* Engine classes tracked for utilization. */
enum iegd_pmu_engine_class
{
	IEGD_PMU_ENGINE_RENDER = 0,
	IEGD_PMU_ENGINE_COPY,
	IEGD_PMU_ENGINE_MAX
};

/* Per-engine utilization over the interval between two reads. */
struct iegd_engine_util
{
	u64 active_ns;		 /* engine busy time in the interval (ns) */
	u64 total_ns;		 /* wall-clock length of the interval (ns) */
	u32 utilization_pct; /* active_ns / total_ns, clamped to 0-100 */
	u64 timestamp_ns;	 /* CLOCK_MONOTONIC end of the interval (ns) */
};

struct iegd_gpu_utilization
{
	u32 gpu_busy_pct; /* overall GPU busy = max(engine util) */
	struct iegd_engine_util engines[IEGD_PMU_ENGINE_MAX];
};

int iegd_pmu_init(struct iegd_device *dev);
void iegd_pmu_fini(struct iegd_device *dev);

int iegd_pmu_read_engine_util(struct iegd_device *dev, enum iegd_pmu_engine_class engine_class,
							  struct iegd_engine_util *util);

int iegd_pmu_get_utilization(struct iegd_device *dev, struct iegd_gpu_utilization *util);

/*
 * Submission hooks, called from the GuC submit / job-completion paths.
 * @engine_class is an enum iegd_engine_class value.
 */
void iegd_pmu_engine_submission_inc(struct iegd_device *dev, u32 engine_class);
void iegd_pmu_engine_submission_dec(struct iegd_device *dev, u32 engine_class);

#endif /* _IEGD_PMU_H_ */
