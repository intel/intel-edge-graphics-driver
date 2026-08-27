/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef VAM_H
#define VAM_H

/**
 * struct vam_node - One allocated or free VAM range
 * @rbnode: Red-black tree node
 * @addr: Range start address
 * @key: Tree ordering key alias for @addr
 * @size: Range size in bytes
 */
struct vam_node
{
	struct rb_node rbnode;
	union
	{
		uint64_t addr;
		uint64_t key;
	};
	uint64_t size;
};

/**
 * struct vam_root - Root of a virtual address manager tree
 * @tree: Red-black tree of ranges
 * @lock: Serializes tree updates
 */
struct vam_root
{
	struct rb_root tree;
	oal_mutex_t lock;
};

bool vam_init(struct vam_root *root, uint64_t addr, uint64_t size);
void vam_fini(struct vam_root *root);

struct vam_node *vam_alloc(struct vam_root *root, uint64_t size, uint64_t align);
struct vam_node *vam_alloc_at(struct vam_root *root, uint64_t addr, uint64_t size);
void vam_free(struct vam_root *root, struct vam_node *node);

#endif
