/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * Per-exec-queue seqno page (zero-syscall GPU completion). Built only when
 * IEGD_ENABLE_OPENGL_FEATURES=1; otherwise the __weak fallback in
 * exec_queue.c is linked instead.
 */

#include "oal.h"
#include "hal.h"
#include "idr.h"
#include "buffer.h"
#include "exec_queue.h"
#include "exec_internal.h"
#include "file_priv.h"
#include "iegd.h"

/* Allocate and expose a per-queue 1-page seqno GPUVM for zero-syscall
 * busy/completion checks. Failure is non-fatal: userspace can fall back to
 * WAIT_SEQNO(timeout=0) and skip compositor-side seqno-page polling. */
void iegd_exec_queue_init_seqno_page(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
									 struct iegd_exec_queue *q, struct iegd_exec_queue_create *args)
{
	struct iegd_buffer_object *seqno_buf = alloc_buffer(dev, PAGE_SIZE, PAGE_SIZE, false);
	struct iegd_gpuvm *seqno_gpuvm = NULL;
	struct iegd_global_buffer *gb = NULL;
	u32 ghandle = INVALID_HANDLE;

	args->seqno_bo_handle = 0;
	args->seqno_global_handle = 0;

	if (oal_is_err(seqno_buf)) {
		return;
	}
	/* Completion writes come solely from the driver's CPU-side fence signal
	 * path, never from GPU commands, so this also blocks binding into any
	 * PPGTT (explicit BIND_GPUVM, implicit exec-submission bind, or an
	 * IMPORT of the shared global handle) that would let a client forge
	 * completion seqnos. */
	seqno_buf->mmap_read_only = true;

	if (!vmap_buffer(seqno_buf)) {
		free_buffer(seqno_buf);
		return;
	}

	gb = oal_malloc(sizeof(*gb));
	if (!gb) {
		free_buffer(seqno_buf);
		return;
	}

	ghandle = iegd_idr_alloc(&dev->global_idr, seqno_buf);
	if (ghandle == INVALID_HANDLE) {
		oal_free(gb);
		free_buffer(seqno_buf);
		return;
	}

	seqno_gpuvm = iegd_create_handle(iegd_priv, seqno_buf, &args->seqno_bo_handle, false, true, false);
	if (oal_is_err(seqno_gpuvm) || !args->seqno_bo_handle) {
		iegd_idr_free(&dev->global_idr, ghandle);
		oal_free(gb);
		free_buffer(seqno_buf);
		return;
	}

	q->seqno_gpuvm = seqno_gpuvm;
	q->seqno_kva = (u32 *)BUFFER_VIRT_ADDR(seqno_buf);
	oal_write_once(*q->seqno_kva, 0);
	/* Publish the producer engine IRQ so consumers can CPU-wait on this
	 * page via iegd_wait_on_fence().  The IRQ handler is device-lifetime. */
	seqno_buf->fence_irq = q->lrc[0].fence_ctx.irq;

	gb->global_idr = &dev->global_idr;
	gb->global_handle = ghandle;
	seqno_buf->global_buf = gb;
	args->seqno_global_handle = ghandle;
}
