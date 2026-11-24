/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * CPU fence waits for IEGD_IOCTL_EXEC_BATCHBUFFER in-fences. Built only when
 * IEGD_ENABLE_OPENGL_FEATURES=1; otherwise the __weak fallbacks in
 * guc_submit.c are linked instead.
 */

#include "oal.h"
#include "hal.h"
#include "idr.h"
#include "buffer.h"
#include "hw_fence.h"
#include "exec_queue.h"
#include "exec_internal.h"
#include "iegd.h"

/**
 * iegd_wait_on_fence - CPU-block until a producer seqno page reaches a value
 * @dev: the IEGD device
 * @seqno_global_handle: device-global handle of the producer's seqno page
 * @seqno_value: completion value to wait for
 * @timeout_ns: wait budget in nanoseconds
 * @who: caller identifier printed in the timeout log, to tell apart the
 *       different wait sites sharing this helper (e.g. "raw" for a raw
 *       EXEC_BATCHBUFFER in-fence)
 *
 * Blocks the calling thread until the named producer's seqno page reaches
 * @seqno_value.  The producer's completion IRQ callback writes the page, and a
 * wait-only iegd_hw_fence armed on that producer's engine IRQ (recorded on the
 * page as @fence_irq) signals as soon as it retires.  Because the wait fence is
 * appended to the IRQ pending list after the producer's own job fences, the
 * same IRQ scan that signals the producer also signals this wait — no missed
 * wakeups.  Instead of an MI_SEMAPHORE_WAIT (which would burn the consumer
 * context's timeslice busy-polling, as the GPU runs contexts serially), this
 * costs no GPU time and no submission stall beyond the actual wait.
 *
 * Used by wait_for_fences() for EXEC_BATCHBUFFER in-fences.
 *
 * Return: 0 on success, including no wait or an absent producer (its writes
 * already landed).  -ETIME if the producer did not reach @seqno_value within
 * @timeout_ns; the caller decides whether that is fatal.  Other negative errno:
 * -EINVAL for a handle that does not name a waitable seqno page, -ENOMEM, or
 * -ERESTARTSYS if interrupted.
 *
 * A ban of the producer queue is not reported here: the wait fence polls the
 * exported seqno page, which iegd_hw_fence_cancel_ctx() does not match, and
 * cancelling the producer's pending jobs advances that page, so the wait can
 * return 0 even though the producer's work failed.
 */
int iegd_wait_on_fence(struct iegd_device *dev, u32 seqno_global_handle, u32 seqno_value, s64 timeout_ns,
					   const char *who)
{
	struct iegd_buffer_object *buf = NULL;
	struct iegd_hw_fence_irq *irq = NULL;
	struct iegd_hw_fence_ctx wait_ctx;
	struct iegd_hw_fence *fence = NULL;
	u32 *seqno_va = NULL;
	s64 tmo = timeout_ns;
	long ret = 0;

	buf = iegd_idr_find_and_get(&dev->global_idr, seqno_global_handle, offsetof(struct iegd_buffer_object, refcount));
	if (!buf) {
		/* Producer gone (e.g. client exited) — its writes already landed. */
		DBG("iegd: fence wait on unknown seqno_global_handle 0x%x — skipping\n", seqno_global_handle);
		return 0;
	}

	seqno_va = (u32 *)BUFFER_VIRT_ADDR(buf);
	irq = (struct iegd_hw_fence_irq *)buf->fence_irq;
	if (!seqno_va || !irq) {
		ERR("iegd: fence wait handle 0x%x is not a waitable seqno page\n", seqno_global_handle);
		free_buffer(buf);
		return -EINVAL;
	}

	/* Fast path: producer already retired (the common case). */
	if ((s32)(oal_read_once(*seqno_va) - seqno_value) >= 0) {
		free_buffer(buf);
		return 0;
	}

	fence = iegd_hw_fence_alloc();
	if (!fence) {
		free_buffer(buf);
		return -ENOMEM;
	}

	/*
	 * Wait context: poll the producer's kernel-written seqno page, armed on
	 * the producer's exact engine IRQ (recorded at queue creation).  The
	 * find_and_get reference keeps the page (and thus seqno_va) alive for the
	 * whole wait; @irq is device-lifetime so it is always valid.
	 */
	iegd_hw_fence_ctx_init(&wait_ctx, dev, irq, (void *)seqno_va, "iegd_fence");
	iegd_hw_fence_init_for_wait(fence, &wait_ctx, seqno_value);

	ret = iegd_fence_wait(fence, &tmo); /* consumes the fence reference */

	if (ret == -ETIME) {
		/* Producer overran the budget.  Read the page before dropping
		 * our reference to @buf. */
		DBG("iegd: fence wait TIMEOUT (%s) gh=0x%x want=%u have=%u after %lld ns\n", who, seqno_global_handle,
			seqno_value, oal_read_once(*seqno_va), (long long)timeout_ns);
	}

	free_buffer(buf);

	return (int)ret;
}

/**
 * wait_for_fences - CPU-block on every EXEC_BATCHBUFFER in-fence before submit
 * @q: consumer exec queue (submitting this job)
 * @args: exec arguments carrying the userspace fences array and flags
 *
 * Each fence gets an IEGD_WAIT_FENCE_TIMEOUT_NS budget, and the fences are
 * waited on in order.  If a fence times out, the wait stops and -ETIME is
 * returned, unless @args->flags has IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT: then
 * the timeout is logged and the next fence is waited on, so the batch can be
 * submitted against a possibly incomplete producer surface.
 *
 * The budget is per fence, not for the whole call: a fence that signals just
 * before its deadline is not a timeout and the next fence starts a fresh
 * budget, so the total wait can approach IEGD_EXEC_MAX_FENCES budgets whether
 * or not the flag is set.  Stopping at the first timeout only bounds the time
 * spent in timed-out waits, to one budget.
 *
 * Return: 0 on success (including no fences, or tolerated timeouts), -ETIME
 * for a timeout that is not tolerated, other negative errno on failure.
 */
#define IEGD_WAIT_FENCE_TIMEOUT_NS                                                                                     \
	200000000LL /* 200 ms per-fence budget (covers heavy producer frames down to ~5 fps) */

int wait_for_fences(struct iegd_exec_queue *q, struct iegd_exec_batchbuffer *args)
{
	struct iegd_exec_fence *fences = (struct iegd_exec_fence *)(uintptr_t)args->fences;
	u32 n = 0;

	if (!fences || args->num_fences == 0) {
		return 0;
	}
	if (args->num_fences > IEGD_EXEC_MAX_FENCES) {
		ERR("GuC submit: num_fences %u exceeds max %u\n", args->num_fences, IEGD_EXEC_MAX_FENCES);
		return -EINVAL;
	}

	for (n = 0; n < args->num_fences; n++) {
		int ret = iegd_wait_on_fence(q->dev, fences[n].seqno_global_handle, fences[n].seqno_value,
									 IEGD_WAIT_FENCE_TIMEOUT_NS, "raw");
		if (ret == -ETIME && (args->flags & IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT)) {
			DBG("iegd: in-fence %u/%u timed out; submitting anyway (IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT)\n", n + 1,
				args->num_fences);
			continue;
		}
		if (ret) {
			return ret;
		}
	}

	return 0;
}
