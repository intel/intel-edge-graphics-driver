/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "buffer.h"
#include "file_priv.h"
#include "display/init.h"
#include "iegd_display_caps.h"
#include "iegd_opengl_caps.h"
#include "iegd_ioctl.h"
#include "display/fb.h"
#include "device_platform.h"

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
 * @brief Convert a display name to lowercase.
 * @param dst Destination buffer for the lowercase name.
 * @param dst_size Size of the destination buffer.
 * @param src Source display name.
 */
static void iegd_display_name_lower(char *dst, size_t dst_size, const char *src)
{
	size_t i = 0;

	if (!dst || dst_size == 0 || !src) {
		return;
	}

	for (i = 0; i + 1 < dst_size && src[i] != '\0'; i++) {
		dst[i] = (char)tolower((unsigned char)src[i]);
	}
	dst[i] = '\0';
}

/**
 * @brief Format the canonical connector name for a display configuration.
 * @param dev IEGD device containing the display configuration.
 * @param cfg Display configuration to name.
 * @param name Destination buffer for the connector name.
 * @param name_size Size of the destination buffer.
 */
static void iegd_get_display_name(struct iegd_device *dev, struct iegd_display_config *cfg, char *name,
								  size_t name_size)
{
	u32 port_num = 0;

	if (!dev || !cfg || !name || name_size == 0) {
		return;
	}

	port_num = (u32)(cfg - dev->port_configs);

	switch (cfg->connector_type) {
	case IEGD_PROTO_HDMI:
		snprintf(name, name_size, "HDMI-%u", port_num);
		break;
	case IEGD_PROTO_DP:
	case IEGD_PROTO_DP_USBC:
		snprintf(name, name_size, "DP-%u", port_num);
		break;
	default:
		snprintf(name, name_size, "Display-%u", port_num);
		break;
	}
}

/**
 * @brief Resolve a display selector to an initialized display configuration.
 * @param dev IEGD device containing display configurations.
 * @param name Connector name, or empty to select the first initialized display.
 * @param out_cfg Receives the matching display configuration when non-NULL.
 * @param out_pipe Receives the matching pipe when non-NULL.
 * @return 0 on success or -EINVAL when no matching display is initialized.
 */
static int iegd_resolve_display_target(struct iegd_device *dev, const char *name, struct iegd_display_config **out_cfg,
									   u8 *out_pipe)
{
	struct iegd_display_config *cfg = NULL;
	char normalized_name[IEGD_DISPLAY_NAME_LEN] = {0};
	int i = 0;
	bool have_name = name && name[0] != '\0';

	if (out_cfg) {
		*out_cfg = NULL;
	}
	if (out_pipe) {
		*out_pipe = 0;
	}

	if (have_name) {
		iegd_display_name_lower(normalized_name, sizeof(normalized_name), name);
		for (i = 0; i < MAX_DDI_PORTS; i++) {
			cfg = &dev->port_configs[i];
			if (!cfg->initialized) {
				continue;
			}

			char display_name[IEGD_DISPLAY_NAME_LEN] = {0};
			char display_name_lower[IEGD_DISPLAY_NAME_LEN] = {0};
			iegd_get_display_name(dev, cfg, display_name, sizeof(display_name));
			iegd_display_name_lower(display_name_lower, sizeof(display_name_lower), display_name);
			if (!strncmp(normalized_name, display_name_lower, sizeof(normalized_name))) {
				if (out_cfg) {
					*out_cfg = cfg;
				}
				if (out_pipe) {
					*out_pipe = (u8)cfg->pipe;
				}
				return 0;
			}
		}
		DBG("iegd: no initialized display matches selector '%s'\n", name);
		return -EINVAL;
	}

	/* Default to the first initialized display */
	for (i = 0; i < MAX_DDI_PORTS; i++) {
		if (dev->port_configs[i].initialized) {
			if (out_cfg) {
				*out_cfg = &dev->port_configs[i];
			}
			if (out_pipe) {
				*out_pipe = (u8)dev->port_configs[i].pipe;
			}
			return 0;
		}
	}

	return -EINVAL;
}

