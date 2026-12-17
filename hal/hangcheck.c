/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * DOC: Per-exec-queue hangcheck (TDR) with seqno-based detection
 *
 * Terminology: this driver uses "hangcheck" for what xe and the Windows
 * graphics stack call TDR (Timeout Detection and Recovery).  The two
 * terms are interchangeable — both refer to the per-exec-queue watchdog
 * implemented in this file.  The name "hangcheck" was kept here for
 * historical/i915 continuity; reviewers and porters from xe/Windows
 * should read every reference to "hangcheck" as TDR.
 *
 * Each exec queue has a delayed_work timer that fires every @timeout_ms
 * (default 2 s).  On each tick, the hangcheck reads the HW completion
 * seqno from the LRC PPHWSP and compares it with the previous snapshot.
 *
 * If the GPU has pending work (pending_seqno > hw_seqno) and the HW
 * seqno has not advanced since the last tick, the queue is declared hung.
 * The offending queue is banned and an async GT reset is triggered.
 *
 * If the GT reset fails, the device is declared wedged and all future
 * submissions return -EIO.
 */

#include "oal.h"
#include "iegd.h"
#include "hangcheck.h"
#include "exec_types.h"
#include "exec_internal.h"
#include "exec_queue.h"
#include "hw_engine.h"
#include "hw_fence.h"
#include "guc.h"
#include "guc_ct.h"
#include "hal.h"
#include "mocs.h"
#include "regs/cmn_guc_regs.h"

/* ── wedged state ─────────────────────────────────────────────────── */

/**
 * iegd_emit_wedged_uevent - Notify userspace/platform of a wedge event
 * @dev: the iegd device
 * @wedged_val: value for the WEDGED= environment variable
 *
 * Sends a KOBJ_CHANGE uevent carrying "WEDGED=<wedged_val>" on the iegd
 * char device's kobject.  This mirrors xe's drm_dev_wedged_event() but
 * uses our own device kobject because iegd is a PCI/char driver with no
 * struct drm_device.  It is a notification only: the kernel performs the
 * actual recovery itself (see wedge_recovery_work_fn).
 */
static void iegd_emit_wedged_uevent(struct iegd_device *dev, const char *wedged_val)
{
	char event[48];
	char *envp[] = {event, NULL};

	if (!dev->device) {
		return;
	}

	oal_snprintf(event, sizeof(event), "WEDGED=%s", wedged_val);
	oal_device_uevent_change(dev->device, envp);
}

/**
 * iegd_device_wedged - Check if the device is wedged
 * @dev: the iegd device
 *
 * Returns true if the device has been permanently declared wedged.
 */
bool iegd_device_wedged(struct iegd_device *dev) { return oal_atomic_read(&dev->wedged.flag) != 0; }

/**
 * iegd_device_declare_wedged - Permanently wedge the device
 * @dev: the iegd device
 *
 * Marks the device as wedged (all submissions return -EIO) and sets
 * every live exec queue to the WEDGED state.  Called when GT reset
 * fails or when wedge mode is ON_ANY_HANG.
 *
 * After wedging, it notifies userspace via a uevent (Gap 1) and queues
 * the in-kernel recovery worker (Gap 2) which attempts a GT reset + re-init
 * so a single device can come back without a module reload.
 */
void iegd_device_declare_wedged(struct iegd_device *dev)
{
	struct iegd_exec_queue *q = NULL;
	int id = 0;

	if (oal_atomic_xchg(&dev->wedged.flag, 1)) {
		return; /* already wedged */
	}

	ERR("iegd: device declared WEDGED — all submissions blocked\n");

	oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
	oal_idr_for_each_entry(&dev->guc.submission_state.exec_queue_lookup, q, id) { set_exec_queue_wedged(q); }
	oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

	/*
	 * Gap 1: tell the platform the device wedged.  The advertised
	 * recovery methods mirror xe (rebind / bus-reset).  This is a
	 * breadcrumb for any health/telemetry agent; it does not by itself
	 * drive recovery because we ship kernel-only.
	 *
	 * Last-resort recovery: if the in-kernel GDRST recovery below is
	 * exhausted (or GT reset keeps failing), userspace can recover the
	 * device in place via the PCI core sysfs that already exists for any
	 * registered pci_driver -- no extra kernel code is needed to expose
	 * it:
	 *     echo <BDF> > /sys/bus/pci/drivers/iegd/unbind   # iegd_pci_remove()
	 *     echo <BDF> > /sys/bus/pci/drivers/iegd/bind     # iegd_pci_probe()
	 * or a full PCI reset via /sys/bus/pci/devices/<BDF>/reset.  This is
	 * the "rebind" method advertised above and matches how upstream xe
	 * delegates final recovery to userspace.  NOTE: this rebind path is
	 * available but not yet hardened for the wedged case -- making it a
	 * guaranteed recovery requires iegd_pci_remove() to be proven
	 * hang-free against a dead GuC (cancel the per-queue guc_reset_work
	 * and avoid blocking on a failing teardown GT reset).  Treat it as
	 * best-effort until that follow-up lands.
	 */
	iegd_emit_wedged_uevent(dev, "rebind,bus-reset");

	/*
	 * Gap 2: attempt in-kernel recovery so one device can come back in
	 * place (xe achieves this via a userspace-driven rebind; we do the
	 * equivalent in the kernel).
	 */
	oal_schedule_work(&dev->wedge_recovery_worker);
}

/* ── GT reset worker ──────────────────────────────────────────────── */

/**
 * gt_reset_work_fn - Async GT reset worker
 * @work: the work_struct embedded in iegd_device.gt_reset_worker
 *
 * Performs a full GT reset (GDRST), TLB invalidation, GuC firmware
 * reload, and CT channel re-enable.  On failure, declares the device
 * wedged.
 */
