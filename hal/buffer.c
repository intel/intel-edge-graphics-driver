/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "idr.h"
#include "vam.h"
#include "ggtt.h"
#include "file_priv.h"
#include "buffer.h"

#ifndef MAX_ORDER
#define MAX_ORDER MAX_PAGE_ORDER
#endif

static int prepare_buffer_for_bind(oal_device_t *dev, struct iegd_buffer_object *bo);

static int validate_buffer_size(size_t size)
{
	size_t npages = 0;

	if (size == 0) {
		return -EINVAL;
	}

	if (size > SIZE_MAX - (PAGE_SIZE - 1)) {
		return -E2BIG;
	}

	npages = (size + PAGE_SIZE - 1) >> PAGE_SHIFT;
	if (npages > INT_MAX) {
		return -E2BIG;
	}

	return 0;
}

static int buffer_get_npages(const struct iegd_buffer_object *bo, unsigned int *npages_out)
{
	int ret = validate_buffer_size(bo->size);

	if (ret) {
		ERR("iegd: buffer size %zu is invalid or exceeds supported page-count range (%d)\n", bo->size, ret);
		return ret;
	}

	*npages_out = (unsigned int)((bo->size + PAGE_SIZE - 1) >> PAGE_SHIFT);
	return 0;
}

/**
 * @brief Allocate a new GPUVM
 * @param dev Owning device (stored on the buffer; used at release time for GGTT/pdev access)
 * @param size Size of the buffer in bytes (must be > 0)
 * @param alignment Alignment requirement in bytes (0 defaults to 1)
 * @param is_wc true for write-combined CPU caching, false for write-back
 * @return Pointer to allocated buffer on success, ERR_PTR on failure
 *
 * Allocates and initializes a new iegd_buffer_object structure. The buffer is initially
 * unbound from any address space (GGTT/PPGTT) and has no backing pages allocated.
 * Page allocation occurs lazily during vmap_buffer or bind operations.
 *
 * The buffer is initialized with:
 * - Size and alignment fields set
 * - Owning device stored so release can unbind GGTT / drop sg_ref without external context
 * - All pointers (pages, virt_addr, vam_nodes) set to NULL (via oal_zalloc)
 *
 * Error codes:
 * - -EINVAL: size is 0
 * - -E2BIG: size exceeds the supported page-count range
 * - -ENOMEM: allocation failed
 */
struct iegd_buffer_object *alloc_buffer(struct iegd_device *dev, size_t size, size_t alignment, bool is_wc)
{
	int ret = 0;

	if (size == 0) {
		DBG("iegd: allocating buffer with size 0\n");
		return oal_err_ptr(-EINVAL);
	}

	ret = validate_buffer_size(size);
	if (ret) {
		ERR("iegd: buffer size %zu exceeds supported page-count range\n", size);
		return oal_err_ptr(ret);
	}

	struct iegd_buffer_object *bo = oal_zalloc(sizeof(struct iegd_buffer_object));
	if (!bo) {
		return oal_err_ptr(-ENOMEM);
	}

	bo->dev = dev;
	bo->size = size;
	bo->alignment = alignment ? alignment : 1;
	bo->is_wc = is_wc;
	oal_mutex_init(&bo->lock);
	oal_kref_init(&bo->refcount);

	return bo;
}

/**
 * @brief Free all physical pages allocated for a buffer
 * @param bo Pointer to the buffer whose pages should be freed
 *
 * For WC buffers, restores page cache attributes from WC back to WB
 * before freeing. Frees all physical pages in the bo->pages array
 * and deallocates the array itself. Sets bo->pages to NULL after
 * freeing. Safe to call on buffers with no allocated pages (no-op).
 */
static void buffer_free_pages(struct iegd_buffer_object *bo)
{
	unsigned int npages = 0;
	int i = 0;

	if (!bo->pages) {
		return;
	}

	if (OAL_WARN_ON(buffer_get_npages(bo, &npages))) {
		oal_kvfree((void *)bo->pages);
		bo->pages = NULL;
		return;
	}

	if (bo->is_wc) {
		if (oal_set_pages_array_wb(bo->pages, (int)npages)) {
			ERR("iegd: Failed to set pages back to write-back before freeing\n");
		}
	}

	for (i = 0; i < npages; i++) {
		oal_free_page(bo->pages[i]);
	}

	oal_kvfree((void *)bo->pages);
	bo->pages = NULL;
}

