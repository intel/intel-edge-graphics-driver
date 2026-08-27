/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_IDR_H
#define HAL_IDR_H

#define INVALID_HANDLE 0
#define IEGD_MAX_HANDLES 0x100000 /* Exclusive upper bound for 20-bit internal handles */

/* Handles are left-shifted by 12 bits for mmap offset encoding */
#define IEGD_MMAP_OFFSET_SHIFT 12
#define IDR_TO_UMD(handle) ((u32)((handle) << IEGD_MMAP_OFFSET_SHIFT))
#define UMD_TO_IDR(umd_handle) ((u32)((umd_handle) >> IEGD_MMAP_OFFSET_SHIFT))
#define IEGD_HANDLE_IS_VALID(handle)                                                                                   \
	((handle) != INVALID_HANDLE && ((handle) & ((1 << IEGD_MMAP_OFFSET_SHIFT) - 1)) == 0)

/**
 * struct iegd_idr - One handle-to-pointer mapping entry
 * @rbnode: Red-black tree node
 * @free_node: Free-list node
 * @handle: Assigned handle value
 * @ptr: Associated object pointer
 */
struct iegd_idr
{
	struct rb_node rbnode;
	oal_list_head_t free_node;
	u32 handle;
	void *ptr;
};

/**
 * struct iegd_idr_root - Root of an IEGD IDR handle table
 * @root: Red-black tree root
 * @max_handle: Highest internal handle value ever allocated
 * @used_handle: Number of live handles
 * @free_nodes: Free-node buckets
 * @lock: Serializes table updates
 */
struct iegd_idr_root
{
	struct rb_root root;
	u32 max_handle;
	u32 used_handle;
	oal_list_head_t *free_nodes;
	oal_mutex_t lock;
};

void iegd_idr_init(struct iegd_idr_root *idr_root);
void iegd_idr_fini(struct iegd_idr_root *idr_root);
u32 iegd_idr_alloc(struct iegd_idr_root *idr_root, void *ptr);
void *iegd_idr_find_and_get(struct iegd_idr_root *idr_root, u32 handle, size_t kref_offset);
void *iegd_idr_free(struct iegd_idr_root *idr_root, u32 handle);
#endif