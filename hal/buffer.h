/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_BUFFER_H
#define HAL_BUFFER_H

struct iegd_device;
struct iegd_ggtt;
struct iegd_ppgtt;
struct iegd_file_private;
struct iegd_idr_root;

/**
 * struct iegd_global_buffer - Cross-process sharing metadata
 * @global_idr:    Pointer to the device-level IDR that holds this entry
 * @global_handle: Handle within global_idr (returned to exporter)
 *
 * Attached to iegd_buffer.global_buf when IEGD_ALLOC_GLOBAL is set.
 * Lifetime: created at alloc time, removed in buffer_release() when the
 * buffer's last refcount is dropped (i.e. after all importers release it).
 */
struct iegd_global_buffer
{
	struct iegd_idr_root *global_idr;
	u32 global_handle;
};

/**
 * struct iegd_buffer - Backing storage for a GPU buffer object
 * @size: Allocated size in bytes
 * @alignment: Requested alignment in bytes
 * @is_wc: True if the allocation uses write-combine caching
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
struct iegd_buffer
{
	size_t size;
	size_t alignment;
	bool is_wc;
	bool is_tiled;		/**< true if tiled (bound via DPT for display) */
	bool is_compressed; /**< true if leaf PTEs should use a COMP_EN PAT entry
							(Xe2 flat-CCS render compression) */
	oal_kref_t refcount;
	oal_mutex_t lock;
	struct iegd_device *dev; /**< Owning device; set at alloc_buffer() time.  Lets buffer_release()
					 reach the GGTT/pdev for release-time unbind and sg_ref drop
					 without needing a BO handle or PPGTT container_of. */
	union
	{
		struct vam_node *ggtt_vam_node; /**< GGTT allocation (linear / DPT buffer itself) */
		struct iegd_buffer *dpt;		/**< DPT buffer (when is_tiled=true) */
	};
	int tiling;
	int stride;
	oal_page_t **pages;
	oal_sg_table_t *sg_table;
	int sg_refcount;
	void *virt_addr;
	struct iegd_global_buffer *global_buf; /* non-NULL if registered in device global_idr */
};

/**
 * struct iegd_buffer_object - Handle-visible wrapper around an iegd_buffer
 * @refcount: Object lifetime reference count
 * @bind_lock: Serializes bind/unbind transitions with refcount changes
 * @bind_refcount: Number of active PPGTT binds
 * @pinned: True if the BO stays bound until free time
 * @buffer: Backing buffer
 * @ppgtt_vam_node: PPGTT VAM node for the BO binding
 * @ppgtt_vam: Owning PPGTT VAM tree
 * @committed: True if the buffer size was counted toward file limits
 */
struct iegd_buffer_object
{
	oal_kref_t refcount;
	oal_mutex_t bind_lock; /**< Serializes bind_refcount transitions with
					actual PPGTT bind/unbind operations */
	int bind_refcount;	   /**< PPGTT bind reference count; actual bind/unbind
					happens on first bind (0->1) and last unbind (1->0) */
	bool pinned;		   /**< Persistent PPGTT binding (IEGD_ALLOC_BIND): bound at
					allocation, unbound at FREE_BO.  Eliminates per-submit
					page-table reprogramming for long-lived buffers. */
	struct iegd_buffer *buffer;
	struct vam_node *ppgtt_vam_node;
	struct vam_root *ppgtt_vam;
	bool committed; /**< true if this handle's size was counted in bo_committed_bytes */
};

/*
 * Buffer accessor macros — no NULL checks, caller responsibility.
 * BUFFER_GGTT_ADDR: For tiled scanout buffers (is_tiled=true), returns the DPT's
 *   GGTT address (what PLANE_SURF expects). For other buffers, returns
 *   the buffer's own GGTT address.
 */
#define BUFFER_GGTT_ADDR(buffer)                                                                                       \
	((buffer)->is_tiled ? (buffer)->dpt->ggtt_vam_node->addr : (buffer)->ggtt_vam_node->addr)
#define BUFFER_VIRT_ADDR(buffer) ((buffer)->virt_addr)
#define BUFFER_PAGES(buffer) (ALIGN((buffer)->size, PAGE_SIZE) >> PAGE_SHIFT)

struct iegd_buffer *alloc_buffer(struct iegd_device *dev, size_t size, size_t alignment, bool is_wc);
void free_buffer(struct iegd_buffer *buffer);
int buffer_get_sg_ref(oal_device_t *dev, struct iegd_buffer *buffer);
void buffer_put_sg_ref(struct iegd_buffer *buffer);
bool bind_buffer_to_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer *buffer);
void unbind_buffer_from_ggtt(struct iegd_ggtt *ggtt, struct iegd_buffer *buffer);
bool bind_bo_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo);
void unbind_bo_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo);
bool vmap_buffer(struct iegd_buffer *buffer);
int mmap_buffer(oal_vm_area_t *vma, struct iegd_buffer *buffer);

struct iegd_buffer_object *iegd_create_handle(struct iegd_file_private *iegd_priv, struct iegd_buffer *buffer,
											  u32 *handle, bool bind, bool count_committed);
int iegd_destroy_handle(struct iegd_file_private *iegd_priv, u32 handle);
void iegd_buffer_object_put(struct iegd_buffer_object *bo);
#endif
