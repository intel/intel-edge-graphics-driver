// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * IEGD hardware fence implementation.
 *
 * Mirrors xe_hw_fence.c but without dma_fence.  The blocking wait helper
 * iegd_fence_wait() uses a wait_queue; the core signaling path does not.
 *
 * Signaling path:
 *   GT IRQ handler
 *     -> iegd_hw_fence_irq_run(&hwe->fence_irq)
 *          -> irq_work_queue(&irq->work)
 *               -> hw_fence_irq_run_cb()           [irq_work context]
 *                    -> fence_signal_locked()       [under irq->lock]
 *                         -> cb->func()             [per registered callback]
 *
 * All fence state transitions are serialised by iegd_hw_fence_irq.lock.
 * iegd_hw_fence_is_signaled() is safe to call locklessly.
 */

#include "oal.h"
#include "hw_fence.h"

/* ------------------------------------------------------------------ *
 * Internal helpers                                                    *
 * ------------------------------------------------------------------ */

/*
 * Polling interval for the interrupt-loss recovery fallback in
 * iegd_fence_wait().  After each slice, hw_seqno_passed() is checked
 * directly so a dropped MI_USER_INTERRUPT does not stall the caller
 * for the full user-supplied timeout.
 */
#define FENCE_POLL_INTERVAL_MS 100UL

/*
 * hw_seqno_passed - check whether the GPU has written at least @fence->seqno
 * to the LRC PPHWSP seqno slot.
 *
 * Reads the slot with READ_ONCE to prevent the compiler from coalescing
 * repeated reads across the polling loop.
 *
 * Use a signed-subtraction comparison so the check is correct across u32
 * wraparound: (s32)(hw - expected) >= 0 is true iff hw is within [expected,
 * expected + 2^31 - 1] mod 2^32.  More than 2^31 fences in flight at once
 * is impossible in practice.
 */
static bool hw_seqno_passed(struct iegd_hw_fence *fence)
{
	u32 hw_seqno = oal_read_once(*(u32 *)fence->seqno_va);

	return (s32)(hw_seqno - fence->seqno) >= 0;
}

/*
 * fence_signal_locked - mark @fence as done and fire all registered callbacks.
 *
 * Caller must hold irq->lock.  Idempotent: a second call on an already
 * signaled fence is a no-op.
 *
 * Removes the fence from the pending list, invokes all callbacks, then drops
 * the pending-list reference that was acquired in iegd_hw_fence_arm().
 */
static void fence_signal_locked(struct iegd_hw_fence *fence)
{
	struct iegd_hw_fence_cb *cb = NULL, *next = NULL;

	if (fence->signaled) {
		return;
	}

	fence->signaled = true;
	oal_list_del_init(&fence->irq_link);

	/* Update the per-queue userspace seqno page so iris userspace can check
	 * GPU completion with a zero-syscall volatile memory read instead of
	 * issuing IEGD_IOCTL_WAIT_SEQNO(timeout=0).  Equivalent to Xe user fence
	 * writes.  Written under irq->lock for ordering with iegd_bo_is_busy(). */
	if (fence->user_seqno_va) {
		oal_write_once(*fence->user_seqno_va, fence->seqno);
	}

	oal_list_for_each_entry_safe(cb, next, &fence->cb_list, node)
	{
		oal_list_del_init(&cb->node);
		cb->func(cb);
	}

	/* Drop the pending-list reference acquired in iegd_hw_fence_arm(). */
	iegd_hw_fence_put(fence);
}

/* ------------------------------------------------------------------ *
 * irq_work bottom-half                                                *
 * ------------------------------------------------------------------ */

static void hw_fence_irq_run_cb(oal_irq_work_t *work)
{
	struct iegd_hw_fence_irq *irq = oal_container_of(work, struct iegd_hw_fence_irq, work);
	struct iegd_hw_fence *fence = NULL, *next = NULL;
	unsigned long flags = 0;

	oal_spin_lock_irqsave(&irq->lock, flags);
	if (irq->enabled) {
		oal_list_for_each_entry_safe(fence, next, &irq->pending, irq_link)
		{
			if (hw_seqno_passed(fence)) {
				fence_signal_locked(fence);
			}
		}
	}
	oal_spin_unlock_irqrestore(&irq->lock, flags);
}

/* ------------------------------------------------------------------ *
 * iegd_hw_fence_irq                                                   *
 * ------------------------------------------------------------------ */

