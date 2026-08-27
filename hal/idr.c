/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#include "oal_rbtree.h"
#include "oal.h"
#include "idr.h"

static bool idr_less(struct rb_node *a, const struct rb_node *b)
{
	return (oal_rb_entry(a, struct iegd_idr, rbnode))->handle < (oal_rb_entry(b, struct iegd_idr, rbnode))->handle;
}

/**
 * @brief Initialize an IDR (ID to pointer mapper) root structure
 * @param idr_root Pointer to the iegd_idr_root structure to initialize
 *
 * This function initializes an IDR root structure by setting up the red-black tree,
 * resetting handle counters, and clearing the free node list.
 */
void iegd_idr_init(struct iegd_idr_root *idr_root)
{
	idr_root->root = RB_ROOT;
	idr_root->max_handle = 0;
	idr_root->used_handle = 0;
	idr_root->free_nodes = NULL;
	oal_mutex_init(&idr_root->lock);
}

/**
 * @brief Clean up and destroy an IDR root structure
 * @param idr_root Pointer to the iegd_idr_root structure to clean up
 *
 * This function frees all iegd_idr nodes in the tree and resets the handle counters.
 * All allocations made through idr_alloc will be invalidated.
 */
void iegd_idr_fini(struct iegd_idr_root *idr_root)
{
	struct iegd_idr *pos = NULL;
	struct iegd_idr *n = NULL;

	oal_rbtree_postorder_for_each_entry_safe(pos, n, (const struct rb_root *)&idr_root->root, rbnode) { oal_free(pos); }

	iegd_idr_init(idr_root);
}

/**
 * @brief Allocate a unique handle for a pointer
 * @param idr_root Pointer to the iegd_idr_root structure
 * @param ptr Pointer to associate with the allocated handle (must not be NULL)
 * @return Allocated handle on success, 0 (INVALID_HANDLE) on failure
 *
 * This function allocates a unique handle (limited to 20 bits for mmap offset encoding)
 * and associates it with the given pointer. It will reuse handles from freed entries
 * if available, or allocate a new handle if needed.
 * Returns 0 if ptr is NULL, handle limit is reached, or memory allocation fails.
 */
u32 iegd_idr_alloc(struct iegd_idr_root *idr_root, void *ptr)
{
	u32 handle = INVALID_HANDLE;
	if (!ptr) {
		DBG("iegd idr_alloc: Cannot allocate handle for NULL pointer\n");
		return handle;
	}

	oal_mutex_lock(&idr_root->lock);
	if (idr_root->used_handle >= IEGD_MAX_HANDLES) {
		DBG("iegd idr_alloc: Invalid pointer or handle limit reached\n");
		goto out_unlock;
	}

	if (idr_root->max_handle > idr_root->used_handle) {
		OAL_BUG_ON(idr_root->free_nodes == NULL);

		oal_list_head_t *node = idr_root->free_nodes->prev;
		struct iegd_idr *idr = oal_container_of(node, struct iegd_idr, free_node);
		if (node == idr_root->free_nodes) {
			idr_root->free_nodes = NULL;
		} else {
			idr_root->free_nodes->prev = node->prev;
			node->prev->next = idr_root->free_nodes;
		}

		node->prev = node->next = NULL;
		idr->ptr = ptr;

		idr_root->used_handle++;
		handle = IDR_TO_UMD(idr->handle);
		goto out_unlock;
	} else {
		struct iegd_idr *new_idr = oal_malloc(sizeof(struct iegd_idr));
		if (new_idr != NULL) {
			/* Keep internal handles in the valid 20-bit range. */
			if (idr_root->max_handle >= IEGD_MAX_HANDLES - 1) {
				oal_free(new_idr);
				DBG("iegd idr_alloc: Handle limit exceeded\n");
				goto out_unlock;
			}
			idr_root->max_handle++;
			new_idr->handle = idr_root->max_handle;
			new_idr->ptr = ptr;
			oal_rb_add(&new_idr->rbnode, &idr_root->root, idr_less);
			idr_root->used_handle++;
			handle = IDR_TO_UMD(new_idr->handle);
			goto out_unlock;
		}
	}
	DBG("iegd idr_alloc: Memory allocation failed\n");
out_unlock:
	oal_mutex_unlock(&idr_root->lock);
	return handle;
}