/**
 * @brief Allocate physical pages for a buffer
 * @param bo Pointer to the buffer to allocate pages for
 * @return 0 on success, -ENOMEM on allocation failure
 *
 * Allocates physical pages to back the buffer using a buddy allocator strategy.
 * Attempts to allocate the largest possible contiguous chunks (up to MAX_ORDER)
 * and falls back to smaller orders if large allocations fail. Pages are split
 * and stored in the bo->pages array. For WC buffers, sets page cache attributes
 * to write-combining via set_pages_array_wc().
 *
 * Idempotent - returns 0 if pages are already allocated.
 */
static int buffer_alloc_pages(struct iegd_buffer_object *bo)
{
	unsigned long max_order = oal_get_order(bo->size);
	unsigned int pg = 0;
	unsigned int npages = 0;
	unsigned int total_npages = 0;
	oal_page_t **page_array = NULL;
	int ret = 0;

	if (max_order > MAX_ORDER) {
		max_order = MAX_ORDER;
	}

	if (bo->pages) {
		return 0;
	}

	ret = buffer_get_npages(bo, &npages);
	if (ret) {
		return ret;
	}
	total_npages = npages;
	page_array = (oal_page_t **)oal_kvmalloc_array(npages, sizeof(oal_page_t *));
	if (!page_array) {
		return -ENOMEM;
	}

	while (npages > 0) {
		unsigned int order = min(oal_fls(npages), max_order);
		oal_page_t *pages = NULL;
		int i = 0;

		while (1) {
			pages = oal_alloc_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN, order);
			if (pages) {
				break;
			}

			if (!order--) {
				goto err_alloc;
			}
			max_order = order;
		}

		oal_split_page(pages, order);
		for (i = 0; i < (1U << order); i++) {
			page_array[pg++] = pages + i;
		}

		npages -= 1U << order;
	}

	if (bo->is_wc) {
		if (oal_set_pages_array_wc(page_array, (int)total_npages)) {
			oal_set_pages_array_wb(page_array, (int)total_npages);
			pg = total_npages;
			goto err_alloc;
		}
	}

	bo->pages = page_array;
	return 0;

err_alloc:
	while (pg-- > 0) {
		oal_free_page(page_array[pg]);
	}
	oal_kvfree((void *)page_array);
	return -ENOMEM;
}

/**
 * @brief Unmap and free the buffer's DMA segment table
 * @param bo Pointer to the buffer to unmap
 *
 * Frees the DMA scatter-gather table; OAL unmaps it first when necessary.
 */
static void buffer_unmap_sg(struct iegd_buffer_object *bo) { oal_sg_table_free(&bo->sg_table); }

/**
 * buffer_get_sg_ref - Increment DMA scatter-gather reference count
 * @dev: Device used for DMA mapping
 * @bo: Buffer whose sg_refcount to increment
 *
 * Prepares the buffer's DMA scatter-gather mapping (if not already mapped)
 * and increments sg_refcount. Must be paired with buffer_put_sg_ref().
 * Caller must hold bo->lock.
 *
 * Returns: 0 on success, negative errno on failure.
 */
int buffer_get_sg_ref(oal_device_t *dev, struct iegd_buffer_object *bo)
{
	int ret = prepare_buffer_for_bind(dev, bo);
	if (ret)
		return ret;
	bo->sg_refcount++;
	return 0;
}

/**
 * buffer_put_sg_ref - Decrement DMA scatter-gather reference count
 * @bo: Buffer whose sg_refcount to decrement
 *
 * Decrements sg_refcount and frees the OAL DMA segment table when it reaches
 * zero. Must be paired with a prior buffer_get_sg_ref().
 * Caller must hold bo->lock.
 */
void buffer_put_sg_ref(struct iegd_buffer_object *bo)
{
	if (OAL_WARN_ON(!bo->sg_table || bo->sg_refcount == 0)) {
		return;
	}

	if (--bo->sg_refcount == 0) {
		buffer_unmap_sg(bo);
	}
}

/**
 * @brief Create and map a DMA segment table for a buffer
 * @param dev Pointer to the device for DMA mapping
 * @param bo Pointer to the buffer to map
 * @return 0 on success, negative errno on allocation or mapping failure
 *
 * Creates an OAL DMA segment table from the buffer's pages and maps it for DMA.
 * The buffer must have pages already allocated.
 *
 * Idempotent - returns 0 if the existing table is mapped for this device and
 * direction.
 */
