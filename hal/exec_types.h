/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#ifndef _IEGD_EXEC_TYPES_H_
#define _IEGD_EXEC_TYPES_H_

#include "vam.h"
#include "idr.h"
#include "ppgtt.h"
#include "ggtt.h"
#include "hw_engine.h"
#include "hw_fence.h"
#include "iegd_ioctl.h"

struct iegd_file_private;
struct iegd_gpuvm;

enum iegd_hw_engine_id
{
	IEGD_HW_ENGINE_RCS0,
	IEGD_HW_ENGINE_BCS0,
	IEGD_HW_ENGINE_BCS1,
	IEGD_HW_ENGINE_BCS2,
	IEGD_HW_ENGINE_BCS3,
	IEGD_HW_ENGINE_BCS4,
	IEGD_HW_ENGINE_BCS5,
	IEGD_HW_ENGINE_BCS6,
	IEGD_HW_ENGINE_BCS7,
	IEGD_HW_ENGINE_BCS8,
	IEGD_HW_ENGINE_MAX,
};

#define IEGD_HW_ENGINE_MAX_INSTANCE 9

/*
 * Upper bound on the number of gpuvm handles a single
 * IEGD_IOCTL_EXEC_BATCHBUFFER call may reference.  Validated at the IAL
 * boundary before any allocation/copy_from_user, so a userspace caller
 * cannot trigger arbitrary kernel allocations via these counts.  1024
 * is comfortably above any realistic workload while keeping the
 * worst-case allocation small (1024 * sizeof(u32) = 4 KiB).
 */
#define IEGD_EXEC_MAX_GPUVM_HANDLES 1024U

enum iegd_guc_action
{
	/* H2G action codes (Host-to-GuC, sent as REQUEST or FAST_REQUEST) */
	XE_GUC_ACTION_SCHED_CONTEXT = 0x1000,
	XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET = 0x1001,
	XE_GUC_ACTION_HOST2GUC_UPDATE_CONTEXT_POLICIES = 0x100B,
	XE_GUC_ACTION_REGISTER_CONTEXT = 0x4502,
	XE_GUC_ACTION_DEREGISTER_CONTEXT = 0x4503,
	XE_GUC_ACTION_REGISTER_CONTEXT_MULTI_LRC = 0x4601,

	/*
	 * G2H event action codes (GuC-to-Host, sent as GUC_HXG_TYPE_EVENT,
	 * no corresponding H2G fence — dispatched out-of-band by ct_dispatch_g2h).
	 *
	 * SCHED_CONTEXT_MODE_DONE (0x1002) is GuC's asynchronous "completion"
	 * notification for the matching H2G action (0x1001
	 * SCHED_CONTEXT_MODE_SET).  The H2G ack only confirms the request was
	 * received; the context is only actually quiesced once the DONE event
	 * arrives.  Recovery paths that rewind LRCs MUST wait for it (see
	 * iegd_ct_wait_for_sched_done()).
	 *
	 * NOTE: the action code is 0x1002 per the GuC ABI (xe
	 * XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE); 0x1007 is
	 * SET_CONTEXT_PREEMPTION_TIMEOUT and must not be used here.
	 */
	XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE = 0x1002,

	/* G2H unsolicited events (GuC -> host notifications) */
	XE_GUC_ACTION_CONTEXT_RESET_NOTIFICATION = 0x1008,
	XE_GUC_ACTION_ENGINE_FAILURE_NOTIFICATION = 0x1009,
	XE_GUC_ACTION_NOTIFY_MEMORY_CAT_ERROR = 0x6000,
	XE_GUC_ACTION_NOTIFY_FLUSH_LOG_BUFFER_TO_FILE = 0x8003,
	XE_GUC_ACTION_NOTIFY_CRASH_DUMP_POSTED = 0x8004,
	XE_GUC_ACTION_NOTIFY_EXCEPTION = 0x8005,
};

/**
 * struct iegd_lrc - Logical ring context backing one exec queue instance
 * @buf: Buffer holding the ring image
 * @ggtt: GGTT mapping used for the ring
 * @ppgtt: PPGTT used for bound GPUVMs
 * @ring: Ring size and tail bookkeeping
 * @desc: GuC descriptor address
 * @fence_ctx: Per-LRC fence context for IRQ-driven completion tracking
 */
struct iegd_lrc
{
	struct iegd_buffer_object *buf;
	struct iegd_ggtt *ggtt;
	struct iegd_ppgtt *ppgtt;
	struct
	{
		uint32_t size;
		uint32_t tail;
		uint32_t old_tail;
	} ring;
	uint64_t desc;
	/** @fence_ctx: per-LRC fence context for IRQ-driven completion tracking */
	struct iegd_hw_fence_ctx fence_ctx;
};

/**
 * struct iegd_guc_exec_context - GuC-side execution context state
 * @q: Back-pointer to the owning exec queue
 * @state: GuC registration and enablement flags
 * @wqi_head: GuC workqueue item head index
 * @wqi_tail: GuC workqueue item tail index
 * @ctx_id: Assigned GuC context ID
 */