/**
 * iegd_hw_fence_irq_init - initialise a per-engine-class IRQ handler.
 * @irq: handler to initialise
 */
void iegd_hw_fence_irq_init(struct iegd_hw_fence_irq *irq)
{
	oal_spin_lock_init(&irq->lock);
	oal_init_irq_work(&irq->work, hw_fence_irq_run_cb);
	oal_init_list_head(&irq->pending);
	irq->enabled = true;
}

/**
 * iegd_hw_fence_irq_finish - drain and disable a per-engine-class IRQ handler.
 * @irq: handler to shut down
 *
 * Signals all remaining pending fences so their callbacks fire and
 * references are dropped, then marks the handler disabled.  Calls
 * oal_irq_work_sync() before returning so that any hw_fence_irq_run_cb()
 * invocation that was already queued by iegd_hw_fence_irq_run() runs to
 * completion before the caller can free the containing struct.  Without
 * this sync, engine teardown can free the iegd_hw_fence_irq while the
 * irq_work bottom-half still holds a pointer to it.
 */
void iegd_hw_fence_irq_finish(struct iegd_hw_fence_irq *irq)
{
	struct iegd_hw_fence *fence = NULL, *next = NULL;
	unsigned long flags = 0;

	oal_spin_lock_irqsave(&irq->lock, flags);
	irq->enabled = false;
	oal_list_for_each_entry_safe(fence, next, &irq->pending, irq_link) { fence_signal_locked(fence); }
	oal_spin_unlock_irqrestore(&irq->lock, flags);

	/*
	 * Wait for any hw_fence_irq_run_cb() that was already queued before
	 * we set enabled=false to finish executing.  After this returns no
	 * further invocation can touch irq: the pending list is empty so
	 * iegd_hw_fence_irq_run() has nothing to signal, and the GT IRQ for
	 * this engine is disabled by the caller before teardown.
	 */
	oal_irq_work_sync(&irq->work);
}

/**
 * iegd_hw_fence_irq_run - schedule the irq_work bottom-half.
 * @irq: handler to schedule
 *
 * Called from the GT IRQ handler (hard IRQ context) when
 * MI_USER_INTERRUPT fires.  The actual fence scanning runs in irq_work
 * context, which is safe to call oal_kref_put from.  oal_zalloc (GFP_KERNEL)
 * must never be called from this path; fence allocation happens earlier in
 * process context via iegd_hw_fence_alloc().
 */
void iegd_hw_fence_irq_run(struct iegd_hw_fence_irq *irq) { oal_irq_work_queue(&irq->work); }

/**
 * iegd_hw_fence_cancel_ctx - signal all pending fences on @ctx with @err.
 * @ctx: per-LRC fence context whose pending fences should be cancelled
 * @err: errno to record on each fence (e.g. -ECANCELED)
 *
 * Called from the hangcheck banning path so userspace waiters on the
 * banned queue's WAIT_SEQNO ioctl wake up immediately with @err instead
 * of blocking for the full ioctl timeout.
 *
 * Fences are identified by matching @ctx->seqno_va — every fence created
 * from this ctx (via iegd_hw_fence_init/_for_wait) inherits that VA.
 * Walks the shared per-engine-class pending list under irq->lock and
 * calls fence_signal_locked() with fence->error pre-set.
 */
void iegd_hw_fence_cancel_ctx(struct iegd_hw_fence_ctx *ctx, int err)
{
	struct iegd_hw_fence_irq *irq = ctx->irq;
	struct iegd_hw_fence *fence = NULL, *next = NULL;
	unsigned long flags = 0;

	oal_spin_lock_irqsave(&irq->lock, flags);
	oal_list_for_each_entry_safe(fence, next, &irq->pending, irq_link)
	{
		if (fence->seqno_va != ctx->seqno_va || fence->signaled) {
			continue;
		}
		fence->error = err;
		fence_signal_locked(fence);
	}
	oal_spin_unlock_irqrestore(&irq->lock, flags);
}

/* ------------------------------------------------------------------ *
 * iegd_hw_fence_ctx                                                   *
 * ------------------------------------------------------------------ */

/**
 * iegd_hw_fence_ctx_init - initialise a per-LRC fence context.
 * @ctx:      context to initialise
 * @dev:      IEGD device
 * @irq:      engine-class IRQ handler
 * @seqno_va: CPU VA of the u32 seqno slot in the LRC PPHWSP
 * @name:     human-readable engine name (e.g. "RCS0")
 */