static int buffer_map_sg(oal_device_t *dev, struct iegd_buffer_object *bo)
{
	int ret = 0;
	unsigned int npages = 0;

	if (bo->sg_table) {
		return oal_sg_table_map(dev, bo->sg_table, OAL_DMA_BIDIRECTIONAL);
	}

	ret = buffer_get_npages(bo, &npages);
	if (ret) {
		return ret;
	}

	ret = oal_sg_table_alloc_from_pages(&bo->sg_table, bo->pages, npages, (unsigned long)npages << PAGE_SHIFT);
	if (ret) {
		return ret;
	}

	ret = oal_sg_table_map(dev, bo->sg_table, OAL_DMA_BIDIRECTIONAL);
	if (ret) {
		oal_sg_table_free(&bo->sg_table);
		return ret;
	}
	bo->sg_refcount = 0;
	return 0;
}

/**
 * @brief Prepare buffer pages for GPU binding by allocating and DMA mapping
 * @param dev Pointer to the device for DMA mapping
 * @param bo Pointer to the buffer to prepare
 * @return 0 on success, -ENOMEM on allocation or mapping failure
 *
 * Ensures the buffer has physical pages allocated and creates a DMA-mapped
 * scatter-gather list for GPU access. This is required before binding a
 * buffer to GGTT or PPGTT.
 *
 * Steps:
 * - Allocates physical pages if not already allocated
 * - Creates scatter-gather list
 * - Maps scatter-gather list for DMA
 *
 * Idempotent - returns 0 if buffer is already prepared.
 */
static int prepare_buffer_for_bind(oal_device_t *dev, struct iegd_buffer_object *bo)
{
	int ret = 0;

	ret = buffer_alloc_pages(bo);
	if (ret) {
		return ret;
	}

	return buffer_map_sg(dev, bo);
}

/**
 * @brief Internal callback for final buffer cleanup when refcount reaches zero
 * @param ref Pointer to the kref structure within the buffer
 *
 * Called automatically by kref_put() when the buffer's reference count drops to zero.
 * Performs final cleanup:
 * - Unbinds from GGTT if still bound (linear or DPT-parent scanout FB)
 * - Drops the scanout DPT (recurses into DPT's own release for its GGTT unbind)
 * - Unmaps kernel virtual address if mapped (via oal_vunmap)
 * - Frees physical pages via buffer_free_pages()
 * - Frees buffer structure
 *
 * The GGTT/DPT teardown here (rather than at GPUVM handle release) means the
 * mapping stays valid as long as any owner - including in-flight scanout via
 * flip[].scanout_fb / prev_fb - still holds a buffer reference, even after
 * the userspace fd that allocated the GPUVM has closed.
 *
 * This function should never be called directly - always use free_buffer() or
 * let kref_put() invoke it automatically.
 */
static void buffer_release(oal_kref_t *ref)
{
	struct iegd_buffer_object *bo = oal_container_of(ref, struct iegd_buffer_object, refcount);

	if (bo->is_tiled && bo->dpt) {
		struct iegd_buffer_object *dpt = bo->dpt;

		bo->dpt = NULL;
		/* DPT setup takes a persistent sg_ref on the scanout FB; drop it now that
		 * the FB is being released. */
		oal_mutex_lock(&bo->lock);
		if (bo->sg_table && bo->sg_refcount > 0) {
			buffer_put_sg_ref(bo);
		}
		oal_mutex_unlock(&bo->lock);
		/* Recurses into dpt's buffer_release() which does the DPT's own GGTT unbind. */
		free_buffer(dpt);
	} else if (bo->ggtt_vam_node) {
		unbind_buffer_from_ggtt(&bo->dev->ggtt, bo);
	}

	if (bo->global_buf) {
		iegd_idr_free(bo->global_buf->global_idr, bo->global_buf->global_handle);
		oal_free(bo->global_buf);
		bo->global_buf = NULL;
	}

	if (bo->virt_addr) {
		oal_vunmap(bo->virt_addr);
		bo->virt_addr = NULL;
	}

	if (bo->pages) {
		buffer_free_pages(bo);
	}

	oal_free(bo);
}

