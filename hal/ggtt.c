/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "regs/cmn_guc_regs.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "file_priv.h"
#include "buffer.h"
#include "ggtt_platform.h"

#define GGTT_GSM_OFFSET SZ_8M
#define IEGD_GGTT_TOP 0xFEE00000 /* ~4040MB */
#define WOPCM_SIZE SZ_2M

/**
 * @brief Initialize the Global Graphics Translation Table (GGTT)
 * @param dev Pointer to the IEGD device structure
 * @param ggtt Pointer to the GGTT structure to initialize
 * @return true on success, false on failure
 *
 * This function initializes the GGTT with a ~4040MB virtual address space.
 * It maps the GSM base address at MMIO offset 8MB, and initializes the VAM
 * starting at WOPCM_SIZE (2MB) up to ~4040MB. The GGTT provides system-wide
 * GPU memory management for kernel resources.
 */
bool ggtt_init(struct iegd_device *dev, struct iegd_ggtt *ggtt)
{
	ggtt->gsm = (u64 *)((char *)dev->mmio_base + GGTT_GSM_OFFSET);
	ggtt->size = IEGD_GGTT_TOP - WOPCM_SIZE;
	vam_init(&ggtt->vam, WOPCM_SIZE, ggtt->size);
	oal_mutex_init(&ggtt->invalidate_lock);
	oal_atomic_set(&ggtt->tlb_invalidation, 0);
	ggtt->dev = dev;
	return true;
}

/**
 * @brief Encode a DMA address into a platform-specific GGTT page table entry
 * @param ggtt Owning GGTT, used to select the platform entry format
 * @param addr DMA address to encode
 * @param is_wc true for write-combined, false for write-back
 * @param is_compressed true if the GPUVM is flat-CCS compressed
 * @return Encoded PTE value with cache attributes and present flag
 */
u64 ggtt_encode(const struct iegd_ggtt *ggtt, u64 addr, bool is_wc, bool is_compressed)
{
	return ggtt->dev->platform_desc->ggtt_ops->encode(addr, is_wc, is_compressed);
}

/**
 * @brief Clean up and destroy the GGTT
 * @param ggtt Pointer to the GGTT structure to clean up
 *
 * This function tears down the GGTT by releasing all VAM allocations.
 * All GPU virtual address space managed by the GGTT will be freed.
 */
void ggtt_fini(struct iegd_ggtt *ggtt)
{
	vam_fini(&ggtt->vam);
	oal_mutex_destroy(&ggtt->invalidate_lock);
}

/**
 * @brief Bind a buffer to the GGTT
 * @param ggtt Pointer to the GGTT structure
 * @param bo Pointer to the buffer to bind
 * @return true on success, false if the OAL DMA segment table cannot be traversed
 *
 * This function binds a buffer to the GGTT by mapping its DMA addresses
 * to GPU virtual addresses through the Graphics Stolen Memory (GSM) page tables.
 * The buffer must have a valid VAM node with an allocated GPU virtual address
 * and a valid DMA-mapped scatter/gather table.
 *
 * Caller must ensure buffer has a valid ggtt_vam_node and DMA-mapped SG table.
 */
struct ggtt_bind_segment_context
{
	struct iegd_ggtt *ggtt;
	struct iegd_buffer_object *bo;
	u32 ggtt_index;
	u32 total_pages;
	u32 pages_written;
};

static int ggtt_bind_segment(oal_dma_addr_t dma_addr, size_t len, void *data)
{
	struct ggtt_bind_segment_context *context = data;
	unsigned int page_count = len >> PAGE_SHIFT;
	unsigned int j = 0;

	if (context->pages_written > context->total_pages || page_count > context->total_pages - context->pages_written) {
		return -E2BIG;
	}

	OAL_WARN_ON(!IS_ALIGNED(len, PAGE_SIZE));
	for (; j < page_count; j++) {
		context->ggtt->gsm[context->ggtt_index] =
			ggtt_encode(context->ggtt, dma_addr, context->bo->is_wc, context->bo->is_compressed);
		dma_addr += PAGE_SIZE;
		context->ggtt_index++;
		context->pages_written++;
	}

	return 0;
}