/**
 * disarm_all_queues - Cancel hangcheck timers on every live exec queue
 * @dev: the device
 *
 * Called at the top of GT reset so that pending hangcheck timers don't
 * mis-fire (and re-trigger reset) while the engines/GuC are being
 * re-initialised.  Each queue is re-armed on its next submission via
 * iegd_hangcheck_arm().
 */
static void disarm_all_queues(struct iegd_device *dev)
{
	struct iegd_exec_queue *q = NULL;
	int id = 0;

	/*
	 * Phase 1: under the lock, mark every queue's hangcheck inactive.
	 * A timer that fires after this point bails at its !active check and
	 * none re-arm.  This is cheap and never sleeps, so holding the lock
	 * here is safe.
	 */
	oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
	oal_idr_for_each_entry(&dev->guc.submission_state.exec_queue_lookup, q, id)
	{
		oal_write_once(q->hangcheck.active, false);
	}
	oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

	/*
	 * Phase 2: cancel each timer WITHOUT holding guc_id_lock.
	 *
	 * An in-flight hangcheck work item may be parked inside
	 * iegd_guc_exec_queue_stop() spin-waiting in
	 * iegd_ct_wait_for_sched_done() for the SCHED_CONTEXT_MODE_DONE G2H.
	 * That wait can run for up to ~640 ms.  If we held guc_id_lock across
	 * oal_cancel_delayed_work_sync() we would block every other path that
	 * needs the lock for that whole window, and risk a deadlock against
	 * the submission paths the stopped queue may still be unwinding.
	 *
	 * Re-acquire the lock only long enough to fetch the next queue and
	 * take a reference (so a concurrent destroy cannot free it), then
	 * drop the lock before cancelling.
	 */
	id = 0;
	for (;;) {
		bool got_ref = false;

		oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
		q = oal_idr_get_next(&dev->guc.submission_state.exec_queue_lookup, &id);
		if (!q) {
			/* IDR exhausted — every queue has been processed. */
			oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);
			break;
		}
		/*
		 * A queue mid-destroy may already have refcount 0.  In that
		 * case skip it (its own teardown cancels the timer) and keep
		 * scanning — do NOT break, or later queues would be left with
		 * their hangcheck timers still armed across the GT reset.
		 */
		got_ref = oal_kref_get_unless_zero(&q->refcount);
		oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

		if (got_ref) {
			oal_cancel_delayed_work_sync(&q->hangcheck.work);
			iegd_exec_queue_put(q);
		}
		id++;
	}
}

/**
 * iegd_gt_bringup - Re-initialise GT, GuC and CT after a reset
 * @dev: the device
 *
 * Runs the common post-reset bring-up (steps 2-7) shared by the GT reset
 * worker and the wedge recovery worker.  The caller must already have
 * performed the actual reset (GDRST GRDOM_FULL) and quiesced CT.
 *
 * Returns 0 on success or a negative errno; on error the caller decides
 * whether to declare the device wedged.
 */
static int iegd_gt_bringup(struct iegd_device *dev)
{
	struct iegd_exec_queue *q = NULL;
	int id = 0;
	int ret = 0;

	/*
	 * Steps 2-6 below all program GT-domain MMIO (GGTT TLB invalidate
	 * descriptors, WOPCM partition registers, per-engine ring regs, GuC
	 * reload SOFT_SCRATCH + DMA, CT SELF_CFG scratch).  All need force-wake
	 * held on GT0; iegd_gt_reset() released its own FW grip on the way out,
	 * and the GT may have re-entered RC6 by the time we get here.  Without
	 * holding FW across the whole bring-up sequence, writes are silently
	 * dropped (WOPCM -EIO, GuC bootrom never runs, CT SELF_CFG -ENXIO).
	 *
	 * Hold a single FW grip across the entire re-init.  force_wake is
	 * refcounted, so the nested get/put pairs inside helpers like
	 * iegd_hw_engines_restart() and iegd_guc_reload() only bump and drop
	 * the reference — the hardware grip we take here stays asserted until
	 * our matching put below.
	 */
	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		return ret;
	}

	/*
	 * Step 2: Re-program PAT + MOCS on main GT.  GDRST clears these
	 * banks, so reset recovery must restore them before engines resume
	 * and before GuC/CT traffic is re-enabled.
	 */
	pat_init(dev, XE_GT_TYPE_MAIN);
	mocs_init(dev, XE_GT_TYPE_MAIN);

	/*
	 * Step 3: GGTT TLB invalidate. GT reset clears engine TLB state but
	 * not the GuC's GGTT TLB; use `ggtt_invalidate_tlb()` to run the
	 * platform-specific invalidation sequence. Force the dirty flag so
	 * the helper does not early-out -- after a GT reset we must flush
	 * unconditionally regardless of pending PTE-write state.
	 */
	oal_atomic_set(&dev->ggtt.tlb_invalidation, 1);
	ret = ggtt_invalidate_tlb(&dev->ggtt);
	if (ret) {
		force_wake_put(dev, XE_GT_TYPE_MAIN);
		return ret;
	}

	/*
	 * Step 4: Re-partition WOPCM.  iegd_wopcm_init() handles the
	 * "registers already locked" case so this is safe across resets.
	 * Required because iegd_guc_reload() reads WOPCM layout.
	 */
	ret = iegd_guc_wopcm_reinit(dev);
	if (ret) {
		force_wake_put(dev, XE_GT_TYPE_MAIN);
		ERR("iegd: WOPCM re-init failed (%d)\n", ret);
		return ret;
	}

	/*
	 * Step 5: Reprogram per-engine MMIO (RING_HWSTAM, RING_HWS_PGA,
	 * RING_MODE, RING_CMD_CCTL, RING_MI_MODE).  GT reset wipes these
	 * registers; without re-programming, GuC's CT bring-up will time
	 * out (-110) because GuC cannot drive the engines in legacy mode.
	 */
	ret = iegd_hw_engines_restart(dev);
	if (ret) {
		force_wake_put(dev, XE_GT_TYPE_MAIN);
		ERR("iegd: engine restart failed (%d)\n", ret);
		return ret;
	}

	/* Step 6: Reload GuC firmware */
	ret = iegd_guc_reload(dev);
	if (ret) {
		force_wake_put(dev, XE_GT_TYPE_MAIN);
		ERR("iegd: GuC reload failed (%d)\n", ret);
		return ret;
	}

	/* Step 7: Re-enable CT channel (SELF_CFG registrations + CONTROL_CTB
	 * ENABLE, all via MMIO).  This recovers deterministically because the
	 * reset path uses GDRST(GRDOM_FULL) only — exactly like xe.  A PCI
	 * Function Level Reset must NOT be used in the reset path: it tears
	 * down function-level GuC/CTB state that a post-reset GuC reload cannot
	 * reconstruct, which made CONTROL_CTB(ENABLE) NACK with
	 * CTB_INVALID_DESC (error=0x306).
	 */
	ret = iegd_ct_enable(dev);
	force_wake_put(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		ERR("iegd: CT re-enable failed (%d)\n", ret);
		return ret;
	}

	/*
	 * Step 7: Mark all registered queues as unregistered so they
	 * re-register with the fresh GuC on next submission.  Banned
	 * queues stay banned (state bit preserved).
	 *
	 * This also closes the ENABLE-race for idle queues: clearing
	 * q->registered here ensures iegd_submit_exec() always calls
	 * register_exec_queue() before sending ENABLE, even for a queue
	 * whose last job completed cleanly before the reset.
	 * iegd_guc_replay_inflight() therefore only needs to handle
	 * in-flight (Class A) queues; idle queues need no proactive
	 * re-registration.
	 */
	oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
	oal_idr_for_each_entry(&dev->guc.submission_state.exec_queue_lookup, q, id)
	{
		q->registered = false;
		q->submission_enabled = false;
	}
	oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

	return 0;
}