/**
 * @brief Release a reference to a GPUVM
 * @param bo Pointer to the buffer to release (NULL-safe)
 *
 * Decrements the buffer's reference count. When the count reaches zero,
 * buffer_release() runs and performs the full teardown, including any
 * remaining GGTT/DPT unbind (bind_buffer_to_ggtt() and
 * unbind_buffer_from_ggtt() are refcount-neutral, so callers do not have
 * to unbind before dropping the last reference - buffer_release() handles it).
 *
 * Reference counting:
 * - alloc_buffer() creates buffer with refcount = 1
 * - Callers that need to keep the buffer alive (GPUVM handle, importers,
 *   flip[].scanout_fb / prev_fb slots) take additional references
 * - This function releases one reference
 * - Buffer is freed when refcount reaches 0
 *
 * NULL-safe: Does nothing if buffer is NULL.
 */
void free_buffer(struct iegd_buffer_object *bo)
{
	if (!bo) {
		return;
	}
	oal_kref_put(&bo->refcount, buffer_release);
}

/**
 * @brief Bind a buffer to the Global Graphics Translation Table (GGTT)
 * @param ggtt Pointer to the GGTT instance
 * @param bo Pointer to the buffer to bind
 * @return true on success, false on failure
 *
 * Binds the buffer into the kernel's global address space (GGTT). Allocates
 * a virtual address range from the GGTT's VAM and maps the buffer's pages
 * into the GPU's page tables. Idempotent - safe to call multiple times.
 *
 * On successful binding:
 * - Allocates VAM node from GGTT's address space
 * - Programs GPU page table entries via ggtt_bind()
 * - Stores VAM node in buffer->ggtt_vam_node
 *
 * Refcount-neutral: the caller must keep a reference on the buffer for as
 * long as it needs the binding.  buffer_release() will do the final unbind
 * automatically when the last reference is dropped.
 *
 * Failure cases:
 * - buffer_get_sg_ref() failure
 * - VAM allocation failure (address space exhausted)
 */
bool bind_buffer_to_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo)
{
	oal_mutex_lock(&bo->lock);
	if (!bo->ggtt_vam_node) {
		if (buffer_get_sg_ref(&GGTT_TO_DEV(ggtt), bo)) {
			ERR("iegd bind_buffer_to_ggtt: Failed to prepare pages for bind\n");
			goto error_exit;
		}

		bo->ggtt_vam_node = vam_alloc(&ggtt->vam, bo->size, bo->alignment);
		if (!bo->ggtt_vam_node) {
			ERR("iegd bind_buffer_to_ggtt: Failed to allocate VAM node\n");
			goto error_exit_put_sg;
		}
		if (!ggtt_bind(ggtt, bo)) {
			ERR("iegd bind_buffer_to_ggtt: Failed to program GGTT entries\n");
			vam_free(&ggtt->vam, bo->ggtt_vam_node);
			bo->ggtt_vam_node = NULL;
			goto error_exit_put_sg;
		}
	}
	oal_mutex_unlock(&bo->lock);
	return true;

error_exit_put_sg:
	buffer_put_sg_ref(bo);
error_exit:
	oal_mutex_unlock(&bo->lock);
	return false;
}

/**
 * @brief Unbind a buffer from the Global Graphics Translation Table (GGTT)
 * @param ggtt Pointer to the GGTT instance
 * @param bo Pointer to the buffer to unbind
 *
 * Removes the buffer from the GGTT address space. Clears GPU page table entries,
 * frees the VAM node, and sets ggtt_vam_node to NULL.
 * Idempotent - safe to call on unbound buffers (no-op).
 *
 * On successful unbinding:
 * - Clears GPU page table entries via ggtt_unbind()
 * - Frees VAM node back to GGTT
 * - Sets buffer->ggtt_vam_node to NULL
 *
 * Refcount-neutral: does not drop a buffer reference.  Callers that want
 * the buffer freed must still call free_buffer() afterward.
 *
 * @warning The caller must ensure no GPU operations are in-flight that
 *          reference this buffer's GGTT address before unbinding.
 */
void unbind_buffer_from_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo)
{
	oal_mutex_lock(&bo->lock);
	if (bo->ggtt_vam_node) {
		ggtt_unbind(ggtt, bo);

		vam_free(&ggtt->vam, bo->ggtt_vam_node);
		bo->ggtt_vam_node = NULL;

		buffer_put_sg_ref(bo);
	}
	oal_mutex_unlock(&bo->lock);
}

