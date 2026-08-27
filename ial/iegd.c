/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "idr.h"
#include "vam.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "buffer.h"
#include "file_priv.h"

/**
 * @brief Open the IEGD character device.
 *
 * @param inode Pointer to the inode structure.
 * @param file Pointer to the file structure.
 * @return 0 on success, negative value on failure.
 */
s32 iegd_open(oal_inode_t *inode, oal_file_t *file)
{
	struct iegd_device *dev = oal_container_of(inode->i_cdev, struct iegd_device, cdev);
	struct iegd_file_private *iegd_priv = oal_malloc(sizeof(struct iegd_file_private));
	if (!iegd_priv) {
		ERR("iegd: Failed to allocate file private data\n");
		return -ENOMEM;
	}

	if (!file_priv_init(dev, iegd_priv)) {
		ERR("iegd: Failed to initialize file private data\n");
		oal_free(iegd_priv);
		return -ENOMEM;
	}

	file->private_data = iegd_priv;

	oal_mutex_lock(&dev->scanout_owner_lock);
	if (!dev->scanout_owner) {
		/* The first opener becomes the current scanout/page-flip owner. */
		file_priv_get(iegd_priv);
		dev->scanout_owner = iegd_priv;
		INFO("iegd: scanout/page-flip owner claimed by first opener\n");
	}
	oal_mutex_unlock(&dev->scanout_owner_lock);

	DBG("iegd: Device opened\n");
	return 0;
}

/**
 * @brief Release the IEGD character device.
 *
 * @param inode Pointer to the inode structure.
 * @param file Pointer to the file structure.
 * @return 0 on success, negative value on failure.
 */
s32 iegd_release(UNUSED oal_inode_t *inode, oal_file_t *file)
{
	struct iegd_file_private *iegd_priv = NULL;
	iegd_priv = (struct iegd_file_private *)file->private_data;

	if (iegd_priv) {
		struct iegd_device *dev = iegd_priv->ppgtt.dev;

		if (dev) {
			oal_mutex_lock(&dev->scanout_owner_lock);
			if (dev->scanout_owner == iegd_priv) {
				/* Tear the plane down and release the parked scanout FBs
				 * before clearing ownership.  Doing this inside the
				 * scanout_owner_lock critical section prevents a racing
				 * iegd_open() from claiming ownership and issuing a
				 * PAGE_FLIP whose new scanout_fb we would then tear
				 * down here.  Lock order scanout_owner_lock ->
				 * display_lock is safe: every other site releases
				 * scanout_owner_lock before taking display_lock. */
				oal_mutex_lock(&dev->display_lock);
				display_shutdown_scanout(dev);
				oal_mutex_unlock(&dev->display_lock);

				/* Drop the ownership reference paired with the
				 * file_priv_get() in iegd_open(). */
				dev->scanout_owner = NULL;
				file_priv_put(iegd_priv);
			}
			oal_mutex_unlock(&dev->scanout_owner_lock);
		}

		/* Drop the fd's reference. */
		file_priv_put(iegd_priv);
	}

	return 0;
}

/**
 * @brief Read from the IEGD character device.
 *
 * @param file Pointer to the file structure.
 * @param buf User-space buffer to read data into.
 * @param count Number of bytes to read.
 * @param ppos Current file position.
 * @return Number of bytes read, or negative value on failure.
 */
ssize_t iegd_read(UNUSED oal_file_t *file, UNUSED char __user *buf, UNUSED size_t count, UNUSED oal_loff_t *ppos)
{
	/* Implement read functionality */
	DBG("iegd: Read operation\n");
	return 0;
}

/**
 * @brief Memory-map the IEGD device into user space.
 *
 * @param filp Pointer to the file structure.
 * @param vma Pointer to the virtual memory area structure.
 * @return 0 on success, negative value on failure.
 */
s32 iegd_mmap(oal_file_t *filp, oal_vm_area_t *vma)
{
	struct iegd_file_private *iegd_priv = filp->private_data;
	struct iegd_buffer_object *bo = NULL;
	u32 handle = 0;
	int ret = 0;

	if (!iegd_priv) {
		ERR("iegd: mmap called without file private data\n");
		return -EINVAL;
	}

	/* The mmap offset is the buffer handle (already in UMD format) */
	handle = vma->vm_pgoff << PAGE_SHIFT;

	DBG("iegd: mmap operation - handle=0x%x\n", handle);

	/* Look up the buffer object using the handle */
	bo = iegd_idr_find_and_get(&iegd_priv->ppgtt.idr, handle, offsetof(struct iegd_buffer_object, refcount));
	if (!bo) {
		ERR("iegd: Invalid buffer handle 0x%x for mmap\n", handle);
		return -EINVAL;
	}

	if (!bo->buffer) {
		ERR("iegd: Buffer object has no buffer for handle 0x%x\n", handle);
		iegd_buffer_object_put(bo);
		return -EINVAL;
	}

	/* Map the buffer into user space */
	ret = mmap_buffer(vma, bo->buffer);
	if (!ret) {
		DBG("iegd: Successfully mapped buffer handle 0x%x\n", handle);
	}

	iegd_buffer_object_put(bo);

	return ret;
}
