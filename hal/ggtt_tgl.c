/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "ggtt_platform.h"
#include "oal.h"
#include "iegd.h"
#include "regs/cmn_guc_regs.h"

#define GEN12_GGTT_PTE_PRESENT 1ULL

/**
 * @brief Encode a TGL Gen12 GGTT PTE.
 * @param addr DMA address of the page to map.
 * @param is_wc Cache-policy request; ignored by the Gen12 GGTT format.
 * @param is_compressed Compression request; ignored by the Gen12 GGTT format.
 * @return Page-aligned address with the present bit set.
 *
 * TGL GGTT PTEs contain the page-aligned address and present bit. The
 * cache and compression arguments do not map to TGL GGTT PTE fields.
 */
static u64 ggtt_encode_tgl(u64 addr, bool is_wc, bool is_compressed)
{
	(void)is_wc;
	(void)is_compressed;

	return (addr & ~0xfffULL) | GEN12_GGTT_PTE_PRESENT;
}

/**
 * ggtt_invalidate_tlb_tgl - Request a Gen12 GGTT TLB invalidation
 * @dev: Device providing the Gen12 GuC invalidation register
 *
 * Return: 0 after issuing the request; hardware exposes no completion bit.
 */
static int ggtt_invalidate_tlb_tgl(struct iegd_device *dev)
{
	/*
	 * Gen12 invalidates the GGTT TLB by writing bit 0 of GUC_TLB_INV_CR.
	 * Unlike the Xe2 descriptor interface, this path has no completion bit
	 * to poll; this is the sequence used by i915 for graphics IP 12-19.
	 */
	mmio_write32(dev->mmio_base, GUC_TLB_INV_CR, GUC_TLB_INV_CR_INVALIDATE);
	return 0;
}

const struct iegd_ggtt_ops iegd_ggtt_tgl_ops = {
	.encode = ggtt_encode_tgl,
	.invalidate_tlb = ggtt_invalidate_tlb_tgl,
};
