/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "idr.h"
#include "vam.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "file_priv.h"
#include "buffer.h"

#ifndef MAX_ORDER
#define MAX_ORDER MAX_PAGE_ORDER
#endif

static int prepare_buffer_for_bind(oal_device_t *dev, struct iegd_buffer *buffer);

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

static int buffer_get_npages(const struct iegd_buffer *buffer, unsigned int *npages_out)
{
	int ret = validate_buffer_size(buffer->size);

	if (ret) {
		ERR("iegd: buffer size %zu is invalid or exceeds supported page-count range (%d)\n", buffer->size, ret);
		return ret;
	}

	*npages_out = (unsigned int)((buffer->size + PAGE_SIZE - 1) >> PAGE_SHIFT);
	return 0;
}

/**
 * @brief Allocate a new GPU buffer object
 * @param dev Owning device (stored on the buffer; used at release time for GGTT/pdev access)
 * @param size Size of the buffer in bytes (must be > 0)
 * @param alignment Alignment requirement in bytes (0 defaults to 1)
 * @param is_wc true for write-combined CPU caching, false for write-back
 * @return Pointer to allocated buffer on success, ERR_PTR on failure
 *
 * Allocates and initializes a new iegd_buffer structure. The buffer is initially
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
struct iegd_buffer *alloc_buffer(struct iegd_device *dev, size_t size, size_t alignment, bool is_wc)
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

	struct iegd_buffer *buffer = oal_zalloc(sizeof(struct iegd_buffer));
	if (!buffer) {
		return oal_err_ptr(-ENOMEM);
	}

	buffer->dev = dev;
	buffer->size = size;
	buffer->alignment = alignment ? alignment : 1;
	buffer->is_wc = is_wc;
	oal_mutex_init(&buffer->lock);
	oal_kref_init(&buffer->refcount);

	return buffer;
}

/**
 * @brief Free all physical pages allocated for a buffer
 * @param buffer Pointer to the buffer whose pages should be freed
 *
 * For WC buffers, restores page cache attributes from WC back to WB
 * before freeing. Frees all physical pages in the buffer->pages array
 * and deallocates the array itself. Sets buffer->pages to NULL after
 * freeing. Safe to call on buffers with no allocated pages (no-op).
 */
static void buffer_free_pages(struct iegd_buffer *buffer)
{
	unsigned int npages = 0;
	int i = 0;

	if (!buffer->pages) {
		return;
	}

	if (OAL_WARN_ON(buffer_get_npages(buffer, &npages))) {
		oal_kvfree((void *)buffer->pages);
		buffer->pages = NULL;
		return;
	}

	if (buffer->is_wc) {
		if (oal_set_pages_array_wb(buffer->pages, (int)npages)) {
			ERR("iegd: Failed to set pages back to write-back before freeing\n");
		}
	}

	for (i = 0; i < npages; i++) {
		oal_free_page(buffer->pages[i]);
	}

	oal_kvfree((void *)buffer->pages);
	buffer->pages = NULL;
}

/**
 * @brief Allocate physical pages for a buffer
 * @param buffer Pointer to the buffer to allocate pages for
 * @return 0 on success, -ENOMEM on allocation failure
 *
 * Allocates physical pages to back the buffer using a buddy allocator strategy.
 * Attempts to allocate the largest possible contiguous chunks (up to MAX_ORDER)
 * and falls back to smaller orders if large allocations fail. Pages are split
 * and stored in buffer->pages array. For WC buffers, sets page cache attributes
 * to write-combining via set_pages_array_wc().
 *
 * Idempotent - returns 0 if pages are already allocated.
 */
