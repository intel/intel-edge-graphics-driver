/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "hal.h"
#include "exec_internal.h"
#include "exec_queue.h"
#include "file_priv.h"
#include "guc.h"
#include "hangcheck.h"
#include "hw_engine.h"
#include "mocs.h"
#include "telemetry.h"
#include "pmu/pmu.h"
#include "render_buffer.h"
#include "regs/cmn_gt_regs.h"
#include "platform/platform.h"
#include "device_platform.h"

void flat_ccs_probe(struct iegd_device *iegd_dev)
{
	if (iegd_dev->platform_desc->device_ops->flat_ccs_probe) {
		iegd_dev->platform_desc->device_ops->flat_ccs_probe(iegd_dev);
	}
}

int iegd_render_device_init(struct iegd_device *iegd_dev)
{
	const struct iegd_device_platform_ops *ops = iegd_dev->platform_desc->device_ops;
	int ret = 0;

	oal_atomic_set(&iegd_dev->wedged.flag, 0);
	oal_atomic_set(&iegd_dev->wedged.reset_in_progress, 0);
	oal_atomic_set(&iegd_dev->wedged.recovering, 0);
	oal_atomic_set(&iegd_dev->gt_reset_count, 0);
	iegd_dev->wedged.mode = IEGD_WEDGE_MODE_DEFAULT;
	oal_init_waitqueue_head(&iegd_dev->wedged.submit_wq);
	iegd_gt_reset_worker_init(iegd_dev);
	iegd_wedge_recovery_worker_init(iegd_dev);

	for (u32 i = 0; i < ops->cache_gt_count; i++) {
		enum xe_gt_type gt_type = ops->cache_gt_types[i];

		ret = force_wake_get(iegd_dev, gt_type);
		if (ret) {
			ERR("iegd: failed to acquire forcewake for GT %d: %d\n", gt_type, ret);
			return ret;
		}

		if (ops->has_mocs) {
			mocs_init(iegd_dev, gt_type);
		}
		force_wake_put(iegd_dev, gt_type);
	}

	if (ops->flat_ccs_probe) {
		ret = force_wake_get(iegd_dev, XE_GT_TYPE_MAIN);
		if (ret) {
			ERR("iegd: failed to acquire forcewake for flat-CCS probe: %d\n", ret);
			return ret;
		}
		flat_ccs_probe(iegd_dev);
		force_wake_put(iegd_dev, XE_GT_TYPE_MAIN);
	}

	ret = iegd_hw_engines_init(iegd_dev);
	if (ret) {
		ERR("iegd: HW engine init failed: %d\n", ret);
		return ret;
	}

	ret = iegd_guc_init(iegd_dev);
	if (ret) {
		ERR("iegd: GuC init failed: %d\n", ret);
		INFO("iegd: Continuing without GuC -- CT/scheduling unavailable\n");
	} else {
		ret = iegd_guc_submit_init(&iegd_dev->guc);
		if (ret) {
			ERR("iegd: GuC submission init failed: %d\n", ret);
			INFO("iegd: Continuing without GuC\n");
			iegd_guc_fini(iegd_dev);
		}
	}

	ret = iegd_telemetry_init(iegd_dev);
	if (ret < 0) {
		INFO("iegd: Telemetry init failed (error %d) - continuing without frequency/throttle monitoring\n", ret);
	}
	ret = iegd_pmu_init(iegd_dev);
	if (ret < 0) {
		INFO("iegd: PMU init failed (error %d) - continuing without engine utilization\n", ret);
	}

	return 0;
}

void iegd_render_device_fini(struct iegd_device *iegd_dev)
{
	iegd_pmu_fini(iegd_dev);
	iegd_telemetry_fini(iegd_dev);
	iegd_hw_engines_fini(iegd_dev);
	iegd_guc_submit_fini(&iegd_dev->guc);
	iegd_guc_fini(iegd_dev);
	iegd_gt_reset(iegd_dev);
}

/* gt_reset_worker/wedge_recovery_worker are only ever initialized by
 * iegd_render_device_init(); cancel_work_sync() on an uninitialized
 * work_struct trips WARN_ON(!work->func) in the workqueue core. */
void iegd_render_cancel_recovery_workers(struct iegd_device *iegd_dev)
{
	oal_cancel_work_sync(&iegd_dev->wedge_recovery_worker);
	oal_cancel_work_sync(&iegd_dev->gt_reset_worker);
}

bool iegd_render_file_priv_init(struct iegd_file_private *iegd_priv)
{
	struct iegd_file_private_render *render = oal_zalloc(sizeof(*render));

	if (!render) {
		return false;
	}
	if (!ppgtt_init(iegd_priv->dev, &render->ppgtt)) {
		oal_free(render);
		return false;
	}
	oal_mutex_init(&render->exec_queue_lock);
	oal_idr_init(&render->exec_queue_idr);
	oal_atomic_set(&render->exec_queue_count, 0);
	iegd_priv->render = render;
	return true;
}

/**
 * iegd_render_file_priv_close - detach exec queues owned by a closing file
 * @iegd_priv: per-file private data being closed
 *
 * Queue references can outlive the fd while jobs and recovery work drain.
 * Detach the file-IDR entries now, while the fd's reference still guarantees
 * the owner is alive.  Queues already handed to the async destroy worker
 * (destroy_work_queued) are only detached; the worker tears them down.
 */