static void gt_reset_work_fn(oal_work_t *work)
{
	struct iegd_device *dev = NULL;
	int ret = 0;

	dev = oal_container_of(work, struct iegd_device, gt_reset_worker);

	if (iegd_device_wedged(dev)) {
		ERR("iegd: GT reset skipped — device is wedged\n");
		/* Release the claim so a healthy re-init path can retry. */
		oal_atomic_set(&dev->wedged.reset_in_progress, 0);
		return;
	}

	INFO("iegd: GT reset worker starting\n");

	/*
	 * dev->wedged.reset_in_progress was set to 1 by iegd_gt_reset_async()
	 * when this work was claimed; it stays 1 throughout the reset so new
	 * submissions block on submit_wq rather than proceeding.  Cleared at
	 * the bottom of this function ("out:" label), which wakes submit_wq
	 * so blocked submissions can re-evaluate the device state.
	 */
	disarm_all_queues(dev);

	/*
	 * Step 0: Quiesce CT.  GuC is about to be killed by GDRST; without
	 * this, any thread currently inside iegd_ct_send_recv() would spin
	 * to G2H_POLL_TIMEOUT_MS waiting for a reply that never arrives,
	 * and orphan fence pointers would linger in fence_lookup across
	 * the iegd_ct_enable() re-init.  iegd_ct_stop() marks the channel
	 * disabled, fails every in-flight fence with -ENXIO, and clears
	 * the lookup so post-reset bring-up starts clean.
	 */
	iegd_ct_stop(dev);

	/*
	 * Step 1: Full GT reset (GDRST GRDOM_FULL).  This is exactly how xe
	 * recovers (do_gt_reset); it resets the engines and forces a fresh
	 * GuC firmware DMA upload during bring-up while preserving the GGTT
	 * and GuC-side CTB state the subsequent CONTROL_CTB(ENABLE) needs.
	 * A PCI Function Level Reset must NOT be used here: it tears down
	 * function-level GuC/CTB state that a post-reset GuC reload cannot
	 * reconstruct, which makes CONTROL_CTB(ENABLE) NACK with
	 * CTB_INVALID_DESC (0x306).
	 */
	ret = iegd_gt_reset(dev);
	if (ret) {
		ERR("iegd: GT reset failed (%d) — declaring wedged\n", ret);
		iegd_device_declare_wedged(dev);
		goto out;
	}

	/* Steps 2-8: re-initialise GT, GuC and CT. */
	ret = iegd_gt_bringup(dev);
	if (ret) {
		ERR("iegd: GT re-init failed (%d) — declaring wedged\n", ret);
		iegd_device_declare_wedged(dev);
		goto out;
	}

	/*
	 * Step 9: Replay in-flight jobs.  Ring commands for jobs that were
	 * submitted but not yet completed by the GPU are still in each
	 * queue's ring buffer (GGTT/PPGTT survive GT reset).  Re-register
	 * those queues with the fresh GuC and kick submission so the GPU
	 * picks up where it left off.  Banned queues (the hang culprit)
	 * are skipped — their fences were already cancelled.
	 */
	ret = iegd_guc_replay_inflight(dev);
	if (ret) {
		ERR("iegd: GT replay failed (%d) — declaring wedged\n", ret);
		iegd_device_declare_wedged(dev);
		goto out;
	}

	INFO("iegd: GT reset complete — GuC + CT restored\n");

out:
	/* Open the gate either way: on success new work flows again;
	 * on failure the wedged.flag check will reject submissions.
	 */
	oal_atomic_set(&dev->wedged.reset_in_progress, 0);
	/*
	 * Wake any submission ioctls that blocked while the reset ran.
	 * They will re-evaluate wedged.flag: healthy → proceed, still
	 * wedged → -EIO.
	 */
	oal_wake_up_all(&dev->wedged.submit_wq);
}