static int buffer_alloc_pages(struct iegd_buffer *buffer)
{
	unsigned long max_order = min(MAX_ORDER, oal_get_order(buffer->size));
	unsigned int pg = 0;
	unsigned int npages = 0;
	unsigned int total_npages = 0;
	oal_page_t **page_array = NULL;
	int ret = 0;

	if (buffer->pages) {
		return 0;
	}

	ret = buffer_get_npages(buffer, &npages);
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

	if (buffer->is_wc) {
		if (oal_set_pages_array_wc(page_array, (int)total_npages)) {
			oal_set_pages_array_wb(page_array, (int)total_npages);
			pg = total_npages;
			goto err_alloc;
		}
	}

	buffer->pages = page_array;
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
 * @param buffer Pointer to the buffer to unmap
 *
 * Frees the DMA scatter-gather table; OAL unmaps it first when necessary.
 */
static void buffer_unmap_sg(struct iegd_buffer *buffer) { oal_sg_table_free(&buffer->sg_table); }

/**
 * buffer_get_sg_ref - Increment DMA scatter-gather reference count
 * @dev: Device used for DMA mapping
 * @buffer: Buffer whose sg_refcount to increment
 *
 * Prepares the buffer's DMA scatter-gather mapping (if not already mapped)
 * and increments sg_refcount. Must be paired with buffer_put_sg_ref().
 * Caller must hold buffer->lock.
 *
 * Returns: 0 on success, negative errno on failure.
 */
int buffer_get_sg_ref(oal_device_t *dev, struct iegd_buffer *buffer)
{
	int ret = prepare_buffer_for_bind(dev, buffer);
	if (ret)
		return ret;
	buffer->sg_refcount++;
	return 0;
}

/**
 * buffer_put_sg_ref - Decrement DMA scatter-gather reference count
 * @buffer: Buffer whose sg_refcount to decrement
 *
 * Decrements sg_refcount and frees the OAL DMA segment table when it reaches
 * zero. Must be paired with a prior buffer_get_sg_ref().
 * Caller must hold buffer->lock.
 */
void buffer_put_sg_ref(struct iegd_buffer *buffer)
{
	if (OAL_WARN_ON(!buffer->sg_table || buffer->sg_refcount == 0)) {
		return;
	}

	if (--buffer->sg_refcount == 0) {
		buffer_unmap_sg(buffer);
	}
}

/**
 * @brief Create and map a DMA segment table for a buffer
 * @param dev Pointer to the device for DMA mapping
 * @param buffer Pointer to the buffer to map
 * @return 0 on success, negative errno on allocation or mapping failure
 *
 * Creates an OAL DMA segment table from the buffer's pages and maps it for DMA.
 * The buffer must have pages already allocated.
 *
 * Idempotent - returns 0 if the existing table is mapped for this device and
 * direction.
 */
static int buffer_map_sg(oal_device_t *dev, struct iegd_buffer *buffer)
{
	int ret = 0;
	unsigned int npages = 0;

	if (buffer->sg_table) {
		return oal_sg_table_map(dev, buffer->sg_table, OAL_DMA_BIDIRECTIONAL);
	}

	ret = buffer_get_npages(buffer, &npages);
	if (ret) {
		return ret;
	}

	ret = oal_sg_table_alloc_from_pages(&buffer->sg_table, buffer->pages, npages, (unsigned long)npages << PAGE_SHIFT);
	if (ret) {
		return ret;
	}

	ret = oal_sg_table_map(dev, buffer->sg_table, OAL_DMA_BIDIRECTIONAL);
	if (ret) {
		oal_sg_table_free(&buffer->sg_table);
		return ret;
	}
	buffer->sg_refcount = 0;
	return 0;
}

/**
 * @brief Prepare buffer pages for GPU binding by allocating and DMA mapping
 * @param dev Pointer to the device for DMA mapping
 * @param buffer Pointer to the buffer to prepare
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
static int prepare_buffer_for_bind(oal_device_t *dev, struct iegd_buffer *buffer)
{
	int ret = 0;

	ret = buffer_alloc_pages(buffer);
	if (ret) {
		return ret;
	}

	return buffer_map_sg(dev, buffer);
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
 * The GGTT/DPT teardown here (rather than at BO handle release) means the
 * mapping stays valid as long as any owner - including in-flight scanout via
 * flip[].scanout_fb / prev_fb - still holds a buffer reference, even after
 * the userspace fd that allocated the BO has closed.
 *
 * This function should never be called directly - always use free_buffer() or
 * let kref_put() invoke it automatically.
 */
static void buffer_release(oal_kref_t *ref)
{
	struct iegd_buffer *buffer = oal_container_of(ref, struct iegd_buffer, refcount);

	if (buffer->is_tiled && buffer->dpt) {
		struct iegd_buffer *dpt = buffer->dpt;

		buffer->dpt = NULL;
		/* DPT setup takes a persistent sg_ref on the scanout FB; drop it now that
		 * the FB is being released. */
		oal_mutex_lock(&buffer->lock);
		if (buffer->sg_table && buffer->sg_refcount > 0) {
			buffer_put_sg_ref(buffer);
		}
		oal_mutex_unlock(&buffer->lock);
		/* Recurses into dpt's buffer_release() which does the DPT's own GGTT unbind. */
		free_buffer(dpt);
	} else if (buffer->ggtt_vam_node) {
		unbind_buffer_from_ggtt(&buffer->dev->ggtt, buffer);
	}

	if (buffer->global_buf) {
		iegd_idr_free(buffer->global_buf->global_idr, buffer->global_buf->global_handle);
		oal_free(buffer->global_buf);
		buffer->global_buf = NULL;
	}

	if (buffer->virt_addr) {
		oal_vunmap(buffer->virt_addr);
		buffer->virt_addr = NULL;
	}

	if (buffer->pages) {
		buffer_free_pages(buffer);
	}

	oal_free(buffer);
}

/**
 * @brief Release a reference to a buffer object
 * @param buffer Pointer to the buffer to release (NULL-safe)
 *
 * Decrements the buffer's reference count. When the count reaches zero,
 * buffer_release() runs and performs the full teardown, including any
 * remaining GGTT/DPT unbind (bind_buffer_to_ggtt() and
 * unbind_buffer_from_ggtt() are refcount-neutral, so callers do not have
 * to unbind before dropping the last reference - buffer_release() handles it).
 *
 * Reference counting:
 * - alloc_buffer() creates buffer with refcount = 1
 * - Callers that need to keep the buffer alive (BO handle, importers,
 *   flip[].scanout_fb / prev_fb slots) take additional references
 * - This function releases one reference
 * - Buffer is freed when refcount reaches 0
 *
 * NULL-safe: Does nothing if buffer is NULL.
 */
void free_buffer(struct iegd_buffer *buffer)
{
	if (!buffer) {
		return;
	}
	oal_kref_put(&buffer->refcount, buffer_release);
}

/**
 * @brief Bind a buffer to the Global Graphics Translation Table (GGTT)
 * @param ggtt Pointer to the GGTT instance
 * @param buffer Pointer to the buffer to bind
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
bool bind_buffer_to_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer *buffer)
{
	oal_mutex_lock(&buffer->lock);
	if (!buffer->ggtt_vam_node) {
		if (buffer_get_sg_ref(&GGTT_TO_DEV(ggtt), buffer)) {
			ERR("iegd bind_buffer_to_ggtt: Failed to prepare pages for bind\n");
			goto error_exit;
		}

		buffer->ggtt_vam_node = vam_alloc(&ggtt->vam, buffer->size, buffer->alignment);
		if (!buffer->ggtt_vam_node) {
			ERR("iegd bind_buffer_to_ggtt: Failed to allocate VAM node\n");
			goto error_exit_put_sg;
		}
		if (!ggtt_bind(ggtt, buffer)) {
			ERR("iegd bind_buffer_to_ggtt: Failed to program GGTT entries\n");
			vam_free(&ggtt->vam, buffer->ggtt_vam_node);
			buffer->ggtt_vam_node = NULL;
			goto error_exit_put_sg;
		}
	}
	oal_mutex_unlock(&buffer->lock);
	return true;

error_exit_put_sg:
	buffer_put_sg_ref(buffer);
error_exit:
	oal_mutex_unlock(&buffer->lock);
	return false;
}

/**
 * @brief Unbind a buffer from the Global Graphics Translation Table (GGTT)
 * @param ggtt Pointer to the GGTT instance
 * @param buffer Pointer to the buffer to unbind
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
void unbind_buffer_from_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer *buffer)
{
	oal_mutex_lock(&buffer->lock);
	if (buffer->ggtt_vam_node) {
		ggtt_unbind(ggtt, buffer);

		vam_free(&ggtt->vam, buffer->ggtt_vam_node);
		buffer->ggtt_vam_node = NULL;

		buffer_put_sg_ref(buffer);
	}
	oal_mutex_unlock(&buffer->lock);
}

/**
 * @brief Bind a buffer to a Per-Process Graphics Translation Table (PPGTT)
 * @param ppgtt Pointer to the PPGTT instance
 * @param buffer Pointer to the buffer to bind
 * @param ppgtt_vam_node VAM node containing GPU virtual address for this binding
 * @return true on success, false on failure
 *
 * Low-level static helper that binds a buffer into a PPGTT address space.
 * Prepares the buffer's DMA scatter-gather mapping and programs GPU page
 * table entries. Increments buffer->sg_refcount on success.
 *
 * Does not manipulate buffer->refcount — callers are responsible for
 * holding a buffer reference. Called only via bind_bo_to_ppgtt().
 */
static bool bind_buffer_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer *buffer, struct vam_node *ppgtt_vam_node)
{
	oal_mutex_lock(&buffer->lock);
	if (buffer_get_sg_ref(PPGTT_TO_DEV(ppgtt), buffer)) {
		ERR("iegd bind_buffer_to_ppgtt: Failed to prepare buffer for binding (size=%zu)\n", buffer->size);
		goto error_exit;
	}

	if (!ppgtt_bind(ppgtt, buffer, ppgtt_vam_node)) {
		ERR("iegd bind_buffer_to_ppgtt: Failed to bind to PPGTT\n");
		goto error_exit_put_sg;
	}
	oal_mutex_unlock(&buffer->lock);
	oal_wmb();
	return true;

error_exit_put_sg:
	buffer_put_sg_ref(buffer);
error_exit:
	oal_mutex_unlock(&buffer->lock);
	return false;
}