void iegd_render_file_priv_close(struct iegd_file_private *iegd_priv)
{
	struct iegd_file_private_render *render = iegd_priv->render;
	int id = 0;

	for (;;) {
		struct iegd_exec_queue *q = NULL;
		bool destroy_work_queued = false;

		oal_mutex_lock(&render->exec_queue_lock);
		q = oal_idr_get_next(&render->exec_queue_idr, &id);
		if (q) {
			oal_idr_remove(&render->exec_queue_idr, q->id);
			destroy_work_queued = q->destroy_work_queued;
			if (!destroy_work_queued) {
				set_exec_queue_banned(q);
				oal_wake_up_all(&q->inflight_wq);
			}
		}
		oal_mutex_unlock(&render->exec_queue_lock);

		if (!q) {
			break;
		}
		if (!destroy_work_queued) {
			/*
			 * A job in flight holds its own queue reference, so dropping ours would leave the GuC context
			 * enabled.  If that job has hung, hangcheck no longer watches this banned queue.  Disable the
			 * context now: that preempts or resets the job and cancels its fences, so its cleanup runs.
			 */
			if (oal_atomic_read(&q->inflight_jobs) > 0) {
				oal_mutex_lock(&q->submit_lock);
				iegd_guc_exec_context_disable(q);
				oal_mutex_unlock(&q->submit_lock);
			}
			iegd_exec_queue_destroy(q);
		}
		id = 0;
	}
}

void iegd_render_file_priv_pre_fini(struct iegd_file_private *iegd_priv)
{
	struct iegd_file_private_render *render = iegd_priv->render;
	struct iegd_exec_queue *queue = NULL;
	int id = 0;

	oal_idr_for_each_entry(&render->exec_queue_idr, queue, id)
	{
		oal_warn("iegd file_priv_fini: destroying leaked exec_queue id=%d\n", id);
		iegd_guc_exec_context_disable(queue);
		iegd_exec_queue_destroy(queue);
	}
	oal_idr_destroy(&render->exec_queue_idr);
	oal_mutex_destroy(&render->exec_queue_lock);
}

void iegd_render_file_priv_post_fini(struct iegd_file_private *iegd_priv)
{
	ppgtt_fini(&iegd_priv->render->ppgtt);
	oal_free(iegd_priv->render);
	iegd_priv->render = NULL;
}

int iegd_render_gpuvm_init(struct iegd_file_private *iegd_priv, struct iegd_gpuvm *gpuvm, struct iegd_buffer_object *bo,
						   bool bind, bool alloc_va)
{
	struct iegd_render_gpuvm *render = oal_zalloc(sizeof(*render));

	if (!render) {
		return -ENOMEM;
	}
	gpuvm->render = render;
	oal_mutex_init(&render->bind_lock);
	render->ppgtt_vam = &iegd_priv->render->ppgtt.vam;

	/* Allocate a PPGTT VAM node unless the caller opted out (IEGD_ALLOC_NO_VA).
	 * An unbound GPUVM with no VA can be mapped later via IEGD_IOCTL_BIND_GPUVM.
	 * Binding requires a node, so callers passing bind=true also pass alloc_va. */
	if (alloc_va) {
		render->ppgtt_vam_node = vam_alloc(&iegd_priv->render->ppgtt.vam, bo->size, bo->alignment);
		if (!render->ppgtt_vam_node) {
			goto err_render_alloc;
		}
	}

	if (bind && render->ppgtt_vam_node && !bind_gpuvm_to_ppgtt(&iegd_priv->render->ppgtt, gpuvm)) {
		vam_free(&iegd_priv->render->ppgtt.vam, render->ppgtt_vam_node);
		goto err_render_alloc;
	}
	render->pinned = bind && render->ppgtt_vam_node;
	return 0;

err_render_alloc:
	oal_free(render);
	gpuvm->render = NULL;
	return -ENOMEM;
}

void iegd_render_gpuvm_fini(struct iegd_gpuvm *gpuvm)
{
	struct iegd_render_gpuvm *render = gpuvm->render;
	struct iegd_ppgtt *ppgtt = oal_container_of(render->ppgtt_vam, struct iegd_ppgtt, vam);

	if (render->bind_refcount > 0 && render->ppgtt_vam_node) {
		unbind_buffer_from_ppgtt(ppgtt, gpuvm->bo, render->ppgtt_vam_node);
		render->bind_refcount = 0;
	}
	/* ppgtt_vam_node may be NULL if the GPUVM was created with IEGD_ALLOC_NO_VA
	 * or left unbound via IEGD_IOCTL_BIND_GPUVM. */
	if (render->ppgtt_vam_node) {
		vam_free(render->ppgtt_vam, render->ppgtt_vam_node);
	}
	oal_free(render);
	gpuvm->render = NULL;
}

void iegd_render_gpuvm_unpin(struct iegd_file_private *iegd_priv, struct iegd_gpuvm *gpuvm)
{
	if (gpuvm->render->pinned) {
		unbind_gpuvm_from_ppgtt(&iegd_priv->render->ppgtt, gpuvm);
		gpuvm->render->pinned = false;
	}
}

u64 iegd_render_gpuvm_gpu_addr(const struct iegd_gpuvm *gpuvm)
{
	return gpuvm->render->ppgtt_vam_node ? gpuvm->render->ppgtt_vam_node->addr : 0;
}
