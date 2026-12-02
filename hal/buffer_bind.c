/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * IEGD_IOCTL_BIND_GPUVM: bind-time GPUVM VA/PAT control. Built only when
 * IEGD_ENABLE_OPENGL_FEATURES=1; otherwise the __weak fallback in buffer.c
 * is linked instead.
 */

#include "oal.h"
#include "iegd.h"
#include "idr.h"
#include "vam.h"
#include "ppgtt.h"
#include "ppgtt_platform.h"
#include "file_priv.h"
#include "exec_internal.h"
#include "buffer.h"
#include "render_buffer.h"

/**
 * @brief Bind or unbind an allocated GPUVM at a caller-selected PPGTT GPU VA
 * @param iegd_priv Per-file private data owning the PPGTT and IDR
 * @param handle    GPUVM handle from IEGD_IOCTL_ALLOC_GPUVM
 * @param gpu_addr  Target PPGTT VA to bind at; ignored when @unbind is true
 * @param pat_index PAT index for the binding; ignored when @unbind is true
 * @param unbind    Release the explicit BIND_GPUVM reference, preserving any
 *                  persistent allocation binding
 * @return 0 on success, negative errno on failure
 *
 * An identical repeated BIND is idempotent. A different VA or PAT requires
 * UNBIND first. An unbound reservation created by ALLOC_GLOBAL is reused if
 * its VA matches, or replaced only after the requested mapping succeeds.
 * In-flight jobs are checked and serialized under render->bind_lock.
 */
int iegd_gpuvm_rebind(struct iegd_file_private *iegd_priv, u32 handle, u64 gpu_addr, u32 pat_index, bool unbind)
{
	struct iegd_ppgtt *ppgtt = NULL;
	struct iegd_gpuvm *gpuvm = NULL;
	struct iegd_render_gpuvm *render = NULL;
	struct vam_node *old_node = NULL;
	struct vam_node *new_node = NULL;
	bool allocated_node = false;
	int current_pat_index = 0;
	u32 default_pat_index = 0;
	int ret = 0;

	if (!iegd_priv->dev->render_enabled) {
		return -EOPNOTSUPP;
	}
	ppgtt = &iegd_priv->render->ppgtt;

	gpuvm = iegd_idr_find_and_get(&iegd_priv->gpuvm_idr, handle, offsetof(struct iegd_gpuvm, refcount));
	if (!gpuvm) {
		return -EINVAL;
	}
	render = gpuvm->render;

	oal_mutex_lock(&render->bind_lock);
	if (render->active_job_bind_count != 0) {
		ERR("iegd bind_gpuvm: handle %u busy, active_job_bind_count=%d\n", handle, render->active_job_bind_count);
		ret = -EBUSY;
		goto out_unlock;
	}

	if (unbind) {
		if (!render->user_bound || render->bind_refcount <= 0 || !render->ppgtt_vam_node) {
			ERR("iegd bind_gpuvm: handle %u has no explicit binding to unbind\n", handle);
			ret = -EINVAL;
			goto out_unlock;
		}

		render->user_bound = false;
		if (--render->bind_refcount == 0) {
			unbind_buffer_from_ppgtt(ppgtt, gpuvm->bo, render->ppgtt_vam_node);
			vam_free(&ppgtt->vam, render->ppgtt_vam_node);
			render->ppgtt_vam_node = NULL;
			gpuvm->gpu_pat_index = -1;
		}
		goto out_unlock;
	}
	if (!iegd_gpu_va_normalize(gpu_addr, &gpu_addr)) {
		ERR("iegd bind_gpuvm: handle %u invalid non-canonical GPU VA 0x%llx\n", handle, (unsigned long long)gpu_addr);
		ret = -EINVAL;
		goto out_unlock;
	}

	if (!ppgtt->dev->platform_desc->ppgtt_ops->bind_pat_index_valid(pat_index, gpuvm->bo->is_wc,
																	gpuvm->bo->is_compressed)) {
		ERR("iegd bind_gpuvm: handle %u invalid PAT index %u (compressed=%d, is_wc=%d)\n", handle, pat_index,
			(int)gpuvm->bo->is_compressed, (int)gpuvm->bo->is_wc);
		ret = -EINVAL;
		goto out_unlock;
	}

	if ((gpu_addr & (PAGE_SIZE - 1)) || gpu_addr >= ppgtt->size ||
		ALIGN(gpuvm->bo->size, PAGE_SIZE) > ppgtt->size - gpu_addr) {
		ERR("iegd bind_gpuvm: handle %u invalid GPU VA 0x%llx (size=%zu, ppgtt size=0x%llx)\n", handle,
			(unsigned long long)gpu_addr, gpuvm->bo->size, (unsigned long long)ppgtt->size);
		ret = -EINVAL;
		goto out_unlock;
	}

	old_node = render->ppgtt_vam_node;
	if (render->bind_refcount > 0) {
		current_pat_index = gpuvm->gpu_pat_index;
		if (current_pat_index < 0) {
			if (!ppgtt->dev->platform_desc->ppgtt_ops->leaf_pat_index(gpuvm->bo->is_wc, gpuvm->bo->is_compressed,
																	  &default_pat_index)) {
				ret = -EINVAL;
				goto out_unlock;
			}
			current_pat_index = (int)default_pat_index;
		}
		if (!old_node || old_node->addr != gpu_addr || current_pat_index != (int)pat_index) {
			ERR("iegd bind_gpuvm: handle %u is already bound elsewhere; UNBIND before changing VA/PAT\n", handle);
			ret = -EBUSY;
			goto out_unlock;
		}
		if (render->user_bound) {
			goto out_unlock;
		}

		render->user_bound = true;
		render->bind_refcount++;
		gpuvm->gpu_pat_index = (int)pat_index;
		goto out_unlock;
	}

	if (old_node && old_node->addr == gpu_addr) {
		new_node = old_node;
	} else {
		new_node = vam_alloc_at(&ppgtt->vam, gpu_addr, gpuvm->bo->size);
		if (!new_node) {
			ERR("iegd bind_gpuvm: vam_alloc_at(0x%llx, size=%zu) failed\n", (unsigned long long)gpu_addr,
				gpuvm->bo->size);
			ret = -ENOMEM;
			goto out_unlock;
		}
		allocated_node = true;
	}

	/* Keep any old unbound reservation until the requested mapping succeeds. */
	if (!bind_buffer_to_ppgtt(ppgtt, gpuvm->bo, new_node, (int)pat_index)) {
		if (allocated_node) {
			vam_free(&ppgtt->vam, new_node);
		}
		ret = -ENOMEM;
		goto out_unlock;
	}

	if (old_node && old_node != new_node) {
		vam_free(&ppgtt->vam, old_node);
	}
	render->ppgtt_vam_node = new_node;
	gpuvm->gpu_pat_index = (int)pat_index;
	render->bind_refcount++;
	render->user_bound = true;

out_unlock:
	oal_mutex_unlock(&render->bind_lock);
	iegd_gpuvm_put(gpuvm);
	return ret;
}
