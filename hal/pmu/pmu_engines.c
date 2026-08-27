/* SPDX-License-Identifier: MIT */

/*
 * Copyright © 2025 Intel Corporation
 *
 * Per-engine GPU utilization via submit/complete nanosecond accounting.
 *
 * The engine RING_TIMESTAMP register is a free-running counter that ticks
 * whenever the engine is powered, not only while executing, so it reads
 * ~100% busy even at idle.  Utilization is measured by timing each GuC job:
 * @active_start is stamped when an engine goes from idle to busy (first
 * in-flight job) and the elapsed nanoseconds are accumulated when it returns
 * to idle (last job completes).  This is nanosecond-accurate for batches that
 * finish in microseconds.
 *
 */

#include "pmu.h"
#include <iegd.h>
#include <oal.h>

/*
 * Per hardware-engine-class busyness state.
 *
 * @active_ns:    accumulated GPU execution time (ns), summed on each
 *                idle transition by the completion hook.
 * @active_start: ktime captured when @inflight went 0 -> 1.
 * @inflight:     number of in-flight jobs on this engine class.
 * @prev_active_ns / @prev_wall_ns / @primed: read-side snapshot used to
 *                turn the monotonic @active_ns counter into an interval
 *                utilization percentage.
 *
 * The submit hook (process context, exec-queue submit_lock held), the
 * completion hook (irq_work context) and the read side all mutate this state,
 * so every field is protected by @lock.  @inflight and its @active_start
 * timestamp must update as one atomic step, so a single spinlock covers all
 * three paths.  @lock is taken with irqsave because the completion hook runs
 * in interrupt context.
 */
struct engine_state
{
	u64 active_ns;
	ktime_t active_start;
	u32 inflight;

	u64 prev_active_ns;
	u64 prev_wall_ns;
	bool primed;
	oal_spinlock_t lock;
};

/* Indexed by enum iegd_engine_class (RENDER, BLITTER). One GPU per system. */
static struct engine_state engine_states[IEGD_ENGINE_CLASS_MAX];

/*
 * pmu_to_hw_class - Map a PMU engine class to a hardware engine class.
 *
 * Returns the hardware engine class backing a PMU engine class, or -1 when
 * there is no corresponding hardware engine.
 */
static int pmu_to_hw_class(enum iegd_pmu_engine_class pmu_class)
{
	switch (pmu_class) {
	case IEGD_PMU_ENGINE_RENDER:
		return IEGD_ENGINE_CLASS_RENDER;
	case IEGD_PMU_ENGINE_COPY:
		return IEGD_ENGINE_CLASS_BLITTER;
	default:
		return -1;
	}
}

/*
 * iegd_pmu_init - Initialize the PMU subsystem (per-engine busyness state).
 *
 */
int iegd_pmu_init(struct iegd_device *dev)
{
	int i = 0;

	if (!dev) {
		return -EINVAL;
	}

	for (i = 0; i < IEGD_ENGINE_CLASS_MAX; i++) {
		memset(&engine_states[i], 0, sizeof(engine_states[i]));
		oal_spin_lock_init(&engine_states[i].lock);
	}

	return 0;
}

/*
 * iegd_pmu_fini - Tear down the PMU subsystem.  State is static; nothing
 * to free.
 *
 */
void iegd_pmu_fini(struct iegd_device *dev) { (void)dev; }

/*
 * iegd_pmu_engine_submission_inc - Engine became busy (job submitted).
 * @dev:          IEGD device
 * @engine_class: enum iegd_engine_class of the submitting queue
 *
 * Called from the GuC submission path (process context).  On the 0 -> 1
 * in-flight transition, stamps the moment the engine started executing.
 */
void iegd_pmu_engine_submission_inc(struct iegd_device *dev, u32 engine_class)
{
	struct engine_state *st = NULL;
	unsigned long flags = 0;

	if (!dev || engine_class >= IEGD_ENGINE_CLASS_MAX) {
		return;
	}

	st = &engine_states[engine_class];

	/* Stamp @active_start on the 0 -> 1 transition, under @lock with @inflight. */
	oal_spin_lock_irqsave(&st->lock, flags);
	if (st->inflight == 0) {
		st->active_start = ktime_get();
	}
	st->inflight++;
	oal_spin_unlock_irqrestore(&st->lock, flags);
}

/*
 * iegd_pmu_engine_submission_dec - Engine job completed.
 * @dev:          IEGD device
 * @engine_class: enum iegd_engine_class of the completing job's queue
 *
 * Called from the job completion callback (irq_work context).  On the
 * 1 -> 0 in-flight transition, accumulates the elapsed busy nanoseconds.
 */