/**
 * @brief Unbind a buffer from PPGTT
 * @param ppgtt Pointer to the PPGTT instance
 * @param buffer Pointer to the buffer to unbind
 * @param ppgtt_vam_node VAM node that was used for binding (caller manages VAM lifetime)
 *
 * Low-level static helper that unbinds a buffer from a PPGTT address space.
 * Clears GPU page table entries and decrements buffer->sg_refcount,
 * tearing down the DMA scatter-gather mapping when it reaches zero.
 *
 * Does not manipulate buffer->refcount — callers are responsible for
 * managing buffer lifetime. Called only via unbind_bo_from_ppgtt() or
 * buffer_object_release().
 */
static void unbind_buffer_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer *buffer,
									 struct vam_node *ppgtt_vam_node)
{
	oal_mutex_lock(&buffer->lock);
	ppgtt_unbind(ppgtt, buffer, ppgtt_vam_node);

	buffer_put_sg_ref(buffer);
	oal_mutex_unlock(&buffer->lock);
	oal_wmb();
}

/**
 * @brief Bind a buffer object to PPGTT with reference counting
 * @param ppgtt Pointer to the PPGTT instance
 * @param bo Pointer to the buffer object to bind
 * @return true on success, false on failure
 *
 * Increments bo->bind_refcount under bo->bind_lock. On the first bind
 * (0 -> 1), performs the actual GPU page table programming via
 * bind_buffer_to_ppgtt(). Subsequent calls only bump the refcount.
 *
 * The mutex serializes the refcount transition with the physical bind so
 * that concurrent callers (job submission + workqueue cleanup) cannot
 * interleave a 0->1 bind with a 1->0 unbind.
 */
