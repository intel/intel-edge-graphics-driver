/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_BUFFER_H
#define HAL_BUFFER_H

struct iegd_device;
struct iegd_ggtt;
struct iegd_file_private;
struct iegd_idr_root;
struct iegd_render_gpuvm;
struct vam_node;

/**
 * struct iegd_global_buffer - Cross-process sharing metadata
 * @global_idr:    Pointer to the device-level IDR that holds this entry
 * @global_handle: Handle within global_idr (returned to exporter)
 *
 * Attached to iegd_buffer_object.global_buf when IEGD_ALLOC_GLOBAL is set.
 * Lifetime: created at alloc time, removed in buffer_release() when the
 * buffer's last refcount is dropped (i.e. after all importers release it).
 */
struct iegd_global_buffer
{
	struct iegd_idr_root *global_idr;
	u32 global_handle;
};

/**
 * struct iegd_buffer_object - Backing storage for a GPUVM
 * @size: Allocated size in bytes
 * @alignment: Requested alignment in bytes
 * @is_wc: True if the allocation uses write-combine caching
 * @mmap_read_only: User mappings must not permit writes; also forbids binding
 *                   this buffer into any PPGTT, since a GPU-writable mapping
 *                   would let a client bypass the read-only restriction
 * @is_tiled: True if the buffer is serving as a tiled scanout surface
 * @refcount: Lifetime reference count
 * @lock: Serializes buffer teardown and sg reference transitions
 * @dev: Owning device
 * @ggtt_vam_node: GGTT VAM node for the buffer or DPT backing store
 * @dpt: DPT buffer used for tiled scanout, when @is_tiled is true
 * @tiling: Tiling mode requested for the buffer
 * @stride: Cached stride in bytes
 * @pages: Backing pages
 * @sg_table: OAL-owned DMA segment table for the pages
 * @sg_refcount: Scatter-gather reference count
 * @virt_addr: Optional CPU mapping
 * @global_buf: Optional cross-process sharing metadata
 */
struct iegd_buffer_object
{
	size_t size;
	size_t alignment;
	bool is_wc;
	bool mmap_read_only;
	bool is_tiled;		/**< true if tiled (bound via DPT for display) */
	bool is_compressed; /**< true if leaf PTEs should use a COMP_EN PAT entry
							(Xe2 flat-CCS render compression) */
	oal_kref_t refcount;
	oal_mutex_t lock;
	struct iegd_device *dev; /**< Owning device; set at alloc_buffer() time.  Lets buffer_release()
					 reach the GGTT/pdev for release-time unbind and sg_ref drop
					 without needing a GPUVM handle or PPGTT container_of. */
	union
	{
		struct vam_node *ggtt_vam_node; /**< GGTT allocation (linear / DPT buffer itself) */
		struct iegd_buffer_object *dpt; /**< DPT buffer (when is_tiled=true) */
	};
	int tiling;
	int stride;
	oal_page_t **pages;
	oal_sg_table_t *sg_table;
	int sg_refcount;
	void *virt_addr;
	struct iegd_global_buffer *global_buf; /* non-NULL if registered in device global_idr */
	/**
	 * @fence_irq: producer engine IRQ context (struct iegd_hw_fence_irq *) for
	 * CPU fence waits on this buffer's seqno page.  Set on exec-queue seqno
	 * pages in iegd_exec_queue_init_seqno_page().  The pointed-to IRQ handler
	 * lives in the hw engine (device lifetime), so it stays valid even after
	 * the producing exec queue is destroyed.  NULL for ordinary buffers.
	 */
	void *fence_irq;
};

/**
 * struct iegd_gpuvm - Handle-visible wrapper around an iegd_buffer_object
 * @refcount: Object lifetime reference count
 * @bo: Backing buffer
 * @owner: Per-file owner of this handle
 * @render: Opaque render-only GPUVM state
 * @committed: True if the buffer size was counted toward file limits
 * @gpu_pat_index: PPGTT leaf-PTE PAT index override for this binding, or -1 to
 *                 derive from bo->is_wc + bo->is_compressed
 */
struct iegd_gpuvm
{
	oal_kref_t refcount;
	struct iegd_buffer_object *bo;
	struct iegd_file_private *owner;
	struct iegd_render_gpuvm *render;
	bool committed; /**< true if this handle's size was counted in gpuvm_committed_bytes */
	/**
	 * @gpu_pat_index: bind-time PAT override for *this* binding only (set by
	 * IEGD_IOCTL_BIND_GPUVM).  Lives on the per-handle object rather than on the
	 * shared iegd_buffer: the buffer can be bound into several PPGTTs at once
	 * (ALLOC_GLOBAL + IMPORT_GPUVM), each with its own handle, and one importer's
	 * override must not leak into another's mapping of the same pages.
	 */
	int gpu_pat_index;
};

/*
 * Buffer accessor macros — no NULL checks, caller responsibility.
 * BUFFER_GGTT_ADDR: For tiled scanout buffers (is_tiled=true), returns the DPT's
 *   GGTT address (what PLANE_SURF expects). For other buffers, returns
 *   the buffer's own GGTT address.
 */
#define BUFFER_GGTT_ADDR(bo) ((bo)->is_tiled ? (bo)->dpt->ggtt_vam_node->addr : (bo)->ggtt_vam_node->addr)
#define BUFFER_VIRT_ADDR(bo) ((bo)->virt_addr)
#define BUFFER_PAGES(bo) (ALIGN((bo)->size, PAGE_SIZE) >> PAGE_SHIFT)

struct iegd_buffer_object *alloc_buffer(struct iegd_device *dev, size_t size, size_t alignment, bool is_wc);
void free_buffer(struct iegd_buffer_object *bo);
int buffer_get_sg_ref(oal_device_t *dev, struct iegd_buffer_object *bo);
void buffer_put_sg_ref(struct iegd_buffer_object *bo);
bool bind_buffer_to_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo);
void unbind_buffer_from_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo);
bool vmap_buffer(struct iegd_buffer_object *bo);
int mmap_buffer(oal_vm_area_t *vma, struct iegd_buffer_object *bo);

struct iegd_gpuvm *iegd_create_handle(struct iegd_file_private *iegd_priv, struct iegd_buffer_object *bo, u32 *handle,
									  bool bind, bool alloc_va, bool count_committed);
int iegd_destroy_handle(struct iegd_file_private *iegd_priv, u32 handle);
/* (Re)bind or unbind a GPUVM's PPGTT VA (strong definition in buffer_bind.c,
 * __weak -EOPNOTSUPP fallback in buffer.c when IEGD_ENABLE_OPENGL_FEATURES=0). */
int iegd_gpuvm_rebind(struct iegd_file_private *iegd_priv, u32 handle, u64 gpu_addr, u32 pat_index, bool unbind);
void iegd_gpuvm_put(struct iegd_gpuvm *gpuvm);
#endif