/**
 * @brief Map buffer pages into kernel virtual address space
 * @param bo Pointer to the buffer to map
 * @return true on success, false on failure
 *
 * Creates a kernel virtual mapping of the buffer's physical pages, allowing
 * CPU access to buffer contents. The mapping persists until the buffer is freed.
 *
 * This function is idempotent: if the buffer is already mapped, it returns
 * true immediately without re-mapping.
 *
 * Operation:
 * - Returns true immediately if bo->virt_addr is already set
 * - Allocates physical pages if not already allocated
 * - Creates kernel virtual mapping via oal_vmap
 * - Stores virtual address in bo->virt_addr
 */
bool vmap_buffer(struct iegd_buffer_object *bo)
{
	pgprot_t pgprot = bo->is_wc ? pgprot_writecombine(PAGE_KERNEL) : PAGE_KERNEL;
	unsigned int npages = 0;

	oal_mutex_lock(&bo->lock);
	if (bo->virt_addr) {
		oal_mutex_unlock(&bo->lock);
		return true;
	}

	if (buffer_alloc_pages(bo)) {
		oal_mutex_unlock(&bo->lock);
		return false;
	}

	if (OAL_WARN_ON(buffer_get_npages(bo, &npages))) {
		oal_mutex_unlock(&bo->lock);
		return false;
	}

	bo->virt_addr = oal_vmap(bo->pages, npages, VM_MAP, pgprot);
	oal_mutex_unlock(&bo->lock);

	return bo->virt_addr != NULL;
}

/**
 * @brief VMA open callback for buffer user mappings
 * @param vma Pointer to the VMA being opened or duplicated
 *
 * Called when a VMA referencing an IEGD buffer is opened (for example,
 * during VMA duplication). Takes an additional buffer reference to ensure
 * the backing buffer remains valid for the lifetime of the VMA.
 */
static void iegd_vm_open(oal_vm_area_t *vma)
{
	struct iegd_buffer_object *bo = vma->vm_private_data;
	oal_kref_get(&bo->refcount); // Increment refcount for new VMA
}

/**
 * @brief VMA close callback for buffer user mappings
 * @param vma Pointer to the VMA being closed
 *
 * Called when a user mapping VMA is destroyed. Releases the buffer reference
 * held by the VMA and clears vm_private_data.
 */
static void iegd_vm_close(oal_vm_area_t *vma)
{
	struct iegd_buffer_object *bo = vma->vm_private_data;
	oal_kref_put(&bo->refcount, buffer_release); // Decrement refcount
	vma->vm_private_data = NULL;
}

static const struct vm_operations_struct iegd_vm_ops = {
	.open = iegd_vm_open,
	.close = iegd_vm_close,
};

/**
 * @brief Map buffer pages to user space virtual address
 * @param vma Pointer to the VMA structure from mmap
 * @param bo Pointer to the buffer to map
 * @return 0 on success, negative error code on failure
 *
 * Maps all buffer pages into the user VMA starting at vma->vm_start.
 * The mapping requires an exact page-count match between the buffer and VMA.
 *
 * On success, this function:
 * - Takes a buffer reference via oal_kref_get_unless_zero()
 * - Ensures backing pages are allocated
 * - Sets VM flags and page protection (write-combine if is_wc, default WB otherwise)
 * - Installs VMA callbacks (open/close) via iegd_vm_ops
 * - Inserts pages into user space with vm_insert_pages()
 *
 * Error codes:
 * - -EINVAL: VMA page count does not match buffer size, or buffer is being released
 * - -EACCES: A write mapping was requested for an mmap-read-only buffer
 * - -ENOMEM: Page allocation failed
 * - Other negative values from vm_insert_pages(): Mapping failed
 */
