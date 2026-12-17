/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "vam.h"
#include "regs/cmn_lrc_layout.h"
#include "exec_queue.h"
#include "exec_internal.h"
#include "hw_fence.h"
#include "instructions/xe_mi_commands.h"
#include "buffer.h"
#include "render_buffer.h"
#include "iegd.h"
#include "iegd_render.h"
#include "guc_ct.h"
#include "hangcheck.h"
#include "pmu/pmu.h"

#define GUC_ID_MAX 65535
#define GUC_ID_NUMBER_MLRC 4096
#define GUC_ID_NUMBER_SLRC (GUC_ID_MAX - GUC_ID_NUMBER_MLRC)
#define GUC_ID_START_MLRC GUC_ID_NUMBER_SLRC

#define GUC_RENDER_CLASS 0
#define GUC_BLITTER_CLASS 3

/* GuC KLV encoding: upper 16 bits = key, lower 16 bits = length in DW */
#define GUC_KLV_0_KEY (0xffffu << 16)
#define GUC_KLV_0_LEN (0xffffu << 0)

/* Context policy KLV IDs (from GuC ABI guc_klvs_abi.h) */
#define GUC_CONTEXT_POLICIES_KLV_ID_EXECUTION_QUANTUM 0x2001u
#define GUC_CONTEXT_POLICIES_KLV_ID_PREEMPTION_TIMEOUT 0x2002u
#define GUC_CONTEXT_POLICIES_KLV_ID_SCHEDULING_PRIORITY 0x2003u
#define GUC_CONTEXT_POLICIES_KLV_NUM_IDS 3u

#define GUC_CONTEXT_DISABLE 0
#define GUC_CONTEXT_ENABLE 1

#define CONTEXT_REGISTRATION_FLAG_KMD BIT(0)
#define CACHELINE_BYTES 64

#define MAX_INFLIGHT_JOBS 80

/* Ensure the ring can physically hold MAX_INFLIGHT_JOBS worst-case jobs. */
static_assert(SZ_16K / MAX_JOB_SIZE_BYTES >= MAX_INFLIGHT_JOBS, "MAX_INFLIGHT_JOBS exceeds ring capacity");

/**
 * try_claim_inflight - Atomically increment inflight_jobs if below MAX_INFLIGHT_JOBS.
 * @cnt: atomic counter tracking in-flight jobs on an exec queue
 *
 * Uses a cmpxchg loop to guarantee that the check-and-increment is a single
 * atomic operation.  Returns true if a slot was successfully claimed, false
 * if the counter was already at (or above) MAX_INFLIGHT_JOBS.
 */
static inline bool try_claim_inflight(oal_atomic_t *cnt)
{
	int old = oal_atomic_read(cnt);

	do {
		if (old >= MAX_INFLIGHT_JOBS) {
			return false;
		}
	} while (!oal_atomic_try_cmpxchg(cnt, &old, old + 1));
	return true;
}

static bool inflight_slot_or_queue_stopped(struct iegd_exec_queue *q, bool *claimed)
{
	if (exec_queue_killed_or_banned_or_wedged(q)) {
		return true;
	}
	*claimed = try_claim_inflight(&q->inflight_jobs);
	return *claimed;
}

#define WQ_STATUS_ACTIVE 1
#define WQ_STATUS_SUSPENDED 2
#define WQ_STATUS_CMD_ERROR 3
#define WQ_STATUS_ENGINE_ID_NOT_USED 4
#define WQ_STATUS_SUSPENDED_FROM_RESET 5
#define WQ_TYPE_NOOP 0x4
#define WQ_TYPE_MULTI_LRC 0x5
#define WQ_TYPE_MASK GENMASK(7, 0)
#define WQ_LEN_MASK GENMASK(26, 16)

#define WQ_GUC_ID_MASK GENMASK(15, 0)
#define WQ_RING_TAIL_MASK GENMASK(28, 18)

#define PARALLEL_SCRATCH_SIZE 2048
#define WQ_SIZE (PARALLEL_SCRATCH_SIZE / 2)
#define WQ_OFFSET (PARALLEL_SCRATCH_SIZE - WQ_SIZE)

#define MAX_MLRC_REG_SIZE (13 + IEGD_HW_ENGINE_MAX_INSTANCE * 2)

#define iegd_map_rd(map__, offset__, type__)                                                                           \
	({                                                                                                                 \
		type__ val_;                                                                                                   \
		val_ = oal_read_once(*(type__ *)((u8 *)(map__) + (offset__)));                                                 \
		val_;                                                                                                          \
	})

#define iegd_map_wr(map__, offset__, type__, val__)                                                                    \
	do {                                                                                                               \
		oal_write_once(*(type__ *)((u8 *)(map__) + (offset__)), (val__));                                              \
	} while (0)

#define iegd_map_wr_field(map__, struct_offset__, struct_type__, field__, val__)                                       \
	do {                                                                                                               \
		struct_type__ *s_;                                                                                             \
		iegd_map_wr(map__, (struct_offset__) + oal_offsetof(struct_type__, field__), typeof(s_->field__), (val__));    \
	} while (0)

#define iegd_map_rd_field(map__, struct_offset__, struct_type__, field__)                                              \
	({                                                                                                                 \
		struct_type__ *s_;                                                                                             \
		iegd_map_rd(map__, (struct_offset__) + oal_offsetof(struct_type__, field__), typeof(s_->field__));             \
	})

#define parallel_read(map_, field_) iegd_map_rd_field(map_, 0, struct iegd_guc_submit_parallel_scratch, field_)
#define parallel_write(map_, field_, val_)                                                                             \
	iegd_map_wr_field(map_, 0, struct iegd_guc_submit_parallel_scratch, field_, val_)

#define CIRCBUF_CNT(head, tail, size) (((head) - (tail)) & ((size) - 1))
#define CIRCBUF_SPACE(head, tail, size) CIRCBUF_CNT((tail), ((head) + 1), (size))
#define AVAILABLE_SPACE CIRCBUF_SPACE(q->gctx->wqi_tail, q->gctx->wqi_head, WQ_SIZE)

#define MAX_WAIT_ATTEMPTS 100000

/**
 * struct iegd_guc_ctxt_registration_info - GuC context registration payload
 * @flags: Registration flags
 * @context_idx: GuC context index
 * @engine_class: GuC engine class
 * @engine_submit_mask: Engine submission mask
 * @wq_desc_lo: Low 32 bits of the workqueue descriptor address
 * @wq_desc_hi: High 32 bits of the workqueue descriptor address
 * @wq_base_lo: Low 32 bits of the workqueue base address
 * @wq_base_hi: High 32 bits of the workqueue base address
 * @wq_size: Workqueue size
 * @hwlrca_lo: Low 32 bits of the HWLRCA address
 * @hwlrca_hi: High 32 bits of the HWLRCA address
 */
struct iegd_guc_ctxt_registration_info
{
	u32 flags;
	u32 context_idx;
	u32 engine_class;
	u32 engine_submit_mask;
	u32 wq_desc_lo;
	u32 wq_desc_hi;
	u32 wq_base_lo;
	u32 wq_base_hi;
	u32 wq_size;
	u32 hwlrca_lo;
	u32 hwlrca_hi;
};

/**
 * struct iegd_guc_wq_desc - GuC scheduler workqueue descriptor
 * @head: Workqueue head index
 * @tail: Workqueue tail index
 * @error_offset: Offset of the error field
 * @wq_status: Workqueue status value
 * @reserved: Reserved descriptor words
 */
struct iegd_guc_wq_desc
{
	u32 head;
	u32 tail;
	u32 error_offset;
	u32 wq_status;
	u32 reserved[28];
} __packed;

/**
 * struct iegd_guc_sync_semaphore - Cacheline-aligned GuC sync semaphore
 * @semaphore: Semaphore word visible to GuC and host
 * @unused: Padding to keep each semaphore cacheline-aligned
 */
struct iegd_guc_sync_semaphore
{
	u32 semaphore;
	u8 unused[CACHELINE_BYTES - sizeof(u32)];
};

/**
 * struct iegd_guc_submit_parallel_scratch - Parallel submit scratch buffer
 * @wq_desc: GuC workqueue descriptor
 * @go: Go semaphore
 * @join: Join semaphores for engine instances
 * @unused: Reserved padding between semaphores and workqueue data
 * @wq: Workqueue payload area
 */
struct iegd_guc_submit_parallel_scratch
{
	/** @wq_desc: Guc scheduler workqueue descriptor */
	struct iegd_guc_wq_desc wq_desc;

	/** @go: Go Semaphore */
	struct iegd_guc_sync_semaphore go;
	/** @join: Joined semaphore for the relevant hw engine instances */
	struct iegd_guc_sync_semaphore join[IEGD_HW_ENGINE_MAX_INSTANCE];