struct iegd_guc_exec_context
{
	struct iegd_exec_queue *q;
	oal_atomic_t state;
	u32 wqi_head;
	u32 wqi_tail;
	u16 ctx_id;
};

/**
 * struct iegd_guc_job - One submitted GuC batchbuffer job
 * @q: Owning exec queue
 * @gpuvms: GPUVMs referenced by the job
 * @iegd_priv: File-private context that submitted the job
 * @job_done_work: Deferred completion work item
 * @fence: Fence used to signal job completion
 * @fence_cb: Fence callback hook
 * @num_gpuvms: Number of GPUVM references in @gpuvms
 * @seqno: Completion seqno for the job
 * @batch_addr: Batchbuffer addresses copied inline after the struct
 */
struct iegd_guc_job
{
	struct iegd_exec_queue *q;
	struct iegd_gpuvm **gpuvms;
	struct iegd_file_private *iegd_priv;
	oal_work_t job_done_work;
	struct iegd_hw_fence *fence;
	struct iegd_hw_fence_cb fence_cb;
	u32 num_gpuvms;
	u32 seqno;
	u64 batch_addr[];
};

/* Default scheduling policy values (match Xe driver out-of-box behaviour). */
#define GUC_CONTEXT_POLICIES_KLV_TIMESLICE_US_DEFAULT 1000u /* 1 ms */
#define GUC_CONTEXT_POLICIES_KLV_PREEMPT_TIMEOUT_US_DEFAULT                                                            \
	(640u * 1000u) /* 640 ms — matches Xe XE_HW_ENGINE_PREEMPT_TIMEOUT */

/* GuC scheduling priority (GuC ABI-stable, from guc_scheduler_abi.h). */
#define GUC_CLIENT_PRIORITY_KMD_HIGH 0u
#define GUC_CLIENT_PRIORITY_KMD_NORMAL 2u

/**
 * struct iegd_exec_queue_sched_props - GuC scheduling parameters for a queue
 * @timeslice_us: Requested timeslice in microseconds
 * @preempt_timeout_us: Preemption timeout in microseconds
 * @guc_priority: GuC-native priority (GUC_CLIENT_PRIORITY_KMD_*)
 */
struct iegd_exec_queue_sched_props
{
	u32 timeslice_us;
	u32 preempt_timeout_us;
	/** @guc_priority: GuC-native priority (GUC_CLIENT_PRIORITY_KMD_*). */
	u32 guc_priority;
};

/**
 * struct iegd_exec_queue_hangcheck - Per-exec-queue hangcheck (TDR) state
 *
 * Two complementary detection windows guard each exec queue:
 *
 *   @timeout_ms (stall window) — how long the HW completion seqno is
 *       allowed to stay frozen before the queue is declared hung.
 *       Fires when the GPU stops making *any* visible progress
 *       (classic stuck-in-shader / preemption-lost / CT-lost hang).
 *       Two consecutive ticks with no seqno advance trigger
 *       ban_and_recover().  Default 2000 ms, bounded [100 ms, 60 s]
 *       via iegd_hangcheck_set_timeout().
 *
 *   @max_job_ms (job lifetime ceiling) — how long a *single* job is
 *       allowed to remain in flight even if the seqno keeps moving.
 *       Catches pathological jobs that legitimately advance progress
 *       markers but never complete (infinite loop containing
 *       MI_STORE_DATA_IMM, compute kernel with per-iter timestamps,
 *       etc.).  Set 0 to disable; default 5 * @timeout_ms.
 *
 * @work:                delayed work that fires every @timeout_ms ms
 * @last_seqno:          HW seqno snapshot from the previous timer tick
 * @pending_seqno:       highest submitted seqno (set at submit time)
 * @timeout_ms:          stall-window detection period (see above)
 * @max_job_ms:          single-job lifetime ceiling (see above)
 * @tracked_start_seqno: start_seqno value at which @job_started_at was
 *                       recorded; used to detect when a new job begins
 *                       so the long-running timer resets
 * @job_started_at:      ktime when @tracked_start_seqno was observed
 * @active:              true while the timer is armed
 * @stalled:             true if seqno didn't advance on the last tick
 */
struct iegd_exec_queue_hangcheck
{
	oal_delayed_work_t work;
	u32 last_seqno;
	u32 pending_seqno;
	u32 timeout_ms;
	u32 max_job_ms;
	u32 tracked_start_seqno;
	oal_ktime_t job_started_at;
	bool active;
	bool stalled;
};

/* Per-exec-queue state flags (stored in guc_exec_context.state) */
#define EXEC_QUEUE_STATE_REGISTERED BIT(0)
#define EXEC_QUEUE_STATE_ENABLED BIT(1)
#define EXEC_QUEUE_STATE_BANNED BIT(2)
#define EXEC_QUEUE_STATE_WEDGED BIT(3)

