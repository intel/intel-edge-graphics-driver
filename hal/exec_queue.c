/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "vam.h"
#include "ggtt.h"
#include "exec_queue.h"
#include "exec_internal.h"
#include "buffer.h"
#include "iegd.h"
#include "file_priv.h"
#include "xe_engine_regs.h"
#include "hangcheck.h"

/**
 * iegd_exec_queue_create - Create an execution queue for a given hardware engine
 * @dev: The IEGD device
 * hwe: The hardware engine to create the execution queue for
 * ppgtt: The per-process GTT to use for batchbuffer address translation
 * num_batchbuffers: The number of batchbuffers to support in the execution queue
 * Returns: A pointer to the created execution queue, or an error pointer on failure
 */
struct iegd_exec_queue *iegd_exec_queue_create(struct iegd_device *dev, struct iegd_hw_engine *hwe,
											   struct iegd_ppgtt *ppgtt, uint32_t num_batchbuffers)
{
	struct iegd_exec_queue *q = NULL;
	int i = 0;
	int err = 0;

	q = oal_zalloc(sizeof(*q) + (sizeof(struct iegd_lrc) * num_batchbuffers));
	if (!q) {
		return oal_err_ptr(-ENOMEM);
	}

	oal_kref_init(&q->refcount);
	oal_mutex_init(&q->submit_lock);
	oal_atomic_set(&q->inflight_jobs, 0);
	oal_init_waitqueue_head(&q->inflight_wq);
	q->num_batchbuffers = num_batchbuffers;
	q->dev = dev;
	q->hwe = hwe;
	q->guc = &dev->guc;
	q->engine_class = hwe->class;

	for (i = 0; i < num_batchbuffers; i++) {
		err = iegd_lrc_init(q->lrc + i, hwe, ppgtt, SZ_16K);
		if (err) {
			goto err_lrc_init;
		}
	}

	err = iegd_guc_exec_context_create(q);
	if (err) {
		goto err_lrc_init;
	}

	q->sched_props.timeslice_us = GUC_CONTEXT_POLICIES_KLV_TIMESLICE_US_DEFAULT;
	q->sched_props.preempt_timeout_us = GUC_CONTEXT_POLICIES_KLV_PREEMPT_TIMEOUT_US_DEFAULT;
	q->sched_props.guc_priority = GUC_CLIENT_PRIORITY_KMD_NORMAL;

	iegd_hangcheck_init(q);

	return q;

err_lrc_init:
	for (--i; i >= 0; i--) {
		iegd_lrc_fini(q->lrc + i);
	}
	oal_mutex_destroy(&q->submit_lock);
	oal_free(q);
	return oal_err_ptr(err);
}

static void exec_queue_release(oal_kref_t *kref)
{
	struct iegd_exec_queue *q = oal_container_of(kref, struct iegd_exec_queue, refcount);
	int i = 0;

	iegd_hangcheck_disarm(q);

	/*
	 * DISABLE + DEREGISTER must be sent while the LRC is still mapped in
	 * the GGTT.  The GuC firmware accesses the LRC descriptor during
	 * context teardown; freeing the LRC first causes a GuC fault.
	 * iegd_guc_exec_context_disable() sends Phase 1 (CT commands only);
	 * iegd_guc_exec_context_destroy() runs Phase 2 (ctx_id release + free)
	 * here at last-kref time when no other users can reach q->gctx.
	 */
	iegd_guc_exec_context_disable(q);
	iegd_guc_exec_context_destroy(q);

	for (i = 0; i < q->num_batchbuffers; i++) {
		iegd_lrc_fini(q->lrc + i);
	}

	oal_mutex_destroy(&q->submit_lock);
	oal_free(q);
}

/**
 * iegd_exec_queue_get - acquire a reference to an exec queue.
 * @q: the exec queue
 */
void iegd_exec_queue_get(struct iegd_exec_queue *q) { oal_kref_get(&q->refcount); }

/**
 * iegd_exec_queue_put - release a reference to an exec queue.
 * @q: the exec queue
 *
 * Tears down the LRCs and frees @q when the last reference is dropped.
 */
