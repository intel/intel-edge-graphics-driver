/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef _IEGD_EXEC_INTERNAL_H_
#define _IEGD_EXEC_INTERNAL_H_

#include "oal.h"
#include "exec_types.h"
#include "file_priv.h"

/* Maximum ring commands a single job can emit (worst-case: render/compute).
 * Render: 1+6+1+5+1+3+1+1+6+6+3 = 34 DWs; 48 is sufficient. */
#define MAX_JOB_SIZE_DW 48
#define MAX_JOB_SIZE_BYTES (MAX_JOB_SIZE_DW * 4)

/**
 * struct iegd_file_private_render - Render-only per-file state
 * @ppgtt: Per-file GPU virtual address space
 * @exec_queue_lock: serialises idr_find+kref_get and idr_remove so that a
 *   concurrent EXEC_QUEUE_DESTROY cannot free the queue between the lookup
 *   and the reference acquisition
 * @exec_queue_idr: Per-file exec-queue handle table
 * @exec_queue_count: Number of live exec queues for this file
 *
 * Allocated by iegd_render_file_priv_init() and hung off
 * iegd_file_private.render; full definition is confined to render-only
 * translation units.
 */
struct iegd_file_private_render
{
	struct iegd_ppgtt ppgtt;
	oal_mutex_t exec_queue_lock;
	struct oal_idr exec_queue_idr;
	oal_atomic_t exec_queue_count;
};

/**
 * iegd_exec_queue_lookup - look up an exec queue by ID and acquire a reference.
 * @iegd_priv: per-file private data that owns the IDR
 * @exec_queue_id: user-visible handle
 *
 * Holds iegd_priv->render->exec_queue_lock across the find+get so that a
 * concurrent EXEC_QUEUE_DESTROY cannot remove and free the queue between the
 * IDR lookup and the kref acquisition.  Returns NULL if the handle is not
 * found or if the queue is already being destroyed (kref == 0).
 *
 * The caller must call iegd_exec_queue_put() when done.
 */
struct iegd_exec_queue *iegd_exec_queue_lookup(struct iegd_file_private *iegd_priv, uint32_t exec_queue_id);
void iegd_exec_queue_get(struct iegd_exec_queue *q);
void iegd_exec_queue_put(struct iegd_exec_queue *q);

static inline bool iegd_exec_queue_is_parallel(struct iegd_exec_queue *q) { return q->num_batchbuffers > 1; }

/* ── exec queue state accessors (BANNED/WEDGED/REGISTERED/ENABLED) ── */

static inline bool exec_queue_banned(struct iegd_exec_queue *q)
{
	return oal_atomic_read(&q->gctx->state) & EXEC_QUEUE_STATE_BANNED;
}

static inline bool exec_queue_wedged(struct iegd_exec_queue *q)
{
	return oal_atomic_read(&q->gctx->state) & EXEC_QUEUE_STATE_WEDGED;
}

static inline void set_exec_queue_banned(struct iegd_exec_queue *q)
{
	oal_atomic_or(EXEC_QUEUE_STATE_BANNED, &q->gctx->state);
}

static inline void set_exec_queue_wedged(struct iegd_exec_queue *q)
{
	oal_atomic_or(EXEC_QUEUE_STATE_WEDGED, &q->gctx->state);
	oal_wake_up_all(&q->inflight_wq);
}

static inline void clear_exec_queue_wedged(struct iegd_exec_queue *q)
{
	oal_atomic_and(~(u32)EXEC_QUEUE_STATE_WEDGED, &q->gctx->state);
}

static inline bool exec_queue_killed_or_banned_or_wedged(struct iegd_exec_queue *q)
{
	u32 mask = EXEC_QUEUE_STATE_BANNED | EXEC_QUEUE_STATE_WEDGED;

	return oal_atomic_read(&q->gctx->state) & mask;
}

struct iegd_exec_queue *iegd_exec_queue_create(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
											   struct iegd_hw_engine *hwe, uint32_t num_batchbuffers);
void iegd_exec_queue_destroy(struct iegd_exec_queue *q);

int iegd_lrc_init(struct iegd_lrc *lrc, struct iegd_hw_engine *hwe, struct iegd_ppgtt *ppgtt, size_t ring_size);
void iegd_lrc_fini(struct iegd_lrc *lrc);
u32 iegd_lrc_size(const struct iegd_hw_engine *hwe);
u32 iegd_lrc_pphwsp_offset(struct iegd_lrc *lrc);

void iegd_lrc_write_ring(struct iegd_lrc *lrc, const void *data, u32 size);

u32 iegd_lrc_ggtt_addr(struct iegd_lrc *lrc);
void iegd_lrc_write_ctx_reg(struct iegd_lrc *lrc, int reg_nr, u32 val);

u64 iegd_lrc_descriptor(struct iegd_lrc *lrc);
u32 iegd_lrc_seqno_ggtt_addr(struct iegd_lrc *lrc);
u32 iegd_lrc_seqno(struct iegd_lrc *lrc);
u32 iegd_lrc_start_seqno_ggtt_addr(struct iegd_lrc *lrc);
u32 iegd_lrc_start_seqno(struct iegd_lrc *lrc);

u32 iegd_lrc_parallel_ggtt_addr(struct iegd_lrc *lrc);
void *iegd_lrc_parallel_map(struct iegd_lrc *lrc);

int iegd_guc_exec_context_create(struct iegd_exec_queue *q);
void iegd_guc_exec_context_disable(struct iegd_exec_queue *q);
void iegd_guc_exec_context_destroy(struct iegd_exec_queue *q);
int iegd_guc_exec_queue_stop(struct iegd_exec_queue *q);
int iegd_guc_exec_batchbuffer(struct iegd_exec_queue *q, struct iegd_file_private *iegd_priv,
							  struct iegd_exec_batchbuffer *args);
const struct iegd_ring_ops *iegd_ring_ops_get(enum iegd_engine_class class);
#endif /* _IEGD_EXEC_INTERNAL_H_ */
