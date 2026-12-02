/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "ppgtt_platform.h"
#include "ppgtt.h"
#include "oal.h"
#include "iegd.h"

/**
 * @brief Encode a Xe2 (PTL/WCL) PPGTT directory/PML4 entry.
 *
 * xe2_pat_table[] orders WB at PAT index 2 and UC at index 3.
 */
static u64 ppgtt_encode_pte_xe2(u64 addr, bool is_wc) { return encode_leaf_pte(addr, is_wc ? 3 : 2); }

static bool ppgtt_leaf_pat_index_xe2(bool is_wc, bool is_compressed, u32 *pat_index)
{
	if (!pat_index) {
		return false;
	}
	if (is_compressed) {
		*pat_index = is_wc ? 12 : 9;
	} else {
		*pat_index = is_wc ? 3 : 2;
	}
	return true;
}

static bool ppgtt_bind_pat_index_valid_xe2(u32 pat_index, bool is_wc, bool is_compressed)
{
	if (is_compressed) {
		return pat_index == 9 || pat_index == 11 || pat_index == 12;
	}
	if (is_wc) {
		return pat_index == 0 || pat_index == 3 || pat_index == 6;
	}
	return pat_index == 1 || pat_index == 2 || pat_index == 4 || pat_index == 5;
}

/**
 * @brief Allocate and initialize the Xe2 PPGTT root (PML5) page
 * @param ppgtt Pointer to the PPGTT structure (pt_root.pd must already be set)
 * @return true on success, false on failure
 *
 * Xe2 uses 5-level paging: an extra root page sits above the PML4. Allocates a
 * single page for it, marks it write-combining (WC), DMA-maps it, and vmaps it
 * with WC semantics. The first entry (root[0]) is programmed with the PML4 DMA
 * address. The resulting root_dma_addr is written into the context image PTBP
 * registers.
 */
static bool ppgtt_root_page_init_xe2(struct iegd_ppgtt *ppgtt)
{
	u64 *root = NULL;
	struct page_table_root *pt_root = &ppgtt->pt_root;

	pt_root->root_page = oal_alloc_page(GFP_KERNEL);
	if (!pt_root->root_page) {
		ERR("iegd ppgtt: Failed to allocate page for PPGTT root\n");
		return false;
	}

	if (oal_set_pages_array_wc(&pt_root->root_page, 1)) {
		ERR("iegd ppgtt: Failed to set PPGTT root page cache attribute to WC\n");
		goto err_set_wc;
	}

	pt_root->root_dma_addr = oal_dma_map_page(PPGTT_TO_DEV(ppgtt), pt_root->root_page, 0, PAGE_SIZE, DMA_TO_DEVICE);
	if (oal_dma_mapping_error(PPGTT_TO_DEV(ppgtt), pt_root->root_dma_addr)) {
		ERR("iegd ppgtt: Failed to map PPGTT root page for DMA\n");
		goto err_dma_map;
	}

	root = oal_vmap(&pt_root->root_page, 1, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	if (!root) {
		ERR("iegd ppgtt: Failed to vmap PPGTT root page\n");
		goto err_vmap;
	}
	memset(root, 0, PAGE_SIZE);
	root[0] = ppgtt_encode_pte_xe2(ppgtt_pml4_dma_addr(ppgtt), true);
	oal_vunmap(root);

	oal_wmb();

	return true;
err_vmap:
	oal_dma_unmap_page(PPGTT_TO_DEV(ppgtt), pt_root->root_dma_addr, PAGE_SIZE, DMA_TO_DEVICE);
err_dma_map:
	oal_set_pages_array_wb(&pt_root->root_page, 1);
err_set_wc:
	oal___free_page(pt_root->root_page);
	return false;
}

/**
 * @brief Tear down the Xe2 PPGTT root page
 * @param ppgtt Pointer to the PPGTT structure
 *
 * Unmaps the root page DMA mapping, restores the page cache attributes from WC
 * back to WB, and frees the page. Must be called before the PML4 page directory
 * is freed.
 */
static void ppgtt_root_page_fini_xe2(struct iegd_ppgtt *ppgtt)
{
	struct page_table_root *pt_root = &ppgtt->pt_root;

	oal_dma_unmap_page(PPGTT_TO_DEV(ppgtt), pt_root->root_dma_addr, PAGE_SIZE, DMA_TO_DEVICE);
	oal_set_pages_array_wb(&pt_root->root_page, 1);
	oal___free_page(pt_root->root_page);
	oal_wmb();
}

/**
 * @brief Return the Xe2 context-image root descriptor.
 *
 * Encodes root_dma_addr with pat_index=3 (XE_CACHE_NONE / UC on Xe2) so the
 * hardware page-table walker reads the root page directly from DRAM without
 * caching, matching the WC write path used by root_page_init(). Hardware checks
 * the PRESENT bit (bit 0) to validate the pointer.
 */
static u64 ppgtt_get_descriptor_xe2(struct iegd_ppgtt *ppgtt)
{
	return ppgtt_encode_pte_xe2(ppgtt->pt_root.root_dma_addr, true);
}

const struct iegd_ppgtt_ops iegd_ppgtt_ptl_ops = {
	.encode_pte = ppgtt_encode_pte_xe2,
	.leaf_pat_index = ppgtt_leaf_pat_index_xe2,
	.bind_pat_index_valid = ppgtt_bind_pat_index_valid_xe2,
	.root_page_init = ppgtt_root_page_init_xe2,
	.root_page_fini = ppgtt_root_page_fini_xe2,
	.get_descriptor = ppgtt_get_descriptor_xe2,
};