bool bind_bo_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo)
{
	bool ret = true;

	oal_mutex_lock(&bo->bind_lock);
	if (bo->bind_refcount++ > 0) {
		goto out;
	}

	if (!bind_buffer_to_ppgtt(ppgtt, bo->buffer, bo->ppgtt_vam_node)) {
		bo->bind_refcount--;
		ret = false;
	}
out:
	oal_mutex_unlock(&bo->bind_lock);
	return ret;
}

/**
 * @brief Unbind a buffer object from PPGTT with reference counting
 * @param ppgtt Pointer to the PPGTT instance
 * @param bo Pointer to the buffer object to unbind
 *
 * Decrements bo->bind_refcount under bo->bind_lock. Only when the count
 * reaches zero (last unbind) are the GPU page table entries actually torn
 * down via unbind_buffer_from_ppgtt(). Warns if called when bind_refcount
 * is already zero.
 */
void unbind_bo_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo)
{
	oal_mutex_lock(&bo->bind_lock);
	if (OAL_WARN_ON(bo->bind_refcount <= 0)) {
		goto out;
	}

	if (--bo->bind_refcount > 0) {
		goto out;
	}

	unbind_buffer_from_ppgtt(ppgtt, bo->buffer, bo->ppgtt_vam_node);
out:
	oal_mutex_unlock(&bo->bind_lock);
}