int mmap_buffer(oal_vm_area_t *vma, struct iegd_buffer_object *bo)
{
	unsigned int buffer_npages = 0;
	unsigned long npages = 0;
	int ret = 0;

	if (bo->mmap_read_only) {
		if (vma->vm_flags & VM_WRITE) {
			return -EACCES;
		}
		vm_flags_clear(vma, VM_MAYWRITE);
	}

	ret = buffer_get_npages(bo, &buffer_npages);
	if (ret) {
		return ret;
	}
	npages = buffer_npages;

	/* Validate size mismatch BEFORE locking */
	if (npages != vma_pages(vma)) {
		ERR("iegd: Buffer size (0x%lx pages) does not match VMA size (0x%lx pages)\n", npages, vma_pages(vma));
		return -EINVAL;
	}

	if (oal_kref_get_unless_zero(&bo->refcount) == 0) {
		return -EINVAL;
	}

	oal_mutex_lock(&bo->lock);

	/* Ensure pages are allocated */
	ret = buffer_alloc_pages(bo);
	if (ret) {
		ERR("iegd: Failed to allocate pages for buffer mapping\n");
		goto exit_with_ret;
	}

	/* Set VM flags for proper caching and access */
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

	if (bo->is_wc) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	}

	/* Map all pages to user space at once */
	ret = vm_insert_pages(vma, vma->vm_start, bo->pages, &npages);
	if (ret) {
		ERR("iegd: vm_insert_pages failed: %d\n", ret);
		goto exit_with_ret;
	}
	vma->vm_private_data = bo; // Store buffer pointer for VMA callbacks
	vma->vm_ops = &iegd_vm_ops;
	oal_mutex_unlock(&bo->lock);
	return 0;
exit_with_ret:
	oal_mutex_unlock(&bo->lock);
	oal_kref_put(&bo->refcount, buffer_release);
	return ret;
}

/**
 * @brief Release a GPUVM when its reference count reaches zero
 * @param ref Pointer to the kref embedded in iegd_gpuvm
 *
 * If the GPUVM still has an outstanding PPGTT bind (bind_refcount > 0),
 * unbinds from the PPGTT first to prevent leaking GPU page table entries and
 * DMA mappings. Then destroys the per-handle VAM node, releases the underlying
 * shared buffer allocation, and frees the GPUVM container.
 *
 * Note: any GGTT/DPT scanout binding on the underlying buffer is intentionally
 * NOT torn down here - it may still be in use by the display via
 * flip[].scanout_fb / prev_fb after this handle is dropped.  buffer_release()
 * does that teardown when the last buffer reference is finally released.
 */
static void gpuvm_release(oal_kref_t *ref)
{
	struct iegd_gpuvm *gpuvm = oal_container_of(ref, struct iegd_gpuvm, refcount);
	struct iegd_buffer_object *bo = gpuvm->bo;

	/*
	 * Release the committed-bytes accounting here, at the single point where
	 * the GPUVM is destroyed, so both the explicit CLOSE_GPUVM path
	 * (iegd_destroy_handle) and the fd-close reap path (iegd_file_priv_fini) balance
	 * the reservation taken in iegd_create_handle().  gpuvm->committed records
	 * whether the size was counted; the per-context and device-wide totals
	 * are reached through the owning PPGTT.
	 */
	if (gpuvm->committed) {
		s64 sz = (s64)ALIGN(bo->size, PAGE_SIZE);

		atomic64_sub(sz, &gpuvm->owner->gpuvm_committed_bytes);
		atomic64_sub(sz, &gpuvm->owner->dev->mem_committed_bytes);
	}

	IEGD_RENDER_GPUVM_FINI(gpuvm);
	free_buffer(bo);
	oal_free(gpuvm);
}

/**
 * @brief Drop a reference to a GPUVM
 * @param gpuvm Pointer to the GPUVM
 *
 * Decrements the GPUVM reference count and, when it reaches zero,
 * releases the PPGTT VAM mapping, the underlying buffer, and the container.
 */
void iegd_gpuvm_put(struct iegd_gpuvm *gpuvm) { oal_kref_put(&gpuvm->refcount, gpuvm_release); }

