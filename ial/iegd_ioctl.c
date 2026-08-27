/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "buffer.h"
#include "file_priv.h"
#include "display/init.h"
#include "iegd_display_caps.h"
#include "iegd_ioctl.h"
#include "display/fb.h"
#include "exec_queue.h"
#include "exec_types.h"
#include "hangcheck.h"
#include "telemetry.h"
#include "pmu/pmu.h"

/*
 * The GET_TELEMETRY handler copies PMU engine slots into the ABI engine array
 * by index, so the two enums must match in both length and per-engine order.
 */
static_assert((int)IEGD_ENGINE_MAX == (int)IEGD_PMU_ENGINE_MAX,
			  "ABI engine count (IEGD_ENGINE_MAX) must match PMU engine count (IEGD_PMU_ENGINE_MAX)");
static_assert((int)IEGD_ENGINE_RENDER == (int)IEGD_PMU_ENGINE_RENDER, "ABI and PMU render engine indices must match");
static_assert((int)IEGD_ENGINE_COPY == (int)IEGD_PMU_ENGINE_COPY, "ABI and PMU copy engine indices must match");

static int iegd_require_scanout_owner(struct iegd_device *dev, struct iegd_file_private *iegd_priv)
{
	int ret = 0;

	oal_mutex_lock(&dev->scanout_owner_lock);
	if (dev->scanout_owner != iegd_priv) {
		ret = -EACCES;
	}
	oal_mutex_unlock(&dev->scanout_owner_lock);

	if (ret) {
		DBG("iegd: scanout/page-flip denied for non-owner file context\n");
	}

	return ret;
}

/**
 * @brief Allocate a userspace-visible buffer object handle
 * @param iegd_priv Per-file private data containing PPGTT VAM/IDR state
 * @param args Pointer to IOCTL arguments; updated with allocated handle and GPU address
 * @return 0 on success, negative errno on failure
 *
 * Creates a shared buffer allocation and an associated per-handle buffer object,
 * allocates a PPGTT virtual address node for that handle, and inserts the object
 * into the per-file IDR table. For SCANOUT allocations, the size is derived from
 * the active display configuration instead of the caller-provided size. On any
 * failure path, all intermediate allocations are cleaned up and args->handle is
 * set to INVALID_HANDLE.
 */