void iegd_exec_queue_put(struct iegd_exec_queue *q) { oal_kref_put(&q->refcount, exec_queue_release); }

/**
 * iegd_exec_queue_destroy - Destroy an execution queue and free its resources.
 * @q: The execution queue to destroy
 *
 * Drops the reference that was held by the IDR.  If a concurrent
 * WAIT_SEQNO holds its own reference the actual teardown is deferred
 * until that reference is released.
 */
void iegd_exec_queue_destroy(struct iegd_exec_queue *q) { iegd_exec_queue_put(q); }

/**
 * iegd_exec_queue_lookup - look up an exec queue by handle and get a reference.
 * @iegd_priv:     per-file private data owning the IDR
 * @exec_queue_id: user-space handle
 *
 * Holds iegd_priv->exec_queue_lock across idr_find + kref_get_unless_zero so
 * that a concurrent EXEC_QUEUE_DESTROY cannot slip between the two.
 * Returns NULL if the handle is unknown or the queue is already gone.
 *
 * The caller must call iegd_exec_queue_put() when done.
 */
struct iegd_exec_queue *iegd_exec_queue_lookup(struct iegd_file_private *iegd_priv, uint32_t exec_queue_id)
{
	struct iegd_exec_queue *q = NULL;

	oal_mutex_lock(&iegd_priv->exec_queue_lock);
	q = oal_idr_find(&iegd_priv->exec_queue_idr, exec_queue_id);
	if (q && !oal_kref_get_unless_zero(&q->refcount)) {
		q = NULL;
	}
	oal_mutex_unlock(&iegd_priv->exec_queue_lock);
	return q;
}

/**
 * iegd_hw_engine_lookup - Look up or create a hardware engine context for a
 * given engine class
 * @dev: The IEGD device
 * @engine_class: The class of the hardware engine to look up (e.g., render, blitter)
 * Returns: A pointer to the hardware engine context, or NULL if the engine
 * class is invalid
 */
static struct iegd_hw_engine *iegd_hw_engine_lookup(struct iegd_device *dev, uint32_t engine_class)
{
	if (engine_class >= IEGD_ENGINE_CLASS_MAX) {
		return NULL;
	}

	return dev->hw_engines[engine_class];
}

/**
 * iegd_exec_queue_create_ioctl - IOCTL handler to create an execution queue
 * for a given hardware engine
 * @dev: The IEGD device
 * @data: Pointer to the IOCTL argument structure containing the engine class
 * and number of batchbuffers
 * @iegd_priv: Per-file private data for the calling process
 *
 * Returns: 0 on success, or a negative error code on failure
 */