/**
 * @brief Map buffer pages into kernel virtual address space
 * @param buffer Pointer to the buffer to map
 * @return true on success, false on failure
 *
 * Creates a kernel virtual mapping of the buffer's physical pages, allowing
 * CPU access to buffer contents. The mapping persists until the buffer is freed.
 *
 * This function is idempotent: if the buffer is already mapped, it returns
 * true immediately without re-mapping.
 *
 * Operation:
 * - Returns true immediately if buffer->virt_addr is already set
 * - Allocates physical pages if not already allocated
 * - Creates kernel virtual mapping via oal_vmap
 * - Stores virtual address in buffer->virt_addr
 */
bool vmap_buffer(struct iegd_buffer *buffer)
{
	pgprot_t pgprot = buffer->is_wc ? pgprot_writecombine(PAGE_KERNEL) : PAGE_KERNEL;
	unsigned int npages = 0;

	oal_mutex_lock(&buffer->lock);
	if (buffer->virt_addr) {
		oal_mutex_unlock(&buffer->lock);
		return true;
	}

	if (buffer_alloc_pages(buffer)) {
		oal_mutex_unlock(&buffer->lock);
		return false;
	}

	if (OAL_WARN_ON(buffer_get_npages(buffer, &npages))) {
		oal_mutex_unlock(&buffer->lock);
		return false;
	}

	buffer->virt_addr = oal_vmap(buffer->pages, npages, VM_MAP, pgprot);
	oal_mutex_unlock(&buffer->lock);

	return buffer->virt_addr != NULL;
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
	struct iegd_buffer *buffer = vma->vm_private_data;
	oal_kref_get(&buffer->refcount); // Increment refcount for new VMA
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
	struct iegd_buffer *buffer = vma->vm_private_data;
	oal_kref_put(&buffer->refcount, buffer_release); // Decrement refcount
	vma->vm_private_data = NULL;
}

static const struct vm_operations_struct iegd_vm_ops = {
	.open = iegd_vm_open,
	.close = iegd_vm_close,
};

/**
 * @brief Map buffer pages to user space virtual address
 * @param vma Pointer to the VMA structure from mmap
 * @param buffer Pointer to the buffer to map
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
 * - -ENOMEM: Page allocation failed
 * - Other negative values from vm_insert_pages(): Mapping failed
 */