static int iegd_ioctl_alloc_bo(struct iegd_file_private *iegd_priv, struct iegd_alloc_bo *args)
{
	struct iegd_device *dev = iegd_priv->ppgtt.dev;
	struct iegd_buffer *buffer = NULL;
	struct iegd_buffer_object *bo = NULL;
	struct iegd_display_info display_info = {0};
	u32 alloc_size = args->size;
	enum display_tiling scanout_tiling = DISPLAY_TILING_LINEAR;
	bool pin_ppgtt = false;
	int ret = 0;

	/* Validate alignment is power of 2 */
	if ((args->vma_alignment & (args->vma_alignment - 1)) != 0) {
		ERR("iegd: alignment 0x%x is not a power of 2\n", args->vma_alignment);
		return -EINVAL;
	}

	args->vma_alignment = args->vma_alignment ? args->vma_alignment : 1;

	/* Reject reserved fields that must be zero (forward-compat) */
	if (args->pad) {
		ERR("iegd: alloc_bo pad must be zero\n");
		return -EINVAL;
	}

	/* Validate flags */
	if (args->flags &
		~(IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL | IEGD_ALLOC_BIND | IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED)) {
		ERR("iegd: invalid flags 0x%x\n", args->flags);
		return -EINVAL;
	}

	if ((args->flags & IEGD_ALLOC_SCANOUT) && (args->flags & ~(IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED)) != 0) {
		ERR("iegd: IEGD_ALLOC_SCANOUT may only be combined with IEGD_ALLOC_COMPRESSED "
			"(got 0x%x)\n",
			args->flags);
		return -EINVAL;
	}

	/* Reject compressed allocations when flat-CCS is not available
	 * (BIOS disabled the metadata carveout).  The PTE would carry
	 * COMP_EN but the HW has no CCS backing, producing garbled reads. */
	if ((args->flags & IEGD_ALLOC_COMPRESSED) && !dev->has_flat_ccs) {
		ERR("iegd: IEGD_ALLOC_COMPRESSED requested but flat-CCS is disabled\n");
		return -EOPNOTSUPP;
	}

	if (args->flags & IEGD_ALLOC_SCANOUT) {
		ret = iegd_require_scanout_owner(dev, iegd_priv);
		if (ret) {
			return ret;
		}

		oal_mutex_lock(&dev->display_lock);
		ret = display_get_display_info(dev, &display_info);
		oal_mutex_unlock(&dev->display_lock);
		if (ret) {
			ERR("iegd: no active display for SCANOUT allocation\n");
			return ret;
		}

		alloc_size = display_info.stride * display_info.height;
		scanout_tiling = (enum display_tiling)display_info.tiling;
		args->size = alloc_size;
	} else if (!args->size) {
		return -EINVAL;
	}

	buffer = alloc_buffer(dev, alloc_size, args->vma_alignment, !(args->flags & IEGD_ALLOC_WB));
	if (oal_is_err(buffer)) {
		return (int)oal_ptr_err(buffer);
	}

	buffer->is_compressed = !!(args->flags & IEGD_ALLOC_COMPRESSED);
	if (buffer->is_compressed) {
		DBG("iegd: compressed BO alloc: size=%llu is_wc=%d flags=0x%x\n", (unsigned long long)alloc_size,
			(int)buffer->is_wc, args->flags);
	}

	pin_ppgtt = !!(args->flags & IEGD_ALLOC_BIND) ^ !!(args->flags & IEGD_ALLOC_SCANOUT);

	bo = iegd_create_handle(iegd_priv, buffer, &args->handle, pin_ppgtt, true);
	if (oal_is_err(bo)) {
		free_buffer(buffer);
		return (int)oal_ptr_err(bo);
	}

	/*
	 * bo already carries a setup reference from iegd_create_handle() (taken
	 * before the handle was published), protecting bo/buffer below from a
	 * sibling thread's concurrent FREE_BO. Drop it via iegd_buffer_object_put()
	 * on every return path from here on.
	 */
	args->gpu_addr = bo->ppgtt_vam_node->addr;
	args->global_handle = 0;

	if (args->flags & IEGD_ALLOC_SCANOUT) {
		buffer->stride = (int)display_info.stride;
		buffer->tiling = (int)display_info.tiling;

		if (scanout_tiling == DISPLAY_TILING_LINEAR) {
			if (!bind_buffer_to_ggtt(&dev->ggtt, buffer)) {
				ret = -ENOMEM;
				goto out_cleanup;
			}
		} else {
			if (!display_bind_fb_to_dpt(dev, buffer, display_info.stride, scanout_tiling)) {
				ERR("iegd: failed to bind tiled scanout BO to DPT (tiling=%u stride=%u)\n", display_info.tiling,
					display_info.stride);
				ret = -ENOMEM;
				goto out_cleanup;
			}
		}
	}

	if (args->flags & IEGD_ALLOC_GLOBAL) {
		struct iegd_global_buffer *gb = oal_malloc(sizeof(*gb));

		if (!gb) {
			ret = -ENOMEM;
			goto out_cleanup;
		}
		gb->global_idr = &dev->global_idr;

		args->global_handle = iegd_idr_alloc(&dev->global_idr, buffer);
		if (args->global_handle == INVALID_HANDLE) {
			oal_free(gb);
			ret = -ENOMEM;
			goto out_cleanup;
		}
		gb->global_handle = args->global_handle;
		buffer->global_buf = gb;
	}

out_cleanup:
	if (ret) {
		iegd_destroy_handle(iegd_priv, args->handle);
	}
	iegd_buffer_object_put(bo);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_GET_INFO to query basic device and driver info
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data (unused)
 * @param arg User-space pointer to struct iegd_info for output
 * @return 0 on success, negative errno on copy_to_user failure
 */
static long iegd_ioctl_get_info(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_info info;

	DBG("iegd: IOCTL_GET_INFO called\n");
	info.vendor_id = oal_pci_vendor_id(dev->pdev);
	info.device_id = oal_pci_device_id(dev->pdev);
	info.version = IEGD_INFO_VERSION; /* Encoded as 0x00MMmmpp (major/minor/patch). */

	if (copy_to_user((void __user *)arg, &info, sizeof(info))) {
		ERR("iegd: Failed to copy info to user space\n");
		return -EFAULT;
	}

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_GET_DISPLAY_INFO to query active display geometry
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data (unused)
 * @param arg User-space pointer to struct iegd_display_info for output
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_get_display_info(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_display_info info;
	int ret = 0;

	DBG("iegd: IOCTL_GET_DISPLAY_INFO called\n");
	oal_mutex_lock(&dev->display_lock);
	ret = display_get_display_info(dev, &info);
	oal_mutex_unlock(&dev->display_lock);
	if (ret) {
		ERR("iegd: No active display for GET_DISPLAY_INFO\n");
		return ret;
	}
	if (copy_to_user((void __user *)arg, &info, sizeof(info))) {
		ERR("iegd: Failed to copy display_info to user space\n");
		return -EFAULT;
	}

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_PAGE_FLIP to scan out a userspace BO
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data used for handle lookup
 * @param arg User-space pointer to struct iegd_page_flip
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_page_flip(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_page_flip flip_args;
	struct iegd_buffer_object *bo = NULL;
	struct iegd_display_info display_info;
	int ret = 0;

	DBG("iegd: IOCTL_PAGE_FLIP called\n");

	if (copy_from_user(&flip_args, (void __user *)arg, sizeof(flip_args))) {
		ERR("iegd: Failed to copy page_flip args from user space\n");
		return -EFAULT;
	}

	if (flip_args.pad) {
		ERR("iegd: page_flip pad must be zero\n");
		return -EINVAL;
	}

	ret = iegd_require_scanout_owner(dev, iegd_priv);
	if (ret) {
		return ret;
	}

	bo = iegd_idr_find_and_get(&iegd_priv->ppgtt.idr, flip_args.handle, offsetof(struct iegd_buffer_object, refcount));
	if (!bo) {
		ERR("iegd: Invalid BO handle 0x%x for page flip\n", flip_args.handle);
		return -EINVAL;
	}

	if (!bo->buffer ||
		(!bo->buffer->ggtt_vam_node && !(bo->buffer->is_tiled && bo->buffer->dpt && bo->buffer->dpt->ggtt_vam_node)) ||
		!bo->buffer->stride || bo->buffer->tiling >= DISPLAY_TILING_MAX) {
		ERR("iegd: BO handle 0x%x is not a scanout BO (allocate with IEGD_ALLOC_SCANOUT)\n", flip_args.handle);
		ret = -EINVAL;
		goto out_put_bo;
	}

	oal_mutex_lock(&dev->display_lock);
	ret = display_get_display_info(dev, &display_info);
	if (ret) {
		ERR("iegd: no active display for page flip\n");
		goto out_unlock;
	}

	if (bo->buffer->stride != display_info.stride || bo->buffer->tiling != display_info.tiling) {
		ERR("iegd: scanout BO layout mismatch (stride=%u tiling=%u, expected stride=%u tiling=%u)\n",
			bo->buffer->stride, bo->buffer->tiling, display_info.stride, display_info.tiling);
		ret = -EINVAL;
		goto out_unlock;
	}

	/*
	 * Take a dedicated buffer reference for the flip. bo holds a strong
	 * reference on bo->buffer, so refcount is guaranteed non-zero here.
	 * Ownership transfers to display_page_flip() on success; on failure we
	 * release it ourselves.
	 */
	oal_kref_get(&bo->buffer->refcount);

	ret = display_page_flip(dev, bo->buffer);
	if (ret) {
		ERR("iegd: Failed to page-flip to BO handle 0x%x\n", flip_args.handle);
		free_buffer(bo->buffer);
		goto out_unlock;
	}

out_unlock:
	oal_mutex_unlock(&dev->display_lock);
out_put_bo:
	iegd_buffer_object_put(bo);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_SET_MODE to log requested display mode
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data (unused)
 * @param arg User-space pointer to struct iegd_mode describing mode
 * @return 0 on success, negative errno on copy_from_user failure
 */
static long iegd_ioctl_set_mode(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_mode mode;

	DBG("iegd: IOCTL_SET_MODE called\n");
	if (copy_from_user(&mode, (void __user *)arg, sizeof(mode))) {
		ERR("iegd: Failed to copy mode from user space\n");
		return -EFAULT;
	}

	INFO("iegd: Setting mode: %dx%d@%dHz, %d bpp\n", mode.width, mode.height, mode.refresh_rate, mode.bpp);
	/* TODO: Implement actual mode setting */

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_ALLOC_BO to allocate a buffer object
 * @param iegd_priv Per-file private data for handle/PPGTT state
 * @param arg User-space pointer to struct iegd_alloc_bo for in/out
 * @return 0 on success, negative errno on validation or allocation failure
 */
static long iegd_ioctl_alloc_bo_dispatch(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
										 unsigned long arg)
{
	struct iegd_alloc_bo alloc_bo_args;
	int ret = 0;

	DBG("iegd: IOCTL_ALLOC_BO called\n");

	/* Copy the structure from user space */
	if (copy_from_user(&alloc_bo_args, (void __user *)arg, sizeof(alloc_bo_args))) {
		ERR("iegd: Failed to copy alloc_bo from user space\n");
		return -EFAULT;
	}
	ret = iegd_ioctl_alloc_bo(iegd_priv, &alloc_bo_args);
	if (ret) {
		return ret;
	}
	if (copy_to_user((void __user *)arg, &alloc_bo_args, sizeof(alloc_bo_args))) {
		iegd_destroy_handle(iegd_priv, alloc_bo_args.handle);
		ERR("iegd: Failed to copy alloc_bo to user space\n");
		return -EFAULT;
	}

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_IMPORT_BO to import a shared buffer into this file context
 * @param dev Pointer to the IEGD device (holds global_idr)
 * @param iegd_priv Per-file private data for handle/PPGTT state
 * @param arg User-space pointer to struct iegd_import_bo for in/out
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_import_bo(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_import_bo import_args;
	struct iegd_buffer *buffer = NULL;
	struct iegd_buffer_object *bo = NULL;
	int ret = 0;

	DBG("iegd: IOCTL_IMPORT_BO called\n");

	if (copy_from_user(&import_args, (void __user *)arg, sizeof(import_args))) {
		return -EFAULT;
	}

	buffer = iegd_idr_find_and_get(&dev->global_idr, import_args.global_handle, offsetof(struct iegd_buffer, refcount));
	if (!buffer) {
		ERR("iegd: invalid or dying global_handle 0x%x\n", import_args.global_handle);
		return -EINVAL;
	}

	/*
	 * Pin imported BO in the importer's PPGTT at import time so a
	 * subsequently-shared BO is not repeatedly bound/unbound around every
	 * submit -- avoids per-frame bind + TLB invalidate on shared surfaces
	 * (e.g. compositor's view of a client render target).
	 *
	 * Count the pinned mapping against the importer's per-context
	 * committed-bytes budget: the import bind consumes a fresh VAM node
	 * and page-table entries in *this* PPGTT, so an unbounded number of
	 * imports would otherwise let a caller exhaust page-table / VAM
	 * resources without hitting IEGD_MAX_BO_BYTES_PER_CONTEXT.
	 */
	bo = iegd_create_handle(iegd_priv, buffer, &import_args.handle, true, true);
	if (oal_is_err(bo)) {
		free_buffer(buffer);
		return oal_ptr_err(bo);
	}

	/*
	 * bo already carries a setup reference from iegd_create_handle() (taken
	 * before the handle was published), protecting bo from a sibling
	 * thread's concurrent FREE_BO. Drop it via iegd_buffer_object_put() on
	 * every return path from here on.
	 */
	import_args.gpu_addr = bo->ppgtt_vam_node->addr;

	if (copy_to_user((void __user *)arg, &import_args, sizeof(import_args))) {
		ret = -EFAULT;
		goto out_cleanup;
	}

out_cleanup:
	if (ret) {
		iegd_destroy_handle(iegd_priv, import_args.handle);
	}
	iegd_buffer_object_put(bo);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_FREE_BO to free a buffer object handle
 * @param dev Pointer to the IEGD device (unused)
 * @param iegd_priv Per-file private data providing handle state
 * @param arg User-space pointer to struct iegd_bo_handle specifying handle
 * @return 0 on success, negative errno on copy or destroy failure
 */
static long iegd_ioctl_free_bo(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_bo_handle bo_handle;

	DBG("iegd: IOCTL_FREE_BO called\n");
	if (copy_from_user(&bo_handle, (void __user *)arg, sizeof(bo_handle))) {
		ERR("iegd: Failed to copy bo_handle from user space\n");
		return -EFAULT;
	}

	/* Reject reserved fields that must be zero (forward-compat) */
	if (bo_handle.reserved) {
		ERR("iegd: free_bo reserved must be zero\n");
		return -EINVAL;
	}

	return iegd_destroy_handle(iegd_priv, bo_handle.handle);
}

/**
 * @brief Handle IEGD_IOCTL_EXEC_QUEUE_CREATE to create an execution queue
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for queue state
 * @param arg User-space pointer to struct iegd_exec_queue_create in/out
 * @return 0 on success, negative errno on copy or creation failure
 */
static long iegd_ioctl_exec_queue_create(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
										 unsigned long arg)
{
	struct iegd_exec_queue_create exec_queue_create;
	int ret = 0;

	DBG("iegd: IOCTL_EXEC_QUEUE_CREATE called\n");
	if (copy_from_user(&exec_queue_create, (void __user *)arg, sizeof(exec_queue_create))) {
		ERR("iegd: Failed to copy exec_queue_create from user space\n");
		return -EFAULT;
	}
	ret = iegd_exec_queue_create_ioctl(dev, &exec_queue_create, iegd_priv);
	if (ret < 0) {
		ERR("iegd: Failed to create exec queue\n");
		return ret;
	}
	if (copy_to_user((void __user *)arg, &exec_queue_create, sizeof(exec_queue_create))) {
		ERR("iegd: Failed to copy exec_queue_create to user space\n");
		return -EFAULT;
	}

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_EXEC_QUEUE_DESTROY to destroy an execution queue
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for queue state
 * @param arg User-space pointer to struct iegd_exec_queue_destroy input
 * @return 0 on success, negative errno on copy or destroy failure
 */
static long iegd_ioctl_exec_queue_destroy(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
										  unsigned long arg)
{
	struct iegd_exec_queue_destroy exec_queue_destroy;
	int ret = 0;

	DBG("iegd: IOCTL_EXEC_QUEUE_DESTROY called\n");
	if (copy_from_user(&exec_queue_destroy, (void __user *)arg, sizeof(exec_queue_destroy))) {
		ERR("iegd: Failed to copy exec_queue_destroy from user space\n");
		return -EFAULT;
	}
	ret = iegd_exec_queue_destroy_ioctl(dev, &exec_queue_destroy, iegd_priv);
	if (ret < 0) {
		ERR("iegd: Failed to destroy exec queue\n");
		return ret;
	}

	return 0;
}

/**
 * @brief Validate batch/BO handle arrays before execution.
 *
 * Rejects the submission with -EINVAL if:
 *   - Any handle in either array is zero (INVALID_HANDLE).
 *   - Any duplicate appears in bo_handles.
 *   - Any batch handle is not present in bo_handles.
 *
 * Duplicate batch_handles are intentionally permitted: MLRC (multi-LRC)
 * callers repeat the same batch BO handle across multiple slots to match
 * the exec queue width.
 *
 * @param exec  Pointer to the exec_batchbuffer struct (bo_handles and
 *              batch_handles fields must already point to kernel buffers).
 * @return 0 on success, -EINVAL on invalid input.
 */
static int validate_batch_bo_handles(struct iegd_exec_batchbuffer *exec)
{
	u32 *bo_handles = (u32 *)(uintptr_t)exec->bo_handles;
	u32 *batch_handles = (u32 *)(uintptr_t)exec->batch_handles;
	u32 i = 0, j = 0;

	/* Validate batch_handles: reject zero handles and verify membership in
	 * bo_handles.  Duplicates are intentionally allowed — MLRC callers may
	 * repeat the same batch BO handle across multiple LRC slots; in most
	 * cases each batchbuffer is different but there can be duplicates. */
	for (i = 0; i < exec->num_batchbuffers; i++) {
		bool found = false;

		if (batch_handles[i] == 0) {
			ERR("iegd: invalid batch_handle 0 at index %u\n", i);
			return -EINVAL;
		}
		for (j = 0; j < exec->bo_handle_count; j++) {
			if (batch_handles[i] == bo_handles[j]) {
				found = true;
				break;
			}
		}
		if (!found) {
			ERR("iegd: batch_handle %u not found in bo_handles\n", batch_handles[i]);
			return -EINVAL;
		}
	}

	/* Validate bo_handles: reject zero handles and duplicates. */
	for (i = 0; i < exec->bo_handle_count; i++) {
		if (bo_handles[i] == 0) {
			ERR("iegd: invalid bo_handle 0 at index %u\n", i);
			return -EINVAL;
		}
		for (j = 0; j < i; j++) {
			if (bo_handles[j] == bo_handles[i]) {
				ERR("iegd: duplicate bo_handle %u at indices %u and %u\n", bo_handles[i], j, i);
				return -EINVAL;
			}
		}
	}

	return 0;
}

/**
 * @brief Pre-extracts all user-space nested data (bo_handles array, batch buffer
 * addresses array) to kernel buffers BEFORE passing to HAL. This ensures
 * HAL functions never directly access user-space memory, maintaining proper
 * architectural separation between IAL (user boundary) and HAL (kernel).
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for execution state
 * @param arg User-space pointer to struct iegd_exec_batchbuffer in/out
 * @return 0 on success, negative errno on copy or execution failure
 */
static long iegd_ioctl_exec_batchbuffer(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_exec_batchbuffer exec_batchbuffer;
	u32 *kernel_bo_handles = NULL;
	u32 *kernel_batch_handles = NULL;
	u64 original_bo_handles = 0;
	u64 original_batch_handles = 0;
	int ret = 0;

	DBG("iegd: IOCTL_EXEC_BATCHBUFFER called\n");
	if (copy_from_user(&exec_batchbuffer, (void __user *)arg, sizeof(exec_batchbuffer))) {
		ERR("iegd: Failed to copy exec_batchbuffer from user space\n");
		return -EFAULT;
	}

	/*
	 * Sanity-check userspace-supplied counts before any allocation or
	 * copy_from_user.  Without these, a malicious caller could request
	 * very large arrays and trigger memory pressure / DoS.
	 */
	if (exec_batchbuffer.bo_handle_count == 0 || exec_batchbuffer.bo_handle_count > IEGD_EXEC_MAX_BO_HANDLES) {
		ERR("iegd: bo_handle_count %u out of range (1..%u)\n", exec_batchbuffer.bo_handle_count,
			IEGD_EXEC_MAX_BO_HANDLES);
		return -EINVAL;
	}
	if (exec_batchbuffer.num_batchbuffers == 0 || exec_batchbuffer.num_batchbuffers > IEGD_HW_ENGINE_MAX_INSTANCE) {
		ERR("iegd: num_batchbuffers %u out of range (1..%u)\n", exec_batchbuffer.num_batchbuffers,
			IEGD_HW_ENGINE_MAX_INSTANCE);
		return -EINVAL;
	}
	if (!exec_batchbuffer.bo_handles) {
		ERR("iegd: bo_handles pointer is NULL\n");
		return -EINVAL;
	}
	if (!exec_batchbuffer.batch_handles) {
		ERR("iegd: batch_handles pointer is NULL\n");
		return -EINVAL;
	}

	/* Extract user-space arrays to kernel buffers before calling HAL. */
	kernel_bo_handles = oal_malloc_array(exec_batchbuffer.bo_handle_count, sizeof(u32));
	if (!kernel_bo_handles) {
		return -ENOMEM;
	}
	if (copy_from_user(kernel_bo_handles, u64_to_user_ptr(exec_batchbuffer.bo_handles),
					   exec_batchbuffer.bo_handle_count * sizeof(u32))) {
		ERR("iegd: Failed to copy bo_handles from user space\n");
		ret = -EFAULT;
		goto err_bo_handles;
	}
	original_bo_handles = exec_batchbuffer.bo_handles;
	exec_batchbuffer.bo_handles = (u64)kernel_bo_handles;

	kernel_batch_handles = oal_malloc_array(exec_batchbuffer.num_batchbuffers, sizeof(u32));
	if (!kernel_batch_handles) {
		ERR("iegd: Failed to allocate kernel buffer for batch_handles\n");
		ret = -ENOMEM;
		goto err_bo_handles;
	}
	if (copy_from_user(kernel_batch_handles, u64_to_user_ptr(exec_batchbuffer.batch_handles),
					   exec_batchbuffer.num_batchbuffers * sizeof(u32))) {
		ERR("iegd: Failed to copy batch_handles from user space\n");
		ret = -EFAULT;
		goto err_batch_handles;
	}
	original_batch_handles = exec_batchbuffer.batch_handles;
	exec_batchbuffer.batch_handles = (u64)kernel_batch_handles;

	ret = validate_batch_bo_handles(&exec_batchbuffer);
	if (ret) {
		ERR("iegd: validate_batch_bo_handles failed\n");
		goto err_batch_handles;
	}

	ret = iegd_exec_batchbuffer_ioctl(dev, &exec_batchbuffer, iegd_priv);

	if (ret < 0) {
		ERR("iegd: Failed to execute batchbuffer\n");
		goto err_batch_handles;
	}

	/* Restore original user pointers before copying results back */
	exec_batchbuffer.bo_handles = original_bo_handles;
	exec_batchbuffer.batch_handles = original_batch_handles;
	oal_free(kernel_bo_handles);
	oal_free(kernel_batch_handles);

	if (copy_to_user((void __user *)arg, &exec_batchbuffer, sizeof(exec_batchbuffer))) {
		/* Submission succeeded; best-effort copy of results back to userspace */
		ERR("iegd: Failed to copy exec_batchbuffer results to user space\n");
		ret = -EFAULT;
	}

	return ret;
err_batch_handles:
	oal_free(kernel_batch_handles);
err_bo_handles:
	oal_free(kernel_bo_handles);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_WAIT_PAGE_FLIP to wait for vblank-synchronized flip completion
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data (unused)
 * @param arg User-space pointer to struct iegd_page_flip_wait for in/out
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_wait_page_flip(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_page_flip_wait wait_page_flip;
	int ret = 0;

	DBG("iegd: IOCTL_WAIT_PAGE_FLIP called\n");
	if (copy_from_user(&wait_page_flip, (void __user *)arg, sizeof(wait_page_flip))) {
		ERR("iegd: Failed to copy wait_page_flip from user space\n");
		return -EFAULT;
	}
	if (wait_page_flip.flags & ~IEGD_PAGE_FLIP_QUERY) {
		ERR("iegd: Invalid flags 0x%x for WAIT_PAGE_FLIP\n", wait_page_flip.flags);
		return -EINVAL;
	}
	if (wait_page_flip.pipe >= MAX_NUM_PIPES) {
		ERR("iegd: Invalid pipe %u for WAIT_PAGE_FLIP\n", wait_page_flip.pipe);
		return -EINVAL;
	}
	/* flags == 0 blocks until completed_seq > sequence; QUERY returns current completed_seq. */
	if (wait_page_flip.flags == 0) {
		u64 target = wait_page_flip.sequence;
		/*
		 * Use a timeout of 50 ms (~3x the nominal 16.7 ms frame period at
		 * 60 Hz).  This prevents indefinite blocking when the display is
		 * powered off, enters a low-power state, or hardware stops
		 * generating vblanks due to an error or suspend.
		 */
		long tmo = oal_wait_event_interruptible_timeout(/* NOLINT(bugprone-assignment-in-if-condition) */
														dev->irq.flip[wait_page_flip.pipe].wq,
														oal_read_once(
															dev->irq.flip[wait_page_flip.pipe].completed_seq) > target,
														oal_msecs_to_jiffies(50));
		if (tmo == 0) {
			ret = -ETIMEDOUT;
		} else if (tmo < 0) {
			ret = (int)tmo; /* -ERESTARTSYS */
		}
	}
	wait_page_flip.sequence = oal_read_once(dev->irq.flip[wait_page_flip.pipe].completed_seq);
	if (copy_to_user((void __user *)arg, &wait_page_flip, sizeof(wait_page_flip))) {
		ERR("iegd: Failed to copy wait_page_flip to user space\n");
		return -EFAULT;
	}
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_WAIT_SEQNO to wait for a job seqno
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for the calling process
 * @param arg User-space pointer to struct iegd_wait_seqno in/out
 * @return 0 on success, -ETIME on timeout, negative errno otherwise
 */
static long iegd_ioctl_wait_seqno(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_wait_seqno wait_seqno;
	int ret = 0;

	DBG("iegd: IOCTL_WAIT_SEQNO called\n");
	if (copy_from_user(&wait_seqno, (void __user *)arg, sizeof(wait_seqno))) {
		return -EFAULT;
	}

	ret = iegd_wait_seqno_ioctl(dev, &wait_seqno, iegd_priv);

	if (copy_to_user((void __user *)arg, &wait_seqno, sizeof(wait_seqno))) {
		return -EFAULT;
	}

	return ret;
}

static long iegd_ioctl_debug_wedge(struct iegd_device *dev, UNUSED struct iegd_file_private *iegd_priv,
								   UNUSED unsigned long arg)
{
	/*
	 * Debug-only knob that force-wedges the device to exercise the
	 * recovery path.  Wedging is a device-wide denial of service, so
	 * restrict it to privileged callers — without this gate any process
	 * able to open /dev/iegd could take the GPU down.
	 */
	if (!oal_capable(OAL_CAP_SYS_ADMIN)) {
		return -EPERM;
	}

	INFO("iegd: IOCTL_DEBUG_WEDGE — forcing device wedge for recovery test\n");
	iegd_device_declare_wedged(dev);
	return 0;
}

/*
 * iegd_ioctl_get_telemetry - Return the full telemetry snapshot in one call:
 * device identity, GT frequency (+range), throttle reasons, GPU busy %,
 * per-engine utilization, GPU memory usage, and reset count.
 */
static long iegd_ioctl_get_telemetry(struct iegd_device *dev, UNUSED struct iegd_file_private *iegd_priv,
									 unsigned long arg)
{
	struct iegd_telemetry_snapshot_user out;
	struct iegd_telemetry_snapshot snapshot;
	struct iegd_gpu_utilization util;
	s64 used = 0;
	int ret = 0, i = 0;

	memset(&out, 0, sizeof(out));
	memset(&snapshot, 0, sizeof(snapshot));

	/* Fill identity, frequency (+range), and throttle fields. */
	ret = iegd_telemetry_get_snapshot(dev, &snapshot);
	if (ret < 0) {
		return ret;
	}

	strscpy(out.platform_name, snapshot.platform_name, sizeof(out.platform_name));
	strscpy(out.driver_version, DRIVER_VERSION, sizeof(out.driver_version));
	out.vendor_id = (u16)dev->pdev->vendor;
	out.device_id = snapshot.device_id;
	out.revision = dev->pdev->revision;
	out.num_gts = snapshot.num_gts;
	out.guc_fw_major = dev->guc.fw.major;
	out.guc_fw_minor = dev->guc.fw.minor;
	out.guc_fw_patch = dev->guc.fw.patch;
	out.freq_actual_mhz = snapshot.freq_actual_mhz;
	out.freq_requested_mhz = snapshot.freq_requested_mhz;
	out.freq_max_mhz = snapshot.freq_max_mhz;
	out.freq_min_mhz = snapshot.freq_min_mhz;
	out.freq_rpe_mhz = snapshot.freq_rpe_mhz;
	out.freq_rpa_mhz = snapshot.freq_rpa_mhz;
	out.freq_min_op_mhz = snapshot.freq_min_op_mhz;
	out.freq_max_op_mhz = snapshot.freq_max_op_mhz;
	out.rc6_residency_ms = snapshot.rc6_residency_ms;
	out.gt_cstate = (u8)snapshot.gt_cstate;
	out.num_dss = snapshot.num_dss;
	out.eus_per_dss = snapshot.eus_per_dss;
	out.total_eus = snapshot.total_eus;
	out.throttle_reasons = snapshot.throttle_reasons;

	/* Overall + per-engine utilization (submit/complete timing). */
	ret = iegd_pmu_get_utilization(dev, &util);
	if (ret == 0) {
		out.gpu_busy_pct = util.gpu_busy_pct;
		/* ABI and PMU engine tables must stay the same length (asserted below). */
		for (i = 0; i < IEGD_ENGINE_MAX; i++) {
			out.engines[i].active_ns = util.engines[i].active_ns;
			out.engines[i].total_ns = util.engines[i].total_ns;
			out.engines[i].utilization_pct = util.engines[i].utilization_pct;
			out.engines[i].timestamp_ns = util.engines[i].timestamp_ns;
		}
	}

	/*
	 * GPU memory: committed buffer-object bytes against the GGTT aperture span.
	 * No dedicated VRAM on the iGPU; both are reported for aperture occupancy.
	 */
	out.mem_total_bytes = dev->ggtt.size;
	used = atomic64_read(&dev->mem_committed_bytes);
	out.mem_used_bytes = used > 0 ? (u64)used : 0;

	out.reset_count = (u32)oal_atomic_read(&dev->gt_reset_count);

	/*
	 * Sample time of the cold-read GT state (residency, frequency, C-state),
	 * stamped inside iegd_telemetry_get_snapshot before the force-wake throttle
	 * read.  Userspace uses it for time-delta calculations (e.g. RC6 residency
	 * %) against those cold-sampled values.
	 */
	out.timestamp_ns = snapshot.timestamp_ns;

	if (copy_to_user((void __user *)arg, &out, sizeof(out))) {
		return -EFAULT;
	}

	return 0;
}

/**
 * struct iegd_ioctl_entry - One IOCTL dispatch table entry
 * @cmd: IOCTL command number
 * @handler: Handler for the command
 */
struct iegd_ioctl_entry
{
	u32 cmd;
	long (*handler)(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg);
};

static const struct iegd_ioctl_entry iegd_ioctl_table[] = {
	{IEGD_IOCTL_GET_INFO, iegd_ioctl_get_info},
	{IEGD_IOCTL_GET_DISPLAY_INFO, iegd_ioctl_get_display_info},
	{IEGD_IOCTL_PAGE_FLIP, iegd_ioctl_page_flip},
	{IEGD_IOCTL_SET_MODE, iegd_ioctl_set_mode},
	{IEGD_IOCTL_ALLOC_BO, iegd_ioctl_alloc_bo_dispatch},
	{IEGD_IOCTL_FREE_BO, iegd_ioctl_free_bo},
	{IEGD_IOCTL_EXEC_QUEUE_CREATE, iegd_ioctl_exec_queue_create},
	{IEGD_IOCTL_EXEC_QUEUE_DESTROY, iegd_ioctl_exec_queue_destroy},
	{IEGD_IOCTL_EXEC_BATCHBUFFER, iegd_ioctl_exec_batchbuffer},
	{IEGD_IOCTL_WAIT_PAGE_FLIP, iegd_ioctl_wait_page_flip},
	{IEGD_IOCTL_IMPORT_BO, iegd_ioctl_import_bo},
	{IEGD_IOCTL_WAIT_SEQNO, iegd_ioctl_wait_seqno},
	{IEGD_IOCTL_DEBUG_WEDGE, iegd_ioctl_debug_wedge},
	{IEGD_IOCTL_GET_TELEMETRY, iegd_ioctl_get_telemetry},
};

/**
 * @brief Dispatch IOCTL commands for the IEGD device
 * @param file Pointer to the file structure (private_data holds the iegd_file_private)
 * @param cmd IOCTL command code (IEGD_IOCTL_*)
 * @param arg User-space pointer to the command-specific argument structure
 * @return 0 on success, negative errno on failure (-ENOTTY for unknown commands)
 *
 * Supported commands:
 * - IEGD_IOCTL_GET_INFO: Query device vendor/device ID and driver version
 * - IEGD_IOCTL_GET_DISPLAY_INFO: Query display width/height/stride/format (no allocation)
 * - IEGD_IOCTL_PAGE_FLIP: Flip to a userspace scanout BO (IEGD_ALLOC_SCANOUT)
 * - IEGD_IOCTL_SET_MODE: Set display resolution (stub)
 * - IEGD_IOCTL_ALLOC_BO: Allocate a buffer object (WC default, WB with flag)
 * - IEGD_IOCTL_FREE_BO: Release a buffer object handle
 * - IEGD_IOCTL_EXEC_QUEUE_CREATE: Create a GPU execution queue
 * - IEGD_IOCTL_EXEC_QUEUE_DESTROY: Destroy a GPU execution queue
 * - IEGD_IOCTL_EXEC_BATCHBUFFER: Submit a batchbuffer for GPU execution
 * - IEGD_IOCTL_WAIT_PAGE_FLIP: Block until a queued page flip completes
 */
long iegd_ioctl(oal_file_t *file, u32 cmd, unsigned long arg)
{
	struct iegd_file_private *iegd_priv = file->private_data;
	struct iegd_device *dev = NULL;
	size_t i = 0;

	if (!iegd_priv) {
		ERR("iegd: Invalid file private data in IOCTL\n");
		return -ENODEV;
	}

	dev = iegd_priv->ppgtt.dev;
	if (!dev) {
		ERR("iegd: Invalid device in file private data\n");
		return -ENODEV;
	}

	for (i = 0; i < ARRAY_SIZE(iegd_ioctl_table); i++) {
		if (iegd_ioctl_table[i].cmd == cmd) {
			return iegd_ioctl_table[i].handler(dev, iegd_priv, arg);
		}
	}

	ERR("iegd: Unknown IOCTL command: 0x%x\n", cmd);
	return -ENOTTY;
}
