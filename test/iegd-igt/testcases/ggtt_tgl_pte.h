/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _IGT_GGTT_TGL_PTE_H_
#define _IGT_GGTT_TGL_PTE_H_

#include <stdbool.h>
#include <stdint.h>

/**
 * iegd_igt_encode_tgl_pte - Encode a userspace reference Gen12 GGTT entry
 * @addr: DMA address of the page to map
 * @is_wc: Cache-policy request; ignored by the Gen12 GGTT format
 * @is_compressed: Compression request; ignored by the Gen12 GGTT format
 *
 * This is a reference encoder for tests, not the driver implementation.
 *
 * Return: Page-aligned address with the present bit set.
 */
static inline uint64_t iegd_igt_encode_tgl_pte(uint64_t addr, bool is_wc, bool is_compressed)
{
	(void)is_wc;
	(void)is_compressed;

	return (addr & ~0xfffULL) | 1ULL;
}

#endif /* _IGT_GGTT_TGL_PTE_H_ */