int mmap_buffer(oal_vm_area_t *vma, struct iegd_buffer *buffer)
{
	unsigned int buffer_npages = 0;
	unsigned long npages = 0;
	int ret = 0;

	ret = buffer_get_npages(buffer, &buffer_npages);
	if (ret) {
		return ret;
	}
	npages = buffer_npages;

	/* Validate size mismatch BEFORE locking */
	if (npages != vma_pages(vma)) {
		ERR("iegd: Buffer size (0x%lx pages) does not match VMA size (0x%lx pages)\n", npages, vma_pages(vma));
		return -EINVAL;
	}

	if (oal_kref_get_unless_zero(&buffer->refcount) == 0) {
		return -EINVAL;
	}

	oal_mutex_lock(&buffer->lock);

	/* Ensure pages are allocated */
	ret = buffer_alloc_pages(buffer);
	if (ret) {
		ERR("iegd: Failed to allocate pages for buffer mapping\n");
		goto exit_with_ret;
	}

	/* Set VM flags for proper caching and access */
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

	if (buffer->is_wc) {
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	}

	/* Map all pages to user space at once */
	ret = vm_insert_pages(vma, vma->vm_start, buffer->pages, &npages);
	if (ret) {
		ERR("iegd: vm_insert_pages failed: %d\n", ret);
		goto exit_with_ret;
	}
	vma->vm_private_data = buffer; // Store buffer pointer for VMA callbacks
	vma->vm_ops = &iegd_vm_ops;
	oal_mutex_unlock(&buffer->lock);
	return 0;
exit_with_ret:
	oal_mutex_unlock(&buffer->lock);
	oal_kref_put(&buffer->refcount, buffer_release);
	return ret;
}

/**
 * @brief Release a buffer object when its reference count reaches zero
 * @param ref Pointer to the kref embedded in iegd_buffer_object
 *
 * If the buffer object still has an outstanding PPGTT bind (bind_refcount > 0),
 * unbinds from the PPGTT first to prevent leaking GPU page table entries and
 * DMA mappings. Then destroys the per-handle VAM node, releases the underlying
 * shared buffer allocation, and frees the buffer object container.
 *
 * Note: any GGTT/DPT scanout binding on the underlying buffer is intentionally
 * NOT torn down here - it may still be in use by the display via
 * flip[].scanout_fb / prev_fb after this handle is dropped.  buffer_release()
 * does that teardown when the last buffer reference is finally released.
 */
static void buffer_object_release(oal_kref_t *ref)
{
	struct iegd_buffer_object *bo = oal_container_of(ref, struct iegd_buffer_object, refcount);
	struct iegd_buffer *buffer = bo->buffer;
	struct iegd_ppgtt *ppgtt = oal_container_of(bo->ppgtt_vam, struct iegd_ppgtt, vam);

	/*
	 * Release the committed-bytes accounting here, at the single point where
	 * the buffer object is destroyed, so both the explicit FREE_BO path
	 * (iegd_destroy_handle) and the fd-close reap path (ppgtt_fini) balance
	 * the reservation taken in iegd_create_handle().  bo->committed records
	 * whether the size was counted; the per-context and device-wide totals
	 * are reached through the owning PPGTT.
	 */
	if (bo->committed) {
		struct iegd_file_private *iegd_priv = oal_container_of(ppgtt, struct iegd_file_private, ppgtt);
		s64 sz = (s64)ALIGN(buffer->size, PAGE_SIZE);

		atomic64_sub(sz, &iegd_priv->bo_committed_bytes);
		atomic64_sub(sz, &ppgtt->dev->mem_committed_bytes);
	}

	if (bo->bind_refcount > 0) {
		unbind_buffer_from_ppgtt(ppgtt, buffer, bo->ppgtt_vam_node);
		bo->bind_refcount = 0;
	}

	vam_free(bo->ppgtt_vam, bo->ppgtt_vam_node);
	free_buffer(buffer);
	oal_free(bo);
}