	/** @unused: Unused/Reserved memory space */
	u8 unused[WQ_OFFSET - sizeof(struct iegd_guc_wq_desc) -
			  (sizeof(struct iegd_guc_sync_semaphore) * (IEGD_HW_ENGINE_MAX_INSTANCE + 1))];

	/** @wq: Workqueue info */
	u32 wq[WQ_SIZE / sizeof(u32)];
};

/*
 * Blocking CT send — waits for GuC G2H response.  Used for
 * CONTEXT_REGISTRATION and SCHED_CONTEXT_MODE_SET ENABLE where the driver
 * must confirm success before proceeding.
 */
static void iegd_guc_ct_send(struct iegd_device *dev, const u32 *action, u32 len)
{
	int ret = 0;

	ret = iegd_ct_send_recv(dev, action, len);
	if (ret < 0) {
		ERR("GuC submit: CT send failed action=0x%04x ret=%d\n", action[0], ret);
	}
}

/*
 * Fire-and-forget CT send.  Uses FAST_REQUEST so GuC processes the message
 * without sending a G2H response; returns immediately after ringing the
 * doorbell.  Use for CONTEXT_POLICIES and SCHED_CONTEXT KICK.
 */
static void iegd_guc_ct_send_fast(struct iegd_device *dev, const u32 *action, u32 len)
{
	int ret = 0;

	ret = iegd_ct_send_fast(dev, action, len);
	if (ret < 0) {
		ERR("GuC submit: CT fast send failed action=0x%04x ret=%d\n", action[0], ret);
	}
}

/**
 * iegd_engine_class_to_guc_class - Convert IEGD engine class to GuC engine class
 * @engine_class: IEGD engine class
 * Returns: Corresponding GuC engine class
 */
static u16 iegd_engine_class_to_guc_class(u32 engine_class)
{
	switch (engine_class) {
	case IEGD_ENGINE_CLASS_BLITTER:
		return GUC_BLITTER_CLASS;
	case IEGD_ENGINE_CLASS_RENDER:
	default:
		return GUC_RENDER_CLASS;
	}
}

/**
 * __release_guc_id - Release a range of GuC context IDs (unlocked)
 * @q: Exec queue whose GuC context IDs are to be released
 * @id: Number of context IDs to release
 *
 * Caller must hold guc->submission_state.guc_id_lock.
 */
static void __release_guc_id(struct iegd_exec_queue *q, u32 id)
{
	struct iegd_guc *guc = q->guc;
	int i = 0;

	for (i = 0; i < id; i++) {
		oal_idr_remove(&guc->submission_state.exec_queue_lookup, q->gctx->ctx_id + i);
	}

	if (iegd_exec_queue_is_parallel(q)) {
		oal_bitmap_release_region(guc->submission_state.ctx_ids_bitmap, q->gctx->ctx_id - GUC_ID_START_MLRC,
								  order_base_2(q->num_batchbuffers));
	} else {
		/*
		 * Do NOT recycle SLRC context IDs.  GuC 70.54.0+ retains
		 * per-ctx_id scheduler state (e.g. accumulated execution
		 * time) across DEREGISTER/REGISTER cycles.  Reusing a ctx_id
		 * that previously belonged to a long-running context causes
		 * GuC's fair-scheduler to give it an unfair head-start,
		 * permanently starving a co-scheduled equal-priority context
		 * of timeslices.  With 61k SLRC IDs available, exhaustion
		 * is not a practical concern within a single module lifetime.
		 */
	}
}

/**
 * release_guc_id - Release a range of GuC context IDs for an exec queue
 * @q: Exec queue whose GuC context IDs are to be released
 * @id: Number of context IDs to release
 *
 * Takes guc_id_lock internally.
 */
static void release_guc_id(struct iegd_exec_queue *q, u32 id)
{
	struct iegd_guc *guc = q->guc;

	oal_mutex_lock(&guc->submission_state.guc_id_lock);
	__release_guc_id(q, id);
	oal_mutex_unlock(&guc->submission_state.guc_id_lock);
}

/**
 * alloc_guc_id - Allocate a range of GuC context IDs for an exec queue
 * @q: Exec queue for which GuC context IDs are to be allocated
 * Returns: 0 on success, negative error code on failure
 *
 * Takes guc_id_lock internally.
 */
static int alloc_guc_id(struct iegd_exec_queue *q)
{
	struct iegd_guc *guc = q->guc;
	void *bitmap = NULL;
	int i = 0;
	int ret = 0;

	oal_mutex_lock(&guc->submission_state.guc_id_lock);

	if (iegd_exec_queue_is_parallel(q)) {
		bitmap = guc->submission_state.ctx_ids_bitmap;

		ret = oal_bitmap_find_free_region(bitmap, GUC_ID_NUMBER_MLRC, order_base_2(q->num_batchbuffers));
	} else {
		ret = oal_ida_alloc_max(&guc->submission_state.ctx_ids, GUC_ID_NUMBER_SLRC - 1, GFP_NOWAIT);
	}
	if (ret < 0) {
		oal_mutex_unlock(&guc->submission_state.guc_id_lock);
		return ret;
	}

	q->gctx->ctx_id = ret;
	if (iegd_exec_queue_is_parallel(q)) {
		q->gctx->ctx_id += GUC_ID_START_MLRC;
	}

	for (i = 0; i < q->num_batchbuffers; i++) {
		ret = oal_idr_alloc(&guc->submission_state.exec_queue_lookup, q, q->gctx->ctx_id + i, q->gctx->ctx_id + i + 1,
							GFP_NOWAIT);
		if (ret < 0) {
			goto err_alloc;
		}
	}

	oal_mutex_unlock(&guc->submission_state.guc_id_lock);
	return 0;
err_alloc:
	oal_mutex_unlock(&guc->submission_state.guc_id_lock);
	release_guc_id(q, i);
	return ret;
}

/**
 * iegd_guc_exec_context_create - Create a GuC execution context for an exec
 * queue
 * @q: Exec queue for which the GuC execution context is to be created
 * Returns: 0 on success, negative error code on failure
 */
int iegd_guc_exec_context_create(struct iegd_exec_queue *q)
{
	struct iegd_guc_exec_context *gctx = NULL;
	int err = 0;

	gctx = oal_zalloc(sizeof(*gctx));
	if (!gctx) {
		return -ENOMEM;
	}

	q->gctx = gctx;
	gctx->q = q;

	err = alloc_guc_id(q);

	if (err) {
		oal_free(gctx);
		return err;
	}

	return 0;
}

/**
 * set_min_preemption_timeout - Slash preemption timeout to 1 µs before DISABLE
 * @q: Exec queue about to be disabled
 *
 * GuC firmware ≥ 70.54.0 returns G2H RESPONSE_SUCCESS for
 * SCHED_CONTEXT_MODE_SET DISABLE as an early ACK before actually quiescing
 * the running context.  The context remains active on the engine for up to
 * preemption_timeout (640 ms default) after the ACK arrives, so a subsequent
 * DEREGISTER_CONTEXT races against a live context and corrupts GuC internal
 * state — manifesting as a GPU hang on the next exec queue registration.
 *
 * Fix: before sending DISABLE, reduce the context's preemption timeout to
 * 1 µs.  This tells the GuC to preempt the context at the very next
 * MI_ARB_CHECK point (the hog batch hits one every loop iteration), so the
 * context quiesces in sub-millisecond time and the DISABLE/DEREGISTER
 * sequence completes cleanly.
 *
 * Mirrors xe_guc_submit.c::set_min_preemption_timeout().
 */
static void set_min_preemption_timeout(struct iegd_exec_queue *q)
{
	/*
	 * action + guc_id + kl-word + value = 4 DWs.
	 *
	 * UPDATE_CONTEXT_POLICIES is a FAST_REQUEST (fire-and-forget); GuC
	 * processes it from the same H2G ring as the subsequent DISABLE
	 * REQUEST, so FIFO ordering is guaranteed.  By the time ct_send_recv()
	 * for DISABLE returns (G2H RESPONSE received), GuC has already
	 * processed this message and reduced preemption_timeout to 1 µs.
	 */
	u32 action[4];
	u32 len = 0;

	action[len++] = XE_GUC_ACTION_HOST2GUC_UPDATE_CONTEXT_POLICIES;
	action[len++] = q->gctx->ctx_id;
	action[len++] =
		FIELD_PREP(GUC_KLV_0_KEY, GUC_CONTEXT_POLICIES_KLV_ID_PREEMPTION_TIMEOUT) | FIELD_PREP(GUC_KLV_0_LEN, 1);
	action[len++] = 1; /* 1 µs — forces immediate preemption at next MI_ARB_CHECK */

	iegd_guc_ct_send_fast(q->dev, action, len);
}