/**
 * @brief Create a GPUVM handle for a per-file buffer binding
 * @param iegd_priv Per-file private data containing the GPUVM IDR and, when
 *                  render is enabled, the PPGTT
 * @param bo Pointer to the shared buffer to create a handle for
 * @param handle Pointer to output handle value (set to INVALID_HANDLE on error)
 * @param bind   If true, request an immediate PPGTT binding. On render-enabled
 *               devices, callers must also request @alloc_va for the binding
 *               to be created; without render (display-only builds, or Tiger
 *               Lake), this request fails with -EOPNOTSUPP.
 * @param alloc_va If true, allocate a PPGTT VAM node on render-enabled devices.
 *               Ignored without render, which creates no PPGTT state.
 * @param count_committed If true, account the backing buffer size against the
 *               per-context committed-bytes budget. This charge applies to
 *               allocations and imports whether or not render is enabled; it
 *               is independent of PPGTT mappings.
 * @return Pointer to allocated GPUVM on success, ERR_PTR on failure
 *
 * Creates a per-file handle for a buffer and registers it in the file's IDR.
 * On render-enabled devices, the handle may also own a PPGTT VAM node and
 * mapping, as requested by @alloc_va and @bind. Without render, the handle
 * retains the buffer without allocating PPGTT state. Multiple open
 * files can reference the same buffer with separate handles.
 *
 * On successful creation:
 * - Creates the GPUVM container
 * - On render-enabled devices, optionally allocates a PPGTT VAM node and binds
 *   it when requested
 * - Without render, creates no PPGTT VAM node or mapping; @bind must be false
 * - Allocates unique handle via IDR as the last step, once gpuvm is fully
 *   initialized, so a concurrent CLOSE_GPUVM can never see a partially-built gpuvm
 * - Stores handle in *handle parameter
 *
 * The returned gpuvm holds two references: one owned by the handle (dropped by
 * iegd_destroy_handle()) and one extra "setup" reference for the caller,
 * covering any post-creation work the caller still needs to do with gpuvm/buffer
 * (e.g. scanout binding, global registration) after the handle is already
 * visible to other threads sharing this fd. The caller must drop the setup
 * reference with iegd_gpuvm_put() once that work is done.
 *
 * Failure cases:
 * - Memory, IDR, PPGTT VAM, or PPGTT bind allocation failure (-ENOMEM)
 * - Committed-byte budget exceeded (-EMFILE)
 * - @bind requested without render (-EOPNOTSUPP)
 *
 * Caller must call iegd_destroy_handle() to release the handle and associated
 * resources when done with the GPUVM.
 *
 * Error codes:
 * - -ENOMEM: Memory, IDR, VAM, or PPGTT bind allocation failed
 * - -EMFILE: Per-context committed-byte budget exceeded
 * - -EOPNOTSUPP: Binding requested without render
 */
struct iegd_gpuvm *iegd_create_handle(struct iegd_file_private *iegd_priv, struct iegd_buffer_object *bo, u32 *handle,
									  bool bind, bool alloc_va, bool count_committed)
{
	struct iegd_gpuvm *gpuvm = NULL;
	int ret = 0;
	u64 aligned_size = ALIGN(bo->size, PAGE_SIZE);

	*handle = INVALID_HANDLE;

	if (count_committed) {
		/*
		 * Atomically reserve space in the per-context committed-bytes
		 * budget before any allocation.  oal_atomic64_try_cmpxchg retries
		 * on contention without overshooting the cap.
		 */
		s64 old_bytes = oal_atomic64_read(&iegd_priv->gpuvm_committed_bytes);
		s64 new_bytes = 0;

		do {
			new_bytes = old_bytes + (s64)aligned_size;
			if ((u64)new_bytes > IEGD_MAX_GPUVM_BYTES_PER_CONTEXT) {
				ERR("iegd: per-context GPUVM memory limit (%llu bytes) reached\n",
					(unsigned long long)IEGD_MAX_GPUVM_BYTES_PER_CONTEXT);
				return oal_err_ptr(-EMFILE);
			}
		} while (!oal_atomic64_try_cmpxchg(&iegd_priv->gpuvm_committed_bytes, &old_bytes, new_bytes));

		/* Mirror into the device-wide total for telemetry. */
		atomic64_add((s64)aligned_size, &iegd_priv->dev->mem_committed_bytes);
	}

	gpuvm = oal_zalloc(sizeof(struct iegd_gpuvm));
	if (!gpuvm) {
		if (count_committed) {
			oal_atomic64_sub((s64)aligned_size, &iegd_priv->gpuvm_committed_bytes);
			atomic64_sub((s64)aligned_size, &iegd_priv->dev->mem_committed_bytes);
		}
		return oal_err_ptr(-ENOMEM);
	}

	/*
	 * Finish initializing gpuvm - including a setup reference on top of the
	 * handle's own - before publishing it via the IDR below, so a
	 * concurrent CLOSE_GPUVM can never observe or free a partially-built gpuvm.
	 * Caller must drop the setup reference with iegd_gpuvm_put()
	 * once done with any post-creation setup (binding, registration, etc).
	 */
	oal_kref_init(&gpuvm->refcount);
	oal_kref_get(&gpuvm->refcount);
	gpuvm->bo = bo;
	gpuvm->owner = iegd_priv;
	gpuvm->committed = count_committed;
	gpuvm->gpu_pat_index = -1;

	ret = IEGD_RENDER_GPUVM_INIT(iegd_priv, gpuvm, bo, bind, alloc_va);
	if (ret) {
		goto err_render_init;
	}

	*handle = iegd_idr_alloc(&iegd_priv->gpuvm_idr, gpuvm);
	if (*handle == INVALID_HANDLE) {
		ret = -ENOMEM;
		goto err_idr_alloc;
	}

	return gpuvm;

err_idr_alloc:
	IEGD_RENDER_GPUVM_FINI(gpuvm);
err_render_init:
	oal_free(gpuvm);
	if (count_committed) {
		oal_atomic64_sub((s64)aligned_size, &iegd_priv->gpuvm_committed_bytes);
		atomic64_sub((s64)aligned_size, &iegd_priv->dev->mem_committed_bytes);
	}
	return oal_err_ptr(ret);
}

