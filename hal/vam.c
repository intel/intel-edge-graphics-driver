/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */
#include "oal_rbtree.h"
#include "oal.h"
#include "vam.h"

static inline void vam_node_init(struct vam_node *node, uint64_t addr, uint64_t size)
{
	node->addr = addr;
	node->size = size;
}

static inline void vam_node_set_size(struct vam_node *node, uint64_t size) { node->size = size; }

static inline void vam_node_set_addr(struct vam_node *node, uint64_t addr) { node->addr = addr; }

static inline bool vam_less(struct rb_node *a, const struct rb_node *b)
{
	return (oal_rb_entry(a, struct vam_node, rbnode))->key < (oal_rb_entry(b, struct vam_node, rbnode))->key;
}

/**
 * @brief Initialize a Virtual Address Manager (VAM) tree
 * @param root Pointer to the VAM root structure
 * @param addr Starting address of the virtual address space
 * @param size Size of the virtual address space in bytes
 * @return true if initialization succeeded, false if memory allocation failed
 *
 * This function initializes a VAM tree with a single free block representing
 * the entire virtual address space and initializes the mutex for thread safety.
 */
bool vam_init(struct vam_root *root, uint64_t addr, uint64_t size)
{
	struct vam_node *node = oal_malloc(sizeof(struct vam_node));
	if (node != NULL) {
		root->tree = RB_ROOT;
		oal_mutex_init(&root->lock);
		vam_node_init(node, addr, size);
		oal_rb_add(&node->rbnode, &root->tree, vam_less);
	}
	return node != NULL;
}

/**
 * @brief Clean up and destroy a VAM tree
 * @param root Pointer to the VAM root structure
 *
 * This function frees all VAMNode structures in the tree, resets the root,
 * and destroys the mutex. It will emit a warning if there are outstanding
 * allocations (non-root nodes).
 */
void vam_fini(struct vam_root *root)
{
	struct vam_node *pos = NULL;
	struct vam_node *n = NULL;
	int i = 0;

	// RB root still has nodes
	if (root->tree.rb_node != NULL && (root->tree.rb_node->rb_left != NULL || root->tree.rb_node->rb_right != NULL)) {
		DBG("iegd vam_fini: Warning! There are still allocated VAM nodes!\n");
	}

	// tear down all nodes
	oal_rbtree_postorder_for_each_entry_safe(pos, n, (const struct rb_root *)&root->tree, rbnode)
	{
		oal_free(pos);
		i++;
	}
	root->tree.rb_node = NULL;
}

/**
 * @brief Allocate a virtual address range with alignment
 * @param root Pointer to the VAM root structure
 * @param size Size of the allocation in bytes (will be page-aligned)
 * @param alignment Required alignment for the allocation (0 or 1 means no alignment)
 * @return Pointer to allocated vam_node on success, NULL if allocation failed
 *
 * This function searches for a free block large enough to satisfy the allocation
 * with the specified alignment. The size is automatically aligned to PAGE_SIZE.
 * The function may split existing free blocks to satisfy the request.
 * Thread-safe: Uses internal mutex locking.
 */
struct vam_node *vam_alloc(struct vam_root *root, uint64_t size, uint64_t alignment)
{
	struct vam_node *alloc_node = NULL;
	size = ALIGN(size, PAGE_SIZE);
	alignment = alignment ? alignment : 1;

	oal_mutex_lock(&root->lock);
	for (struct rb_node *node = oal_rb_last(&root->tree); node; node = oal_rb_prev(node)) {
		struct vam_node *vamnode = oal_rb_entry(node, struct vam_node, rbnode);
		if (vamnode->size >= size + ALIGN(vamnode->addr, alignment) - vamnode->addr) {
			uint64_t aligned_addr = ALIGN_DOWN(vamnode->addr + vamnode->size - size, alignment);
			if (aligned_addr == vamnode->addr) {
				oal_rb_erase(&vamnode->rbnode, &root->tree);
				alloc_node = vamnode;
				goto out_unlock;
			}

			struct vam_node *back = NULL;
			struct vam_node *node = oal_malloc(sizeof(struct vam_node));
			if (node == NULL) {
				ERR("iegd vam_alloc: Memory allocation failed\n");
				goto out_unlock;
			}

			uint64_t back_size = vamnode->addr + vamnode->size - (aligned_addr + size);
			if (back_size) {
				back = oal_malloc(sizeof(struct vam_node));
				if (back == NULL) {
					oal_free(node);
					ERR("iegd vam_alloc: Memory allocation failed\n");
					goto out_unlock;
				}
				vam_node_init(back, aligned_addr + size, back_size);
				oal_rb_add(&back->rbnode, &root->tree, vam_less);
			}

			vam_node_set_size(vamnode, aligned_addr - vamnode->addr);
			vam_node_init(node, aligned_addr, size);
			alloc_node = node;
			goto out_unlock;
		}
	}
	INFO(KERN_INFO "vam_alloc: No suitable free block found\n");
out_unlock:
	oal_mutex_unlock(&root->lock);
	return alloc_node;
}