/**
 * iegd_gt_reset_worker_init - Initialize the async GT reset worker
 * @dev: the iegd device
 */
void iegd_gt_reset_worker_init(struct iegd_device *dev) { oal_init_work(&dev->gt_reset_worker, gt_reset_work_fn); }

/**
 * wedge_recovery_work_fn - In-kernel wedge recovery worker
 * @work: the work_struct embedded in iegd_device.wedge_recovery_worker
 *
 * Queued by iegd_device_declare_wedged().  Attempts to bring a wedged
 * device back without a module reload by performing a full GT reset
 * (GDRST GRDOM_FULL) followed by a full GT/GuC/CT re-init, then clearing
 * the wedged state.  This is the kernel-only equivalent of xe's userspace
 * rebind recovery (Gap 2).
 *
 * Recovery deliberately uses GDRST only, exactly like xe: a function-level
 * reset (FLR) wipes GuC/CTB state that a post-reset GuC reload cannot
 * rebuild, which makes CONTROL_CTB(ENABLE) NACK with CTB_INVALID_DESC
 * (0x306).  If the re-init fails the device stays wedged and a
 * rebind/module reload is then required.
 */
static void wedge_recovery_work_fn(oal_work_t *work)
{
	struct iegd_device *dev = oal_container_of(work, struct iegd_device, wedge_recovery_worker);
	struct iegd_exec_queue *q = NULL;
	int id = 0;
	int ret = 0;

	/* Only one recovery at a time. */
	if (oal_atomic_xchg(&dev->wedged.recovering, 1) == 1) {
		return;
	}

	INFO("iegd: wedge recovery starting — GT reset + re-init\n");

	/* Stop hangcheck timers and quiesce CT before resetting the HW. */
	disarm_all_queues(dev);
	iegd_ct_stop(dev);

	/*
	 * Re-establish a known GT baseline via GDRST(GRDOM_FULL) + the shared
	 * bring-up, exactly like xe.  No FLR: a function-level reset wipes
	 * GuC/CTB state a post-reset GuC reload cannot rebuild and makes
	 * CONTROL_CTB(ENABLE) NACK with CTB_INVALID_DESC (0x306).
	 */
	ret = iegd_gt_reset(dev);
	if (ret) {
		ERR("iegd: wedge recovery GT reset failed (%d) — staying wedged\n", ret);
		goto out;
	}

	ret = iegd_gt_bringup(dev);
	if (ret) {
		ERR("iegd: wedge recovery re-init failed (%d) — staying wedged\n", ret);
		goto out;
	}

	/*
	 * Success: clear the collateral WEDGED bit on every queue (queues
	 * that were specifically BANNED for hanging keep that bit), then
	 * drop the device-level wedged state so submissions flow again.
	 */
	oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
	oal_idr_for_each_entry(&dev->guc.submission_state.exec_queue_lookup, q, id) { clear_exec_queue_wedged(q); }
	oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

	oal_atomic_set(&dev->wedged.flag, 0);

	/*
	 * Replay in-flight jobs on non-banned queues whose ring commands
	 * survived the reset.  Must come after wedged.flag is cleared so
	 * the re-registration CT messages aren't rejected.
	 */
	ret = iegd_guc_replay_inflight(dev);
	if (ret) {
		ERR("iegd: wedge recovery replay failed (%d) — staying wedged\n", ret);
		/* Restore the wedge without scheduling another recovery attempt. */
		oal_atomic_set(&dev->wedged.flag, 1);
		oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
		oal_idr_for_each_entry(&dev->guc.submission_state.exec_queue_lookup, q, id) { set_exec_queue_wedged(q); }
		oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);
		goto out;
	}

	INFO("iegd: wedge recovery complete — device restored\n");

	/* Mirror xe's "recovered through reset" notification. */
	iegd_emit_wedged_uevent(dev, "none");

out:
	oal_atomic_set(&dev->wedged.recovering, 0);
	/*
	 * Wake any submission ioctls that blocked during wedge recovery.
	 * On success wedged.flag was cleared above so they proceed; on
	 * failure it stays set and they get -EIO (permanent wedge).
	 */
	oal_wake_up_all(&dev->wedged.submit_wq);
}

/**
 * iegd_wedge_recovery_worker_init - Initialize the wedge recovery worker
 * @dev: the iegd device
 */
void iegd_wedge_recovery_worker_init(struct iegd_device *dev)
{
	oal_init_work(&dev->wedge_recovery_worker, wedge_recovery_work_fn);
}

/**
 * iegd_gt_reset_async - Queue an async GT reset; drop the request if one
 *                       is already in flight.
 * @dev: the iegd device
 *
 * Multiple call sites can land here in quick succession (hangcheck timer
 * on engine A, CAT_ERROR G2H on engine B, CONTEXT_RESET G2H for the
 * same queue, patch-10 stop-ack timeout escalation, ...).  Without a
 * guard each path would queue the worker independently, and the
 * underlying schedule_work() semantics would cause the worker to run
 * back-to-back N times — N separate full GT resets to address a single
 * recovery event.  Worse, two recovery callers can simultaneously poke
 * GDRST MMIO between worker invocations, leaving the GT in an undefined
 * intermediate state.
 *
 * Use dev->wedged.reset_in_progress as a one-shot claim flag (matches
 * the pattern xe uses in xe_gt_reset_async()).  Whoever wins the atomic
 * xchg(0->1) is responsible for scheduling the worker; losers log and
 * skip.  The worker clears the flag at completion, so a genuinely new
 * hang after recovery is free to claim a fresh slot.
 */
