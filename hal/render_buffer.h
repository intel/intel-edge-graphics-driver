/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef HAL_RENDER_BUFFER_H
#define HAL_RENDER_BUFFER_H

#include "buffer.h"
#include "ppgtt.h"

/**
 * struct iegd_render_gpuvm - Render-only per-handle PPGTT binding state
 * @bind_lock: Serializes bind state and job-pin count changes
 * @bind_refcount: PPGTT bind reference count; actual bind/unbind happens on
 *   first bind (0->1) and last unbind (1->0)
 * @active_job_bind_count: In-flight GuC job pins; protected by @bind_lock
 * @pinned: Persistent PPGTT binding (IEGD_ALLOC_BIND): bound at allocation,
 *   unbound at CLOSE_GPUVM
 * @user_bound: Explicit BIND_GPUVM reference, released only by UNBIND
 * @ppgtt_vam_node: VA reservation for this binding
 * @ppgtt_vam: VAM root that owns @ppgtt_vam_node
 */
struct iegd_render_gpuvm
{
	oal_mutex_t bind_lock;
	int bind_refcount;
	int active_job_bind_count;
	bool pinned;
	bool user_bound;
	struct vam_node *ppgtt_vam_node;
	struct vam_root *ppgtt_vam;
};

bool bind_gpuvm_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_gpuvm *gpuvm);
void unbind_gpuvm_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_gpuvm *gpuvm);
/* Low-level PPGTT (un)bind helpers, shared by bind_gpuvm_to_ppgtt()/
 * unbind_gpuvm_from_ppgtt() and iegd_gpuvm_rebind() (buffer_bind.c). */
bool bind_buffer_to_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node,
						  int pat_index_override);
void unbind_buffer_from_ppgtt(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node);

#endif /* HAL_RENDER_BUFFER_H */