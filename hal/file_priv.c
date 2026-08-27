/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "oal_rbtree.h"
#include "iegd.h"
#include "hal.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "file_priv.h"
#include "exec_internal.h"

/**
 * @brief Initialize per-file private state with PPGTT (Per-Process Graphics Translation Table)
 * @param dev Pointer to the device associated with this file
 * @param iegd_priv Per-file private data to initialize
 * @return true on successful initialization
 *
 * Sets up per-file PPGTT address space (256TB) using VAM for address
 * management and IDR for handle mapping.
 */
bool file_priv_init(struct iegd_device *dev, struct iegd_file_private *iegd_priv)
{
	DBG("iegd file_priv_init: Initializing per-file PPGTT\n");
	OAL_BUG_ON(!iegd_priv);
	oal_kref_init(&iegd_priv->refcount);
	oal_mutex_init(&iegd_priv->exec_queue_lock);
	oal_idr_init(&iegd_priv->exec_queue_idr);
	oal_atomic64_set(&iegd_priv->bo_committed_bytes, 0);
	oal_atomic_set(&iegd_priv->exec_queue_count, 0);
	return ppgtt_init(dev, &iegd_priv->ppgtt);
}

/**
 * @brief Clean up and destroy per-file private state
 * @param iegd_priv Per-file private data to clean up
 *
 * Tears down per-file state by releasing the PPGTT address space,
 * VAM allocations, and IDR handle mappings. Must be called at file close
 * before freeing the iegd_file_private structure. After this call, all
 * PPGTT allocations and buffer handles associated with this file are
 * invalidated.
 */
void file_priv_fini(struct iegd_file_private *iegd_priv)
{
	struct iegd_exec_queue *q = NULL;
	int id = 0;

	DBG("iegd file_priv_fini: Cleaning up per-file PPGTT\n");
	OAL_BUG_ON(!iegd_priv);

	/*
	 * Destroy any exec queues still in the IDR — this sends DISABLE +
	 * DEREGISTER to the GuC so their IDs can be reused. Without this,
	 * a subsequent REGISTER_CONTEXT for the same ID fails with 0x101.
	 */
	oal_idr_for_each_entry(&iegd_priv->exec_queue_idr, q, id)
	{
		oal_warn("iegd file_priv_fini: destroying leaked exec_queue id=%d\n", id);
		iegd_guc_exec_context_disable(q);
		iegd_exec_queue_destroy(q);
	}
	oal_idr_destroy(&iegd_priv->exec_queue_idr);
	ppgtt_fini(&iegd_priv->ppgtt);
	oal_mutex_destroy(&iegd_priv->exec_queue_lock);
}

/**
 * file_priv_release - kref release callback that destroys per-file private data.
 * @kref: embedded refcount inside struct iegd_file_private
 *
 * Called by oal_kref_put() when the last reference is dropped.
 * Tears down all resources (exec queues, PPGTT) via file_priv_fini()
 * and then frees the object itself.
 *
 * Must not be called directly; use file_priv_put() instead.
 */
static void file_priv_release(oal_kref_t *kref)
{
	struct iegd_file_private *iegd_priv = oal_container_of(kref, struct iegd_file_private, refcount);

	file_priv_fini(iegd_priv);
	oal_free(iegd_priv);
}

/**
 * file_priv_get - acquire a reference to per-file private data.
 * @iegd_priv: the per-file private data
 */
void file_priv_get(struct iegd_file_private *iegd_priv) { oal_kref_get(&iegd_priv->refcount); }

/**
 * file_priv_put - release a reference to per-file private data.
 * @iegd_priv: the per-file private data
 *
 * Tears down the PPGTT, exec queues, and frees @iegd_priv when the last
 * reference is dropped.  Must not be called from IRQ context.
 */
void file_priv_put(struct iegd_file_private *iegd_priv) { oal_kref_put(&iegd_priv->refcount, file_priv_release); }