static void iegd_gt_reset_async(struct iegd_device *dev)
{
	if (oal_atomic_xchg(&dev->wedged.reset_in_progress, 1) == 1) {
		INFO("iegd: GT reset already in flight — skipping request\n");
		return;
	}
	oal_schedule_work(&dev->gt_reset_worker);
}

/* ── per-exec-queue hangcheck timer ───────────────────────────────── */

/**
 * ban_and_recover - Recovery path for a hung queue.
 * @q: the hung exec queue
 * @reason: short string describing the trigger, for logs
 *
 * Bans the hung queue and triggers a full GT reset to restore the GPU
 * engine to a known-good state.  A per-queue stop (SCHED_DISABLE +
 * DEREGISTER) is attempted first as a clean-up step so the GT reset
 * starts with no stale context registered in GuC's tables, but a GT
 * reset always follows regardless.
 *
 * Per-queue stop alone is NOT sufficient recovery: SCHED_DISABLE only
 * removes the context from GuC's scheduler; it does NOT reset the GPU
 * engine hardware.  When a context is stuck mid-execution the engine
 * may be in a corrupted state, and GuC will reject subsequent
 * REGISTER_CONTEXT calls (error 0x0070) until the engine is reset via
 * GDRST.  Skipping the GT reset after a successful per-queue stop caused
 * exactly this failure: REGISTER_CONTEXT failures on the next test run.
 *
 * This matches the iegd_hangcheck_handle_guc_reset() path which always
 * calls iegd_gt_reset_async() regardless of per-queue teardown state.
 *
 * Innocent bystander queues are replayed by iegd_guc_replay_inflight()
 * after the reset succeeds.
 */
static void ban_and_recover(struct iegd_exec_queue *q, const char *reason)
{
	int ret = 0;

	/*
	 * Attempt a clean per-queue stop first (SCHED_DISABLE + DEREGISTER).
	 * If GuC acks both, the context is cleanly removed from GuC's tables
	 * before the GT reset, which prevents GuC from seeing a stale
	 * registered context after the engine comes back up.  If the stop
	 * fails (GuC unresponsive), skip straight to the GT reset.
	 */
	ret = iegd_guc_exec_queue_stop(q);

	set_exec_queue_banned(q);
	iegd_hw_fence_cancel_ctx(&q->lrc[0].fence_ctx, -ECANCELED);

	if (ret == 0) {
		ERR("iegd: exec queue guc_id=%u BANNED (%s) — per-queue stop succeeded, triggering GT reset for engine "
			"recovery\n",
			q->gctx->ctx_id, reason);
	} else {
		ERR("iegd: exec queue guc_id=%u BANNED (%s) — per-queue stop failed (%d), escalating to GT reset\n",
			q->gctx->ctx_id, reason, ret);
	}

	/*
	 * Always trigger a GT reset after a confirmed hang.  The per-queue
	 * stop cleaned up GuC's scheduler tables, but only GDRST restores
	 * the engine hardware to a state where GuC will accept new
	 * REGISTER_CONTEXT calls.
	 */
	iegd_gt_reset_async(q->dev);
}

/**
 * iegd_hangcheck_handle_guc_reset - Entry point for GuC-reported context reset
 * @q: the exec queue GuC reported as reset / failed
 * @reason: short string for logs (e.g. "GuC CONTEXT_RESET")
 *
 * When GuC explicitly reports a context as reset/failed, the context is
 * provably dead (GuC already killed it).  Ban immediately and cancel
 * fences — no per-queue stop needed because GuC already did it.  Then
 * trigger a GT reset to recover the engine state for other queues.
 *
 * MUST run in a plain process context with NO ct_lock held.
 */
static void iegd_hangcheck_handle_guc_reset(struct iegd_exec_queue *q, const char *reason)
{
	if (!q) {
		return;
	}

	if (exec_queue_banned(q)) {
		DBG("iegd: GuC reset for already-banned guc_id=%u (%s) — skipping\n", q->gctx->ctx_id, reason ? reason : "?");
		/*
		 * GuC reports the context dead.  If EXEC_QUEUE_DESTROY or closing the file banned it while a job was
		 * running, nobody has cancelled that job's fence (hangcheck skips banned queues), so cancel it here;
		 * it is idempotent if hangcheck already did.  No second GT reset: the ban accounted for recovery.
		 */
		iegd_hw_fence_cancel_ctx(&q->lrc[0].fence_ctx, -ECANCELED);
		return;
	}

	/*
	 * GuC explicitly told us this context is dead — ban unconditionally.
	 * Unlike the hangcheck-timer path, there's no ambiguity here: GuC
	 * already reset the context.
	 */
	set_exec_queue_banned(q);
	ERR("iegd: exec queue guc_id=%u BANNED (%s)\n", q->gctx->ctx_id, reason ? reason : "GuC reset");
	iegd_hw_fence_cancel_ctx(&q->lrc[0].fence_ctx, -ECANCELED);

	/*
	 * Trigger GT reset to clean up engine state.  Other (innocent)
	 * queues will be replayed by iegd_guc_replay_inflight().
	 */
	iegd_gt_reset_async(q->dev);
}