void iegd_hw_fence_ctx_init(struct iegd_hw_fence_ctx *ctx, struct iegd_device *dev, struct iegd_hw_fence_irq *irq,
							void *seqno_va, const char *name)
{
	ctx->dev = dev;
	ctx->irq = irq;
	ctx->seqno_va = seqno_va;
	ctx->next_seqno = IEGD_FENCE_INITIAL_SEQNO;
	strscpy(ctx->name, name, sizeof(ctx->name));
}

/* ------------------------------------------------------------------ *
 * iegd_hw_fence lifecycle                                             *
 * ------------------------------------------------------------------ */
static void fence_release(oal_kref_t *kref)
{
	struct iegd_hw_fence *fence = oal_container_of(kref, struct iegd_hw_fence, kref);

	oal_warn_on(!oal_list_empty(&fence->irq_link));
	oal_warn_on(!oal_list_empty(&fence->cb_list));
	oal_free(fence);
}

/**
 * iegd_hw_fence_alloc - allocate an uninitialised hardware fence.
 *
 * Returns an oal_zalloc'd fence or NULL on OOM.  The caller must call
 * iegd_hw_fence_init() before using the fence.
 */
struct iegd_hw_fence *iegd_hw_fence_alloc(void) { return oal_zalloc(sizeof(struct iegd_hw_fence)); }

static void hw_fence_init_common(struct iegd_hw_fence *fence, struct iegd_hw_fence_ctx *ctx, u32 seqno)
{
	oal_kref_init(&fence->kref);
	fence->lock = &ctx->irq->lock;
	fence->seqno = seqno;
	fence->seqno_va = ctx->seqno_va;
	oal_init_list_head(&fence->irq_link);
	oal_init_list_head(&fence->cb_list);
	fence->signaled = false;
	fence->error = 0;
	strscpy(fence->name, ctx->name, sizeof(fence->name));
}

/**
 * iegd_hw_fence_init - initialise an allocated hardware fence.
 * @fence: fence to initialise (from iegd_hw_fence_alloc())
 * @ctx:   per-LRC context that owns this fence
 *
 * Assigns the next seqno from @ctx, reads the PPHWSP seqno VA from
 * @ctx->seqno_va for polling, and sets the initial refcount to 1.
 *
 * The fence is not yet on any pending list.  Call iegd_hw_fence_arm() after
 * the ring commands that will write this seqno have been emitted.
 */
void iegd_hw_fence_init(struct iegd_hw_fence *fence, struct iegd_hw_fence_ctx *ctx)
{
	u32 seqno = ctx->next_seqno++;

	/* Skip 0 on wrap: seqno 0 is reserved for "not yet written" (zeroed PPHWSP). */
	if (ctx->next_seqno == 0) {
		ctx->next_seqno = IEGD_FENCE_INITIAL_SEQNO;
	}
	hw_fence_init_common(fence, ctx, seqno);
}

/**
 * iegd_hw_fence_init_for_wait - initialise a fence for use in WAIT_SEQNO.
 * @fence:  fence to initialise (from iegd_hw_fence_alloc())
 * @ctx:    per-LRC fence context to borrow IRQ handler and seqno VA from
 * @seqno:  the completion seqno to wait for
 *
 * Like iegd_hw_fence_init() but takes an explicit @seqno instead of
 * consuming ctx->next_seqno.  Use this on the wait path where the seqno
 * was assigned by a prior submission — bumping next_seqno here would waste
 * a counter slot and race with concurrent submitters.
 *
 * The fence must not be armed; only iegd_fence_wait() and
 * iegd_hw_fence_put() should be called on it.
 */
void iegd_hw_fence_init_for_wait(struct iegd_hw_fence *fence, struct iegd_hw_fence_ctx *ctx, u32 seqno)
{
	hw_fence_init_common(fence, ctx, seqno);
}

/**
 * iegd_hw_fence_arm - add the fence to the pending list for IRQ-driven signaling.
 * @fence: initialised fence to arm
 *
 * Acquires a reference for the pending list entry.  If the GPU has already
 * written the seqno (race between fast GPU and slow CPU), the irq_work is
 * queued immediately so the fence is signaled without waiting for the next IRQ.
 *
 * Must be called after iegd_hw_fence_init() and after emitting the ring
 * commands that write this fence's seqno to the PPHWSP, but before calling
 * submit_exec_queue() to kick the GPU.
 */
