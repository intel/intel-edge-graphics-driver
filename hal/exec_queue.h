/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef _IEGD_EXEC_H_
#define _IEGD_EXEC_H_

#include "oal.h"

struct iegd_device;
struct iegd_file_private;
struct iegd_guc;
struct iegd_exec_queue;
struct iegd_exec_queue_create;
struct iegd_exec_batchbuffer;

int iegd_exec_queue_create_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);
int iegd_exec_queue_destroy_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);
void iegd_exec_queue_destroy_work_drain(struct iegd_device *dev);
int iegd_exec_batchbuffer_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);
int iegd_wait_seqno_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);

/* Allocate and expose a per-queue 1-page seqno BO for zero-syscall
 * busy/completion checks (strong definition in exec_queue_seqno.c, __weak
 * no-op fallback in exec_queue.c when IEGD_ENABLE_OPENGL_FEATURES=0). */
void iegd_exec_queue_init_seqno_page(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
									 struct iegd_exec_queue *q, struct iegd_exec_queue_create *args);

/* CPU-block until a producer seqno page reaches @seqno_value, bounded by
 * @timeout_ns.  Returns -ETIME if the producer has not reached it in time.
 * Called for EXEC in-fences by wait_for_fences().  @who identifies the caller
 * in the timeout log (e.g. "raw"). */
int iegd_wait_on_fence(struct iegd_device *dev, u32 seqno_global_handle, u32 seqno_value, s64 timeout_ns,
					   const char *who);

/* CPU-block on every EXEC_BATCHBUFFER in-fence before submit; a timeout fails
 * with -ETIME unless IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT is set (strong
 * definition in guc_fence_wait.c, __weak no-op fallback in guc_submit.c when
 * IEGD_ENABLE_OPENGL_FEATURES=0). */
int wait_for_fences(struct iegd_exec_queue *q, struct iegd_exec_batchbuffer *args);

int iegd_guc_submit_init(struct iegd_guc *guc);
void iegd_guc_submit_fini(struct iegd_guc *guc);
int iegd_guc_replay_inflight(struct iegd_device *dev);

#endif
