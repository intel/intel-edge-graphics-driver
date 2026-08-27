/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "regs/xe_guc_regs.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "file_priv.h"
#include "buffer.h"

#define GGTT_GSM_OFFSET SZ_8M
#define IEGD_GGTT_TOP 0xFEE00000 /* ~4040MB */
#define WOPCM_SIZE SZ_2M

#define IEGD_GGTT_PAGE_PRESENT 1ULL
#define IEGD_GGTT_PTE_PAT0 (1ULL << 52)
#define IEGD_GGTT_PTE_PAT1 (1ULL << 53)
/* Xe2+ extends the GGTT PAT index to 4 bits (indices 0..15) via bits 62,63. */
#define IEGD_GGTT_PTE_PAT2 (1ULL << 62)
#define IEGD_GGTT_PTE_PAT3 (1ULL << 63)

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
	oal_atomic_set(&ggtt->tlb_invalidation, 0);
	ggtt->dev = dev;
	return true;
}

/**
 * @brief Encode a DMA address into a GGTT page table entry (PTE)
 * @param addr DMA address to encode
 * @param is_wc true for write-combined, false for write-back
 * @param is_compressed true if the BO is flat-CCS compressed (selects a
 *        COMP_EN PAT so the display engine decompresses on read)
 * @return Encoded PTE value with PAT bits and present flag
 *
 * Cache mode selection (mirrors PPGTT choice in hal/ppgtt.c bind_commit):
 * - is_compressed + is_wc:  PAT index 12 (WC + COMP_EN): PAT2 + PAT3 = 0b1100
 * - is_compressed + !is_wc: PAT index 9  (WB + COMP_EN): PAT0 + PAT3 = 0b1001
 * - is_wc only:            PAT index 3  (UC, non-coherent): PAT0 + PAT1
 * - !is_wc:                PAT index 2  (WB, 2-way coherent): PAT1
 */
u64 ggtt_encode(u64 addr, bool is_wc, bool is_compressed)
{
	u64 pte = addr & PAGE_MASK;
	if (is_compressed && is_wc) {
		/* pat_index=12 on Xe2 (WC + COMP_EN): PAT2 + PAT3 = 0b1100 */
		pte |= IEGD_GGTT_PTE_PAT2 | IEGD_GGTT_PTE_PAT3;
	} else if (is_compressed) {
		/* pat_index=9 on Xe2 (WB + COMP_EN): PAT0 + PAT3 = 0b1001 */
		pte |= IEGD_GGTT_PTE_PAT0 | IEGD_GGTT_PTE_PAT3;
	} else if (is_wc) {
		/* pat_index=3 (UC on Xe2): PAT0 + PAT1 */
		pte |= IEGD_GGTT_PTE_PAT0 | IEGD_GGTT_PTE_PAT1;
	} else {
		/* pat_index=2 (WB on Xe2): PAT1 only */
		pte |= IEGD_GGTT_PTE_PAT1;
	}
	pte |= IEGD_GGTT_PAGE_PRESENT;
	return pte;
}

/**
 * @brief Clean up and destroy the GGTT
 * @param ggtt Pointer to the GGTT structure to clean up
 *
 * This function tears down the GGTT by releasing all VAM allocations.
 * All GPU virtual address space managed by the GGTT will be freed.
 */
void ggtt_fini(struct iegd_ggtt *ggtt) { vam_fini(&ggtt->vam); }