void iegd_hw_fence_arm(struct iegd_hw_fence *fence)
{
	struct iegd_hw_fence_irq *irq = oal_container_of(fence->lock, struct iegd_hw_fence_irq, lock);
	unsigned long flags = 0;

	iegd_hw_fence_get(fence); /* pending-list reference */

	oal_spin_lock_irqsave(&irq->lock, flags);
	oal_list_add_tail(&fence->irq_link, &irq->pending);
	oal_spin_unlock_irqrestore(&irq->lock, flags);

	/* HW may have already written the seqno if the ring was pre-loaded. */
	if (hw_seqno_passed(fence)) {
		iegd_hw_fence_irq_run(irq);
	}
}

/**
 * iegd_hw_fence_get - increment the fence reference count.
 * @fence: fence to reference
 */
void iegd_hw_fence_get(struct iegd_hw_fence *fence) { oal_kref_get(&fence->kref); }

/**
 * iegd_hw_fence_put - decrement the fence reference count.
 * @fence: fence to release
 *
 * Frees the fence when the last reference is dropped.
 */
void iegd_hw_fence_put(struct iegd_hw_fence *fence) { oal_kref_put(&fence->kref, fence_release); }

/* ------------------------------------------------------------------ *
 * Fence state queries                                                  *
 * ------------------------------------------------------------------ */

/**
 * iegd_hw_fence_is_signaled - check whether a fence has completed.
 * @fence: fence to query
 *
 * Lock-free.  Checks the software @signaled flag first (set by the irq_work),
 * then falls back to a direct READ_ONCE of the PPHWSP seqno slot for the case
 * where the irq_work has not yet run after the GPU wrote the seqno.
 *
 * Safe to call from any context, including the polling loop in the ioctl path.
 */
bool iegd_hw_fence_is_signaled(struct iegd_hw_fence *fence)
{
	if (oal_read_once(fence->signaled)) {
		return true;
	}

	return hw_seqno_passed(fence);
}

/* ------------------------------------------------------------------ *
 * Callback registration                                               *
 * ------------------------------------------------------------------ */

/**
 * iegd_hw_fence_add_callback - register a completion callback on a fence.
 * @fence: fence to watch
 * @cb:    callback node to register (caller-allocated)
 * @func:  function to call when the fence is signaled
 *
 * If the fence is already signaled at call time, @func is invoked before
 * this function returns and 1 is returned.  Otherwise the callback is
 * queued and 0 is returned; @func will be called from irq_work context
 * with irq->lock held when the fence is eventually signaled.
 *
 * In both cases @func is called with irq->lock held, so the locking
 * contract is identical to the normal signaling path.
 *
 * Returns 0 if the callback was queued, 1 if it fired immediately.
 */
int iegd_hw_fence_add_callback(struct iegd_hw_fence *fence, struct iegd_hw_fence_cb *cb,
							   void (*func)(struct iegd_hw_fence_cb *))
{
	unsigned long flags = 0;
	int ret = 0;

	cb->func = func;
	oal_init_list_head(&cb->node);

	oal_spin_lock_irqsave(fence->lock, flags);
	if (fence->signaled) {
		ret = 1;
		func(cb);
	} else {
		oal_list_add_tail(&cb->node, &fence->cb_list);
	}
	oal_spin_unlock_irqrestore(fence->lock, flags);

	return ret;
}

/**
 * iegd_hw_fence_remove_callback - dequeue a pending callback before it fires.
 * @fence: fence the callback was registered on
 * @cb:    callback node to remove
 *
 * Removes @cb from fence->cb_list under fence->lock.  Returns 1 if the
 * callback was successfully removed before firing, 0 if the fence had
 * already been signaled (and the callback has already completed).
 *
 * The lock acquisition guarantees that if the callback was not removed
 * (return value 0), fence_signal_locked() has already called cb->func()
 * and returned — no further synchronization is needed by the caller.
 */
int iegd_hw_fence_remove_callback(struct iegd_hw_fence *fence, struct iegd_hw_fence_cb *cb)
{
	unsigned long flags = 0;
	int removed = 0;

	oal_spin_lock_irqsave(fence->lock, flags);
	if (!oal_list_empty(&cb->node)) {
		oal_list_del_init(&cb->node);
		removed = 1;
	}
	/*
	 * If removed == 0, fence_signal_locked() already dequeued and called
	 * this callback under fence->lock.  Holding the lock here until
	 * unlock guarantees cb->func() has fully returned before we release
	 * it — the caller's stack frame is safe to unwind without a spin.
	 */
	oal_spin_unlock_irqrestore(fence->lock, flags);
	return removed;
}