/**
 * @brief Drop a reference to a buffer object
 * @param bo Pointer to the buffer object
 *
 * Decrements the buffer object reference count and, when it reaches zero,
 * releases the PPGTT VAM mapping, the underlying buffer, and the container.
 */
void iegd_buffer_object_put(struct iegd_buffer_object *bo) { oal_kref_put(&bo->refcount, buffer_object_release); }

/**
 * @brief Create a buffer object handle for a per-file buffer binding
 * @param iegd_priv Per-file private data containing PPGTT and IDR
 * @param buffer Pointer to the shared buffer to create a handle for
 * @param handle Pointer to output handle value (set to INVALID_HANDLE on error)
 * @param pin    If true, bind the BO to the context's PPGTT immediately and
 *               keep it bound until iegd_destroy_handle() (IEGD_ALLOC_BIND
 *               semantics).  This avoids per-submit page-table programming
 *               overhead for long-lived buffers such as textures.
 * @param count_committed If true, account the buffer size against the
 *               per-context committed-bytes budget.  Pass true whenever
 *               this call causes real per-context resource consumption:
 *               ALLOC_BO (fresh alloc pinned in this PPGTT) and IMPORT_BO
 *               (imported BO pinned in this PPGTT — the mapping consumes
 *               a VAM node and page-table entries just like an owned
 *               alloc, and must count so a caller cannot exhaust
 *               page-table / VAM resources by importing unbounded shared
 *               memory).
 * @return Pointer to allocated buffer object on success, ERR_PTR on failure
 *
 * Creates a per-file handle for a buffer, allocating a PPGTT VAM node in
 * the file's virtual address space and registering it in the file's IDR
 * (ID to pointer mapper). Multiple open files can reference the same buffer
 * with different handles and different virtual address mappings.
 *
 * On successful creation:
 * - Allocates VAM node from the file's PPGTT address space
 * - Creates buffer object container
 * - If @pin is set, programs PPGTT page tables (bind_refcount starts at 1)
 * - Allocates unique handle via IDR as the last step, once bo is fully
 *   initialized, so a concurrent FREE_BO can never see a partially-built bo
 * - Stores handle in *handle parameter
 *
 * The returned bo holds two references: one owned by the handle (dropped by
 * iegd_destroy_handle()) and one extra "setup" reference for the caller,
 * covering any post-creation work the caller still needs to do with bo/buffer
 * (e.g. scanout binding, global registration) after the handle is already
 * visible to other threads sharing this fd. The caller must drop the setup
 * reference with iegd_buffer_object_put() once that work is done.
 *
 * Failure cases:
 * - Memory allocation failure (ENOMEM)
 * - VAM allocation failure (address space exhausted)
 * - IDR allocation failure (ran out of handles)
 * - PPGTT bind failure (when pin=true)
 *
 * Caller must call iegd_destroy_handle() to release the handle and associated
 * resources when done with the buffer object.
 *
 * Error codes:
 * - -ENOMEM: Memory, VAM/IDR allocation, or PPGTT bind failed
 */