/**
 * @brief Bind a buffer to the GGTT
 * @param ggtt Pointer to the GGTT structure
 * @param buffer Pointer to the buffer to bind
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
	struct iegd_buffer *buffer;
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
			ggtt_encode(dma_addr, context->buffer->is_wc, context->buffer->is_compressed);
		dma_addr += PAGE_SIZE;
		context->ggtt_index++;
		context->pages_written++;
	}

	return 0;
}

bool ggtt_bind(struct iegd_ggtt *ggtt, struct iegd_buffer *buffer)
{
	u32 start_index = BUFFER_GGTT_ADDR(buffer) / PAGE_SIZE;
	u32 total_pages = BUFFER_PAGES(buffer);
	struct ggtt_bind_segment_context context = {
		.ggtt = ggtt,
		.buffer = buffer,
		.ggtt_index = start_index,
		.total_pages = total_pages,
	};
	int ret = 0;

	ret = oal_sg_table_for_each_dma_segment(buffer->sg_table, ggtt_bind_segment, &context);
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
 * @param buffer Pointer to the buffer to unbind
 *
 * This function unbinds a buffer from the GGTT by clearing its page table
 * entries in the GSM. The GPU virtual address mappings are removed by zeroing
 * the corresponding GGTT entries. After unbinding, the GPU cannot access the
 * buffer through the GGTT.
 *
 * Caller must ensure buffer has a valid ggtt_vam_node.
 */
void ggtt_unbind(struct iegd_ggtt *ggtt, struct iegd_buffer *buffer)
{
	u32 num_pages = 0;
	u32 ggtt_index = BUFFER_GGTT_ADDR(buffer) / PAGE_SIZE;

	for (num_pages = BUFFER_PAGES(buffer); num_pages > 0; num_pages--) {
		ggtt->gsm[ggtt_index++] = 0;
	}
}

/**
 * @brief Invalidate all GGTT TLB entries if any PTEs have been modified
 * @param ggtt Pointer to the GGTT structure
 *
 * Checks the pending invalidation flag (set by ggtt_bind() and on probe
 * by ggtt_init()'s scrub) and, if set, issues a full GGTT TLB invalidation.
 * On Xe2+ (graphics IP version >= 20) this drives the GUC_GGTT_TLB_INV_DESC0/DESC1
 * descriptor pair (the legacy GUC_TLB_INV_CR at 0xcee8 is a
 * silent no-op on this generation).  A write memory barrier ensures all
 * prior PTE writes are visible in the GSM before the invalidation fires.
 * Polls DESC0.VALID for hardware completion with a 100 us timeout.
 *
 * Call this before any GPU access to GGTT-mapped buffers (e.g., batch
 * submission, display scan-out, blitter operations) to ensure the GPU sees
 * up-to-date GGTT translations. Safe to call unconditionally — returns
 * immediately if no PTEs have changed since the last invalidation.
 *
 * Caller must ensure the GT is powered on (RC6 disabled) before calling.
 * The TLB invalidation hardware is part of the GT and cannot process
 * requests while the GT is power-gated.
 */
void ggtt_invalidate_tlb(struct iegd_ggtt *ggtt)
{
	struct iegd_device *dev = ggtt->dev;
	int timeout_us = 100;

	if (oal_atomic_xchg(&ggtt->tlb_invalidation, 0) == 0) {
		return;
	}

	oal_wmb(); /* ensure PTE writes are visible before invalidation */

	/*
	 * Drive the Xe2+ descriptor-pair register interface.  The legacy
	 * GUC_TLB_INV_CR (0xcee8) is unwired on this generation — writes are
	 * accepted and the bit self-clears, but no TLB flush actually happens,
	 * which leaves engine TLBs (notably BCS) serving stale GGTT translations
	 * across rebinds.  Sequence per xe: write DESC1.INVALIDATE first, then
	 * DESC0.VALID to fire; HW clears DESC0.VALID when the invalidation is
	 * complete.
	 */
	mmio_write32(dev->mmio_base, GUC_GGTT_TLB_INV_DESC1, GUC_GGTT_TLB_INV_DESC1_INVALIDATE);
	mmio_write32(dev->mmio_base, GUC_GGTT_TLB_INV_DESC0, GUC_GGTT_TLB_INV_DESC0_VALID);

	while (mmio_read32(dev->mmio_base, GUC_GGTT_TLB_INV_DESC0) & GUC_GGTT_TLB_INV_DESC0_VALID) {
		if (--timeout_us == 0) {
			DBG("GGTT TLB invalidation timed out\n");
			break;
		}
		oal_udelay(1);
	}
}