int iegd_exec_queue_create_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv)
{
	struct iegd_exec_queue_create *args = data;
	struct iegd_exec_queue *q = NULL;
	struct iegd_hw_engine *hwe = NULL;
	int ret = 0;

	hwe = iegd_hw_engine_lookup(dev, args->engine_class);
	if (!hwe) {
		return -EINVAL;
	}

	if (args->num_batchbuffers == 0 || args->num_batchbuffers > IEGD_HW_ENGINE_MAX_INSTANCE) {
		return -EINVAL;
	}

	/*
	 * Parallel (multi-batch) submission via the GuC workqueue requires
	 * multiple physical engine instances of the same class.  Render (RCS)
	 * has only one instance on all supported platforms, so reject width > 1
	 * here the same way xe rejects it — returning -EINVAL — rather than
	 * letting the GuC reject it later with INVALID_CONTEXT (0x104).
	 *
	 * Blitter (BCS0-8) has up to 9 instances and may support parallel
	 * submission in the future once the rest of the MLRC path is wired up.
	 */
	if (args->num_batchbuffers > 1 && hwe->class == IEGD_ENGINE_CLASS_RENDER) {
		return -EINVAL;
	}

	/* Validate and map priority to GuC-native value. */
	if (args->priority > IEGD_EXEC_QUEUE_PRIORITY_MAX) {
		return -EINVAL;
	}
	if (args->priority == IEGD_EXEC_QUEUE_PRIORITY_HIGH && !oal_capable(OAL_CAP_SYS_NICE)) {
		return -EPERM;
	}

	/*
	 * Atomically increment and check so concurrent creates cannot race
	 * past the per-context cap (TOCTOU-safe).
	 */
	if ((unsigned int)oal_atomic_inc_return(&iegd_priv->exec_queue_count) > IEGD_MAX_EXEC_QUEUES_PER_CONTEXT) {
		oal_atomic_dec(&iegd_priv->exec_queue_count);
		ERR("iegd: per-context exec queue limit (%u) reached\n", IEGD_MAX_EXEC_QUEUES_PER_CONTEXT);
		return -EMFILE;
	}

	q = iegd_exec_queue_create(dev, hwe, &iegd_priv->ppgtt, args->num_batchbuffers);
	if (oal_is_err(q)) {
		oal_atomic_dec(&iegd_priv->exec_queue_count);
		return (int)oal_ptr_err(q);
	}

	if (args->priority == IEGD_EXEC_QUEUE_PRIORITY_HIGH) {
		q->sched_props.guc_priority = GUC_CLIENT_PRIORITY_KMD_HIGH;
	}

	/*
	 * Hold exec_queue_lock across alloc+replace+id assignment so that
	 * concurrent CREATE_EXEC_QUEUE calls on the same file cannot
	 * race to the same IDR slot.
	 */
	oal_mutex_lock(&iegd_priv->exec_queue_lock);
	ret = oal_idr_alloc(&iegd_priv->exec_queue_idr, NULL, 1, 0, GFP_NOWAIT);
	if (ret < 0) {
		oal_mutex_unlock(&iegd_priv->exec_queue_lock);
		oal_atomic_dec(&iegd_priv->exec_queue_count);
		iegd_exec_queue_destroy(q);
		return ret;
	}
	oal_idr_replace(&iegd_priv->exec_queue_idr, q, ret);
	args->exec_queue_id = ret;
	oal_mutex_unlock(&iegd_priv->exec_queue_lock);
	return 0;
}

/**
 * iegd_exec_queue_destroy_ioctl - IOCTL handler to destroy an execution queue
 * for a given execution queue ID
 * @dev: The IEGD device
 * @data: Pointer to the IOCTL argument structure containing the execution queue ID
 * @iegd_priv: Per-file private data for the calling process
 *
 * Returns: 0 on success, or a negative error code on failure
 */
int iegd_exec_queue_destroy_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv)
{
	struct iegd_exec_queue_destroy *args = data;
	struct iegd_exec_queue *q = NULL;

	/*
	 * Remove from the IDR under the lock so that concurrent lookups
	 * either see the queue and get a reference, or see nothing.  After
	 * idr_remove the queue is invisible to new lookups; the actual
	 * teardown is deferred to when the last reference is dropped.
	 */
	oal_mutex_lock(&iegd_priv->exec_queue_lock);
	q = oal_idr_remove(&iegd_priv->exec_queue_idr, args->exec_queue_id);
	oal_mutex_unlock(&iegd_priv->exec_queue_lock);
	if (!q) {
		return -EINVAL;
	}

	oal_atomic_dec(&iegd_priv->exec_queue_count);
	/*
	 * Send DISABLE + DEREGISTER eagerly while the LRC is live in the
	 * GGTT.  A pending job holds a kref on q, deferring exec_queue_release
	 * until that job's fence signals — potentially into the next test.
	 * Without this, the recycled ctx_id stays registered in GuC and
	 * REGISTER_CONTEXT fails with 0x101, leaving the new context silent.
	 *
	 * Only Phase 1 (CT commands) is called here; Phase 2 (ctx_id release
	 * + q->gctx free) remains in exec_queue_release() at last-kref time,
	 * preventing UAF of q->gctx by concurrent submission paths.
	 */
	iegd_guc_exec_context_disable(q);
	iegd_exec_queue_destroy(q);
	return 0;
}

/**
 * iegd_exec_batchbuffer_ioctl - IOCTL handler to execute a batchbuffer on a
 * given execution queue
 * @dev: The IEGD device
 * @data: Pointer to the IOCTL argument structure containing the execution
 * queue ID and batchbuffer details
 * @iegd_priv: Per-file private data for the calling process
 *
 * Returns: 0 on success, or a negative error code on failure
 */