/**
 * @brief Internal helper to find an IDR node by handle
 * @param idr_root Pointer to the iegd_idr_root structure
 * @param handle Handle to search for (user-mode handle, will be converted)
 * @return Pointer to iegd_idr node if found, NULL otherwise
 *
 * Searches the red-black tree for the given handle. The handle is
 * automatically converted from user-mode format (left-shifted 12 bits)
 * to internal format before searching.
 */
static struct iegd_idr *find_idr_node_by_handle(struct iegd_idr_root *idr_root, u32 handle)
{
	struct rb_node *node = idr_root->root.rb_node;
	u32 idr_handle = UMD_TO_IDR(handle);

	/* Fast-reject handles that have never been allocated. */
	if (idr_handle > idr_root->max_handle) {
		return NULL;
	}

	while (node) {
		struct iegd_idr *idr = oal_rb_entry(node, struct iegd_idr, rbnode);

		if (idr_handle < idr->handle) {
			node = node->rb_left;
		} else if (idr_handle > idr->handle) {
			node = node->rb_right;
		} else {
			return idr;
		}
	}

	DBG("iegd iegd_idr_find: Handle not found\n");
	return NULL;
}

/**
 * @brief Atomically look up a pointer by handle and acquire a kref reference
 * @param idr_root Pointer to the iegd_idr_root structure
 * @param handle Handle to look up (already shifted by 12 bits)
 * @param kref_offset Byte offset of the struct kref within the stored object
 * @return Referenced pointer on success, NULL if not found or refcount already zero
 *
 * Holds the IDR lock across the lookup and oal_kref_get_unless_zero, preventing a
 * concurrent iegd_idr_free (which also takes the lock) from removing the entry
 * and freeing the object between the lookup and the refcount increment.
 */
void *iegd_idr_find_and_get(struct iegd_idr_root *idr_root, u32 handle, size_t kref_offset)
{
	void *ptr = NULL;

	if (!IEGD_HANDLE_IS_VALID(handle)) {
		return NULL;
	}

	oal_mutex_lock(&idr_root->lock);
	struct iegd_idr *idr = find_idr_node_by_handle(idr_root, handle);

	if (idr != NULL && idr->ptr != NULL) {
		oal_kref_t *kref = (oal_kref_t *)((char *)idr->ptr + kref_offset);

		if (oal_kref_get_unless_zero(kref)) {
			ptr = idr->ptr;
		}
	}
	oal_mutex_unlock(&idr_root->lock);
	return ptr;
}

/**
 * @brief Free a handle and make it available for reuse
 * @param idr_root Pointer to the iegd_idr_root structure
 * @param handle Handle to free (already shifted by 12 bits)
 *
 * This function frees the given handle, clearing its associated pointer and adding
 * the node to the free list for reuse. Invalid or stale handles are treated as
 * a quiet miss and return NULL. The handle can be reused by subsequent idr_alloc
 * calls.
 */
void *iegd_idr_free(struct iegd_idr_root *idr_root, u32 handle)
{
	void *ptr = NULL;
	if (!IEGD_HANDLE_IS_VALID(handle)) {
		return ptr;
	}

	oal_mutex_lock(&idr_root->lock);
	struct iegd_idr *idr = find_idr_node_by_handle(idr_root, handle);
	/*
	 * idr->ptr == NULL means the node is already on the free list (double-free).
	 * Freed nodes stay in the rbtree (ptr cleared, node reused later), so
	 * find_idr_node_by_handle will find them again on a second free attempt.
	 * Guard with ptr != NULL to prevent counter corruption and list corruption
	 * that would trigger BUG_ON in iegd_idr_alloc.
	 */
	if (idr != NULL && idr->ptr != NULL) {
		oal_list_head_t *free = &idr->free_node;
		ptr = idr->ptr;
		idr->ptr = NULL;
		idr_root->used_handle--;

		if (idr_root->free_nodes != NULL) {
			free->next = idr_root->free_nodes;
			free->prev = idr_root->free_nodes->prev;
			idr_root->free_nodes->prev->next = free;
			idr_root->free_nodes->prev = free;
		} else {
			free->next = free->prev = free;
		}

		idr_root->free_nodes = free;
	}
	oal_mutex_unlock(&idr_root->lock);
	return ptr;
}