/**
 * iegd_guc_exec_queue_stop - Stop a single exec queue at the GuC
 * @q: exec queue to stop
 *
 * Sends SCHED_CONTEXT_MODE_SET(DISABLE) followed by DEREGISTER_CONTEXT
 * for @q only.  Other registered queues continue running on the same
 * GT — this is the surgical alternative to a full GT reset.
 *
 * Used by the hangcheck ban path, which tries to stop a hung queue
 * first and only falls back to a full GT reset if the GuC will not
 * ack the DISABLE/DEREGISTER (i.e. GuC itself is in trouble).
 *
 * Sends the H2G actions via the blocking iegd_ct_send_recv() so the
 * negative CT error code can drive the GT-reset fallback decision.
 *
 * Caller MUST NOT hold guc_id_lock — the G2H response handler path may
 * need it.
 *
 * Return: 0 on success (queue marked unregistered); -EIO if GuC did not
 *         ack the DISABLE or DEREGISTER H2G; -ETIMEDOUT if the
 *         SCHED_CONTEXT_MODE_DONE G2H did not arrive within the wait.
 *         Any negative return drives the caller's full-GT-reset fallback.
 */
int iegd_guc_exec_queue_stop(struct iegd_exec_queue *q)
{
	u32 action[3] = {0};
	int ret = 0;

	if (!q->registered) {
		return 0;
	}

	/*
	 * On a wedged device or a CT that has already been torn down
	 * (gt_reset_work_fn already ran iegd_ct_stop()), any further H2G
	 * is guaranteed to fail with -ENODEV / -EPIPE and spam the log on
	 * the userspace cleanup path.  Mark the queue unregistered and
	 * exit silently -- GuC is gone, there is nothing left to disable.
	 */
	if (iegd_device_wedged(q->dev) || !q->dev->ct.enabled) {
		q->submission_enabled = false;
		q->registered = false;
		return 0;
	}

	if (q->submission_enabled) {
		/*
		 * Arm the SCHED_CONTEXT_MODE_DONE capture slot BEFORE sending
		 * the DISABLE H2G so a fast G2H is never missed.
		 */
		iegd_ct_arm_sched_done_capture(q->dev);

		action[0] = XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET;
		action[1] = q->gctx->ctx_id;
		action[2] = GUC_CONTEXT_DISABLE;
		ret = iegd_ct_send_recv(q->dev, action, 3);
		if (ret < 0) {
			ERR("GuC: SCHED_DISABLE ack failed for guc_id=%u (%d)\n", q->gctx->ctx_id, ret);
			return -EIO;
		}

		/*
		 * Wait for SCHED_CONTEXT_MODE_DONE (G2H 0x1002).  Until this
		 * arrives the engine may still be executing the old context;
		 * proceeding to LRC rewind here is a use-after-free in GPU
		 * terms.  Timeout escalates to caller (-ETIMEDOUT).
		 */
		ret = iegd_ct_wait_for_sched_done(q->dev, q->gctx->ctx_id);
		if (ret < 0) {
			ERR("GuC: SCHED_CONTEXT_MODE_DONE wait failed for guc_id=%u (%d%s)\n", q->gctx->ctx_id, ret,
				ret == -ETIMEDOUT ? " [timeout]" : "");
			return ret;
		}
		q->submission_enabled = false;
	}

	action[0] = XE_GUC_ACTION_DEREGISTER_CONTEXT;
	action[1] = q->gctx->ctx_id;
	ret = iegd_ct_send_recv(q->dev, action, 2);
	if (ret < 0) {
		ERR("GuC: DEREGISTER ack failed for guc_id=%u (%d)\n", q->gctx->ctx_id, ret);
		return -EIO;
	}
	q->registered = false;

	return 0;
}

/**
 * igd_guc_exec_context_destroy - Destroy the GuC execution context for an
 * exec queue
 * @q: Exec queue for which the GuC execution context is to be destroyed
 */
void iegd_guc_exec_context_disable(struct iegd_exec_queue *q)
{
	u32 action[3] = {0};
	bool quiesced = false;
	int ret = 0;

	/*
	 * Phase 1 only: send DISABLE + DEREGISTER CT commands.
	 * Safe to call eagerly at destroy-ioctl time while other krefs may
	 * still be alive — this does NOT free q->gctx or release the ctx_id,
	 * so concurrent submission paths that dereference q->gctx remain safe.
	 *
	 * CT commands are sent WITHOUT guc_id_lock; CT has its own lock, and
	 * holding both would risk deadlock if the G2H response handler needs
	 * guc_id_lock.
	 */
	if (q->registered) {
		/*
		 * On a wedged device or after CT teardown (gt_reset_work_fn
		 * already ran iegd_ct_stop()), GuC is unreachable — skip all
		 * CT commands and silently mark the queue cleaned up, mirroring
		 * the same guard in iegd_guc_exec_queue_stop().
		 */
		if (iegd_device_wedged(q->dev) || !q->dev->ct.enabled) {
			q->submission_enabled = false;
			q->registered = false;
			return;
		}
		if (q->submission_enabled) {
			/*
			 * Wait up to 640 ms (the default preemption timeout) for
			 * the last submitted job to complete before slashing the
			 * preemption timeout.
			 *
			 * On PTL/Xe3, GuC force-preemption of a context executing
			 * a PIPE_CONTROL CS_STALL (e.g. the render_cache_flush in
			 * the ring-wrapper cleanup path) corrupts the GPU render
			 * pipeline: subsequent CS_STALL commands from ANY context
			 * hang indefinitely.
			 *
			 * The ring-wrapper CS_STALL for a context with no EU work
			 * (HOG spinner, CHECKER) takes < 100 µs. Waiting up to
			 * 640 ms lets it complete so the context reaches the
			 * MI_ARB_CHECK in emit_user_interrupt() naturally.
			 * set_min_preemption_timeout(1 µs) then causes GuC to
			 * preempt AT that MI_ARB_CHECK — a clean preemption with
			 * no pipeline corruption.
			 *
			 * If the job does not complete within 640 ms it is genuinely
			 * stuck; fall through to force-preemption as before (the
			 * context is broken and a GT reset will follow from
			 * hangcheck anyway).
			 */
			if (oal_read_once(q->hangcheck.pending_seqno)) {
				oal_ktime_t deadline = oal_ktime_add_ms(oal_ktime_get(), 640);
				while ((s32)(iegd_lrc_seqno(&q->lrc[0]) - oal_read_once(q->hangcheck.pending_seqno)) < 0 &&
					   oal_ktime_before(oal_ktime_get(), deadline)) {
					oal_msleep(1);
				}
			}

			/*
			 * Set preemption timeout to 1 µs before disabling so
			 * the GuC preempts any running context immediately at
			 * the next MI_ARB_CHECK.  Without this, newer GuC
			 * firmware (≥ 70.54.0) sends G2H ACK for DISABLE
			 * before quiescing the context; the subsequent
			 * DEREGISTER would race against a live context and
			 * corrupt GuC's scheduler state — manifesting as the
			 * next context registered with the recycled guc_id
			 * never reaching the GPU.
			 */
			/*
			 * Sequence (mirrors iegd_guc_exec_queue_stop):
			 *   1. set_min_preemption_timeout(1 µs): tells GuC to
			 *      preempt this context at the very next MI_ARB_CHECK.
			 *   2. Arm the SCHED_DONE capture slot BEFORE sending
			 *      DISABLE so a fast G2H event is never missed.
			 *   3. Send SCHED_CONTEXT_MODE_SET(DISABLE) via
			 *      iegd_ct_send_recv(); check the return value.
			 *   4. iegd_ct_wait_for_sched_done(): only when step 3
			 *      succeeded; on timeout request a GT reset so the
			 *      stuck context is cleaned up asynchronously.
			 */
			/* Serialise the single-slot SCHED_DONE claim: exec-queue
			 * teardowns now run on independent workqueue workers (render
			 * and blitter queues concurrently), and sched_done_ctx_id
			 * supports only one arm/wait at a time. */
			oal_mutex_lock(&q->dev->ct.sched_done_lock);
			set_min_preemption_timeout(q);
			iegd_ct_arm_sched_done_capture(q->dev);
			action[0] = XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET;
			action[1] = q->gctx->ctx_id;
			action[2] = GUC_CONTEXT_DISABLE;
			ret = iegd_ct_send_recv(q->dev, action, 3);
			q->submission_enabled = false;
			if (ret < 0) {
				ERR("GuC: SCHED_DISABLE send failed for guc_id=%u (%d)\n", q->gctx->ctx_id, ret);
			} else {
				/*
				 * Wait for SCHED_CONTEXT_MODE_DONE before
				 * proceeding to DEREGISTER.  On PTL/GuC 70.54.0
				 * the ACK arrives before the context is quiesced;
				 * the DONE event is the authoritative signal.
				 * Timeout is 2 s; set_min_preemption_timeout(1 µs)
				 * ensures SCHED_DONE arrives in ~200 ms in practice.
				 */
				if (iegd_ct_wait_for_sched_done(q->dev, q->gctx->ctx_id) < 0) {
					ERR("GuC: SCHED_CONTEXT_MODE_DONE timeout for guc_id=%u — GT reset\n", q->gctx->ctx_id);
					iegd_hangcheck_request_gt_reset(q->dev, "SCHED_DONE timeout on destroy");
				} else {
					quiesced = true;
				}
			}
			oal_mutex_unlock(&q->dev->ct.sched_done_lock);

			/*
			 * The context is off the GPU, so a job on it that has not completed (it hung, or was preempted)
			 * can never signal its fence.  The queue is banned, so hangcheck no longer watches it: cancel the
			 * fences, or the job keeps its queue, file and GPUVM references for the life of the module.  If
			 * the disable timed out, a GT reset was requested and iegd_guc_replay_inflight() cancels them.
			 */
			if (quiesced) {
				iegd_hw_fence_cancel_ctx(&q->lrc[0].fence_ctx, -ECANCELED);
			}
		}

		/* Deregister context from GuC */
		action[0] = XE_GUC_ACTION_DEREGISTER_CONTEXT;
		action[1] = q->gctx->ctx_id;
		ret = iegd_ct_send_recv(q->dev, action, 2);
		if (ret < 0) {
			ERR("GuC: DEREGISTER send failed for guc_id=%u (%d) — GT reset\n", q->gctx->ctx_id, ret);
			iegd_hangcheck_request_gt_reset(q->dev, "DEREGISTER failure on destroy");
		}
		q->registered = false;

		/*
		 * Wait for GuC to finish processing DEREGISTER internally
		 * before the guc_id is recycled by exec_queue_release().
		 *
		 * DEREGISTER_CONTEXT is sent fire-and-forget: GuC ACKs the
		 * H2G CT immediately but processes the deregistration
		 * asynchronously in firmware.  If the guc_id is immediately
		 * recycled and a new REGISTER_CONTEXT arrives for the same
		 * guc_id before GuC finishes the DEREGISTER, GuC's internal
		 * scheduling table is in a transient state and the new context
		 * never reaches the GPU (HOG_STARTED_SENTINEL never written,
		 * wait_hog_started times out).
		 *
		 * The correct fix is to wait for GUC2HOST_DEREGISTER_CONTEXT_DONE
		 * (which Xe does via xe_guc_id_mgr).  As a simpler equivalent:
		 * sleep 10 ms after DEREGISTER — GuC's internal DEREGISTER
		 * processing takes < 1 ms, so 10 ms is a safe margin without
		 * measurably impacting teardown throughput.
		 */
		oal_msleep(10);
	}
}