/**
 * @brief Free a previously allocated GPUVM handle
 * @param iegd_priv Per-file private data containing the IDR table
 * @param handle Handle value returned by iegd_create_handle
 * @return 0 on success, -EINVAL if the handle is invalid
 *
 * Removes the handle from the file's IDR and drops its reference to the
 * GPUVM.  If the GPUVM was pinned (IEGD_ALLOC_BIND), unbinds it from
 * the PPGTT before releasing.  Final cleanup is performed via kref when
 * the last reference is released.
 */
int iegd_destroy_handle(struct iegd_file_private *iegd_priv, u32 handle)
{
	struct iegd_gpuvm *gpuvm = iegd_idr_free(&iegd_priv->gpuvm_idr, handle);
	if (!gpuvm) {
		return -EINVAL;
	}
	IEGD_RENDER_GPUVM_UNPIN(iegd_priv, gpuvm);
	iegd_gpuvm_put(gpuvm);
	return 0;
}

/**
 * @brief (Re)bind or unbind an already-allocated GPUVM at a new PPGTT GPU VA
 * @param iegd_priv Per-file private data owning the PPGTT and IDR
 * @param handle    GPUVM handle from IEGD_IOCTL_ALLOC_GPUVM
 * @param gpu_addr  Target PPGTT VA to bind at (via vam_alloc_at); ignored when
 *                  @unbind is true
 * @param unbind    When true, unbind and delete the VAM node but keep the GPUVM
 *                  (and its pages) allocated so it can be bound again later
 * @return 0 on success, negative errno on failure; -EBUSY if a GuC job still
 *         holds this GPUVM bound
 *
 * Any existing binding is torn down first (drop the pinned PPGTT mapping and
 * free the old VAM node) without freeing the GPUVM's pages.  When @unbind is
 * false, a fresh VAM node is allocated at @gpu_addr and the GPUVM is bound there.
 * This lets a cached GPUVM be reused at a new GPU virtual address without a
 * CLOSE_GPUVM / ALLOC_GPUVM round-trip.
 *
 * gpuvm->bind_refcount is also bumped by in-flight GuC jobs via
 * bind_gpuvms_to_ppgtt()/cleanup_job(), independently of gpuvm->pinned. The whole
 * check-then-act sequence runs under gpuvm->bind_lock (calling the low-level
 * bind_buffer_to_ppgtt()/unbind_buffer_from_ppgtt() directly rather than the
 * refcounted bind_gpuvm_to_ppgtt()/unbind_gpuvm_from_ppgtt(), which would self-
 * deadlock on this same mutex) so a concurrent job bind can't race with the
 * busy check. If any holder other than our own pin is present, the ioctl is
 * rejected instead of freeing gpuvm->ppgtt_vam_node out from under that job.
 */

/* __weak fallback for iegd_gpuvm_rebind(): used when
 * IEGD_ENABLE_OPENGL_FEATURES=0, mirroring the display_dp_get_ops()/
 * display_hdmi_get_ops() and iegd_sysfs_init()/fini() pattern. The strong
 * definition lives in buffer_bind.c. */
int __weak iegd_gpuvm_rebind(struct iegd_file_private *iegd_priv, u32 handle, u64 gpu_addr, u32 pat_index, bool unbind)
{
	return -EOPNOTSUPP;
}
