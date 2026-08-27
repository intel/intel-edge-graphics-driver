/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef _IEGD_HANGCHECK_H_
#define _IEGD_HANGCHECK_H_

#include "oal.h"

struct iegd_exec_queue;
struct iegd_device;

/* Default per-queue hang timeout — 2 seconds */
#define IEGD_HANGCHECK_TIMEOUT_MS 2000

/* Bounds for per-queue timeout overrides */
#define IEGD_HANGCHECK_TIMEOUT_MIN_MS 100
#define IEGD_HANGCHECK_TIMEOUT_MAX_MS 60000

void iegd_hangcheck_init(struct iegd_exec_queue *q);
void iegd_hangcheck_arm(struct iegd_exec_queue *q);
void iegd_hangcheck_disarm(struct iegd_exec_queue *q);
int iegd_hangcheck_set_timeout(struct iegd_exec_queue *q, u32 timeout_ms);
void iegd_hangcheck_set_max_job_ms(struct iegd_exec_queue *q, u32 max_job_ms);

bool iegd_device_wedged(struct iegd_device *dev);
void iegd_device_declare_wedged(struct iegd_device *dev);

void iegd_gt_reset_worker_init(struct iegd_device *dev);
void iegd_wedge_recovery_worker_init(struct iegd_device *dev);

/*
 * GuC-initiated recovery entry points.  Called from the G2H dispatch path
 * when GuC notifies us of a context reset or engine failure.
 *
 * iegd_hangcheck_queue_guc_reset() looks up the queue by guc_id, takes a
 * reference, and defers the actual ban + per-queue-stop / GT-reset
 * escalation to a per-queue work item.  This is mandatory: the G2H event
 * is dispatched while the caller holds ct_lock, and the recovery path
 * issues blocking CT round-trips that would otherwise deadlock against the
 * same lock / the very G2H worker that must process their acks.  If the
 * guc_id is unknown, it falls back to a full async GT reset.
 *
 * Returns true when the event is new (newly scheduled work item, or
 * unknown-guc_id escalation to GT reset).  Returns false only when a
 * recovery work item for this queue was already pending (duplicate event).
 * Callers use the return value to downgrade duplicate log messages from
 * ERR to DBG.
 */
bool iegd_hangcheck_queue_guc_reset(struct iegd_device *dev, u32 guc_id, const char *reason);
void iegd_hangcheck_request_gt_reset(struct iegd_device *dev, const char *reason);

#endif /* _IEGD_HANGCHECK_H_ */
