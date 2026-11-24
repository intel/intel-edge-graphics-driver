/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "oal_rbtree.h"
#include "iegd.h"
#include "iegd_render.h"
#include "hal.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "buffer.h"
#include "file_priv.h"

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
	DBG("iegd file_priv_init: Initializing per-file state\n");
	OAL_BUG_ON(!iegd_priv);
	oal_kref_init(&iegd_priv->refcount);
	iegd_priv->dev = dev;
	iegd_priv->render = NULL;
	iegd_idr_init(&iegd_priv->gpuvm_idr);
	oal_atomic64_set(&iegd_priv->gpuvm_committed_bytes, 0);
	oal_init_list_head(&iegd_priv->events);
	oal_spin_lock_init(&iegd_priv->event_lock);
	iegd_priv->event_space = 4096;
	oal_init_waitqueue_head(&iegd_priv->event_wq);
	iegd_priv->scanout_closing = false;
	if (!IEGD_RENDER_FILE_PRIV_INIT(iegd_priv)) {
		iegd_idr_fini(&iegd_priv->gpuvm_idr);
		return false;
	}
	return true;
}

/**
 * @brief Detach and destroy queues owned by a closing file
 * @param iegd_priv Per-file private data to close
 *
 * Queue references can outlive the fd while jobs and recovery work drain.
 * Detach the file-IDR entries now, while the fd's reference still guarantees
 * the owner is alive. Queue release drops its owner reference only after its
 * PPGTT-backed resources have been released.
 */
void file_priv_close(struct iegd_file_private *iegd_priv) { IEGD_RENDER_FILE_PRIV_CLOSE(iegd_priv); }

/**
 * @brief Finalize per-file state after asynchronous owners have drained
 * @param iegd_priv Per-file private data to clean up
 *
 * Tears down per-file state by releasing the GPUVM handle table, the render
 * state (PPGTT address space, VAM allocations, exec-queue table) and any
 * completion events that were never read out. Must be called at file close
 * before freeing the iegd_file_private structure. The fd-close path detaches
 * queues first; queue-owned references keep this state alive until their
 * PPGTT-dependent resources have been released.
 */
void file_priv_fini(struct iegd_file_private *iegd_priv)
{
	struct iegd_idr *pos = NULL;
	struct iegd_idr *next = NULL;

	DBG("iegd file_priv_fini: Cleaning up per-file state\n");
	OAL_BUG_ON(!iegd_priv);

	/* file_priv_close() detached queues before the fd reference was dropped.
	 * Queue owner references keep this state alive until release. */
	IEGD_RENDER_FILE_PRIV_PRE_FINI(iegd_priv);
	oal_rbtree_postorder_for_each_entry_safe(pos, next, (const struct rb_root *)&iegd_priv->gpuvm_idr.root, rbnode)
	{
		if (pos->ptr) {
			iegd_gpuvm_put(pos->ptr);
			pos->ptr = NULL;
		}
	}
	iegd_idr_fini(&iegd_priv->gpuvm_idr);

	/* Drop any completion events that were never read out. */
	{
		struct iegd_pending_event *ev = NULL;
		struct iegd_pending_event *tmp = NULL;
		unsigned long flags = 0;

		oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
		oal_list_for_each_entry_safe(ev, tmp, &iegd_priv->events, link)
		{
			oal_list_del_init(&ev->link);
			oal_free(ev);
		}
		oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
	}

	IEGD_RENDER_FILE_PRIV_POST_FINI(iegd_priv);
}

/**
 * file_priv_release - kref release callback that destroys per-file private data.
 * @kref: embedded refcount inside struct iegd_file_private
 *
 * Called by oal_kref_put() when the last reference is dropped.
 * Tears down remaining per-file resources via file_priv_fini()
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