/* ------------------------------------------------------------------ *
 * iegd_fence_wait                                                     *
 * ------------------------------------------------------------------ */

/*
 * hw_fence_disarm - remove a fence from the pending list after a failed wait.
 *
 * Called on timeout or signal to undo the iegd_hw_fence_arm() that was done
 * at the start of iegd_fence_wait().  If the fence raced to be signaled
 * concurrently, fence_signal_locked() already removed it; in that case we
 * do nothing and return false.
 *
 * When we do remove the fence, we drop the pending-list reference that
 * iegd_hw_fence_arm() acquired, so hw_fence_irq_run_cb() will never see
 * this fence again — eliminating the use-after-free on seqno_va that would
 * otherwise occur once the caller releases its exec-queue reference.
 *
 * Returns true if the fence was removed, false if it was already signaled.
 */
static bool hw_fence_disarm(struct iegd_hw_fence *fence)
{
	struct iegd_hw_fence_irq *irq = oal_container_of(fence->lock, struct iegd_hw_fence_irq, lock);
	unsigned long flags = 0;
	bool removed = false;

	oal_spin_lock_irqsave(&irq->lock, flags);
	if (!oal_list_empty(&fence->irq_link)) {
		oal_list_del_init(&fence->irq_link);
		removed = true;
	}
	oal_spin_unlock_irqrestore(&irq->lock, flags);

	if (removed) {
		iegd_hw_fence_put(fence); /* drop the pending-list reference */
	}

	return removed;
}

/**
 * struct fence_wait_cb_wrapper - Stack-based waiter for fence callbacks
 * @cb: Embedded fence callback object
 * @wq: Wait queue to wake when the fence signals
 * @done: Completion flag updated by the callback
 */
struct fence_wait_cb_wrapper
{
	struct iegd_hw_fence_cb cb;
	oal_waitqueue_head_t *wq;
	bool *done;
};

static void fence_wait_cb_fn(struct iegd_hw_fence_cb *cb)
{
	struct fence_wait_cb_wrapper *w = oal_container_of(cb, struct fence_wait_cb_wrapper, cb);

	oal_write_once(*w->done, true);
	oal_wake_up_all(w->wq);
}

/**
 * iegd_fence_wait - arm a fence and sleep until it signals or times out.
 * @fence:      initialized (but not yet armed) fence; reference is consumed.
 * @timeout_ns: in/out time budget in nanoseconds.
 *              < 0  wait indefinitely
 *              = 0  non-blocking poll
 *              > 0  relative timeout; updated with remaining time on return.
 *
 * Arms @fence, registers a completion callback, and blocks until the GPU
 * signals it or the timeout expires.  The caller's reference to @fence is
 * released (via iegd_hw_fence_put()) before this function returns.
 *
 * Returns 0 on success, -ETIME on timeout, -ERESTARTSYS on signal.
 */
