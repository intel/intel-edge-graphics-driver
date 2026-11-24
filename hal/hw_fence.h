/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * IEGD hardware fence - IRQ-driven GPU job completion tracking.
 *
 * Mirrors xe_hw_fence / xe_hw_fence_types but without dma_fence.
 * Signaling is entirely interrupt-driven via an irq_work bottom-half that
 * scans a per-engine-class pending list and fires registered callbacks when
 * the HW-written seqno reaches the expected value.  The blocking wait helper
 * iegd_fence_wait() uses a wait_queue internally, but the core signaling and
 * callback infrastructure has no wait_queue dependency.
 */

#ifndef _IEGD_HW_FENCE_H_
#define _IEGD_HW_FENCE_H_

#include "oal.h"

#define IEGD_MAX_FENCE_NAME_LEN 16

/*
 * The seqno counter starts at 1 so that the zeroed PPHWSP memory
 * (seqno == 0) is never mistaken for a completed fence.
 */
#define IEGD_FENCE_INITIAL_SEQNO 1

struct iegd_device;
struct iegd_hw_fence;

/**
 * struct iegd_hw_fence_irq - per-engine-class IRQ completion handler
 *
 * One instance lives inside each struct iegd_hw_engine.  The GT IRQ handler
 * calls iegd_hw_fence_irq_run() when MI_USER_INTERRUPT fires for that engine.
 * The irq_work bottom-half scans @pending and invokes callbacks on every fence
 * whose PPHWSP seqno slot has been written by the GPU.
 */
struct iegd_hw_fence_irq
{
	/** @lock: protects @pending and per-fence state transitions */
	oal_spinlock_t lock;
	/** @work: oal_irq_work_t that runs hw_fence_irq_run_cb() */
	oal_irq_work_t work;
	/** @pending: list of iegd_hw_fence objects awaiting completion */
	oal_list_head_t pending;
	/** @enabled: false after iegd_hw_fence_irq_finish() to drain fences */
	bool enabled;
};

/**
 * struct iegd_hw_fence_ctx - per-LRC hardware fence context
 *
 * One instance embedded in struct iegd_lrc.  Owns the monotonically
 * increasing @next_seqno, holds a pointer to the engine-class
 * iegd_hw_fence_irq for IRQ-driven signaling, and caches the CPU
 * virtual address of the LRC PPHWSP seqno slot.
 */
struct iegd_hw_fence_ctx
{
	/** @dev: the IEGD device */
	struct iegd_device *dev;
	/** @irq: engine-class IRQ handler used by fences from this context */
	struct iegd_hw_fence_irq *irq;
	/** @seqno_va: CPU VA of the u32 seqno slot in the LRC PPHWSP */
	void *seqno_va;
	/** @next_seqno: seqno to assign to the next fence */
	u32 next_seqno;
	/** @name: human-readable name (e.g. "RCS0" or "BCS0") */
	char name[IEGD_MAX_FENCE_NAME_LEN];
};

/**
 * struct iegd_hw_fence_cb - completion callback node
 *
 * Embed one of these in the structure that needs to be notified when a fence
 * is signaled, then register it with iegd_hw_fence_add_callback().
 */
struct iegd_hw_fence_cb
{
	/** @node: link in iegd_hw_fence.cb_list */
	oal_list_head_t node;
	/**
	 * @func: invoked with irq->lock held when the fence is signaled.
	 * Must not sleep or re-acquire irq->lock.
	 */
	void (*func)(struct iegd_hw_fence_cb *cb);
};

/**
 * struct iegd_hw_fence - single GPU job completion fence
 *
 * Signaled when the u32 seqno written by the GPU (via PIPE_CONTROL /
 * MI_FLUSH_DW) at @seqno_va has passed @seqno (wrap-safe comparison).
 *
 * Lifetime is managed by @kref.  The pending-list holds one reference
 * (acquired in iegd_hw_fence_arm(), released when signaled).  Callers hold
 * their own reference from iegd_hw_fence_alloc() until iegd_hw_fence_put().
 */
