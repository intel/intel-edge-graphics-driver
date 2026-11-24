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
#include "cmn_engine_regs.h"
#include "hangcheck.h"

static void exec_queue_async_destroy_work_fn(oal_work_t *work);

/**
 * iegd_exec_queue_create - Create an execution queue for a given hardware engine
 * @dev: The IEGD device
 * @iegd_priv: The file-private owner whose PPGTT backs the queue
 * hwe: The hardware engine to create the execution queue for
 * num_batchbuffers: The number of batchbuffers to support in the execution queue
 * Returns: A pointer to the created execution queue, or an error pointer on failure
 */
struct iegd_exec_queue *iegd_exec_queue_create(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
											   struct iegd_hw_engine *hwe, uint32_t num_batchbuffers)
{
	struct iegd_exec_queue *q = NULL;
	struct iegd_ppgtt *ppgtt = &iegd_priv->render->ppgtt;
	int i = 0;
	int err = 0;

	q = oal_zalloc(sizeof(*q) + (sizeof(struct iegd_lrc) * num_batchbuffers));
	if (!q) {
		return oal_err_ptr(-ENOMEM);
	}

	oal_kref_init(&q->refcount);
	file_priv_get(iegd_priv);
	q->iegd_priv = iegd_priv;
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

	oal_init_work(&q->destroy_work, exec_queue_async_destroy_work_fn);

	return q;

err_lrc_init:
	for (--i; i >= 0; i--) {
		iegd_lrc_fini(q->lrc + i);
	}
	oal_mutex_destroy(&q->submit_lock);
	oal_free(q);
	file_priv_put(iegd_priv);
	return oal_err_ptr(err);
}