/**
 * iegd_guc_exec_context_destroy - Release GuC context ID and free gctx.
 * @q: Exec queue whose GuC context resources are to be freed.
 *
 * Phase 2 of exec queue teardown: releases the GuC context ID back to the
 * allocator and frees q->gctx.  Must only be called from exec_queue_release()
 * (i.e. when the last kref is dropped), after iegd_guc_exec_context_disable()
 * has already run and q->registered is false.  At that point no submission
 * path can reach q->gctx, so freeing it is safe.
 */
void iegd_guc_exec_context_destroy(struct iegd_exec_queue *q)
{
	/* Phase 2: ID release + gctx free.  No CT commands here. */
	release_guc_id(q, q->num_batchbuffers);
	oal_free(q->gctx);
	q->gctx = NULL;
}

/**
 * wq_space_until_wrap - Calculate the available space in the workqueue until
 * it wraps around
 * @q: Exec queue for which to calculate the space
 * Returns: Available space in bytes until the workqueue wraps around
 */
static u32 wq_space_until_wrap(struct iegd_exec_queue *q) { return (WQ_SIZE - q->gctx->wqi_tail); }

/**
 * wq_wait_for_space - Wait until there is enough space in the workqueue for
 * a new work item
 * @q: Exec queue for which to wait for space
 * @wqi_size: Size of the work item to be added to the workqueue
 * Returns: 0 if there is enough space, -ENODEV if waiting timed out
 */
static int wq_wait_for_space(struct iegd_exec_queue *q, u32 wqi_size)
{
	void *map = iegd_lrc_parallel_map(q->lrc);
	unsigned int sleep_period_ms = 1;

	if (wqi_size > AVAILABLE_SPACE) {
	try_again:
		q->gctx->wqi_head = parallel_read(map, wq_desc.head);
		if (wqi_size > AVAILABLE_SPACE) {
			if (sleep_period_ms == 1024) {
				return -ENODEV;
			}

			oal_msleep(sleep_period_ms);
			sleep_period_ms <<= 1;
			goto try_again;
		}
	}

	return 0;
}

/**
 * wq_noop_append - Append a NOOP work item to the workqueue to advance the
 * head pointer
 * @q: Exec queue for which to append the NOOP item
 * Returns: 0 on success, negative error code on failure
 */
static int wq_noop_append(struct iegd_exec_queue *q)
{
	u32 len_dw = (wq_space_until_wrap(q) / sizeof(u32)) - 1;
	void *map = iegd_lrc_parallel_map(q->lrc);

	if (wq_wait_for_space(q, wq_space_until_wrap(q))) {
		return -ENODEV;
	}

	parallel_write(map, wq[q->gctx->wqi_tail / sizeof(u32)],
				   FIELD_PREP(WQ_TYPE_MASK, WQ_TYPE_NOOP) | FIELD_PREP(WQ_LEN_MASK, len_dw));
	q->gctx->wqi_tail = 0;

	return 0;
}

/**
 * wq_item_append - Append a work item to the workqueue for a parallel
 * exec queue
 * @q: Exec queue for which to append the work item
 */
static void wq_item_append(struct iegd_exec_queue *q)
{
	void *map = iegd_lrc_parallel_map(q->lrc);
#define WQ_HEADER_SIZE 4 /* Includes 1 LRC address too */
	u32 wqi[IEGD_HW_ENGINE_MAX_INSTANCE + (WQ_HEADER_SIZE - 1)] = {0};
	u32 wqi_size = (q->num_batchbuffers + (WQ_HEADER_SIZE - 1)) * sizeof(u32);
	u32 len_dw = (wqi_size / sizeof(u32)) - 1;
	struct iegd_lrc *lrc = NULL;
	int i = 0;
	int j = 0;

	if (wqi_size > wq_space_until_wrap(q)) {
		if (wq_noop_append(q)) {
			return;
		}
	}
	if (wq_wait_for_space(q, wqi_size)) {
		return;
	}

	wqi[i++] = FIELD_PREP(WQ_TYPE_MASK, WQ_TYPE_MULTI_LRC) | FIELD_PREP(WQ_LEN_MASK, len_dw);
	wqi[i++] = iegd_lrc_descriptor(q->lrc);
	wqi[i++] =
		FIELD_PREP(WQ_GUC_ID_MASK, q->gctx->ctx_id) | FIELD_PREP(WQ_RING_TAIL_MASK, q->lrc->ring.tail / sizeof(u64));
	wqi[i++] = 0;
	for (j = 1; j < q->num_batchbuffers; ++j) {
		lrc = q->lrc + j;

		wqi[i++] = lrc->ring.tail / sizeof(u64);
	}

	map += oal_offsetof(struct iegd_guc_submit_parallel_scratch, wq[q->gctx->wqi_tail / sizeof(u32)]);
	oal_memcpy(map, wqi, wqi_size);
	q->gctx->wqi_tail += wqi_size;

	map = iegd_lrc_parallel_map(q->lrc);
	parallel_write(map, wq_desc.tail, q->gctx->wqi_tail);
}

/**
 * submit_exec_queue - Submit the exec queue to the GuC scheduler
 * @q: Exec queue to be submitted
 *
 * For parallel exec queues, appends a work item to the workqueue. For non
 * parallel exec queues, writes the ring tail directly to the context register.
 */