struct iegd_hw_fence
{
	/** @kref: reference count */
	oal_kref_t kref;
	/** @lock: pointer to the parent iegd_hw_fence_irq.lock */
	oal_spinlock_t *lock;
	/** @seqno: expected completion sequence number */
	u32 seqno;
	/** @seqno_va: CPU virtual address of the u32 seqno slot in LRC PPHWSP */
	void *seqno_va;
	/** @irq_link: node in iegd_hw_fence_irq.pending */
	oal_list_head_t irq_link;
	/** @cb_list: list of iegd_hw_fence_cb registered on this fence */
	oal_list_head_t cb_list;
	/** @signaled: set true by irq_work after HW seqno passes @seqno */
	bool signaled;
	/**
	 * @error: per-job error code propagated to waiters.
	 *
	 * 0 on normal completion.  Set to a negative errno (e.g. -ECANCELED
	 * when the owning exec queue is banned, -EIO on a wedged device) by
	 * iegd_hw_fence_cancel_ctx() before signalling.  Read by
	 * iegd_fence_wait() to return the error to userspace instead of
	 * 0/-ETIME.
	 */
	int error;
	/**
	 * @user_seqno_va: optional kernel VA of a u32 slot in the per-queue
	 * seqno page.  When non-NULL, fence_signal_locked() writes fence->seqno
	 * here (under irq->lock) so userspace can poll the page without a
	 * syscall (zero-syscall busy check equivalent to Xe user fence).
	 *
	 * Set by guc_submit before arming the fence; NULL for wait-only fences
	 * created by iegd_hw_fence_init_for_wait().
	 */
	u32 *user_seqno_va;
	/** @name: copy of parent context name for debugging */
	char name[IEGD_MAX_FENCE_NAME_LEN];
};

/* --- iegd_hw_fence_irq --- */

void iegd_hw_fence_irq_init(struct iegd_hw_fence_irq *irq);
void iegd_hw_fence_irq_finish(struct iegd_hw_fence_irq *irq);
void iegd_hw_fence_irq_run(struct iegd_hw_fence_irq *irq);

/* --- iegd_hw_fence_ctx --- */

void iegd_hw_fence_ctx_init(struct iegd_hw_fence_ctx *ctx, struct iegd_device *dev, struct iegd_hw_fence_irq *irq,
							void *seqno_va, const char *name);

/* --- iegd_hw_fence lifecycle --- */

struct iegd_hw_fence *iegd_hw_fence_alloc(void);
void iegd_hw_fence_init(struct iegd_hw_fence *fence, struct iegd_hw_fence_ctx *ctx);
void iegd_hw_fence_init_for_wait(struct iegd_hw_fence *fence, struct iegd_hw_fence_ctx *ctx, u32 seqno);
void iegd_hw_fence_arm(struct iegd_hw_fence *fence);
void iegd_hw_fence_get(struct iegd_hw_fence *fence);
void iegd_hw_fence_put(struct iegd_hw_fence *fence);

/* --- fence state --- */

bool iegd_hw_fence_is_signaled(struct iegd_hw_fence *fence);

/**
 * iegd_hw_fence_cancel_ctx - signal all pending fences belonging to @ctx
 *                            with the given error, *without* waiting for HW.
 *
 * Used by hangcheck when banning an exec queue: any pending WAIT_SEQNO
 * waiter on that queue is released immediately with @err (e.g.
 * -ECANCELED) instead of blocking for the full ioctl timeout.
 */
void iegd_hw_fence_cancel_ctx(struct iegd_hw_fence_ctx *ctx, int err);

/* --- callback registration --- */

int iegd_hw_fence_add_callback(struct iegd_hw_fence *fence, struct iegd_hw_fence_cb *cb,
							   void (*func)(struct iegd_hw_fence_cb *));
int iegd_hw_fence_remove_callback(struct iegd_hw_fence *fence, struct iegd_hw_fence_cb *cb);

/* --- blocking wait --- */

long iegd_fence_wait(struct iegd_hw_fence *fence, s64 *timeout_ns);

#endif /* _IEGD_HW_FENCE_H_ */