static void exec_queue_release(oal_kref_t *kref)
{
	struct iegd_exec_queue *q = oal_container_of(kref, struct iegd_exec_queue, refcount);
	struct iegd_file_private *iegd_priv = q->iegd_priv;
	int i = 0;

	/*
	 * Remove any remaining exec_queue_idr slot. Normal queue destruction keeps
	 * it reserved until the last reference drains; file close may detach it
	 * earlier because no further userspace operation can use this file's IDR.
	 */
	if (iegd_priv) {
		oal_mutex_lock(&iegd_priv->render->exec_queue_lock);
		oal_idr_remove(&iegd_priv->render->exec_queue_idr, q->id);
		oal_mutex_unlock(&iegd_priv->render->exec_queue_lock);
	}

	iegd_hangcheck_disarm(q);

	/* Leave a teardown sentinel on the queue copy of the seqno-page VA.
	 * Already-armed fences snapshot user_seqno_va at submission time, so
	 * clearing q->seqno_kva here does not affect their completion writes. */
	q->seqno_kva = NULL;

	/* Drop queue-owned seqno GPUVM ref after seqno writes are disabled. */
	if (q->seqno_gpuvm) {
		iegd_gpuvm_put(q->seqno_gpuvm);
		q->seqno_gpuvm = NULL;
	}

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
	if (iegd_priv) {
		file_priv_put(iegd_priv);
	}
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
 * exec_queue_async_destroy_work_fn - Deferred exec-queue teardown worker.
 * @work: destroy_work embedded in struct iegd_exec_queue
 *
 * Runs the GuC context DISABLE/DEREGISTER (Phase 1, blocking CT round-trips +
 * SCHED_DONE wait, up to ~1 s) off the EXEC_QUEUE_DESTROY ioctl thread, then
 * drops the queue's reference.  Runs on the generic system workqueue and holds
 * a file_priv reference for its whole duration, in addition to the queue's
 * owner reference, so final ppgtt/CT teardown waits for this worker.
 */
static void exec_queue_async_destroy_work_fn(oal_work_t *work)
{
	struct iegd_exec_queue *q = oal_container_of(work, struct iegd_exec_queue, destroy_work);
	struct iegd_device *dev = q->dev;
	struct iegd_file_private *iegd_priv = q->iegd_priv;

	/* Serialize teardown with submissions that already passed the early gate. */
	oal_mutex_lock(&q->submit_lock);
	iegd_guc_exec_context_disable(q);
	oal_mutex_unlock(&q->submit_lock);
	iegd_exec_queue_destroy(q);

	/* Balances the file_priv_get() in iegd_exec_queue_destroy_ioctl().  Held
	 * across teardown so file_priv_fini() cannot free the ppgtt/IDR this
	 * worker touches until it completes. */
	file_priv_put(iegd_priv);

	/* Keep the device alive through queue release and file-private cleanup. */
	oal_atomic_dec(&dev->exec_queue_destroy_count);
	oal_wake_up_all(&dev->exec_queue_destroy_wq);
}

/**
 * iegd_exec_queue_destroy_work_drain - stop and drain async queue teardown
 * @dev: IEGD device being removed
 *
 * Prevents further destroy work from being queued and waits for accepted work
 * to finish before device resources are deinitialized.
 */
void iegd_exec_queue_destroy_work_drain(struct iegd_device *dev)
{
	oal_mutex_lock(&dev->exec_queue_destroy_lock);
	dev->exec_queue_destroy_stopping = true;
	oal_mutex_unlock(&dev->exec_queue_destroy_lock);

	while (oal_atomic_read(&dev->exec_queue_destroy_count)) {
		oal_wait_event_timeout(dev->exec_queue_destroy_wq, /* NOLINT(bugprone-assignment-in-if-condition) */
							   oal_atomic_read(&dev->exec_queue_destroy_count) == 0, oal_max_schedule_timeout);
	}
}

/**
 * iegd_exec_queue_lookup - look up an exec queue by handle and get a reference.
 * @iegd_priv:     per-file private data owning the IDR
 * @exec_queue_id: user-space handle
 *
 * Holds iegd_priv->render->exec_queue_lock across idr_find +
 * kref_get_unless_zero so that a concurrent EXEC_QUEUE_DESTROY cannot slip
 * between the two.  Returns NULL if the handle is unknown or the queue is
 * already gone.
 *
 * The caller must call iegd_exec_queue_put() when done.
 */
struct iegd_exec_queue *iegd_exec_queue_lookup(struct iegd_file_private *iegd_priv, uint32_t exec_queue_id)
{
	struct iegd_exec_queue *q = NULL;

	oal_mutex_lock(&iegd_priv->render->exec_queue_lock);
	q = oal_idr_find(&iegd_priv->render->exec_queue_idr, exec_queue_id);
	if (q && !oal_kref_get_unless_zero(&q->refcount)) {
		q = NULL;
	}
	oal_mutex_unlock(&iegd_priv->render->exec_queue_lock);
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

/* __weak fallback for iegd_exec_queue_init_seqno_page(): used when
 * IEGD_ENABLE_OPENGL_FEATURES=0, mirroring the display_dp_get_ops()/
 * display_hdmi_get_ops() and iegd_sysfs_init()/fini() pattern. The strong
 * definition lives in exec_queue_seqno.c. */
void __weak iegd_exec_queue_init_seqno_page(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
											struct iegd_exec_queue *q, struct iegd_exec_queue_create *args)
{
	args->seqno_bo_handle = 0;
	args->seqno_global_handle = 0;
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
	if ((unsigned int)oal_atomic_inc_return(&iegd_priv->render->exec_queue_count) > IEGD_MAX_EXEC_QUEUES_PER_CONTEXT) {
		oal_atomic_dec(&iegd_priv->render->exec_queue_count);
		ERR("iegd: per-context exec queue limit (%u) reached\n", IEGD_MAX_EXEC_QUEUES_PER_CONTEXT);
		return -EMFILE;
	}

	q = iegd_exec_queue_create(dev, iegd_priv, hwe, args->num_batchbuffers);
	if (oal_is_err(q)) {
		oal_atomic_dec(&iegd_priv->render->exec_queue_count);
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
	oal_mutex_lock(&iegd_priv->render->exec_queue_lock);
	ret = oal_idr_alloc(&iegd_priv->render->exec_queue_idr, NULL, 1, 0, GFP_NOWAIT);
	if (ret < 0) {
		oal_mutex_unlock(&iegd_priv->render->exec_queue_lock);
		oal_atomic_dec(&iegd_priv->render->exec_queue_count);
		iegd_exec_queue_destroy(q);
		return ret;
	}
	q->id = (u32)ret;
	oal_idr_replace(&iegd_priv->render->exec_queue_idr, q, ret);
	args->exec_queue_id = ret;
	iegd_exec_queue_init_seqno_page(dev, iegd_priv, q, args);
	oal_mutex_unlock(&iegd_priv->render->exec_queue_lock);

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

	oal_mutex_lock(&dev->exec_queue_destroy_lock);
	if (dev->exec_queue_destroy_stopping) {
		oal_mutex_unlock(&dev->exec_queue_destroy_lock);
		return -ENODEV;
	}

	/*
	 * Keep the queue in the IDR (marked banned) so its exec_queue_id cannot be
	 * recycled while in-flight jobs still reference it.  A pending job holds a
	 * kref, deferring exec_queue_release() — which frees the IDR slot — until the
	 * job's fence signals.  WAIT_SEQNO still resolves the banned queue and
	 * reports its true drain status; EXEC is rejected via the banned flag.
	 */
	oal_mutex_lock(&iegd_priv->render->exec_queue_lock);
	q = oal_idr_find(&iegd_priv->render->exec_queue_idr, args->exec_queue_id);
	if (!q || exec_queue_banned(q)) {
		oal_mutex_unlock(&iegd_priv->render->exec_queue_lock);
		oal_mutex_unlock(&dev->exec_queue_destroy_lock);
		return -EINVAL;
	}
	set_exec_queue_banned(q);
	q->destroy_work_queued = true;
	oal_wake_up_all(&q->inflight_wq);
	oal_mutex_unlock(&iegd_priv->render->exec_queue_lock);

	oal_atomic_dec(&iegd_priv->render->exec_queue_count);
	/*
	 * Defer the GuC context teardown (DISABLE + DEREGISTER, blocking CT
	 * round-trips + SCHED_DONE wait, up to ~1 s) to a generic system-wq
	 * worker so this ioctl returns immediately.  glmark2 destroys+recreates
	 * its EGL context (and thus these exec queues) at every scene transition;
	 * a synchronous teardown froze the display for ~1 s each time.  Teardown
	 * is non-critical and runs lazily; the queue stays banned in the IDR and
	 * keeps its own reference until the worker runs, so its exec_queue_id
	 * cannot be recycled early.  Mirrors xe's async teardown.
	 *
	 * Hold a file_priv reference across async teardown so final file cleanup
	 * cannot race this worker. The queue also owns a file_priv reference through
	 * exec_queue_release().
	 */
	file_priv_get(iegd_priv);
	oal_atomic_inc(&dev->exec_queue_destroy_count);
	oal_schedule_work(&q->destroy_work);
	oal_mutex_unlock(&dev->exec_queue_destroy_lock);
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
	if (err) {
		iegd_exec_queue_put(q);
		return err;
	}

	iegd_exec_queue_put(q);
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
	 * The queue reference keeps lrc->buf (and therefore seqno_va) alive
	 * for the entire duration of the wait even if a concurrent
	 * EXEC_QUEUE_DESTROY fires while we are sleeping.
	 */
	ret = iegd_fence_wait(fence, &args->timeout_ns);
	iegd_exec_queue_put(q);
	return (int)ret;
}