static void submit_exec_queue(struct iegd_exec_queue *q)
{
	struct iegd_lrc *lrc = q->lrc;
	bool extra_submit = false;
	u32 action[3] = {0};
	int len = 0;

	if (iegd_exec_queue_is_parallel(q)) {
		wq_item_append(q);
	} else {
		iegd_lrc_write_ctx_reg(lrc, CTX_RING_TAIL, lrc->ring.tail);
	}

	if (!q->submission_enabled) {
		action[len++] = XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET;
		action[len++] = q->gctx->ctx_id;
		action[len++] = GUC_CONTEXT_ENABLE;

		if (iegd_exec_queue_is_parallel(q)) {
			extra_submit = true;
		}
		q->submission_enabled = true;
		/*
		 * Use blocking REQUEST (not FAST_REQUEST) for ENABLE so GuC
		 * performs priority-based preemption: a higher-priority context
		 * will preempt a lower-priority one at the next MI_ARB_CHECK
		 * rather than waiting for the timeslice boundary.
		 */
		iegd_guc_ct_send(q->dev, action, len);
	} else {
		action[len++] = XE_GUC_ACTION_SCHED_CONTEXT;
		action[len++] = q->gctx->ctx_id;
		/* KICK is fire-and-forget: just wake GuC to process the WQI */
		iegd_guc_ct_send_fast(q->dev, action, len);
	}

	if (extra_submit) {
		len = 0;
		action[len++] = XE_GUC_ACTION_SCHED_CONTEXT;
		action[len++] = q->gctx->ctx_id;

		iegd_guc_ct_send_fast(q->dev, action, len);
	}
}

/**
 * register_context_with_guc - Register an execution context with the GuC
 * scheduler
 * @dev: IEGD device
 * info: Context registration information containing context index,
 * engine class, workqueue details, etc.
 * Sends a context registration action to the GuC with the provided information.
 */
static void register_context_with_guc(struct iegd_device *dev, struct iegd_guc_ctxt_registration_info *info)
{
	u32 action[] = {
		XE_GUC_ACTION_REGISTER_CONTEXT,
		info->flags,
		info->context_idx,
		info->engine_class,
		info->engine_submit_mask,
		info->wq_desc_lo,
		info->wq_desc_hi,
		info->wq_base_lo,
		info->wq_base_hi,
		info->wq_size,
		info->hwlrca_lo,
		info->hwlrca_hi,
	};

	iegd_guc_ct_send(dev, action, ARRAY_SIZE(action));
}

/**
 * register_mlrc_context_with_guc - Register a multi-LRC execution context with
 * the GuC scheduler
 * @dev: IEGD device
 * q: Exec queue containing multiple LRCs to be registered
 * info: Context registration information containing context index,
 * engine class, workqueue details, etc.
 * Sends a multi-LRC context registration action to the GuC with the provided
 * information and LRC descriptors.
 */
static void register_mlrc_context_with_guc(struct iegd_device *dev, struct iegd_exec_queue *q,
										   struct iegd_guc_ctxt_registration_info *info)
{
	u32 action[MAX_MLRC_REG_SIZE] = {0};
	struct iegd_lrc *lrc = NULL;
	int i = 0;
	int len = 0;

	action[len++] = XE_GUC_ACTION_REGISTER_CONTEXT_MULTI_LRC;
	action[len++] = info->flags;
	action[len++] = info->context_idx;
	action[len++] = info->engine_class;
	action[len++] = info->engine_submit_mask;
	action[len++] = info->wq_desc_lo;
	action[len++] = info->wq_desc_hi;
	action[len++] = info->wq_base_lo;
	action[len++] = info->wq_base_hi;
	action[len++] = info->wq_size;
	action[len++] = q->num_batchbuffers;
	action[len++] = info->hwlrca_lo;
	action[len++] = info->hwlrca_hi;

	for (i = 0; i < q->num_batchbuffers; i++) {
		lrc = q->lrc + i;

		action[len++] = lower_32_bits(iegd_lrc_descriptor(lrc));
		action[len++] = upper_32_bits(iegd_lrc_descriptor(lrc));
	}

	iegd_guc_ct_send(dev, action, len);
}

/**
 * init_policies - Send scheduling policy KLVs to the GuC for an exec queue
 * @q: Exec queue whose policies to programme
 *
 * Sends XE_GUC_ACTION_HOST2GUC_UPDATE_CONTEXT_POLICIES (0x100B) with three
 * KLV pairs — scheduling priority, execution quantum (timeslice), and
 * preemption timeout — immediately after context registration.  The GuC
 * firmware uses these to drive timeslice-based preemption autonomously.
 *
 * KLV format: kl = key (upper 16 bits) | length-in-DW (lower 16 bits).
 * Each policy value is a single DW, so length = 1 in all cases.
 */
static void init_policies(struct iegd_exec_queue *q)
{
	/* action + guc_id + 3*(kl-word + value) = 8 DWs */
	u32 action[8];
	u32 len = 0;

#define POLICY_KL(id) (FIELD_PREP(GUC_KLV_0_KEY, (id)) | FIELD_PREP(GUC_KLV_0_LEN, 1))

	action[len++] = XE_GUC_ACTION_HOST2GUC_UPDATE_CONTEXT_POLICIES;
	action[len++] = q->gctx->ctx_id;

	action[len++] = POLICY_KL(GUC_CONTEXT_POLICIES_KLV_ID_SCHEDULING_PRIORITY);
	action[len++] = q->sched_props.guc_priority;

	action[len++] = POLICY_KL(GUC_CONTEXT_POLICIES_KLV_ID_EXECUTION_QUANTUM);
	action[len++] = q->sched_props.timeslice_us;

	action[len++] = POLICY_KL(GUC_CONTEXT_POLICIES_KLV_ID_PREEMPTION_TIMEOUT);
	action[len++] = q->sched_props.preempt_timeout_us;

#undef POLICY_KL

	iegd_guc_ct_send_fast(q->dev, action, len);
}

/**
 * register_exec_queue - Register an exec queue's context with the GuC
 * scheduler
 * @q: Exec queue to be registered
 * Prepares the context registration information based on the exec queue's
 * properties and LRC descriptors, and registers the context with the GuC.
 * For parallel exec queues, also sets up the workqueue details in the
 * registration information.
 *
 * Return: 0 after registration is issued, or a negative GGTT invalidation
 * error without registering the context.
 */
static int register_exec_queue(struct iegd_exec_queue *q)
{
	struct iegd_guc_ctxt_registration_info info = {0};
	struct iegd_device *dev = q->dev;
	struct iegd_lrc *lrc = q->lrc;
	void *map = NULL;
	u32 ggtt_addr = 0;
	int ret = 0;

	oal_memset(&info, 0, sizeof(info));
	info.context_idx = q->gctx->ctx_id;
	info.engine_class = iegd_engine_class_to_guc_class(q->engine_class);
	info.engine_submit_mask = 1;
	info.hwlrca_lo = lower_32_bits(iegd_lrc_descriptor(lrc));
	info.hwlrca_hi = upper_32_bits(iegd_lrc_descriptor(lrc));
	info.flags = CONTEXT_REGISTRATION_FLAG_KMD;

	/*
	 * The LRC was bound to GGTT in iegd_lrc_init().  Flush the GGTT TLB
	 * now so the GuC sees the correct PTE when it accesses the LRC via
	 * hwlrca_lo/hi below.
	 */
	ret = ggtt_invalidate_tlb(&dev->ggtt);
	if (ret) {
		return ret;
	}

	q->registered = true;
	if (!iegd_exec_queue_is_parallel(q)) {
		register_context_with_guc(dev, &info);
		init_policies(q);
		return 0;
	}

	ggtt_addr = iegd_lrc_parallel_ggtt_addr(lrc);
	map = iegd_lrc_parallel_map(lrc);

	info.wq_desc_lo = lower_32_bits(ggtt_addr + oal_offsetof(struct iegd_guc_submit_parallel_scratch, wq_desc));
	info.wq_desc_hi = upper_32_bits(ggtt_addr + oal_offsetof(struct iegd_guc_submit_parallel_scratch, wq_desc));
	info.wq_base_lo = lower_32_bits(ggtt_addr + oal_offsetof(struct iegd_guc_submit_parallel_scratch, wq[0]));
	info.wq_base_hi = upper_32_bits(ggtt_addr + oal_offsetof(struct iegd_guc_submit_parallel_scratch, wq[0]));
	info.wq_size = WQ_SIZE;

	q->gctx->wqi_head = 0;
	q->gctx->wqi_tail = 0;
	oal_memset(map, 0, PARALLEL_SCRATCH_SIZE - WQ_SIZE);
	parallel_write(map, wq_desc.wq_status, WQ_STATUS_ACTIVE);

	register_mlrc_context_with_guc(dev, q, &info);
	init_policies(q);
	return 0;
}