/**
 * guc_reset_work_fn - Deferred GuC-reset recovery worker (per exec queue)
 * @work: the work_struct embedded in iegd_exec_queue.guc_reset_work
 *
 * Queued by iegd_hangcheck_queue_guc_reset() from the G2H dispatch path.
 * Runs the blocking ban + per-queue-stop / GT-reset escalation here, in a
 * plain process context, so the blocking CT round-trips in
 * iegd_guc_exec_queue_stop() never run under ct_lock or inside the G2H
 * worker (which would self-deadlock waiting on its own acks).  Mirrors
 * xe, which kicks the deferred TDR worker (xe_sched_tdr_queue_imm) from
 * its reset handler rather than disabling the context inline.
 *
 * Drops the queue reference taken at enqueue time.
 */
static void guc_reset_work_fn(oal_work_t *work)
{
	struct iegd_exec_queue *q = oal_container_of(work, struct iegd_exec_queue, guc_reset_work);

	iegd_hangcheck_handle_guc_reset(q, q->guc_reset_reason);
	iegd_exec_queue_put(q);
}

/**
 * iegd_hangcheck_queue_guc_reset - Defer GuC-reported context recovery
 * @dev: the iegd device
 * @guc_id: guc_id from the G2H event payload
 * @reason: short static log string (must outlive the work item)
 *
 * Called from the G2H dispatch path (ct_handle_event) for
 * CONTEXT_RESET / ENGINE_FAILURE / CAT_ERROR notifications that carry a
 * guc_id.  Looks the queue up, takes a reference, and schedules
 * guc_reset_work_fn() to run the actual recovery off the ct_lock / G2H
 * worker context.  If the guc_id is unknown, escalates to a full async
 * GT reset.
 *
 * Returns true when the event is new (newly scheduled work item, or
 * unknown-guc_id escalation to GT reset).  Returns false only when a
 * recovery work item for this queue was already pending (duplicate event).
 * Callers use this to downgrade duplicate log messages from ERR to DBG.
 */
bool iegd_hangcheck_queue_guc_reset(struct iegd_device *dev, u32 guc_id, const char *reason)
{
	struct iegd_exec_queue *q = NULL;
	bool newly_scheduled = false;

	if (!dev) {
		return true; /* not a duplicate — caller should log at ERR */
	}

	oal_mutex_lock(&dev->guc.submission_state.guc_id_lock);
	q = oal_idr_find(&dev->guc.submission_state.exec_queue_lookup, guc_id);
	if (q && !oal_kref_get_unless_zero(&q->refcount)) {
		q = NULL;
	}
	oal_mutex_unlock(&dev->guc.submission_state.guc_id_lock);

	if (!q) {
		ERR("iegd: GuC reset for unknown guc_id=%u (%s) — full GT reset\n", guc_id, reason ? reason : "?");
		iegd_gt_reset_async(dev);
		return true; /* not a duplicate — escalate to ERR at call site */
	}

	/*
	 * If a recovery is already pending/running for this queue, the
	 * reference we just took is dropped immediately by the work item
	 * that wins; oal_schedule_work() coalesces duplicate queueings of
	 * the same already-pending work, so back-to-back GuC events for the
	 * same guc_id collapse to a single recovery.  exec_queue_banned()
	 * inside the handler then makes any second run a no-op.
	 *
	 * Return false only when the work was already queued (duplicate
	 * event — no new information for the caller's logs).
	 */
	q->guc_reset_reason = reason ? reason : "GuC reset notification";
	newly_scheduled = oal_schedule_work(&q->guc_reset_work);
	if (!newly_scheduled) {
		/* Already queued — drop the extra ref we just took. */
		iegd_exec_queue_put(q);
	}
	return newly_scheduled;
}

/**
 * iegd_hangcheck_request_gt_reset - Public entry point for full GT reset
 * @dev: the iegd device
 * @reason: short string for logs
 *
 * Used by the G2H dispatch path for non-context-specific GuC failures
 * (ENGINE_FAILURE with no guc_id, NOTIFY_EXCEPTION, crash dumps...).
 */
void iegd_hangcheck_request_gt_reset(struct iegd_device *dev, const char *reason)
{
	if (!dev) {
		return;
	}
	ERR("iegd: GT reset requested by GuC (%s)\n", reason ? reason : "?");
	iegd_gt_reset_async(dev);
}

/**
 * hangcheck_work_fn - Per-queue delayed work handler
 * @work: delayed_work embedded in iegd_exec_queue_hangcheck
 *
 * Reads the HW completion seqno and compares with the saved snapshot.
 * If the queue has pending work and the seqno hasn't advanced, declares
 * the queue hung.
 */
