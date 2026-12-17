/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "mocs_platform.h"
#include "device_platform.h"
#include "regs/cmn_gt_regs.h"
#include "regs/tgl_gt_regs.h"

/*
 * Gen12/TGL MOCS table — xe's gen12_mocs_desc (Bspec) plus entries 0 and 1
 * programmed as i915's tgl_mocs_table does (uncached).
 * Control values go to GLOBAL_MOCS (0x4000), L3 values to LNCFCMOCS (0xb020).
 * Undefined indices (16, 17, 24-47, 52-59) are programmed with the
 * workhorse entry 2 (WB), matching xe's unused_entries_index. Entry 3 (UC) is
 * what RING_CMD_CCTL selects for command-streamer reads and writes.
 */
struct gen12_mocs_entry
{
	u32 control;
	u16 l3;
	u16 used;
};

#define MOCS_ENT(idx, ctrl, l3cc) [idx] = {.control = (ctrl), .l3 = (l3cc), .used = 1}

static const struct gen12_mocs_entry gen12_mocs_table[GEN12_NUM_MOCS_ENTRIES] = {
	/* i915's TGL value for 0/1: uncached, so default-MOCS scanout writes bypass the LLC. */
	MOCS_ENT(0, LE_0_PAGETABLE | LE_TC_0_PAGETABLE, L3_1_UC),
	MOCS_ENT(1, LE_0_PAGETABLE | LE_TC_0_PAGETABLE, L3_1_UC),
	MOCS_ENT(2, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_3_WB),
	MOCS_ENT(3, LE_1_UC | LE_TC_1_LLC, L3_1_UC),
	MOCS_ENT(4, LE_1_UC | LE_TC_1_LLC, L3_3_WB),
	MOCS_ENT(5, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_1_UC),
	MOCS_ENT(6, LE_3_WB | LE_TC_1_LLC | LE_LRUM(1), L3_1_UC),
	MOCS_ENT(7, LE_3_WB | LE_TC_1_LLC | LE_LRUM(1), L3_3_WB),
	MOCS_ENT(8, LE_3_WB | LE_TC_1_LLC | LE_LRUM(2), L3_1_UC),
	MOCS_ENT(9, LE_3_WB | LE_TC_1_LLC | LE_LRUM(2), L3_3_WB),
	MOCS_ENT(10, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_AOM(1), L3_1_UC),
	MOCS_ENT(11, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_AOM(1), L3_3_WB),
	MOCS_ENT(12, LE_3_WB | LE_TC_1_LLC | LE_LRUM(1) | LE_AOM(1), L3_1_UC),
	MOCS_ENT(13, LE_3_WB | LE_TC_1_LLC | LE_LRUM(1) | LE_AOM(1), L3_3_WB),
	MOCS_ENT(14, LE_3_WB | LE_TC_1_LLC | LE_LRUM(2) | LE_AOM(1), L3_1_UC),
	MOCS_ENT(15, LE_3_WB | LE_TC_1_LLC | LE_LRUM(2) | LE_AOM(1), L3_3_WB),
	MOCS_ENT(18, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_SSE(3), L3_3_WB),
	MOCS_ENT(19, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_SCC(7), L3_3_WB),
	MOCS_ENT(20, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_SCC(3), L3_3_WB),
	MOCS_ENT(21, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_SCC(1), L3_3_WB),
	MOCS_ENT(22, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_RSC(1) | LE_SCC(3), L3_3_WB),
	MOCS_ENT(23, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3) | LE_RSC(1) | LE_SCC(7), L3_3_WB),
	MOCS_ENT(48, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_3_WB),
	MOCS_ENT(49, LE_1_UC | LE_TC_1_LLC, L3_3_WB),
	MOCS_ENT(50, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_1_UC),
	MOCS_ENT(51, LE_1_UC | LE_TC_1_LLC, L3_1_UC),
	MOCS_ENT(60, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_1_UC),
	MOCS_ENT(61, LE_1_UC | LE_TC_1_LLC, L3_3_WB),
	MOCS_ENT(62, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_1_UC),
	MOCS_ENT(63, LE_3_WB | LE_TC_1_LLC | LE_LRUM(3), L3_1_UC),
};

/* Workhorse used to fill undefined slots (xe's unused_entries_index). */
#define GEN12_MOCS_UNUSED_INDEX 2

static u32 gen12_entry_control(u32 i)
{
	if (i < GEN12_NUM_MOCS_ENTRIES && gen12_mocs_table[i].used) {
		return gen12_mocs_table[i].control;
	}
	return gen12_mocs_table[GEN12_MOCS_UNUSED_INDEX].control;
}

static u16 gen12_entry_l3(u32 i)
{
	if (i < GEN12_NUM_MOCS_ENTRIES && gen12_mocs_table[i].used) {
		return gen12_mocs_table[i].l3;
	}
	return gen12_mocs_table[GEN12_MOCS_UNUSED_INDEX].l3;
}

/**
 * @brief Program the Gen12/TGL control (GLOBAL_MOCS) and L3 (LNCFCMOCS) banks.
 *
 * Unlike Xe2's single GLOBAL_MOCS bank, Gen12 also requires the L3 bank, which
 * packs two 16-bit entries per 32-bit register. TGL has no distinct media GT
 * MOCS programming, so @gt_type is unused.
 */
static void mocs_init_gen12(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	(void)gt_type;

	for (u32 i = 0; i < GEN12_NUM_MOCS_ENTRIES; i++) {
		mmio_write32(iegd_dev->mmio_base, GLOBAL_MOCS(i), gen12_entry_control(i));
	}

	/* L3 bank packs two 16-bit entries per 32-bit register. */
	for (u32 i = 0; i < (GEN12_NUM_MOCS_ENTRIES + 1) / 2; i++) {
		u32 entry_index = i * 2;
		u32 val = gen12_entry_l3(entry_index) | ((u32)gen12_entry_l3(entry_index + 1) << 16);
		mmio_write32(iegd_dev->mmio_base, XELP_LNCFCMOCS(i), val);
	}
}

const struct iegd_mocs_ops iegd_mocs_tgl_ops = {
	.init = mocs_init_gen12,
};