/**
 * bind_gpuvms_to_ppgtt - Bind the GPUVMs associated with a GuC job to
 * the PPGTT
 * @job: GuC job containing the GPUVMs to be bound
 *
 * Iterates through the job's GPUVMs and binds each one to the
 * per-file PPGTT via bind_gpuvm_to_ppgtt(). Active job pins were acquired
 * during lookup_gpuvms(), atomically with reading each GPUVM's PPGTT VAM node.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int bind_gpuvms_to_ppgtt(struct iegd_guc_job *job)
{
	struct iegd_file_private *iegd_priv = job->iegd_priv;
	int i = 0;

	for (i = 0; i < job->num_gpuvms; i++) {
		if (!bind_gpuvm_to_ppgtt(&iegd_priv->render->ppgtt, job->gpuvms[i])) {
			ERR("GuC submit: Failed to bind GPUVM to PPGTT\n");
			goto err_bind;
		}
	}
	return 0;

err_bind:
	while (--i >= 0) {
		unbind_gpuvm_from_ppgtt(&iegd_priv->render->ppgtt, job->gpuvms[i]);
	}
	return -ENOMEM;
}

/**
 * lookup_gpuvms - Look up GPUVMs for a GuC job and resolve batch buffer GPU addresses.
 *
 * For every handle in args->gpuvm_handles, looks it up in the per-file IDR,
 * acquires a reference, and stores the result in job->gpuvms[].  For handles that
 * also appear in batch_handles[], the corresponding PPGTT address is written
 * into job->batch_addr[] in the same pass, avoiding a second scan.
 *
 * Returns: 0 on success, negative error code on failure.
 */
static void cleanup_gpuvms(struct iegd_gpuvm **gpuvms, u32 num_gpuvms);

static int lookup_gpuvms(struct iegd_exec_batchbuffer *args, struct iegd_guc_job *job, const u32 *batch_handles)
{
	struct iegd_file_private *iegd_priv = job->iegd_priv;
	struct iegd_gpuvm *gpuvm = NULL;
	u32 *handles = NULL;
	int i = 0;
	int k = 0;
	int ret = 0;

	handles = (u32 *)(uintptr_t)args->gpuvm_handles;

	job->gpuvms = (struct iegd_gpuvm **)oal_malloc_array(args->gpuvm_handle_count, sizeof(*job->gpuvms));
	if (!job->gpuvms) {
		return -ENOMEM;
	}

	for (i = 0; i < args->gpuvm_handle_count; i++) {
		gpuvm = iegd_idr_find_and_get(&iegd_priv->gpuvm_idr, handles[i], offsetof(struct iegd_gpuvm, refcount));
		job->gpuvms[i] = gpuvm;
		if (!gpuvm) {
			ERR("GuC submit: Invalid or dying GPUVM handle %u\n", handles[i]);
			ret = -ENOENT;
			goto err_find;
		}

		oal_mutex_lock(&gpuvm->render->bind_lock);
		if (!gpuvm->render->ppgtt_vam_node) {
			oal_mutex_unlock(&gpuvm->render->bind_lock);
			ERR("GuC submit: GPUVM handle %u does not have valid PPGTT node\n", handles[i]);
			iegd_gpuvm_put(gpuvm);
			job->gpuvms[i] = NULL;
			ret = -EINVAL;
			goto err_find;
		}
		gpuvm->render->active_job_bind_count++;

		/* Pin the node before releasing bind_lock so BIND_GPUVM cannot free it. */
		for (k = 0; k < args->num_batchbuffers; k++) {
			if (handles[i] == batch_handles[k]) {
				job->batch_addr[k] = iegd_render_gpuvm_gpu_addr(gpuvm);
			}
		}
		oal_mutex_unlock(&gpuvm->render->bind_lock);
	}

	job->num_gpuvms = args->gpuvm_handle_count;
	return 0;

err_find:
	cleanup_gpuvms(job->gpuvms, i);
	oal_free((void *)job->gpuvms);
	return ret;
}

/**
 * cleanup_gpuvms - Drop job pins and object references
 * @gpuvms: Array of GPUVMs being released
 * @num_gpuvms: Number of entries in @gpuvms
 */
static void cleanup_gpuvms(struct iegd_gpuvm **gpuvms, u32 num_gpuvms)
{
	int i = 0;

	for (i = 0; i < num_gpuvms; i++) {
		if (gpuvms[i]) {
			oal_mutex_lock(&gpuvms[i]->render->bind_lock);
			if (!OAL_WARN_ON(gpuvms[i]->render->active_job_bind_count <= 0)) {
				gpuvms[i]->render->active_job_bind_count--;
			}
			oal_mutex_unlock(&gpuvms[i]->render->bind_lock);
			iegd_gpuvm_put(gpuvms[i]);
		}
	}
}

/**
 * cleanup_job - Clean up a GuC job after GPU execution completes
 * @job: GuC job to be cleaned up
 *
 * Releases the aggregate PPGTT references, then drops the job-pin counts and
 * GPUVM object references before freeing the job.
 */
static void cleanup_job(struct iegd_guc_job *job)
{
	struct iegd_file_private *iegd_priv = job->iegd_priv;
	int i = 0;

	for (i = 0; i < job->num_gpuvms; i++) {
		if (job->gpuvms[i]) {
			unbind_gpuvm_from_ppgtt(&iegd_priv->render->ppgtt, job->gpuvms[i]);
		}
	}
	cleanup_gpuvms(job->gpuvms, job->num_gpuvms);
	oal_free((void *)job->gpuvms);
	oal_free(job);
}

/**
 * job_fence_cb - hardware fence completion callback for a GuC job.
 * @cb:    callback node embedded in the iegd_guc_job
 *
 * Called from irq_work context (with fence->irq->lock held) when the GPU
 * writes the expected seqno to the LRC PPHWSP.  Schedules the cleanup
 * workqueue item; the actual resource teardown runs in process context.
 */
static void job_fence_cb(struct iegd_hw_fence_cb *cb)
{
	struct iegd_guc_job *job = oal_container_of(cb, struct iegd_guc_job, fence_cb);

	/* Engine became idle for this job: accumulate its busy time. */
	iegd_pmu_engine_submission_dec(job->q->dev, (u32)job->q->engine_class);

	oal_atomic_dec(&job->q->inflight_jobs);
	oal_wake_up(&job->q->inflight_wq);
	oal_queue_work(job->q->guc->job_cleanup_wq, &job->job_done_work);
}

/**
 * handle_job_completed - Clean up a GuC job after GPU execution completes.
 * @work: Work item embedded in the iegd_guc_job
 *
 * Workqueue callback scheduled by job_fence_cb() when the hardware fence
 * fires.  Drops the fence reference and then unbinds GPUVMs, drops context
 * references, and frees the job.
 */
static void handle_job_completed(oal_work_t *work)
{
	struct iegd_guc_job *job = oal_container_of(work, struct iegd_guc_job, job_done_work);
	struct iegd_exec_queue *q = job->q;
	struct iegd_file_private *iegd_priv = job->iegd_priv;

	iegd_hw_fence_put(job->fence);
	cleanup_job(job);
	iegd_exec_queue_put(q);
	file_priv_put(iegd_priv);
}

/**
 * exec_batchbuffer_check_state - Gate submission against device/queue state
 * @q: target exec queue
 *
 * Blocks the calling ioctl while a transient GT reset or wedge recovery is
 * in progress, then re-evaluates once the device is healthy again.  This
 * makes hang recovery transparent to long-running applications: they stall
 * briefly inside the ioctl and resume normally after recovery, instead of
 * seeing -EIO and exiting.
 *
 * Only returns an error for permanent conditions:
 *   -EIO       device is permanently wedged (recovery cap exhausted or
 *              re-init failed); no further submissions will ever succeed
 *   -ECANCELED queue itself is banned / killed / wedged (per-queue state)
 *   -ERESTARTSYS signal delivered while waiting
 *
 * Return: 0 if submission may proceed, negative errno otherwise.
 */

/* __weak fallbacks for iegd_wait_on_fence()/wait_for_fences(): used when
 * IEGD_ENABLE_OPENGL_FEATURES=0, mirroring the display_dp_get_ops()/
 * display_hdmi_get_ops() and iegd_sysfs_init()/fini() pattern. The strong
 * definitions live in guc_fence_wait.c. */
int __weak iegd_wait_on_fence(struct iegd_device *dev, u32 seqno_global_handle, u32 seqno_value, s64 timeout_ns,
							  const char *who)
{
	return 0;
}

int __weak wait_for_fences(struct iegd_exec_queue *q, struct iegd_exec_batchbuffer *args)
{
	return args->num_fences ? -EOPNOTSUPP : 0;
}

static int exec_batchbuffer_check_state(struct iegd_exec_queue *q)
{
	int ret = 0;

	/*
	 * Wait until neither a GT reset nor a wedge recovery is running.
	 * Both workers wake submit_wq on completion (success or failure).
	 * Use interruptible so a signal (SIGTERM etc.) can still unblock the
	 * ioctl — userspace can choose to exit on signal, which is correct.
	 */
	ret = oal_wait_event_interruptible(q->dev->wedged.submit_wq, !oal_atomic_read(&q->dev->wedged.reset_in_progress) &&
																	 !oal_atomic_read(&q->dev->wedged.recovering));
	if (ret) {
		return -ERESTARTSYS;
	}

	/*
	 * After the wait: check whether recovery actually succeeded.
	 * If wedged.flag is still set, recovery failed permanently.
	 */
	if (iegd_device_wedged(q->dev)) {
		return -EIO;
	}

	if (exec_queue_killed_or_banned_or_wedged(q)) {
		return -ECANCELED;
	}

	return 0;
}