struct iegd_buffer_object *iegd_create_handle(struct iegd_file_private *iegd_priv, struct iegd_buffer *buffer,
											  u32 *handle, bool bind, bool count_committed)
{
	struct iegd_buffer_object *bo = NULL;
	int ret = 0;
	u64 aligned_size = ALIGN(buffer->size, PAGE_SIZE);

	*handle = INVALID_HANDLE;

	if (count_committed) {
		/*
		 * Atomically reserve space in the per-context committed-bytes
		 * budget before any allocation.  oal_atomic64_try_cmpxchg retries
		 * on contention without overshooting the cap.
		 */
		s64 old_bytes = oal_atomic64_read(&iegd_priv->bo_committed_bytes);
		s64 new_bytes = 0;

		do {
			new_bytes = old_bytes + (s64)aligned_size;
			if ((u64)new_bytes > IEGD_MAX_BO_BYTES_PER_CONTEXT) {
				ERR("iegd: per-context BO memory limit (%llu bytes) reached\n",
					(unsigned long long)IEGD_MAX_BO_BYTES_PER_CONTEXT);
				return oal_err_ptr(-EMFILE);
			}
		} while (!oal_atomic64_try_cmpxchg(&iegd_priv->bo_committed_bytes, &old_bytes, new_bytes));

		/* Mirror into the device-wide total for telemetry. */
		atomic64_add((s64)aligned_size, &iegd_priv->ppgtt.dev->mem_committed_bytes);
	}

	bo = oal_zalloc(sizeof(struct iegd_buffer_object));
	if (!bo) {
		if (count_committed) {
			oal_atomic64_sub((s64)aligned_size, &iegd_priv->bo_committed_bytes);
			atomic64_sub((s64)aligned_size, &iegd_priv->ppgtt.dev->mem_committed_bytes);
		}
		return oal_err_ptr(-ENOMEM);
	}

	// Allocate PPGTT VAM node
	bo->ppgtt_vam_node = vam_alloc(&iegd_priv->ppgtt.vam, buffer->size, buffer->alignment);
	if (!bo->ppgtt_vam_node) {
		ret = -ENOMEM;
		goto err_vam_alloc;
	}

	/*
	 * Finish initializing bo - including a setup reference on top of the
	 * handle's own - before publishing it via the IDR below, so a
	 * concurrent FREE_BO can never observe or free a partially-built bo.
	 * Caller must drop the setup reference with iegd_buffer_object_put()
	 * once done with any post-creation setup (binding, registration, etc).
	 */
	oal_kref_init(&bo->refcount);
	oal_kref_get(&bo->refcount);
	oal_mutex_init(&bo->bind_lock);
	bo->buffer = buffer;
	bo->ppgtt_vam = &iegd_priv->ppgtt.vam;
	bo->committed = count_committed;

	if (bind) {
		if (!bind_bo_to_ppgtt(&iegd_priv->ppgtt, bo)) {
			ret = -ENOMEM;
			goto err_bind;
		}
		bo->pinned = true;
	}

	*handle = iegd_idr_alloc(&iegd_priv->ppgtt.idr, bo);
	if (*handle == INVALID_HANDLE) {
		ret = -ENOMEM;
		goto err_idr_alloc;
	}

	return bo;

err_idr_alloc:
	if (bo->pinned) {
		unbind_bo_from_ppgtt(&iegd_priv->ppgtt, bo);
		bo->pinned = false;
	}
err_bind:
	vam_free(&iegd_priv->ppgtt.vam, bo->ppgtt_vam_node);
err_vam_alloc:
	oal_free(bo);
	if (count_committed) {
		oal_atomic64_sub((s64)aligned_size, &iegd_priv->bo_committed_bytes);
		atomic64_sub((s64)aligned_size, &iegd_priv->ppgtt.dev->mem_committed_bytes);
	}
	return oal_err_ptr(ret);
}

/**
 * @brief Free a previously allocated buffer object handle
 * @param iegd_priv Per-file private data containing the IDR table
 * @param handle Handle value returned by iegd_create_handle
 * @return 0 on success, -EINVAL if the handle is invalid
 *
 * Removes the handle from the file's IDR and drops its reference to the
 * buffer object.  If the BO was pinned (IEGD_ALLOC_BIND), unbinds it from
 * the PPGTT before releasing.  Final cleanup is performed via kref when
 * the last reference is released.
 */
int iegd_destroy_handle(struct iegd_file_private *iegd_priv, u32 handle)
{
	struct iegd_buffer_object *bo = iegd_idr_free(&iegd_priv->ppgtt.idr, handle);
	if (!bo) {
		return -EINVAL;
	}
	if (bo->pinned) {
		unbind_bo_from_ppgtt(&iegd_priv->ppgtt, bo);
		bo->pinned = false;
	}
	iegd_buffer_object_put(bo);
	return 0;
}
