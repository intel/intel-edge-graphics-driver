/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _PPGTT_PLATFORM_H_
#define _PPGTT_PLATFORM_H_

#include "oal.h"

struct iegd_ppgtt;

/*
 * PPGTT PTE bit layout. The present/RW flags and the five scattered PAT-index
 * bit positions are shared across platforms; only the PAT index number differs
 * (encoded by each platform's encode_pte op).
 */
#define IEGD_PPGTT_PTE_PRESENT 1ULL
#define IEGD_PPGTT_PTE_RW 2ULL
#define IEGD_PPGTT_PTE_PAT0 (1ULL << 3)
#define IEGD_PPGTT_PTE_PAT1 (1ULL << 4)
#define IEGD_PPGTT_PTE_PAT2 (1ULL << 7)
#define IEGD_PPGTT_PTE_PAT3 (1ULL << 62)
#define IEGD_PPGTT_PTE_PAT4 (1ULL << 61)

/**
 * @brief Map a PAT index (0..31) into the scattered PPGTT PTE PAT bits.
 *
 * The 5-bit PAT index is spread across five non-contiguous bits in the PTE:
 *   idx bit 0 -> PTE bit 3  (PAT0)
 *   idx bit 1 -> PTE bit 4  (PAT1)
 *   idx bit 2 -> PTE bit 7  (PAT2)
 *   idx bit 3 -> PTE bit 62 (PAT3)
 *   idx bit 4 -> PTE bit 61 (PAT4)
 */
static inline u64 pat_index_to_pte_bits(u32 idx)
{
	u64 bits = 0;
	if (idx & (1U << 0)) {
		bits |= IEGD_PPGTT_PTE_PAT0;
	}
	if (idx & (1U << 1)) {
		bits |= IEGD_PPGTT_PTE_PAT1;
	}
	if (idx & (1U << 2)) {
		bits |= IEGD_PPGTT_PTE_PAT2;
	}
	if (idx & (1U << 3)) {
		bits |= IEGD_PPGTT_PTE_PAT3;
	}
	if (idx & (1U << 4)) {
		bits |= IEGD_PPGTT_PTE_PAT4;
	}
	return bits;
}

/**
 * @brief Encode a PPGTT entry with a caller-selected PAT index.
 *
 * Shared by every level of the page-table hierarchy and by both platforms;
 * the PTE format (present, R/W, and PAT-index bit positions) is identical,
 * only the PAT index numbers differ per platform.
 */
static inline u64 encode_leaf_pte(u64 addr, u32 pat_index)
{
	return (addr & PAGE_MASK) | IEGD_PPGTT_PTE_PRESENT | IEGD_PPGTT_PTE_RW | pat_index_to_pte_bits(pat_index);
}

/**
 * struct iegd_ppgtt_ops - Platform-specific PPGTT operations
 * @encode_pte: Encode a directory/PML4 entry for the platform's PAT layout
 * @leaf_pat_index: Select the leaf PTE PAT index for the buffer cache policy
 * @root_page_init: Allocate the context root page (no-op where the PML4 is the
 *                  context root); return true on success
 * @root_page_fini: Tear down the context root page (no-op where unused)
 * @get_descriptor: Return the root descriptor for context-image programming
 * @bind_pat_index_valid: Check that a bind-time PAT index matches a buffer's cache policy
 */
struct iegd_ppgtt_ops
{
	u64 (*encode_pte)(u64 addr, bool is_wc);
	bool (*leaf_pat_index)(bool is_wc, bool is_compressed, u32 *pat_index);
	bool (*bind_pat_index_valid)(u32 pat_index, bool is_wc, bool is_compressed);
	bool (*root_page_init)(struct iegd_ppgtt *ppgtt);
	void (*root_page_fini)(struct iegd_ppgtt *ppgtt);
	u64 (*get_descriptor)(struct iegd_ppgtt *ppgtt);
};

#if IEGD_ENABLE_PTL
extern const struct iegd_ppgtt_ops iegd_ppgtt_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_ppgtt_ops iegd_ppgtt_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _PPGTT_PLATFORM_H_ */