/**
 * @brief Allocate a virtual address range at a specific address
 * @param root Pointer to the VAM root structure
 * @param addr Starting address for the allocation (must be page-aligned)
 * @param size Size of the allocation in bytes (will be page-aligned)
 * @return Pointer to allocated struct vam_node on success, NULL if allocation failed
 *
 * This function attempts to allocate a specific address range. It searches for
 * a free block that contains the requested range and may split it as needed.
 * The address must be page-aligned or the function will trigger a BUG_ON.
 * Thread-safe: Uses internal mutex locking.
 */
struct vam_node *vam_alloc_at(struct vam_root *root, uint64_t addr, uint64_t size)
{
	struct vam_node *alloc_node = NULL;
	oal_mutex_lock(&root->lock);
	struct rb_node *node = root->tree.rb_node;

	OAL_BUG_ON(addr & (PAGE_SIZE - 1));
	size = ALIGN(size, PAGE_SIZE);
	while (node != NULL) {
		struct vam_node *vamnode = oal_container_of(node, struct vam_node, rbnode);

		if (vamnode->addr <= addr && vamnode->addr + vamnode->size >= addr + size) {
			struct vam_node *newnode = NULL;
			struct vam_node *backnode = NULL;
			uint64_t frontsize = 0;

			if (addr != vamnode->addr) {
				newnode = oal_malloc(sizeof(struct vam_node));
				if (newnode == NULL) {
					ERR("iegd vam_alloc_at: Memory allocation failed\n");
					goto out_unlock;
				}
				frontsize = addr - vamnode->addr;
			}

			if (addr + size < vamnode->addr + vamnode->size) {
				backnode = oal_malloc(sizeof(struct vam_node));
				if (backnode == NULL) {
					if (newnode != NULL) {
						oal_free(newnode);
					}
					ERR("iegd vam_alloc_at: Memory allocation failed\n");
					goto out_unlock;
				}
				vam_node_init(backnode, addr + size, vamnode->size - frontsize - size);
			}

			if (newnode == NULL) {
				oal_rb_erase(&vamnode->rbnode, &root->tree);
				newnode = vamnode;
			} else {
				vam_node_set_size(vamnode, frontsize);
			}

			if (backnode != NULL) {
				oal_rb_add(&backnode->rbnode, &root->tree, vam_less);
			}

			vam_node_init(newnode, addr, size);
			alloc_node = newnode;
			goto out_unlock;
		}

		node = (vamnode->addr > addr) ? node->rb_left : node->rb_right;
	}
	DBG("iegd vam_alloc_at: No suitable free block found\n");
out_unlock:
	oal_mutex_unlock(&root->lock);
	return alloc_node;
}

/**
 * @brief Free a previously allocated virtual address range
 * @param root Pointer to the VAM root structure
 * @param node Pointer to the struct vam_node to free (can be NULL)
 *
 * This function returns an allocated address range back to the free pool.
 * It attempts to merge the freed block with adjacent free blocks to reduce
 * fragmentation. If node is NULL, the function returns without doing anything.
 * Thread-safe: Uses internal mutex locking.
 */
void vam_free(struct vam_root *root, struct vam_node *node)
{
	if (node == NULL) {
		return;
	}

	oal_mutex_lock(&root->lock);
	struct rb_node **link = &root->tree.rb_node;
	struct rb_node *parent = NULL;
	struct vam_node *prev = NULL;
	struct vam_node *next = NULL;

	while (*link) {
		parent = *link;
		struct vam_node *this = oal_container_of(parent, struct vam_node, rbnode);

		if (node->addr < this->addr) {
			next = this;
			link = &parent->rb_left;
		} else {
			prev = this;
			link = &parent->rb_right;
		}
	}

	bool merged_prev = (prev != NULL && prev->addr + prev->size == node->addr);
	bool merged_next = (next != NULL && node->addr + node->size == next->addr);

	if (merged_prev && merged_next) {
		vam_node_set_size(prev, prev->size + node->size + next->size);
		oal_rb_erase(&next->rbnode, &root->tree);
		oal_free(next);
		oal_free(node);
	} else if (merged_prev) {
		vam_node_set_size(prev, prev->size + node->size);
		oal_free(node);
	} else if (merged_next) {
		vam_node_set_addr(next, node->addr);
		vam_node_set_size(next, next->size + node->size);
		oal_free(node);
	} else {
		oal_rb_add(&node->rbnode, &root->tree, vam_less);
	}
	oal_mutex_unlock(&root->lock);
}