/**
 * struct iegd_exec_queue - Driver state for one executable GPU queue
 * @refcount: Lifetime reference count
 * @submit_lock: Serializes concurrent submissions
 * @engine_class: Engine class assigned to this queue
 * @dev: Owning device
 * @hwe: Hardware engine backing this queue
 * @num_batchbuffers: Number of batchbuffers submitted per job
 * @guc: Owning GuC state
 * @gctx: GuC execution context
 * @inflight_jobs: Number of in-flight jobs
 * @inflight_wq: Wait queue for available inflight slots
 * @registered: True once registered with GuC
 * @submission_enabled: True while submissions are allowed
 * @sched_props: GuC scheduling properties
 * @hangcheck: Per-queue hangcheck state
 * @guc_reset_work: Deferred work item for GuC-initiated per-queue recovery
 * @guc_reset_reason: Static log string captured when reset work is queued
 * @lrc: Flexible array of per-batch logical ring contexts
 */
struct iegd_exec_queue
{
	/** @refcount: reference count; release via iegd_exec_queue_put() */
	oal_kref_t refcount;
	/**
	 * @submit_lock: serialises concurrent submissions to this exec queue.
	 *
	 * Guards the per-queue state mutated during submission: next_seqno
	 * (via iegd_hw_fence_init), lrc->ring.tail (via ops->emit_job),
	 * gctx->wqi_tail (via wq_item_append), and the registered /
	 * submission_enabled flags (via register_exec_queue).  Held from
	 * fence init through GuC CT dispatch; released before returning
	 * the seqno to userspace.
	 */
	oal_mutex_t submit_lock;
	enum iegd_engine_class engine_class;
	struct iegd_device *dev;
	struct iegd_hw_engine *hwe;
	uint32_t num_batchbuffers;
	struct iegd_guc *guc;
	struct iegd_guc_exec_context *gctx;
	/** @inflight_jobs: number of jobs currently in-flight on this queue */
	oal_atomic_t inflight_jobs;
	/** @inflight_wq: woken when inflight_jobs decreases (slot freed) */
	oal_waitqueue_head_t inflight_wq;
	bool registered;
	bool submission_enabled;
	struct iegd_exec_queue_sched_props sched_props;
	struct iegd_exec_queue_hangcheck hangcheck;
	/*
	 * GuC-initiated recovery work.  GuC reports context reset / engine
	 * failure / CAT error as unsolicited G2H events, which are dispatched
	 * from the G2H worker while it holds ct_lock.  The recovery itself
	 * (per-queue stop) issues blocking CT round-trips, so it must NOT run
	 * in that context — instead ct_handle_event() hands the queue to this
	 * work item, which runs the ban + stop / GT-reset escalation in a
	 * plain process context with no ct_lock held.  @guc_reset_reason is a
	 * static log string captured at enqueue time.
	 */
	oal_work_t guc_reset_work;
	const char *guc_reset_reason;
	/*
	 * Async exec-queue teardown work.  EXEC_QUEUE_DESTROY defers the GuC
	 * context DISABLE/DEREGISTER (blocking CT round-trips + SCHED_DONE wait,
	 * up to ~1 s) to a generic system-wq worker so the destroy ioctl returns
	 * immediately and per-scene context churn does not stall the client.
	 */
	oal_work_t destroy_work;
	/** @destroy_work_queued: IDR queue reference belongs to async destroy work. */
	bool destroy_work_queued;
	/**
	 * @seqno_kva: kernel VA of the first u32 in the per-queue seqno page.
	 *
	 * Written by fence_signal_locked() (under irq->lock) with the seqno of
	 * every completed job, giving userspace a zero-syscall completion
	 * indicator.  NULL after exec_queue_release() as a safety sentinel.
	 */
	u32 *seqno_kva;
	/**
	 * @seqno_gpuvm: queue-owned reference to the seqno page GPUVM handle object.
	 *
	 * Keeps the underlying buffer and vmap alive even if userspace closes
	 * seqno_bo_handle before the queue is destroyed. Released in
	 * exec_queue_release().
	 */
	struct iegd_gpuvm *seqno_gpuvm;
	/**
	 * @id: per-file exec_queue_idr handle. Normal EXEC_QUEUE_DESTROY keeps the
	 * IDR slot reserved until the last queue reference drains; fd close detaches
	 * the slot early because no further userspace operation can use it.
	 */
	u32 id;
	/** @iegd_priv: owning file-private, held until queue release completes. */
	struct iegd_file_private *iegd_priv;
	struct iegd_lrc lrc[];
};

/**
 * struct iegd_ring_ops - Engine-specific batchbuffer emission hooks
 * @emit_job: Emit one job into the engine's ring format
 */
struct iegd_ring_ops
{
	void (*emit_job)(struct iegd_guc_job *job);
};

#endif /* _IEGD_EXEC_TYPES_H_ */