int iegd_exec_batchbuffer_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv)
{
	struct iegd_exec_batchbuffer *args = data;
	struct iegd_exec_queue *q = NULL;
	int err = 0;

	q = iegd_exec_queue_lookup(iegd_priv, args->exec_queue_id);
	if (!q) {
		return -EINVAL;
	}

	if (args->num_batchbuffers != q->num_batchbuffers) {
		iegd_exec_queue_put(q);
		return -EINVAL;
	}

	err = iegd_guc_exec_batchbuffer(q, iegd_priv, args);
	iegd_exec_queue_put(q);
	if (err) {
		return err;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* iegd_wait_seqno_ioctl                                               */
/* ------------------------------------------------------------------ */

/**
 * iegd_wait_seqno_ioctl - wait for a previously submitted job to complete.
 * @dev:  IEGD device
 * @data: pointer to struct iegd_wait_seqno (in/out)
 * @iegd_priv: per-file private data for the calling process
 *
 * Looks up the exec queue identified by @args->exec_queue_id, constructs a
 * fence for the requested @args->seqno, and delegates the actual wait to
 * iegd_fence_wait().
 *
 * @args->timeout_ns:
 *   < 0  wait indefinitely
 *   = 0  non-blocking poll
 *   > 0  relative timeout in nanoseconds; updated with remaining time on return.
 *
 * Returns 0 on success, -ETIME on timeout, -ERESTARTSYS on signal,
 * or a negative error code on invalid arguments.
 */
int iegd_wait_seqno_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv)
{
	struct iegd_wait_seqno *args = data;
	struct iegd_exec_queue *q = NULL;
	struct iegd_hw_fence *fence = NULL;
	long ret = 0;

	/*
	 * Seqno 0 is reserved as "not yet written" (the PPHWSP slot is zeroed
	 * at LRC creation time and the fence counter starts at
	 * IEGD_FENCE_INITIAL_SEQNO == 1).  Waiting for 0 would always succeed
	 * immediately via the fast path, masking a missing submission.
	 */
	if (!args->seqno) {
		return -EINVAL;
	}

	q = iegd_exec_queue_lookup(iegd_priv, args->exec_queue_id);
	if (!q) {
		return -EINVAL;
	}

	/*
	 * Fast path: check whether the GPU has already written a seqno >=
	 * the requested value to the LRC PPHWSP.  Use signed subtraction for
	 * u32 wraparound safety (same as hw_seqno_passed()).
	 *
	 * For a pure poll (timeout_ns == 0) there is nothing to wait for, so
	 * return here either way — success if already past, -ETIME otherwise.
	 * This avoids allocating a fence only for iegd_fence_wait() to free
	 * it immediately on its own poll fast-path.
	 */
	if ((s32)(iegd_lrc_seqno(&q->lrc[0]) - args->seqno) >= 0) {
		iegd_exec_queue_put(q);
		return 0;
	}
	if (args->timeout_ns == 0) {
		iegd_exec_queue_put(q);
		return -ETIME;
	}

	fence = iegd_hw_fence_alloc();
	if (!fence) {
		iegd_exec_queue_put(q);
		return -ENOMEM;
	}

	/*
	 * Initialise the fence with the caller's seqno directly.  Using
	 * iegd_hw_fence_init_for_wait() avoids touching
	 * q->lrc->fence_ctx.next_seqno, which would waste a submission slot
	 * and race with any concurrent submitter on this exec queue.
	 */
	iegd_hw_fence_init_for_wait(fence, &q->lrc->fence_ctx, args->seqno);

	/*
	 * The queue reference keeps lrc->bo (and therefore seqno_va) alive
	 * for the entire duration of the wait even if a concurrent
	 * EXEC_QUEUE_DESTROY fires while we are sleeping.
	 */
	ret = iegd_fence_wait(fence, &args->timeout_ns);
	iegd_exec_queue_put(q);
	return (int)ret;
}