bool ggtt_bind(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo)
{
	u32 start_index = BUFFER_GGTT_ADDR(bo) / PAGE_SIZE;
	u32 total_pages = BUFFER_PAGES(bo);
	struct ggtt_bind_segment_context context = {
		.ggtt = ggtt,
		.bo = bo,
		.ggtt_index = start_index,
		.total_pages = total_pages,
	};
	int ret = 0;

	ret = oal_sg_table_for_each_dma_segment(bo->sg_table, ggtt_bind_segment, &context);
	if (ret || context.pages_written != total_pages) {
		while (context.ggtt_index > start_index) {
			context.ggtt->gsm[--context.ggtt_index] = 0;
		}
		return false;
	}

	oal_atomic_set(&ggtt->tlb_invalidation, 1);
	return true;
}

/**
 * @brief Unbind a buffer from the GGTT
 * @param ggtt Pointer to the GGTT structure
 * @param bo Pointer to the buffer to unbind
 *
 * This function unbinds a buffer from the GGTT by clearing its page table
 * entries in the GSM. The GPU virtual address mappings are removed by zeroing
 * the corresponding GGTT entries. After unbinding, the GPU cannot access the
 * buffer through the GGTT.
 *
 * Caller must ensure buffer has a valid ggtt_vam_node.
 */
void ggtt_unbind(struct iegd_ggtt *ggtt, struct iegd_buffer_object *bo)
{
	u32 num_pages = 0;
	u32 ggtt_index = BUFFER_GGTT_ADDR(bo) / PAGE_SIZE;

	for (num_pages = BUFFER_PAGES(bo); num_pages > 0; num_pages--) {
		ggtt->gsm[ggtt_index++] = 0;
	}
}

/**
 * @brief Invalidate all GGTT TLB entries if any PTEs have been modified
 * @param ggtt Pointer to the GGTT structure
 *
 * Checks the pending invalidation flag (set by ggtt_bind() and reset
 * recovery) and, if set, dispatches a full GGTT TLB
 * invalidation through the platform operations. Xe2 uses the GuC descriptor
 * pair and polls for completion; Gen12 uses GUC_TLB_INV_CR. A write memory
 * barrier ensures prior PTE writes are visible in the GSM before invalidation.
 *
 * Call this before any GPU access to GGTT-mapped buffers (e.g., batch
 * submission, display scan-out, blitter operations) to ensure the GPU sees
 * up-to-date GGTT translations. Safe to call unconditionally — returns
 * without touching hardware if no invalidation is pending. May sleep while
 * waiting for another caller's invalidation or acquiring forcewake.
 *
 * i915 handles the required GT wake/PM transition in the invalidate path, so
 * the helper takes the forcewake lock itself rather than relying on every
 * caller to have done a GT bring-up first. Forcewake is only taken when an
 * invalidation is pending; if it cannot be acquired the request stays pending.
 * Backend failures also leave the request pending. Callers must not use the
 * mapping until invalidation succeeds.
 * A GGTT-wide mutex covers the pending check through hardware completion so
 * concurrent callers cannot mistake an in-progress flush for a completed one.
 * New pending requests raised during the flush are preserved.
 *
 * @return 0 if no invalidation is pending or the backend succeeds, otherwise
 * the negative forcewake or backend error.
 */
int ggtt_invalidate_tlb(struct iegd_ggtt *ggtt)
{
	struct iegd_device *dev = ggtt->dev;
	int ret = 0;

	oal_mutex_lock(&ggtt->invalidate_lock);
	if (oal_atomic_xchg(&ggtt->tlb_invalidation, 0) == 0) {
		goto out_unlock;
	}

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		ERR("GGTT TLB invalidation failed to acquire GT forcewake: %d\n", ret);
		oal_atomic_set(&ggtt->tlb_invalidation, 1);
		goto out_unlock;
	}

	oal_wmb(); /* ensure PTE writes are visible before invalidation */

	ret = dev->platform_desc->ggtt_ops->invalidate_tlb(dev);
	if (ret) {
		ERR("GGTT TLB invalidation failed: %d; retry required\n", ret);
		oal_atomic_set(&ggtt->tlb_invalidation, 1);
	}

	force_wake_put(dev, XE_GT_TYPE_MAIN);
out_unlock:
	oal_mutex_unlock(&ggtt->invalidate_lock);
	return ret;
}