void iegd_pmu_engine_submission_dec(struct iegd_device *dev, u32 engine_class)
{
	struct engine_state *st = NULL;
	ktime_t start = 0;
	s64 dur_ns = 0;
	unsigned long flags = 0;

	if (!dev || engine_class >= IEGD_ENGINE_CLASS_MAX) {
		return;
	}

	st = &engine_states[engine_class];

	oal_spin_lock_irqsave(&st->lock, flags);
	/*
	 * Guard against an unbalanced dec (a completion whose matching inc never
	 * ran): only accumulate on a real 1 -> 0 transition, and never let the
	 * count wrap below zero.
	 */
	if (st->inflight > 0) {
		st->inflight--;
		if (st->inflight == 0) {
			start = st->active_start;
			dur_ns = ktime_to_ns(ktime_sub(ktime_get(), start));
			if (dur_ns > 0) {
				st->active_ns += (u64)dur_ns;
			}
		}
	}
	oal_spin_unlock_irqrestore(&st->lock, flags);
}

/*
 * engine_active_ns_now - Current accumulated busy ns including any in-flight
 * job's partial duration since it started.
 *
 * Caller must hold st->lock, so the (inflight, active_start, active_ns) triple
 * is read as a consistent set.
 */
static u64 engine_active_ns_now(struct engine_state *st)
{
	u64 ns = st->active_ns;

	if (st->inflight > 0) {
		s64 partial = ktime_to_ns(ktime_sub(ktime_get(), st->active_start));

		/* A non-positive partial means clock skew; skip it to keep @active_ns monotonic. */
		if (st->active_start != 0 && partial > 0) {
			ns += (u64)partial;
		}
	}
	return ns;
}

/*
 * iegd_pmu_read_engine_util - Compute per-engine utilization percentage.
 *
 * Utilization is the busy-time delta over the wall-clock delta since the
 * previous read of this engine.  The first read primes the snapshot and
 * reports 0% (no interval yet).
 *
 */
int iegd_pmu_read_engine_util(struct iegd_device *dev, enum iegd_pmu_engine_class engine_class,
							  struct iegd_engine_util *util)
{
	struct engine_state *st = NULL;
	u64 cur_active_ns = 0, now_wall_ns = 0, d_active = 0, d_wall = 0;
	unsigned long flags = 0;
	int hw_class = 0;

	if (!dev || !util || engine_class >= IEGD_PMU_ENGINE_MAX) {
		return -EINVAL;
	}

	memset(util, 0, sizeof(*util));

	hw_class = pmu_to_hw_class(engine_class);
	if (hw_class < 0) {
		/* No hardware engine of this class on the driver: always idle. */
		util->timestamp_ns = ktime_get_ns();
		return 0;
	}

	st = &engine_states[hw_class];

	now_wall_ns = ktime_get_ns();

	oal_spin_lock_irqsave(&st->lock, flags);

	/* Read busy-ns under the lock so it is consistent with inflight/start. */
	cur_active_ns = engine_active_ns_now(st);

	if (!st->primed) {
		st->prev_active_ns = cur_active_ns;
		st->prev_wall_ns = now_wall_ns;
		st->primed = true;
		oal_spin_unlock_irqrestore(&st->lock, flags);

		util->timestamp_ns = now_wall_ns;
		return 0; /* first sample: no interval yet */
	}

	d_active = cur_active_ns - st->prev_active_ns;
	d_wall = now_wall_ns - st->prev_wall_ns;

	st->prev_active_ns = cur_active_ns;
	st->prev_wall_ns = now_wall_ns;

	oal_spin_unlock_irqrestore(&st->lock, flags);

	/* Clamp busy time to the interval (guards in-flight partial overrun). */
	if (d_active > d_wall) {
		d_active = d_wall;
	}

	util->active_ns = d_active;
	util->total_ns = d_wall;
	util->timestamp_ns = now_wall_ns;

	if (d_wall > 0) {
		util->utilization_pct = (u32)((d_active * 100) / d_wall);
		if (util->utilization_pct > 100) {
			util->utilization_pct = 100;
		}
	}

	return 0;
}

/*
 * iegd_pmu_get_utilization - Per-engine utilization plus overall GPU busy.
 *
 * Overall GPU busy = max(engine util).  RC6/idle is not reported through this
 * PMU utilization API; RC6 residency is exposed separately by the telemetry
 * snapshot (GT_GFX_RC6, see hal/telemetry.c).
 *
 */
int iegd_pmu_get_utilization(struct iegd_device *dev, struct iegd_gpu_utilization *util)
{
	u32 max_util = 0;
	int i = 0;

	if (!dev || !util) {
		return -EINVAL;
	}

	memset(util, 0, sizeof(*util));

	for (i = 0; i < IEGD_PMU_ENGINE_MAX; i++) {
		if (iegd_pmu_read_engine_util(dev, i, &util->engines[i]) < 0) {
			memset(&util->engines[i], 0, sizeof(util->engines[i]));
		} else if (util->engines[i].utilization_pct > max_util) {
			max_util = util->engines[i].utilization_pct;
		}
	}

	util->gpu_busy_pct = max_util;
	return 0;
}
