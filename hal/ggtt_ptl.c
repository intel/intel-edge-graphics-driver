/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "ggtt_platform.h"
#include "oal.h"
#include "iegd.h"
#include "regs/cmn_guc_regs.h"

#define XE2_GGTT_PTE_PRESENT 1ULL
#define XE2_GGTT_PTE_PAT0 (1ULL << 52)
#define XE2_GGTT_PTE_PAT1 (1ULL << 53)
#define XE2_GGTT_PTE_PAT2 (1ULL << 62)
#define XE2_GGTT_PTE_PAT3 (1ULL << 63)

/**
 * ggtt_encode_xe2 - Encode a Xe2 GGTT entry with cache and compression attributes
 * @addr: DMA address of the page to map
 * @is_wc: Select write-combining rather than the default cache policy
 * @is_compressed: Select a compression-capable PAT entry
 *
 * Return: Page-aligned address, encoded PAT index, and present bit.
 */
static u64 ggtt_encode_xe2(u64 addr, bool is_wc, bool is_compressed)
{
	u64 pte = addr & ~0xfffULL;

	if (is_compressed && is_wc) {
		pte |= XE2_GGTT_PTE_PAT2 | XE2_GGTT_PTE_PAT3;
	} else if (is_compressed) {
		pte |= XE2_GGTT_PTE_PAT0 | XE2_GGTT_PTE_PAT3;
	} else if (is_wc) {
		pte |= XE2_GGTT_PTE_PAT0 | XE2_GGTT_PTE_PAT1;
	} else {
		pte |= XE2_GGTT_PTE_PAT1;
	}

	return pte | XE2_GGTT_PTE_PRESENT;
}

/**
 * ggtt_invalidate_tlb_xe2 - Submit a Xe2 GGTT TLB invalidation and await completion
 * @dev: Device providing the GuC invalidation descriptor registers
 *
 * Return: 0 when the valid bit clears, -ETIMEDOUT if it remains set.
 */
static int ggtt_invalidate_tlb_xe2(struct iegd_device *dev)
{
	int timeout_us = 100;

	mmio_write32(dev->mmio_base, GUC_GGTT_TLB_INV_DESC1, GUC_GGTT_TLB_INV_DESC1_INVALIDATE);
	mmio_write32(dev->mmio_base, GUC_GGTT_TLB_INV_DESC0, GUC_GGTT_TLB_INV_DESC0_VALID);

	while (mmio_read32(dev->mmio_base, GUC_GGTT_TLB_INV_DESC0) & GUC_GGTT_TLB_INV_DESC0_VALID) {
		if (--timeout_us == 0) {
			return -ETIMEDOUT;
		}
		oal_udelay(1);
	}

	return 0;
}

const struct iegd_ggtt_ops iegd_ggtt_ptl_ops = {
	.encode = ggtt_encode_xe2,
	.invalidate_tlb = ggtt_invalidate_tlb_xe2,
};
