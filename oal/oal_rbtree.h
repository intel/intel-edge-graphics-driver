/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#ifndef OAL_RBTREE_H
#define OAL_RBTREE_H
#include <linux/rbtree_types.h>
#include <linux/rbtree.h>

#define oal_rb_add rb_add
#define oal_rb_erase rb_erase
#define oal_rb_entry rb_entry
#define oal_rb_first rb_first
#define oal_rb_last rb_last
#define oal_rb_next rb_next
#define oal_rb_prev rb_prev
#define oal_rbtree_postorder_for_each_entry_safe rbtree_postorder_for_each_entry_safe

#endif