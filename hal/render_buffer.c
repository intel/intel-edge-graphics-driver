/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "render_buffer.h"

/**
 * @brief Bind a buffer to a Per-Process Graphics Translation Table (PPGTT)
 * @param ppgtt Pointer to the PPGTT instance
 * @param bo Pointer to the buffer to bind
 * @param ppgtt_vam_node VAM node containing GPU virtual address for this binding
 * @param pat_index_override Per-binding PPGTT leaf-PTE PAT index, or -1 to
 *                           derive from bo->is_wc + bo->is_compressed
 * @return true on success, false on failure
 *
 * Low-level helper that binds a buffer into a PPGTT address space.
 * Prepares the buffer's DMA scatter-gather mapping and programs GPU page
 * table entries. Increments bo->sg_refcount on success.
 *
 * Does not manipulate bo->refcount - callers are responsible for
 * holding a buffer reference. Called only via bind_gpuvm_to_ppgtt().
 */
bool bind_buffer_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node,
						  int pat_index_override)
{
	if (bo->mmap_read_only) {
		ERR("iegd bind_buffer_to_ppgtt: refusing to bind a read-only buffer into PPGTT\n");
		return false;
	}

	oal_mutex_lock(&bo->lock);
	if (buffer_get_sg_ref(PPGTT_TO_DEV(ppgtt), bo)) {
		ERR("iegd bind_buffer_to_ppgtt: Failed to prepare buffer for binding (size=%zu)\n", bo->size);
		goto error_exit;
	}

	if (!ppgtt_bind(ppgtt, bo, ppgtt_vam_node, pat_index_override)) {
		ERR("iegd bind_buffer_to_ppgtt: Failed to bind to PPGTT\n");
		goto error_exit_put_sg;
	}
	oal_mutex_unlock(&bo->lock);
	oal_wmb();
	return true;

error_exit_put_sg:
	buffer_put_sg_ref(bo);
error_exit:
	oal_mutex_unlock(&bo->lock);
	return false;
}

/**
 * @brief Unbind a buffer from PPGTT
 * @param ppgtt Pointer to the PPGTT instance
 * @param bo Pointer to the buffer to unbind
 * @param ppgtt_vam_node VAM node that was used for binding (caller manages VAM lifetime)
 *
 * Low-level helper that unbinds a buffer from a PPGTT address space.
 * Clears GPU page table entries and decrements bo->sg_refcount,
 * tearing down the DMA scatter-gather mapping when it reaches zero.
 *
 * Does not manipulate bo->refcount - callers are responsible for
 * managing buffer lifetime. Called only via unbind_gpuvm_from_ppgtt() or
 * GPUVM cleanup.
 */
void unbind_buffer_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node)
{
	oal_mutex_lock(&bo->lock);
	ppgtt_unbind(ppgtt, bo, ppgtt_vam_node);

	buffer_put_sg_ref(bo);
	oal_mutex_unlock(&bo->lock);
	oal_wmb();
}

/**
 * @brief Bind a GPUVM to PPGTT with reference counting
 * @param ppgtt Pointer to the PPGTT instance
 * @param gpuvm Pointer to the GPUVM to bind
 * @return true on success, false on failure
 *
 * Increments gpuvm->render->bind_refcount under gpuvm->render->bind_lock. On
 * the first bind (0 -> 1), performs the actual GPU page table programming via
 * bind_buffer_to_ppgtt(). Subsequent calls only bump the refcount.
 *
 * The mutex serializes the refcount transition with the physical bind so
 * that concurrent callers (job submission + workqueue cleanup) cannot
 * interleave a 0->1 bind with a 1->0 unbind.
 */
bool bind_gpuvm_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_gpuvm *gpuvm)
{
	struct iegd_render_gpuvm *render = gpuvm->render;
	bool ret = true;

	oal_mutex_lock(&render->bind_lock);
	if (render->bind_refcount++ > 0) {
		goto out;
	}

	if (!render->ppgtt_vam_node) {
		ERR("iegd bind_gpuvm_to_ppgtt: GPUVM has no PPGTT VAM node\n");
		render->bind_refcount--;
		ret = false;
		goto out;
	}

	if (!bind_buffer_to_ppgtt(ppgtt, gpuvm->bo, render->ppgtt_vam_node, gpuvm->gpu_pat_index)) {
		render->bind_refcount--;
		ret = false;
	}
out:
	oal_mutex_unlock(&render->bind_lock);
	return ret;
}

/**
 * @brief Unbind a GPUVM from PPGTT with reference counting
 * @param ppgtt Pointer to the PPGTT instance
 * @param gpuvm Pointer to the GPUVM to unbind
 *
 * Decrements gpuvm->render->bind_refcount under gpuvm->render->bind_lock. Only
 * when the count reaches zero (last unbind) are the GPU page table entries
 * actually torn down via unbind_buffer_from_ppgtt(). Warns if called when
 * gpuvm->render->bind_refcount is already zero.
 */
void unbind_gpuvm_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_gpuvm *gpuvm)
{
	struct iegd_render_gpuvm *render = gpuvm->render;

	oal_mutex_lock(&render->bind_lock);
	if (OAL_WARN_ON(render->bind_refcount <= 0)) {
		goto out;
	}

	if (--render->bind_refcount > 0) {
		goto out;
	}

	unbind_buffer_from_ppgtt(ppgtt, gpuvm->bo, render->ppgtt_vam_node);
out:
	oal_mutex_unlock(&render->bind_lock);
}