/**
 * iegd_guc_exec_batchbuffer - Submit a batchbuffer to the GuC for execution
 * @q: Exec queue on which the batchbuffer is to be executed
 * @iegd_priv: Per-file private data for batchbuffer execution
 * @args: Batchbuffer execution arguments containing the batch_handles array
 *        (kernel buffer of u32 GPUVM handles, one per batchbuffer),
 *        gpuvm_handles (kernel buffer of GPUVMs to bind for this job), and other
 *        submission metadata.  All arrays are pre-validated by the IAL.
 *
 * Prepares a GuC job, looks up GPUVMs, binds them to the PPGTT,
 * emits the job to the ring, and submits it to the GuC.  Returns immediately
 * after submission; GPU completion is signaled via MI_USER_INTERRUPT which
 * triggers iegd_hw_fence_irq_run(), firing job_fence_cb() to schedule
 * handle_job_completed() on a workqueue.
 *
 * Returns: 0 on success, negative error code on failure
 */
int iegd_guc_exec_batchbuffer(struct iegd_exec_queue *q, struct iegd_file_private *iegd_priv,
							  struct iegd_exec_batchbuffer *args)
{
	const struct iegd_ring_ops *ops = iegd_ring_ops_get(q->engine_class);
	struct iegd_guc_job *job = NULL;
	u32 *batch_handles = NULL;
	bool inflight_claimed = false;
	int ret = 0;

	ret = exec_batchbuffer_check_state(q);
	if (ret) {
		return ret;
	}

	/* Block on the CPU until every client in-fence producer has completed,
	 * before allocating the job or claiming a ring slot. */
	ret = wait_for_fences(q, args);
	if (ret) {
		return ret;
	}

	batch_handles = (u32 *)(uintptr_t)args->batch_handles;

	job = oal_zalloc(sizeof(*job) + (args->num_batchbuffers * sizeof(u64)));
	if (!job) {
		return -ENOMEM;
	}

	job->q = q;
	job->iegd_priv = iegd_priv;
	ret = lookup_gpuvms(args, job, batch_handles);
	if (ret) {
		goto err_lookup;
	}

	ret = bind_gpuvms_to_ppgtt(job);
	if (ret) {
		goto err_bind;
	}

	job->fence = iegd_hw_fence_alloc();
	if (!job->fence) {
		ret = -ENOMEM;
		goto err_fence;
	}

	oal_init_work(&job->job_done_work, handle_job_completed);

	/*
	 * Wait for an in-flight slot before taking submit_lock.  The credit
	 * limit (MAX_INFLIGHT_JOBS) is sized so the ring can never overflow:
	 * ring_size / max_job_bytes = 85 slots; limit is 80 for headroom.
	 * try_claim_inflight() atomically increments inflight_jobs via cmpxchg
	 * only if below the limit.  On completion, job_fence_cb() decrements
	 * and wakes us.
	 */
	ret = oal_wait_event_interruptible(q->inflight_wq, inflight_slot_or_queue_stopped(q, &inflight_claimed));
	if (ret) {
		/* Propagate the actual errno (-ERESTARTSYS) so the ioctl layer
		 * can restart the syscall or return -EINTR as appropriate.
		 */
		oal_free(job->fence);
		cleanup_job(job);
		return ret;
	}
	if (!inflight_claimed) {
		oal_free(job->fence);
		cleanup_job(job);
		return -ECANCELED;
	}

	/*
	 * Hold submit_lock across the per-queue mutation window:
	 *   - register_exec_queue() sets q->registered / q->submission_enabled
	 *   - iegd_hw_fence_init()  bumps lrc->fence_ctx.next_seqno
	 *   - ops->emit_job()       advances lrc->ring.tail
	 *   - submit_exec_queue()   reads ring.tail / gctx->wqi_tail, sends CT
	 *
	 * iegd_hw_fence_init() assigns a monotonically increasing seqno;
	 * keeping it under submit_lock guarantees ring commands are ordered
	 * by seqno, which iegd_hw_fence_irq_run() relies on.
	 *
	 * Fence alloc, GPUVM lookup, and PPGTT bind are intentionally left
	 * outside the lock because they may sleep and do not touch per-queue
	 * state.
	 */
	oal_mutex_lock(&q->submit_lock);
	if (exec_queue_killed_or_banned_or_wedged(q)) {
		oal_mutex_unlock(&q->submit_lock);
		oal_atomic_dec(&q->inflight_jobs);
		oal_wake_up(&q->inflight_wq);
		oal_free(job->fence);
		cleanup_job(job);
		return -ECANCELED;
	}

	if (!q->registered) {
		ret = register_exec_queue(q);
		if (ret) {
			oal_mutex_unlock(&q->submit_lock);
			oal_atomic_dec(&q->inflight_jobs);
			oal_wake_up(&q->inflight_wq);
			oal_free(job->fence);
			cleanup_job(job);
			return ret;
		}
	}

	/*
	 * Initialise the fence from the per-LRC fence_ctx.  The seqno is
	 * written into the LRC PPHWSP by the ring commands emitted below;
	 * job_fence_cb fires when the IRQ confirms the write.
	 */
	iegd_hw_fence_init(job->fence, &q->lrc->fence_ctx);
	job->seqno = job->fence->seqno;
	/* Wire the user seqno page: fence_signal_locked will write seqno here
	 * when the job completes, enabling zero-syscall busy checks in iris. */
	job->fence->user_seqno_va = q->seqno_kva;
	/*
	 * Read args->seqno here, before arming the fence or submitting.
	 * Once iegd_hw_fence_add_callback() or submit_exec_queue() is called,
	 * handle_job_completed() may free job on another CPU before we return.
	 */
	args->seqno = job->seqno;

	/*
	 * Acquire references before emitting the job.  emit_job() writes ring
	 * commands that the GPU will execute after submit_exec_queue(); once
	 * submitted the GPU can complete and fire handle_job_completed() on
	 * another CPU, which calls the matching _put()s.  Taking the refs here
	 * (before any path that can reach handle_job_completed) keeps the
	 * ordering unambiguous and avoids the need to unwind refs in any
	 * future error path added between emit_job and submit_exec_queue.
	 */
	iegd_exec_queue_get(q);
	file_priv_get(iegd_priv);

	ops->emit_job(job);

	/* Arm per-queue hangcheck timer */
	iegd_hangcheck_arm(q);

	/*
	 * Mark the engine busy before arming the fence.  iegd_hw_fence_arm() and
	 * iegd_hw_fence_add_callback() can invoke job_fence_cb() synchronously if
	 * the seqno has already been reached, and that callback runs the matching
	 * iegd_pmu_engine_submission_dec().  Incrementing first guarantees the dec
	 * never observes a zero in-flight count for this job.
	 */
	iegd_pmu_engine_submission_inc(q->dev, (u32)q->engine_class);

	/*
	 * Arm the fence before submitting to the GuC: the pending-list entry
	 * must exist before the GT can fire MI_USER_INTERRUPT for this job.
	 * Register the callback before submit_exec_queue() for the same reason.
	 */
	iegd_hw_fence_arm(job->fence);
	iegd_hw_fence_add_callback(job->fence, &job->fence_cb, job_fence_cb);

	submit_exec_queue(q);

	oal_mutex_unlock(&q->submit_lock);

	return 0;

err_fence:
	/*
	 * bind_gpuvms_to_ppgtt succeeded; undo PPGTT bindings and free all
	 * resources via cleanup_job() before returning the error.
	 */
	cleanup_job(job);
	return ret;
err_bind:
	cleanup_gpuvms(job->gpuvms, job->num_gpuvms);
	oal_free((void *)job->gpuvms);
err_lookup:
	oal_free(job);
	return ret;
}

