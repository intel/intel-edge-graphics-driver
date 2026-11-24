/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_FILE_PRIV_H
#define HAL_FILE_PRIV_H

#include "oal.h"
#include "idr.h"
#include "iegd_ioctl.h" /* IEGD_MAX_GPUVM_BYTES_PER_CONTEXT, IEGD_MAX_EXEC_QUEUES_PER_CONTEXT */

struct iegd_device;
struct iegd_file_private_render;

/**
 * struct iegd_pending_event - A completion event queued for read()/poll()
 * @link:  Linkage in iegd_file_private.events
 * @event: The payload copied out to userspace by iegd_read()
 */
struct iegd_pending_event
{
	oal_list_head_t link;
	struct iegd_flip_complete_event event;
};

/**
 * struct iegd_file_private - Per-open-file state
 * @refcount: File-private lifetime reference count
 * @dev: Owning device
 * @gpuvm_idr: Per-file GPUVM handle table
 * @render: Opaque render-only state; NULL when render is disabled
 * @gpuvm_committed_bytes: Total committed GPUVM bytes for this file
 * @events: Pending completion events (iegd_pending_event) for read()/poll()
 * @event_lock: ISR-safe lock protecting @events
 * @event_space: Available event storage in bytes, protected by @event_lock
 * @event_wq: read()/poll() waiters for @events
 * @scanout_closing: Scanout owner is closing; protected by dev->display_lock
 */
struct iegd_file_private
{
	/** @refcount: reference count; release via file_priv_put() */
	oal_kref_t refcount;
	struct iegd_device *dev;
	struct iegd_idr_root gpuvm_idr;
	struct iegd_file_private_render *render;
	oal_atomic64_t gpuvm_committed_bytes; /**< Total committed GPUVM memory for this file (bytes) */

	oal_list_head_t events;		   /**< pending completion events (iegd_pending_event) */
	oal_spinlock_t event_lock;	   /**< protects @events (enqueued from worker, popped in read) */
	u32 event_space;			   /**< available event storage in bytes; protected by event_lock */
	oal_waitqueue_head_t event_wq; /**< read()/poll() waiters */
	bool scanout_closing;		   /**< protected by dev->display_lock */
};

bool file_priv_init(struct iegd_device *dev, struct iegd_file_private *iegd_priv);
void file_priv_close(struct iegd_file_private *iegd_priv);
void file_priv_fini(struct iegd_file_private *iegd_priv);
void file_priv_get(struct iegd_file_private *iegd_priv);
void file_priv_put(struct iegd_file_private *iegd_priv);
#endif
