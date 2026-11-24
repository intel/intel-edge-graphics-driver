/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#ifndef HAL_GGTT_H
#define HAL_GGTT_H

#include "vam.h"

struct iegd_device;

/**
 * struct iegd_ggtt - Global graphics translation table state
 * @vam: Address-space allocator for GGTT mappings
 * @gsm: CPU mapping of the GGTT-backed GSM aperture
 * @size: GGTT aperture size in bytes
 * @invalidate_lock: Serializes pending checks and hardware invalidation
 * @tlb_invalidation: Atomic pending flag set after GGTT mappings change
 * @dev: Owning device
 */
struct iegd_ggtt
{
	struct vam_root vam;
	u64 *gsm;
	u64 size;
	oal_mutex_t invalidate_lock;
	oal_atomic_t tlb_invalidation;
	struct iegd_device *dev;
};

#define GGTT_TO_DEV(ggtt) ((ggtt)->dev->pdev->dev)

struct iegd_buffer_object;

u64 ggtt_encode(const struct iegd_ggtt *ggtt, u64 addr, bool is_wc, bool is_compressed);
bool ggtt_init(struct iegd_device *dev, struct iegd_ggtt *ggtt);
void ggtt_fini(struct iegd_ggtt *ggtt);
bool ggtt_bind(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo);
void ggtt_unbind(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo);
int ggtt_invalidate_tlb(struct iegd_ggtt *ggtt);

#endif
