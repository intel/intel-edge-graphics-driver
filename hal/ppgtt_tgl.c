/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "ppgtt_platform.h"
#include "ppgtt.h"
#include "oal.h"
#include "iegd.h"
#include "device_platform.h"
#include "regs/tgl_gt_regs.h"

/**
 * @brief Encode a TGL (Gen12) PPGTT directory/PML4 entry.
 *
 * gen12_pat_table[] orders WB at PAT index 0 and WC at index 1, so TGL selects
 * the opposite indices from Xe2 for the same cache request.
 */
static u64 ppgtt_encode_pte_tgl(u64 addr, bool is_wc) { return encode_leaf_pte(addr, is_wc ? 1 : 0); }

static bool ppgtt_leaf_pat_index_tgl(bool is_wc, bool is_compressed, u32 *pat_index)
{
	if (!pat_index || is_compressed) {
		return false;
	}
	*pat_index = is_wc ? 1 : 0;
	return true;
}

static bool ppgtt_bind_pat_index_valid_tgl(u32 pat_index, bool is_wc, bool is_compressed)
{
	if (is_compressed || pat_index >= GEN12_PAT_TABLE_SIZE) {
		return false;
	}

	return gen12_pat_table[pat_index] == (is_wc ? GEN12_PAT_WC : GEN12_PAT_WB);
}

/*
 * TGL uses 4-level paging and loads the raw, page-aligned PML4 address directly
 * into the context PDP0 registers, so there is no extra root (PML5) page to
 * allocate or free.
 */
static bool ppgtt_root_page_init_tgl(struct iegd_ppgtt *ppgtt)
{
	(void)ppgtt;
	return true;
}

static void ppgtt_root_page_fini_tgl(struct iegd_ppgtt *ppgtt) { (void)ppgtt; }

/**
 * @brief Return the TGL context-image root descriptor.
 *
 * Gen12 loads the raw, page-aligned PML4 address into the context PDP0
 * registers — no PRESENT/RW/PAT bits.
 */
static u64 ppgtt_get_descriptor_tgl(struct iegd_ppgtt *ppgtt) { return ppgtt_pml4_dma_addr(ppgtt); }

const struct iegd_ppgtt_ops iegd_ppgtt_tgl_ops = {
	.encode_pte = ppgtt_encode_pte_tgl,
	.leaf_pat_index = ppgtt_leaf_pat_index_tgl,
	.bind_pat_index_valid = ppgtt_bind_pat_index_valid_tgl,
	.root_page_init = ppgtt_root_page_init_tgl,
	.root_page_fini = ppgtt_root_page_fini_tgl,
	.get_descriptor = ppgtt_get_descriptor_tgl,
};