/**
 * iegd_guc_replay_inflight - Replay in-flight jobs after a GT reset.
 * @dev: the iegd device
 *
 * Called after a successful GT reset + bringup.  Mirrors Xe's restore_replay
 * path: the ring buffer contents and LRC context pages (including ring.head)
 * reside in pinned GPU memory and survive a GT reset intact.  PPGTT mappings
 * also survive.  Only GPU register state is cleared by the reset.
 *
 * In-flight queues (hw_seqno < pending_seqno) are handled:
 *  1. Re-register the context with the fresh GuC (REGISTER_CONTEXT).
 *  2. Re-submit via submit_exec_queue(), which writes the saved ring.tail into
 *     the LRC context register and sends SCHED_CONTEXT_MODE_SET(ENABLE).
 *     The GPU loads the LRC context, finds ring.head at the start of the
 *     in-flight commands, and executes through to ring.tail — replaying all
 *     queued work transparently without any userspace involvement.
 *  3. Re-arm the hangcheck timer so the replayed job is watched for completion.
 *
 * Idle queues (hw_seqno >= pending_seqno) do not need proactive re-registration
 * here.  iegd_gt_bringup() step 7 clears q->registered for every queue before
 * this function runs, so iegd_submit_exec() will always encounter !q->registered
 * and call register_exec_queue() inline before sending ENABLE — closing the
 * ENABLE-race without any action needed in this path.
 *
 * Fences are left armed and complete normally when the replayed job writes
 * its seqno to GGTT and fires MI_USER_INTERRUPT.  inflight_jobs is not reset.
 * Any PIPE_CONTROL CS_STALL in the ring wrapper drains instantly on the fresh
 * GPU (no in-flight EU threads), so there is no risk of a stall-hang on replay.
 *
 * Queues that were banned (the hang culprit) are skipped — their fences were
 * already cancelled with -ECANCELED by ban_and_recover().
 *
 * Return: 0 on success, or a negative GGTT invalidation error. On error,
 * replay stops before submitting the affected queue; the caller must fail
 * recovery rather than resume normal submissions.
 */
int iegd_guc_replay_inflight(struct iegd_device *dev)
{
	struct iegd_exec_queue *q = NULL;
	int id = 0;
	int replayed = 0;
	int ret = 0;

	/*
	 * Iterate the IDR using the same lock-drop pattern as
	 * disarm_all_queues(): hold guc_id_lock only long enough to fetch
	 * the next queue and take a reference, then drop the lock before
	 * issuing blocking CT messages (register).  This avoids holding the
	 * global IDR lock across potentially slow GuC comms.
	 *
	 * Only in-flight queues (hw_seqno < pending_seqno) need action here.
	 * Idle queues are handled naturally: iegd_gt_bringup() step 7 cleared
	 * q->registered for all queues, so iegd_submit_exec() will re-register
	 * before sending ENABLE whenever the next job arrives.
	 */
	for (;;) {
		bool got_ref = false;

		oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
		q = oal_idr_get_next(&dev->guc.submission_state.exec_queue_lookup, &id);
		if (!q) {
			oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);
			break;
		}

		if (exec_queue_killed_or_banned_or_wedged(q)) {
			/*
			 * A banned queue is never replayed, and the reset has stopped its job, so that job's fence can
			 * never signal.  Cancel it (idempotent if hangcheck already did) so the job releases its
			 * references.  Take a queue reference and drop guc_id_lock first: cancelling can drop the last
			 * reference, whose release path takes guc_id_lock.
			 */
			if (exec_queue_banned(q) && oal_kref_get_unless_zero(&q->refcount)) {
				oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);
				iegd_hw_fence_cancel_ctx(&q->lrc[0].fence_ctx, -ECANCELED);
				iegd_exec_queue_put(q);
			} else {
				oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);
			}
			id++;
			continue;
		}

		got_ref = oal_kref_get_unless_zero(&q->refcount);
		oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

		if (got_ref) {
			u32 hw_seqno = 0;
			u32 pending = 0;

			oal_mutex_lock(&q->submit_lock);

			/*
			 * Re-read seqnos under submit_lock for a stable snapshot.
			 * iegd_submit_exec() also holds submit_lock while updating
			 * pending_seqno, so these values are now coherent.
			 */
			hw_seqno = iegd_lrc_seqno(&q->lrc[0]);
			pending = oal_read_once(q->hangcheck.pending_seqno);

			if (hw_seqno < pending) {
				/*
				 * Class A: in-flight work.  Clear stalled state —
				 * the ring is replayed from scratch on a fresh GPU
				 * so the previous stall observation is no longer
				 * meaningful.  pending_seqno is intentionally left
				 * unchanged: it still points at the seqno we expect
				 * the in-flight jobs to write.
				 */
				q->hangcheck.stalled = false;
				q->hangcheck.last_seqno = hw_seqno;

				/*
				 * Reset submission_enabled so submit_exec_queue()
				 * sends SCHED_CONTEXT_MODE_SET(ENABLE) to the fresh
				 * GuC rather than a bare KICK.  After a GT reset GuC
				 * has no knowledge of any context; register_exec_queue
				 * sends REGISTER_CONTEXT (acked) but does NOT send
				 * ENABLE.  If submission_enabled is left true,
				 * submit_exec_queue skips ENABLE and sends only a KICK,
				 * which GuC ignores for a context that is registered
				 * but not yet scheduled — resulting in a hang
				 * (start=0 hw=0 pending=N, hangcheck fires at 2 s).
				 */
				q->submission_enabled = false;

				/*
				 * Re-register the context with the fresh GuC, then
				 * replay by submitting the existing ring content.
				 * ring.tail was not reset, so submit_exec_queue()
				 * writes the saved tail into the LRC context register.
				 * The GPU loads the LRC (ring.head intact in pinned
				 * context pages) and executes from ring.head to
				 * ring.tail — identical to Xe's restore_replay path
				 * where emit_job() is skipped and submit_exec_queue()
				 * is called directly.
				 */
				ret = register_exec_queue(q);
				if (ret) {
					oal_mutex_unlock(&q->submit_lock);
					iegd_exec_queue_put(q);
					return ret;
				}
				submit_exec_queue(q);

				/*
				 * Re-arm the hangcheck timer so the replayed job is
				 * watched for completion.  iegd_hangcheck_arm() reuses
				 * next_seqno - 1 as pending_seqno (matching the
				 * in-flight seqno already set before the reset) and
				 * restarts the delayed-work timer.
				 */
				iegd_hangcheck_arm(q);
				replayed++;
			}

			oal_mutex_unlock(&q->submit_lock);
			iegd_exec_queue_put(q);
		}
		id++;
	}

	if (replayed) {
		INFO("iegd: GT reset recovery: replayed %d in-flight exec queue(s)\n", replayed);
	}
	return 0;
}

/**
 * iegd_guc_submit_init - Initialize the GuC submission state by allocating
 * necessary data structures for context ID management and execution queue
 * lookup
 * guc: IEGD GuC structure for which the submission state is to be initialized
 * Allocates a bitmap for managing multi-LRC context IDs, initializes an IDA
 * for single-LRC context IDs, and initializes an IDR for looking up exec
 * queues based on context IDs. Returns 0 on success or a negative error code
 * on failure.
 */
int iegd_guc_submit_init(struct iegd_guc *guc)
{
	guc->submission_state.ctx_ids_bitmap = oal_bitmap_zalloc(GUC_ID_NUMBER_MLRC, GFP_KERNEL);
	if (!guc->submission_state.ctx_ids_bitmap) {
		return -ENOMEM;
	}

	/*
	 * WQ_MEM_RECLAIM: completion may free pinned GPUVM pages on a reclaim
	 *                 path, so the worker must be runnable under memory
	 *                 pressure.
	 * WQ_UNBOUND:     any available CPU can pick up the worker (no CPU
	 *                 affinity pinning), keeping cleanup latency low on
	 *                 a busy system.
	 */
	guc->job_cleanup_wq = oal_alloc_workqueue("job_cleanup", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!guc->job_cleanup_wq) {
		oal_bitmap_free(guc->submission_state.ctx_ids_bitmap);
		guc->submission_state.ctx_ids_bitmap = NULL;
		return -ENOMEM;
	}

	oal_mutex_init(&guc->submission_state.guc_id_lock);
	oal_ida_init(&guc->submission_state.ctx_ids);
	oal_idr_init(&guc->submission_state.exec_queue_lookup);
	return 0;
}

/**
 * iegd_guc_submit_cleanup - Clean up the GuC submission state by releasing
 * resources associated with context ID management and execution queue lookup
 * guc: IEGD GuC structure for which the submission state is to be cleaned up
 * Frees the bitmap used for managing multi-LRC context IDs, destroys the IDA
 * used for single-LRC context IDs, and destroys the IDR used for looking up
 * exec queues based on context IDs.
 */
void iegd_guc_submit_fini(struct iegd_guc *guc)
{
	if (!guc->submission_state.ctx_ids_bitmap) {
		return;
	}

	if (guc->job_cleanup_wq) {
		oal_destroy_workqueue(guc->job_cleanup_wq);
		guc->job_cleanup_wq = NULL;
	}

	oal_mutex_destroy(&guc->submission_state.guc_id_lock);
	oal_bitmap_free(guc->submission_state.ctx_ids_bitmap);
	oal_ida_destroy(&guc->submission_state.ctx_ids);
	oal_idr_destroy(&guc->submission_state.exec_queue_lookup);
}