long iegd_fence_wait(struct iegd_hw_fence *fence, s64 *timeout_ns)
{
	struct fence_wait_cb_wrapper wrapper;
	oal_waitqueue_head_t wq;
	bool done = false;
	oal_ktime_t start = 0;
	long timeout_jiffies = 0;
	long poll_slice = 0;
	long ret = 0;
	bool infinite = false;

	/*
	 * Pure poll: avoid arming (which would leave a dangling pending-list
	 * entry if the fence is not yet signaled) and just check the seqno
	 * directly.  hw_seqno_passed() is safe to call without the lock
	 * because READ_ONCE prevents compiler reordering and the worst case
	 * is a spurious -ETIME that the caller retries.
	 */
	if (*timeout_ns == 0) {
		ret = hw_seqno_passed(fence) ? 0 : -ETIME;
		iegd_hw_fence_put(fence);
		return ret;
	}

	oal_init_waitqueue_head(&wq);
	wrapper.wq = &wq;
	wrapper.done = &done;

	/*
	 * Arm the fence (adds it to the pending list) then register the
	 * callback before sleeping.  iegd_hw_fence_add_callback() handles
	 * the race where the fence has already been signaled.
	 */
	iegd_hw_fence_arm(fence);
	iegd_hw_fence_add_callback(fence, &wrapper.cb, fence_wait_cb_fn);

	start = oal_ktime_get();

	/*
	 * infinite == true when the caller passed *timeout_ns < 0 ("wait
	 * forever").  In that case timeout_jiffies is never decremented so
	 * the poll loop runs until the fence signals, the GPU seqno is seen,
	 * or the wait is interrupted — preserving the unbounded-wait contract.
	 */
	infinite = (*timeout_ns < 0);
	if (infinite) {
		timeout_jiffies = oal_max_schedule_timeout;
	} else {
		timeout_jiffies = oal_nsecs_to_jiffies(*timeout_ns);
		if (timeout_jiffies == 0) {
			timeout_jiffies = 1;
		}
	}

	poll_slice = oal_msecs_to_jiffies(FENCE_POLL_INTERVAL_MS);
	if (poll_slice < 1) {
		poll_slice = 1;
	}

	/*
	 * Poll loop: wait in slices of FENCE_POLL_INTERVAL_MS so a lost
	 * MI_USER_INTERRUPT does not stall the caller for the full timeout.
	 * After each slice expiry, hw_seqno_passed() is checked directly;
	 * if the GPU has already written the seqno we treat it as success
	 * even though the interrupt-driven callback never fired.
	 *
	 * For infinite waits the loop condition never expires via
	 * timeout_jiffies; only a callback, seqno detection, or a signal
	 * will break out.
	 */
	while ((infinite || timeout_jiffies > 0) && !oal_read_once(done)) {
		long slice = infinite ? poll_slice : min_t(long, timeout_jiffies, poll_slice);

		/* NOLINTNEXTLINE(bugprone-assignment-in-if-condition) */
		ret = oal_wait_event_interruptible_timeout(wq, oal_read_once(done), slice);
		if (ret > 0) {
			/* Woken by callback — fence signaled normally. */
			ret = 0;
			break;
		}
		if (ret == -ERESTARTSYS) {
			break;
		}
		/* Slice timed out (ret == 0). */
		if (!infinite) {
			timeout_jiffies -= slice;
		}
		if (hw_seqno_passed(fence)) {
			/* GPU finished but interrupt was lost — recover here. */
			ret = 0;
			break;
		}
	}
	/* If we fell out of the loop without success, report timeout. */
	if (ret == 0 && !oal_read_once(done) && !hw_seqno_passed(fence)) {
		ret = -ETIME;
	}
	/* ret == -ERESTARTSYS: propagate as-is */

	/*
	 * Remove the callback before the stack frame containing wrapper
	 * unwinds.  If the fence signaled concurrently, the lock acquisition
	 * inside remove_callback() ensures cb->func() has already returned
	 * by the time we continue — no spin required.
	 */
	iegd_hw_fence_remove_callback(fence, &wrapper.cb);

	/*
	 * On failure (timeout or signal), remove the fence from the pending
	 * list and drop the pending-list reference.  Without this, the fence
	 * would remain on irq->pending indefinitely: hw_fence_irq_run_cb()
	 * would keep reading fence->seqno_va even after the caller has
	 * released the exec queue and lrc_fini() has freed the buffer
	 * backing seqno_va — a use-after-free.
	 *
	 * On success via interrupt (done == true) the fence was already removed
	 * from the pending list by fence_signal_locked(), so hw_fence_disarm()
	 * is a safe no-op in that case.
	 *
	 * On the polling-recovery path (hw_seqno_passed but done == false), ret
	 * is 0 but the interrupt callback never fired, so the fence was never
	 * removed from irq->pending.  Disarm unconditionally whenever done is
	 * false to avoid a use-after-free: hw_fence_irq_run_cb() would keep
	 * dereferencing fence->seqno_va after the exec queue is released and
	 * lrc_fini() has freed the backing buffer.
	 */
	if (!oal_read_once(done)) {
		hw_fence_disarm(fence);
	}

	/*
	 * Propagate per-job error set by iegd_hw_fence_cancel_ctx()
	 * (e.g. -ECANCELED for a banned queue).  Only override when the wait
	 * itself succeeded; do not mask -ERESTARTSYS or -ETIME.
	 */
	if (ret == 0 && fence->error) {
		ret = fence->error;
	}

	iegd_hw_fence_put(fence);

	if (*timeout_ns > 0) {
		*timeout_ns -= oal_ktime_to_ns(oal_ktime_sub(oal_ktime_get(), start));
		if (*timeout_ns < 0) {
			*timeout_ns = 0;
		}
	}

	return ret;
}
