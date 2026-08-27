/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_FILE_PRIV_H
#define HAL_FILE_PRIV_H

#include "oal.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "iegd_ioctl.h" /* IEGD_MAX_BO_BYTES_PER_CONTEXT, IEGD_MAX_EXEC_QUEUES_PER_CONTEXT */

/**
 * struct iegd_file_private - Per-open-file state
 * @refcount: File-private lifetime reference count
 * @ppgtt: Per-file PPGTT state
 * @exec_queue_lock: Serializes exec-queue lookup and removal
 * @exec_queue_idr: Per-file exec-queue handle table
 * @bo_committed_bytes: Total committed BO bytes for this file
 * @exec_queue_count: Number of live exec queues for this file
 */
struct iegd_file_private
{
	/** @refcount: reference count; release via file_priv_put() */
	oal_kref_t refcount;
	struct iegd_ppgtt ppgtt;
	/**
	 * @exec_queue_lock: serialises idr_find+kref_get and idr_remove so
	 * that a concurrent EXEC_QUEUE_DESTROY cannot free the queue between
	 * the lookup and the reference acquisition.
	 */
	oal_mutex_t exec_queue_lock;
	struct oal_idr exec_queue_idr;
	oal_atomic64_t bo_committed_bytes; /**< Total committed BO memory for this file (bytes) */
	oal_atomic_t exec_queue_count;	   /**< Number of live exec queues for this file */
};

bool file_priv_init(struct iegd_device *dev, struct iegd_file_private *iegd_priv);
void file_priv_fini(struct iegd_file_private *iegd_priv);
void file_priv_get(struct iegd_file_private *iegd_priv);
void file_priv_put(struct iegd_file_private *iegd_priv);
#endif