static void hangcheck_work_fn(oal_work_t *work)
{
	struct delayed_work *dwork = NULL;
	struct iegd_exec_queue_hangcheck *hc = NULL;
	struct iegd_exec_queue *q = NULL;
	const char *engine_name = NULL;
	u32 hw_seqno = 0;
	u32 start_seqno = 0;
	u32 pending = 0;

	dwork = container_of(work, struct delayed_work, work);
	hc = container_of(dwork, struct iegd_exec_queue_hangcheck, work);
	q = container_of(hc, struct iegd_exec_queue, hangcheck);
	engine_name = q->engine_class == IEGD_ENGINE_CLASS_RENDER ? "RCS0" : "BCS0";

	if (!oal_read_once(hc->active)) {
		return;
	}

	if (exec_queue_killed_or_banned_or_wedged(q)) {
		oal_write_once(hc->active, false);
		return;
	}

	/*
	 * Serialize the active/pending snapshot against submit-side updates
	 * under q->submit_lock (iegd_hangcheck_arm()).  Without this, a new
	 * submission can update pending_seqno while active is still true, then
	 * this worker can clear active based on a stale pending snapshot and
	 * leave the new in-flight job unmonitored.
	 */
	oal_mutex_lock(&q->submit_lock);
	hw_seqno = iegd_lrc_seqno(&q->lrc[0]);
	start_seqno = iegd_lrc_start_seqno(&q->lrc[0]);
	pending = oal_read_once(hc->pending_seqno);

	DBG("iegd: hangcheck tick guc_id=%u engine=%s start=%u hw=%u pending=%u stalled=%d\n", q->gctx->ctx_id, engine_name,
		start_seqno, hw_seqno, pending, hc->stalled);

	/* All submitted work completed — stop checking */
	if (hw_seqno >= pending) {
		hc->stalled = false;
		hc->last_seqno = hw_seqno;
		oal_write_once(hc->active, false);
		oal_mutex_unlock(&q->submit_lock);
		return;
	}
	oal_mutex_unlock(&q->submit_lock);

	/*
	 * Long-running job detection.
	 *
	 * The stall check above only catches jobs where the seqno stops
	 * moving.  Some bad jobs keep writing progress markers but never
	 * finish (e.g. an infinite loop that hits MI_STORE_DATA_IMM each
	 * iteration).  Those need a second check: how long the *same* job
	 * has been in flight.
	 *
	 * We track when start_seqno first appeared.  Each new job bumps
	 * start_seqno, which resets the timer.  If the same job has been
	 * running longer than @max_job_ms, treat it as a hang.
	 *
	 * Note: this uses wall-clock time, not actual GPU runtime, so a
	 * job that gets preempted for a while still counts that time
	 * against its budget.  The default budget (5 x timeout_ms) is
	 * large enough that normal preemption gaps don't trip it.  Jobs
	 * that legitimately spend long periods preempted (e.g. long-running
	 * shaders) can opt out via
	 * iegd_hangcheck_set_max_job_ms(q, 0).  Tracking real GPU-active
	 * time would need per-context busy counters from GuC and is a
	 * follow-up for when preemption support lands.
	 */
	if (hc->max_job_ms && start_seqno > hw_seqno) {
		if (start_seqno != hc->tracked_start_seqno) {
			hc->tracked_start_seqno = start_seqno;
			hc->job_started_at = oal_ktime_get();
		} else if (hc->job_started_at) {
			u64 elapsed_ms = oal_ktime_to_ns(oal_ktime_sub(oal_ktime_get(), hc->job_started_at)) / NSEC_PER_MSEC;

			if (elapsed_ms > hc->max_job_ms) {
				ERR("iegd: LONG-RUNNING JOB HANG on exec queue guc_id=%u engine=%s "
					"(start=%u hw=%u pending=%u elapsed=%llums max=%ums)\n",
					q->gctx->ctx_id, engine_name, start_seqno, hw_seqno, pending, elapsed_ms, hc->max_job_ms);

				oal_write_once(hc->active, false);
				/*
				 * Same recovery ladder as the stall-hang path:
				 * ban + cancel waiters (-ECANCELED), try the
				 * preferred per-queue GuC stop, and only fall
				 * back to a full GT reset if that fails.  Share
				 * ban_and_recover() instead of re-implementing a
				 * GT-reset-only subset here so the two hang paths
				 * cannot drift.
				 */
				ban_and_recover(q, "long-running job");
				return;
			}
		}
	}

	/* Pending work exists but GPU made progress — reset stall */
	if (hw_seqno != hc->last_seqno) {
		hc->stalled = false;
		hc->last_seqno = hw_seqno;
		goto rearm;
	}

	/* Seqno stuck with pending work */
	if (hc->stalled) {
		/*
		 * Two consecutive ticks with no progress — HANG.
		 *
		 * Use start_seqno (written by ring_ops emit_job before BB_START)
		 * to classify the hang:
		 *   - start_seqno > hw_seqno  → job dispatched, stuck mid-execution
		 *   - start_seqno == hw_seqno → job not yet started by GPU
		 *                                (likely scheduling/CT problem)
		 */
		const char *kind = NULL;

		kind = (start_seqno > hw_seqno) ? "stuck mid-execution" : "never started on GPU";

		ERR("iegd: HANG DETECTED on exec queue guc_id=%u engine=%s "
			"(start=%u hw=%u stuck=%u pending=%u timeout=%ums) — %s\n",
			q->gctx->ctx_id, engine_name, start_seqno, hw_seqno, hw_seqno + 1, pending, hc->timeout_ms, kind);

		oal_write_once(hc->active, false);
		ban_and_recover(q, kind);
		return;
	}

	/* First stall tick — give it one more chance */
	hc->stalled = true;

rearm:
	/*
	 * Only re-arm if hangcheck is still active.  A concurrent disarm
	 * (iegd_hangcheck_disarm() / disarm_all_queues()) sets hc->active =
	 * false and then calls cancel_delayed_work_sync().  If this work item
	 * had already passed the !active check at the top before that store,
	 * an unconditional re-arm here would queue a fresh timer *after* the
	 * canceller waited for us to finish — leaving a stray timer running
	 * past disarm.  Re-checking active closes that window.
	 */
	if (oal_read_once(hc->active)) {
		oal_schedule_delayed_work(&hc->work, oal_msecs_to_jiffies(hc->timeout_ms));
	}
}

/**
 * iegd_hangcheck_init - Initialize the hangcheck state for an exec queue
 * @q: the exec queue
 *
 * Called at exec queue creation time.  Sets up the delayed_work.
 */
void iegd_hangcheck_init(struct iegd_exec_queue *q)
{
	struct iegd_exec_queue_hangcheck *hc = &q->hangcheck;

	oal_init_delayed_work(&hc->work, hangcheck_work_fn);
	oal_init_work(&q->guc_reset_work, guc_reset_work_fn);
	q->guc_reset_reason = NULL;
	hc->timeout_ms = IEGD_HANGCHECK_TIMEOUT_MS;
	oal_write_once(hc->active, false);
	hc->stalled = false;
	hc->last_seqno = 0;
	hc->pending_seqno = 0;
	hc->tracked_start_seqno = 0;
	hc->job_started_at = 0;
}

