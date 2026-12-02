/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#ifndef HAL_PPGTT_H
#define HAL_PPGTT_H

#include "vam.h"

struct iegd_device;
struct iegd_buffer_object;
struct iegd_pd_node;

/*
 * PPGTT GPU virtual address space: 48 bits. The VAM allocates top-down from
 * IEGD_PPGTT_VA_SIZE, so handed-out addresses have the top (sign) bit set and
 * are sign-extended to canonical form before return to user mode (see
 * iegd_gpu_va_canonical()). Canonical form is required only by A64 stateless
 * shader access (verified on PTL/Xe2); fixed-function/MI paths mask bits
 * [63:48] and tolerate non-canonical VAs.
 */
#define IEGD_PPGTT_VA_BITS 48
#define IEGD_PPGTT_VA_SIZE (1ULL << IEGD_PPGTT_VA_BITS)

static inline u64 iegd_gpu_va_canonical(u64 addr)
{
	const unsigned int shift = 64 - IEGD_PPGTT_VA_BITS;

	return (u64)((s64)(addr << shift) >> shift);
}

static inline bool iegd_gpu_va_normalize(u64 canonical_addr, u64 *addr)
{
	u64 normalized = canonical_addr & (IEGD_PPGTT_VA_SIZE - 1);
	u64 sign_extended = iegd_gpu_va_canonical(normalized);

	if (canonical_addr != normalized && canonical_addr != sign_extended) {
		return false;
	}
	*addr = normalized;
	return true;
}

enum pd_layer
{
	LAYER_PT = 0,
	LAYER_PD = 1,
	LAYER_PDP = 2,
	LAYER_PGD = 3,
	LAYER_MAX = 4
};

/**
 * struct page_table_root - Top-level PPGTT page-table allocation state
 * @pd: Root page-directory node
 * @scratch_page: Shared scratch page used for unmapped entries
 * @scratch_dma_addr: DMA address of the scratch page
 * @scratch_vam: VAM node backing the scratch page
 * @root_page: Top-level PPGTT root page
 * @root_dma_addr: DMA address of the root page
 * @scratch_pde: Pre-encoded scratch PDE entries per layer
 */
struct page_table_root
{
	struct iegd_pd_node *pd;
	oal_page_t *scratch_page;
	oal_dma_addr_t scratch_dma_addr;
	struct vam_node *scratch_vam;
	oal_page_t *root_page;
	oal_dma_addr_t root_dma_addr;
	u64 scratch_pde[LAYER_MAX];
};

/**
 * struct iegd_ppgtt - Per-file page-table state
 * @vam: Virtual address manager for GPU virtual addresses
 * @size: PPGTT aperture size in bytes
 * @guard_vam: Reserved guard page straddling the VA sign bit; keeps any single
 *             allocation within one canonical half of the address space
 * @pt_root: Root page-table allocation state
 * @dev: Owning device
 * @dma_dev: DMA device used for mappings
 * @lock: Serializes PPGTT operations
 * @tlb_invalidation: Serializes TLB invalidation requests
 */
struct iegd_ppgtt
{
	struct vam_root vam;
	u64 size;
	struct vam_node *guard_vam;
	struct page_table_root pt_root;
	struct iegd_device *dev;
	oal_device_t *dma_dev;
	oal_mutex_t lock;
	oal_atomic_t tlb_invalidation;
};

#define PPGTT_TO_DEV(ppgtt) ((ppgtt)->dma_dev)

bool ppgtt_init(struct iegd_device *dev, struct iegd_ppgtt *ppgtt);
void ppgtt_fini(struct iegd_ppgtt *ppgtt);
bool ppgtt_bind(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node,
				int pat_index_override);
void ppgtt_unbind(struct iegd_ppgtt *ppgtt, struct iegd_buffer_object *bo, struct vam_node *ppgtt_vam_node);
u64 ppgtt_get_descriptor(struct iegd_ppgtt *ppgtt);
bool ppgtt_need_tlb_invalidation(struct iegd_ppgtt *ppgtt);

/* DMA address of the top-level PML4 page directory. The Xe2 root (PML5) page
 * points at it, and TGL loads it directly as the context descriptor. */
u64 ppgtt_pml4_dma_addr(const struct iegd_ppgtt *ppgtt);

#endif