/**
 * @brief Allocate a userspace-visible GPUVM handle
 * @param iegd_priv Per-file private data containing PPGTT VAM/IDR state
 * @param args Pointer to IOCTL arguments; updated with allocated handle and GPU address
 * @return 0 on success, negative errno on failure
 *
 * Creates a shared buffer allocation and an associated per-handle gpuvm,
 * allocates a PPGTT virtual address node for that handle, and inserts the gpuvm
 * into the per-file IDR table. For SCANOUT allocations, the size is derived from
 * the active display configuration instead of the caller-provided size. On any
 * failure path, all intermediate allocations are cleaned up and args->handle is
 * set to INVALID_HANDLE.
 */
static int iegd_ioctl_alloc_gpuvm(struct iegd_file_private *iegd_priv, struct iegd_alloc_gpuvm *args)
{
	struct iegd_device *dev = iegd_priv->dev;
	struct iegd_buffer_object *bo = NULL;
	struct iegd_gpuvm *gpuvm = NULL;
	struct iegd_display_info display_info = {0};
	struct iegd_display_config *display_cfg = NULL;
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
		ERR("iegd: alloc_gpuvm pad must be zero\n");
		return -EINVAL;
	}
	/* Validate flags */
	if (args->flags & ~iegd_alloc_gpuvm_valid_flags_mask()) {
		ERR("iegd: invalid flags 0x%x\n", args->flags);
		return -EINVAL;
	}

	/* IEGD_ALLOC_NO_VA (pages only, no VA) is incompatible with any flag that
	 * needs a PPGTT binding. */
	if ((args->flags & IEGD_ALLOC_NO_VA) && (args->flags & (IEGD_ALLOC_BIND | IEGD_ALLOC_SCANOUT))) {
		ERR("iegd: IEGD_ALLOC_NO_VA is incompatible with ALLOC_BIND/ALLOC_SCANOUT\n");
		return -EINVAL;
	}

	/* ALLOC_SCANOUT may be combined with ALLOC_GLOBAL (cross-context import)
	 * and ALLOC_COMPRESSED (tiled scanout with CCS). */
	if ((args->flags & IEGD_ALLOC_SCANOUT) &&
		(args->flags & ~(IEGD_ALLOC_SCANOUT | IEGD_ALLOC_GLOBAL | IEGD_ALLOC_COMPRESSED)) != 0) {
		ERR("iegd: IEGD_ALLOC_SCANOUT may only be combined with ALLOC_GLOBAL/ALLOC_COMPRESSED (got 0x%x)\n",
			args->flags);
		return -EINVAL;
	}

	/* Reject compressed allocations on parts without flat-CCS support.
	 * First the architectural capability (silicon cannot do it at all),
	 * then the effective runtime state (BIOS disabled the metadata
	 * carveout) — the PTE would carry COMP_EN but the HW has no CCS
	 * backing, producing garbled reads. */
	if (args->flags & IEGD_ALLOC_COMPRESSED) {
		if (!(dev->platform_desc->caps & IEGD_CAP_FLAT_CCS)) {
			ERR("iegd: IEGD_ALLOC_COMPRESSED unsupported on this platform\n");
			return -EOPNOTSUPP;
		}
		if (!dev->has_flat_ccs) {
			ERR("iegd: IEGD_ALLOC_COMPRESSED requested but flat-CCS is disabled\n");
			return -EOPNOTSUPP;
		}
	}

	if (args->flags & IEGD_ALLOC_SCANOUT) {
		ret = iegd_require_scanout_owner(dev, iegd_priv);
		if (ret) {
			return ret;
		}

		oal_mutex_lock(&dev->display_lock);
		ret = iegd_resolve_display_target(dev, args->display_name, &display_cfg, NULL);
		if (ret) {
			ERR("iegd: no display matches selector name='%s' for SCANOUT allocation\n", args->display_name);
			goto out_unlock_display;
		}
		if (!display_cfg || !display_cfg->initialized) {
			ERR("iegd: no active display for SCANOUT allocation\n");
			ret = -EINVAL;
			goto out_unlock_display;
		}

		display_info.width = display_cfg->fbinfo.width;
		display_info.height = display_cfg->fbinfo.height;
		display_info.stride = display_cfg->fbinfo.stride;
		display_info.format = display_cfg->fbinfo.format;
		display_info.tiling = display_cfg->fbinfo.tiling;

		u64 size64 = (u64)display_info.stride * (u64)display_info.height;
		if (size64 == 0 || size64 > U32_MAX) {
			ret = -EOVERFLOW;
			goto out_unlock_display;
		}
		alloc_size = (u32)size64;
		scanout_tiling = (enum display_tiling)display_info.tiling;
		args->size = alloc_size;
	out_unlock_display:
		oal_mutex_unlock(&dev->display_lock);
		if (ret) {
			return ret;
		}
	} else if (!args->size) {
		return -EINVAL;
	}

	bo = alloc_buffer(dev, alloc_size, args->vma_alignment, !(args->flags & IEGD_ALLOC_WB));
	if (oal_is_err(bo)) {
		return (int)oal_ptr_err(bo);
	}

	bo->is_compressed = !!(args->flags & IEGD_ALLOC_COMPRESSED);
	if (bo->is_compressed) {
		DBG("iegd: compressed gpuvm alloc: size=%llu is_wc=%d flags=0x%x\n", (unsigned long long)alloc_size,
			(int)bo->is_wc, args->flags);
	}

	/* SCANOUT normally force-pins PPGTT so a render engine can address the
	 * front buffer directly; ALLOC_BIND pins long-lived buffers.  Both are
	 * mutually exclusive per the validation above.  The SCANOUT force-pin is
	 * meaningless (and unsupported) when render is unavailable on this
	 * device, so don't request it for CPU-only scanout writers. */
	pin_ppgtt = !!(args->flags & IEGD_ALLOC_BIND) ^ (!!(args->flags & IEGD_ALLOC_SCANOUT) && dev->render_enabled);

	gpuvm = iegd_create_handle(iegd_priv, bo, &args->handle, pin_ppgtt, !(args->flags & IEGD_ALLOC_NO_VA), true);
	if (oal_is_err(gpuvm)) {
		free_buffer(bo);
		return (int)oal_ptr_err(gpuvm);
	}

	/*
	 * gpuvm already carries a setup reference from iegd_create_handle() (taken
	 * before the handle was published), protecting gpuvm/buffer below from a
	 * sibling thread's concurrent CLOSE_GPUVM. Drop it via iegd_gpuvm_put()
	 * on every return path from here on.
	 */
	/* Unbound allocations (bind=false) have no VAM node and therefore no VA. */
	args->gpu_addr = iegd_gpu_va_canonical(IEGD_RENDER_GPUVM_GPU_ADDR(gpuvm));
	args->global_handle = 0;

	if (args->flags & IEGD_ALLOC_SCANOUT) {
		bo->stride = (int)display_info.stride;
		bo->tiling = (int)display_info.tiling;

		if (scanout_tiling == DISPLAY_TILING_LINEAR || !(dev->platform_desc->caps & IEGD_CAP_FLAT_CCS)) {
			/* Linear (all platforms), and any tiled mode on parts without
			 * flat-CCS (TGL, no DPT), map 1:1 into GGTT — the display reads the
			 * pre-tiled pixels directly. DPT is the Xe2 flat-CCS/super-tile remap. */
			if (!bind_buffer_to_ggtt(&dev->ggtt, bo)) {
				ret = -ENOMEM;
				goto out_cleanup;
			}
		} else {
			ret = display_bind_fb_to_dpt(dev, bo, display_info.stride, scanout_tiling);
			if (ret) {
				ERR("iegd: failed to bind tiled scanout gpuvm to DPT (tiling=%u stride=%u): %d\n", display_info.tiling,
					display_info.stride, ret);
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

		args->global_handle = iegd_idr_alloc(&dev->global_idr, bo);
		if (args->global_handle == INVALID_HANDLE) {
			oal_free(gb);
			ret = -ENOMEM;
			goto out_cleanup;
		}
		gb->global_handle = args->global_handle;
		bo->global_buf = gb;
	}

out_cleanup:
	if (ret) {
		iegd_destroy_handle(iegd_priv, args->handle);
	}
	iegd_gpuvm_put(gpuvm);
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
 * @brief Handle IEGD_IOCTL_GET_DISPLAY_LIST for initialized displays.
 * @param dev IEGD device containing display configurations.
 * @param iegd_priv Per-file private data (unused).
 * @param arg User-space pointer to struct iegd_display_list for output.
 * @return 0 on success or -EFAULT when the result cannot be copied to userspace.
 */
static long iegd_ioctl_get_display_list(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_display_list list = {0};
	int port = 0;

	(void)iegd_priv;
	oal_mutex_lock(&dev->display_lock);
	for (port = 0; port < MAX_DDI_PORTS && list.count < IEGD_MAX_DISPLAYS; port++) {
		struct iegd_display_config *cfg = &dev->port_configs[port];
		struct iegd_display_info *info = &list.displays[list.count];

		if (!cfg->initialized) {
			continue;
		}

		info->width = cfg->fbinfo.width;
		info->height = cfg->fbinfo.height;
		info->stride = cfg->fbinfo.stride;
		info->format = cfg->fbinfo.format;
		info->tiling = cfg->fbinfo.tiling;
		info->actual_height = cfg->height;
		info->display_index = (u32)port;
		iegd_get_display_name(dev, cfg, info->display_name, sizeof(info->display_name));
		list.count++;
	}
	oal_mutex_unlock(&dev->display_lock);

	if (copy_to_user((void __user *)arg, &list, sizeof(list))) {
		ERR("iegd: Failed to copy display list to user space\n");
		return -EFAULT;
	}

	return 0;
}

/* __weak fallback for display_page_flip_async(): used when
 * IEGD_ENABLE_OPENGL_FEATURES=0, mirroring the display_dp_get_ops()/
 * display_hdmi_get_ops() and iegd_sysfs_init()/fini() pattern. The strong
 * definition lives in iegd_page_flip_async.c. */
int __weak display_page_flip_async(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
								   struct iegd_display_config *target_port, struct iegd_buffer_object *buffer,
								   u64 user_data)
{
	return -EOPNOTSUPP;
}

/**
 * @brief Handle IEGD_IOCTL_PAGE_FLIP to scan out a userspace GPUVM
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data used for handle lookup
 * @param arg User-space pointer to struct iegd_page_flip
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_page_flip(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_page_flip flip_args;
	struct iegd_gpuvm *gpuvm = NULL;
	struct iegd_display_info display_info = {0};
	struct iegd_display_config *cfg = NULL;
	u64 required_size = 0;
	int ret = 0;

	DBG("iegd: IOCTL_PAGE_FLIP called\n");

	if (copy_from_user(&flip_args, (void __user *)arg, sizeof(flip_args))) {
		ERR("iegd: Failed to copy page_flip args from user space\n");
		return -EFAULT;
	}
	flip_args.display_name[IEGD_DISPLAY_NAME_LEN - 1] = '\0';

	if (flip_args.flags & ~iegd_page_flip_valid_flags_mask()) {
		ERR("iegd: page_flip invalid flags 0x%x\n", flip_args.flags);
		return -EINVAL;
	}

	ret = iegd_require_scanout_owner(dev, iegd_priv);
	if (ret) {
		return ret;
	}

	gpuvm = iegd_idr_find_and_get(&iegd_priv->gpuvm_idr, flip_args.handle, offsetof(struct iegd_gpuvm, refcount));
	if (!gpuvm) {
		ERR("iegd: Invalid gpuvm handle 0x%x for page flip\n", flip_args.handle);
		return -EINVAL;
	}

	if (!gpuvm->bo ||
		(!gpuvm->bo->ggtt_vam_node && !(gpuvm->bo->is_tiled && gpuvm->bo->dpt && gpuvm->bo->dpt->ggtt_vam_node)) ||
		!gpuvm->bo->stride || gpuvm->bo->tiling >= DISPLAY_TILING_MAX) {
		ERR("iegd: gpuvm handle 0x%x is not a scanout gpuvm (allocate with IEGD_ALLOC_SCANOUT)\n", flip_args.handle);
		ret = -EINVAL;
		goto out_put_gpuvm;
	}

	oal_mutex_lock(&dev->display_lock);
	if (iegd_priv->scanout_closing) {
		ret = -EACCES;
		goto out_unlock;
	}
	ret = iegd_resolve_display_target(dev, flip_args.display_name, &cfg, NULL);
	if (ret) {
		ERR("iegd: no display matches selector name='%s' for page flip\n", flip_args.display_name);
		goto out_unlock;
	}
	if (!cfg || !cfg->initialized) {
		ERR("iegd: no active display for page flip\n");
		ret = -EINVAL;
		goto out_unlock;
	}
	display_info.width = cfg->fbinfo.width;
	display_info.height = cfg->fbinfo.height;
	display_info.stride = cfg->fbinfo.stride;
	display_info.format = cfg->fbinfo.format;
	display_info.tiling = cfg->fbinfo.tiling;
	display_info.actual_height = cfg->height;
	display_info.display_index = (u32)(cfg - dev->port_configs);
	iegd_get_display_name(dev, cfg, display_info.display_name, sizeof(display_info.display_name));
	if (!display_info.stride || !display_info.height) {
		ERR("iegd: no active display for page flip\n");
		ret = -EINVAL;
		goto out_unlock;
	}
	required_size = (u64)display_info.stride * (u64)display_info.height;
	if (required_size > gpuvm->bo->size) {
		ERR("iegd: scanout GPUVM too small for display %s (size=%zu, required=%llu)\n", display_info.display_name,
			gpuvm->bo->size, required_size);
		ret = -EINVAL;
		goto out_unlock;
	}

	if (gpuvm->bo->stride != display_info.stride || gpuvm->bo->tiling != display_info.tiling) {
		ERR("iegd: scanout GPUVM layout mismatch (stride=%u tiling=%u, expected stride=%u tiling=%u)\n",
			gpuvm->bo->stride, gpuvm->bo->tiling, display_info.stride, display_info.tiling);
		ret = -EINVAL;
		goto out_unlock;
	}

	/*
	 * Take a dedicated buffer reference for the flip. gpuvm holds a strong
	 * reference on gpuvm->bo, so refcount is guaranteed non-zero here.
	 * Ownership transfers to display_page_flip()/display_page_flip_async()
	 * on success; on failure we release it ourselves.
	 */
	oal_kref_get(&gpuvm->bo->refcount);

	ret = display_page_flip_check(dev, cfg, gpuvm->bo);
	if (ret) {
		ERR("iegd: Failed to page-flip to gpuvm handle 0x%x\n", flip_args.handle);
		free_buffer(gpuvm->bo);
		goto out_unlock;
	}

	if (flip_args.flags & IEGD_PAGE_FLIP_ASYNC) {
		ret = display_page_flip_async(dev, iegd_priv, cfg, gpuvm->bo, flip_args.user_data);
		if (ret) {
			free_buffer(gpuvm->bo);
		}
		goto out_unlock;
	}

	ret = display_plane_enable_for_frame(dev, (u8)(cfg - dev->port_configs), BUFFER_GGTT_ADDR(gpuvm->bo),
										 gpuvm->bo->is_compressed);
	if (ret) {
		free_buffer(gpuvm->bo);
		goto out_unlock;
	}

	display_page_flip(dev, cfg, gpuvm->bo);

out_unlock:
	oal_mutex_unlock(&dev->display_lock);
out_put_gpuvm:
	iegd_gpuvm_put(gpuvm);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_ALLOC_GPUVM to allocate a GPUVM
 * @param iegd_priv Per-file private data for handle/PPGTT state
 * @param arg User-space pointer to struct iegd_alloc_gpuvm for in/out
 * @return 0 on success, negative errno on validation or allocation failure
 */
static long iegd_ioctl_alloc_gpuvm_dispatch(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
											unsigned long arg)
{
	struct iegd_alloc_gpuvm alloc_gpuvm_args;
	int ret = 0;

	DBG("iegd: IOCTL_ALLOC_GPUVM called\n");

	/* Copy the structure from user space */
	if (copy_from_user(&alloc_gpuvm_args, (void __user *)arg, sizeof(alloc_gpuvm_args))) {
		ERR("iegd: Failed to copy alloc_gpuvm from user space\n");
		return -EFAULT;
	}
	alloc_gpuvm_args.display_name[IEGD_DISPLAY_NAME_LEN - 1] = '\0';
	ret = iegd_ioctl_alloc_gpuvm(iegd_priv, &alloc_gpuvm_args);
	if (ret) {
		return ret;
	}
	if (copy_to_user((void __user *)arg, &alloc_gpuvm_args, sizeof(alloc_gpuvm_args))) {
		iegd_destroy_handle(iegd_priv, alloc_gpuvm_args.handle);
		ERR("iegd: Failed to copy alloc_gpuvm to user space\n");
		return -EFAULT;
	}

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_IMPORT_GPUVM to import a shared buffer into this file context
 * @param dev Pointer to the IEGD device (holds global_idr)
 * @param iegd_priv Per-file private data for handle/PPGTT state
 * @param arg User-space pointer to struct iegd_import_gpuvm for in/out
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_import_gpuvm(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_import_gpuvm import_args;
	struct iegd_buffer_object *bo = NULL;
	struct iegd_gpuvm *gpuvm = NULL;
	int ret = 0;

	DBG("iegd: IOCTL_IMPORT_GPUVM called\n");

	if (copy_from_user(&import_args, (void __user *)arg, sizeof(import_args))) {
		return -EFAULT;
	}

	bo = iegd_idr_find_and_get(&dev->global_idr, import_args.global_handle,
							   offsetof(struct iegd_buffer_object, refcount));
	if (!bo) {
		ERR("iegd: invalid or dying global_handle 0x%x\n", import_args.global_handle);
		return -EINVAL;
	}

	if (import_args.reserved) {
		ERR("iegd: import_bo reserved must be zero\n");
		free_buffer(bo);
		return -EINVAL;
	}

	if (import_args.flags & ~iegd_import_gpuvm_valid_flags_mask()) {
		ERR("iegd: invalid import flags 0x%x\n", import_args.flags);
		free_buffer(bo);
		return -EINVAL;
	}

	/*
	 * Pin imported GPUVM in the importer's PPGTT at import time so a
	 * subsequently-shared GPUVM is not repeatedly bound/unbound around every
	 * submit -- avoids per-frame bind + TLB invalidate on shared surfaces
	 * (e.g. compositor's view of a client render target).
	 *
	 * Count the pinned mapping against the importer's per-context
	 * committed-bytes budget: the import bind consumes a fresh VAM node
	 * and page-table entries in *this* PPGTT, so an unbounded number of
	 * imports would otherwise let a caller exhaust page-table / VAM
	 * resources without hitting IEGD_MAX_GPUVM_BYTES_PER_CONTEXT.
	 *
	 * Display-only devices/builds have no PPGTT, so skip the pin; gpu_addr
	 * stays 0.
	 */
	gpuvm = iegd_create_handle(iegd_priv, bo, &import_args.handle,
							   !(import_args.flags & IEGD_BIND_NO_VA) && dev->render_enabled,
							   !(import_args.flags & IEGD_BIND_NO_VA), true);
	if (oal_is_err(gpuvm)) {
		free_buffer(bo);
		return oal_ptr_err(gpuvm);
	}

	/*
	 * gpuvm already carries a setup reference from iegd_create_handle() (taken
	 * before the handle was published), protecting gpuvm from a sibling
	 * thread's concurrent CLOSE_GPUVM. Drop it via iegd_gpuvm_put() on
	 * every return path from here on.
	 */
	import_args.gpu_addr = iegd_gpu_va_canonical(IEGD_RENDER_GPUVM_GPU_ADDR(gpuvm));

	if (copy_to_user((void __user *)arg, &import_args, sizeof(import_args))) {
		ret = -EFAULT;
		goto out_cleanup;
	}

out_cleanup:
	if (ret) {
		iegd_destroy_handle(iegd_priv, import_args.handle);
	}
	iegd_gpuvm_put(gpuvm);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_CLOSE_GPUVM to close a GPUVM handle
 * @param dev Pointer to the IEGD device (unused)
 * @param iegd_priv Per-file private data providing handle state
 * @param arg User-space pointer to struct iegd_close_gpuvm specifying handle
 * @return 0 on success, negative errno on copy or destroy failure
 */
static long iegd_ioctl_close_gpuvm(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_close_gpuvm close_gpuvm;

	DBG("iegd: IOCTL_CLOSE_GPUVM called\n");
	if (copy_from_user(&close_gpuvm, (void __user *)arg, sizeof(close_gpuvm))) {
		ERR("iegd: Failed to copy GPUVM close request from user space\n");
		return -EFAULT;
	}

	/* Reject reserved fields that must be zero (forward-compat) */
	if (close_gpuvm.reserved) {
		ERR("iegd: close_gpuvm reserved must be zero\n");
		return -EINVAL;
	}

	return iegd_destroy_handle(iegd_priv, close_gpuvm.handle);
}

/**
 * @brief Handle IEGD_IOCTL_BIND_GPUVM to (re)bind or unbind a GPUVM's PPGTT VA
 * @param dev Pointer to the IEGD device (checked for render support)
 * @param iegd_priv Per-file private data owning the PPGTT/IDR
 * @param arg User-space pointer to struct iegd_bind_gpuvm (in/out)
 * @return 0 on success, negative errno on failure
 */
static long iegd_ioctl_bind_gpuvm(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_bind_gpuvm bind_args;
	bool unbind = false;
	int ret = 0;

	if (copy_from_user(&bind_args, (void __user *)arg, sizeof(bind_args))) {
		ERR("iegd: Failed to copy bind_gpuvm from user space\n");
		return -EFAULT;
	}

	/* Reject reserved fields that must be zero (forward-compat) */
	if (bind_args.reserved) {
		ERR("iegd: bind_gpuvm reserved must be zero\n");
		return -EINVAL;
	}

	if (bind_args.flags & ~IEGD_BIND_UNBIND) {
		ERR("iegd: bind_gpuvm invalid flags 0x%x\n", bind_args.flags);
		return -EINVAL;
	}

	unbind = (bind_args.flags & IEGD_BIND_UNBIND) != 0;
	if (!dev->render_enabled) {
		return -EOPNOTSUPP;
	}

	if (!unbind && bind_args.pat_index > IEGD_PAT_INDEX_MAX) {
		ERR("iegd: bind_gpuvm pat_index %u out of range (max %u)\n", bind_args.pat_index, IEGD_PAT_INDEX_MAX);
		return -EINVAL;
	}

	/* vam_alloc_at() BUG_ON()s on a misaligned addr; reject it here instead of crashing */
	if (!unbind && (bind_args.gpu_addr & (PAGE_SIZE - 1))) {
		ERR("iegd: bind_gpuvm gpu_addr 0x%llx not page-aligned\n", (unsigned long long)bind_args.gpu_addr);
		return -EINVAL;
	}

	ret = iegd_gpuvm_rebind(iegd_priv, bind_args.handle, bind_args.gpu_addr, bind_args.pat_index, unbind);
	if (ret) {
		return ret;
	}

	if (copy_to_user((void __user *)arg, &bind_args, sizeof(bind_args))) {
		ERR("iegd: Failed to copy bind_gpuvm to user space\n");
		return -EFAULT;
	}

	return 0;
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
	struct iegd_display_config *cfg = NULL;
	int ret = 0;

	DBG("iegd: IOCTL_WAIT_PAGE_FLIP called\n");
	if (copy_from_user(&wait_page_flip, (void __user *)arg, sizeof(wait_page_flip))) {
		ERR("iegd: Failed to copy wait_page_flip from user space\n");
		return -EFAULT;
	}
	wait_page_flip.display_name[IEGD_DISPLAY_NAME_LEN - 1] = '\0';
	if (wait_page_flip.flags & ~IEGD_PAGE_FLIP_QUERY) {
		ERR("iegd: Invalid flags 0x%x for WAIT_PAGE_FLIP\n", wait_page_flip.flags);
		return -EINVAL;
	}
	if (wait_page_flip.display_name[0] != '\0') {
		oal_mutex_lock(&dev->display_lock);
		ret = iegd_resolve_display_target(dev, wait_page_flip.display_name, &cfg, NULL);
		if (ret || !cfg) {
			ERR("iegd: Invalid display selector for WAIT_PAGE_FLIP: name='%s'\n", wait_page_flip.display_name);
			oal_mutex_unlock(&dev->display_lock);
			return -EINVAL;
		}
		wait_page_flip.pipe = cfg->pipe;
		oal_mutex_unlock(&dev->display_lock);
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
 * struct iegd_ioctl_entry - One IOCTL dispatch table entry
 * @cmd: IOCTL command number
 * @handler: Handler for the command
 */
struct iegd_ioctl_entry
{
	u32 cmd;
	long (*handler)(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg);
	bool render_only;
};

static const struct iegd_ioctl_entry iegd_ioctl_table[] = {
	{IEGD_IOCTL_GET_INFO, iegd_ioctl_get_info, false},
	{IEGD_IOCTL_GET_DISPLAY_LIST, iegd_ioctl_get_display_list, false},
	{IEGD_IOCTL_PAGE_FLIP, iegd_ioctl_page_flip, false},
	{IEGD_IOCTL_ALLOC_GPUVM, iegd_ioctl_alloc_gpuvm_dispatch, false},
	{IEGD_IOCTL_CLOSE_GPUVM, iegd_ioctl_close_gpuvm, false},
	{IEGD_IOCTL_BIND_GPUVM, iegd_ioctl_bind_gpuvm, false},
	IEGD_RENDER_IOCTL_ENTRIES{IEGD_IOCTL_WAIT_PAGE_FLIP, iegd_ioctl_wait_page_flip, false},
	{IEGD_IOCTL_IMPORT_GPUVM, iegd_ioctl_import_gpuvm, false},
};

/**
 * @brief Dispatch IOCTL commands for the IEGD device
 * @param file Pointer to the file structure (private_data holds the iegd_file_private)
 * @param cmd IOCTL command code (IEGD_IOCTL_*)
 * @param arg User-space pointer to the command-specific argument structure
 * @return 0 on success, negative errno on failure (-ENOTTY for unknown commands,
 *         -EOPNOTSUPP for render-only commands on a device without render)
 *
 * Supported commands:
 * - IEGD_IOCTL_GET_INFO: Query device vendor/device ID and driver version
 * - IEGD_IOCTL_GET_DISPLAY_LIST: Query initialized display geometry/layout
 * - IEGD_IOCTL_PAGE_FLIP: Flip to a userspace scanout GPUVM (IEGD_ALLOC_SCANOUT)
 * - IEGD_IOCTL_ALLOC_GPUVM: Allocate a GPUVM (WC default, WB with flag)
 * - IEGD_IOCTL_CLOSE_GPUVM: Release a GPUVM handle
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

	dev = iegd_priv->dev;
	if (!dev) {
		ERR("iegd: Invalid device in file private data\n");
		return -ENODEV;
	}

	for (i = 0; i < ARRAY_SIZE(iegd_ioctl_table); i++) {
		if (iegd_ioctl_table[i].cmd == cmd) {
			if (iegd_ioctl_table[i].render_only && !dev->render_enabled) {
				DBG("iegd: render IOCTL 0x%x is unavailable on %s\n", cmd, dev->platform_desc->name);
				return -EOPNOTSUPP;
			}
			return iegd_ioctl_table[i].handler(dev, iegd_priv, arg);
		}
	}

	ERR("iegd: Unknown IOCTL command: 0x%x\n", cmd);
	return -ENOTTY;
}