/**
 * iegd_hangcheck_arm - Arm the hangcheck timer for an exec queue
 * @q: the exec queue
 *
 * Called at submission time.  Sets pending_seqno and starts (or re-arms)
 * the delayed work.
 */
void iegd_hangcheck_arm(struct iegd_exec_queue *q)
{
	struct iegd_exec_queue_hangcheck *hc = &q->hangcheck;

	if (exec_queue_killed_or_banned_or_wedged(q)) {
		return;
	}

	/*
	 * Per-LRC seqno tracking: each submission bumps
	 * lrc->fence_ctx.next_seqno; the last submitted seqno is
	 * next_seqno - 1, which we use as the in-flight target.
	 *
	 * Use WRITE_ONCE to pair with the READ_ONCE in hangcheck_work_fn(),
	 * making the lockless producer/consumer store well-defined and
	 * avoiding KCSAN data-race warnings.
	 */
	oal_write_once(hc->pending_seqno, READ_ONCE(q->lrc[0].fence_ctx.next_seqno) - 1);

	DBG("iegd: hangcheck arm guc_id=%u engine=%s pending_seqno=%u\n", q->gctx->ctx_id,
		q->engine_class == IEGD_ENGINE_CLASS_RENDER ? "RCS0" : "BCS0", hc->pending_seqno);

	if (!oal_read_once(hc->active)) {
		oal_write_once(hc->active, true);
		hc->stalled = false;
		hc->last_seqno = iegd_lrc_seqno(&q->lrc[0]);
		/* Defer long-job timer start until the GPU actually picks up
		 * the job (start_seqno > hw_seqno observed in work_fn).  */
		hc->tracked_start_seqno = 0;
		hc->job_started_at = 0;
		oal_schedule_delayed_work(&hc->work, oal_msecs_to_jiffies(hc->timeout_ms));
	} else {
		/*
		 * Timer already running.  Reset the countdown so that this new
		 * job gets a full timeout window from its submission time.
		 *
		 * Unlike the !active path, do NOT touch stalled/last_seqno here.
		 * Those fields accumulate stall evidence across ticks; resetting
		 * them on every submission would defer hang detection by up to
		 * N_jobs × timeout_ms (e.g. 10 × 2s = 20s) even when job 1 is
		 * genuinely stuck.  The timer is the only writer once active=true,
		 * so there is no new data race from the mod_delayed_work call.
		 *
		 * Analogue of drm_sched_job_begin() in the DRM scheduler, which
		 * calls mod_delayed_work for every job that starts on hardware.
		 */
		oal_mod_delayed_work(system_wq, &hc->work, oal_msecs_to_jiffies(hc->timeout_ms));
	}
}

/**
 * iegd_hangcheck_disarm - Cancel the hangcheck timer for an exec queue
 * @q: the exec queue
 *
 * Called on exec queue destroy.  Synchronously cancels the delayed work.
 */
void iegd_hangcheck_disarm(struct iegd_exec_queue *q)
{
	struct iegd_exec_queue_hangcheck *hc = &q->hangcheck;

	oal_write_once(hc->active, false);
	oal_cancel_delayed_work_sync(&hc->work);
	/*
	 * Do NOT cancel_work_sync(&q->guc_reset_work) here.  disarm runs from
	 * the exec_queue kref release path, which only fires once the refcount
	 * hits zero — and a pending or running guc_reset_work always holds a
	 * reference, so by construction none can be outstanding at this point.
	 * Worse, this release is frequently reached *from* guc_reset_work_fn
	 * itself (its final iegd_exec_queue_put drops the last ref), so a
	 * sync-cancel would wait for the very work item that is running it,
	 * deadlocking the recovery worker.  The refcount invariant makes the
	 * cancel both unnecessary and unsafe.
	 */
}

/**
 * iegd_hangcheck_set_timeout - Override the per-queue hangcheck timeout
 * @q: the exec queue
 * @timeout_ms: new timeout in milliseconds
 *
 * Allows tuning the hang detection latency per queue (e.g., a
 * long-running shader may need a larger timeout, while latency-sensitive
 * 3D may want a shorter one).  The new value takes effect on the next arm.
 *
 * Bounded by IEGD_HANGCHECK_TIMEOUT_MIN_MS and _MAX_MS.
 *
 * Return: 0 on success, -EINVAL if timeout_ms is out of range.
 */
int iegd_hangcheck_set_timeout(struct iegd_exec_queue *q, u32 timeout_ms)
{
	if (timeout_ms < IEGD_HANGCHECK_TIMEOUT_MIN_MS || timeout_ms > IEGD_HANGCHECK_TIMEOUT_MAX_MS) {
		return -EINVAL;
	}

	q->hangcheck.timeout_ms = timeout_ms;
	return 0;
}

/**
 * iegd_hangcheck_set_max_job_ms - Override the per-queue long-job ceiling
 * @q: the exec queue
 * @max_job_ms: max wall-clock execution time for a single job; 0 disables
 *
 * Long-job detection catches workloads that keep advancing the seqno but
 * never finish (infinite loops with progress markers).  The default is
 * 5 * timeout_ms; callers with legitimately long-running shaders should
 * raise this (or set to 0 to disable entirely).
 */
void iegd_hangcheck_set_max_job_ms(struct iegd_exec_queue *q, u32 max_job_ms) { q->hangcheck.max_job_ms = max_job_ms; }
