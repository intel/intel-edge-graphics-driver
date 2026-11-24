/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _GGTT_PLATFORM_H_
#define _GGTT_PLATFORM_H_

#include "iegd_types.h"

struct iegd_device;

/**
 * struct iegd_ggtt_ops - Platform-specific GGTT operations
 * @encode: Encode a GGTT PTE for the platform
 * @invalidate_tlb: Trigger a GGTT TLB invalidation; return nonzero on failure
 */
struct iegd_ggtt_ops
{
	u64 (*encode)(u64 addr, bool is_wc, bool is_compressed);
	int (*invalidate_tlb)(struct iegd_device *dev);
};

#if IEGD_ENABLE_PTL
extern const struct iegd_ggtt_ops iegd_ggtt_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_ggtt_ops iegd_ggtt_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _GGTT_PLATFORM_H_ */