/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Xe2 (PTL/WCL) LRC register-state context image layout.
 */
#include "oal.h"
#include "lrc_platform.h"

#define XE2_CTX_COMMON                                                                                                 \
	NOP(1),				 /* [0x00] */                                                                                  \
		LRI(15, POSTED), /* [0x01] */                                                                                  \
		REG16(0x244),	 /* [0x02] CTXT_SR_CTL */                                                                      \
		REG(0x034),		 /* [0x04] RING_BUFFER_HEAD */                                                                 \
		REG(0x030),		 /* [0x06] RING_BUFFER_TAIL */                                                                 \
		REG(0x038),		 /* [0x08] RING_BUFFER_START */                                                                \
		REG(0x03c),		 /* [0x0a] RING_BUFFER_CONTROL */                                                              \
		REG(0x168),		 /* [0x0c] BB_ADDR_UDW */                                                                      \
		REG(0x140),		 /* [0x0e] BB_ADDR */                                                                          \
		REG(0x110),		 /* [0x10] BB_STATE */                                                                         \
		REG(0x1c0),		 /* [0x12] BB_PER_CTX_PTR */                                                                   \
		REG(0x1c4),		 /* [0x14] RCS_INDIRECT_CTX */                                                                 \
		REG(0x1c8),		 /* [0x16] RCS_INDIRECT_CTX_OFFSET */                                                          \
		REG(0x180),		 /* [0x18] CCID */                                                                             \
		REG16(0x2b4),	 /* [0x1a] SEMAPHORE_TOKEN */                                                                  \
		REG(0x120),		 /* [0x1c] PRT_BB_STATE */                                                                     \
		REG(0x124),		 /* [0x1e] PRT_BB_STATE_UDW */                                                                 \
                                                                                                                       \
		NOP(1),			/* [0x20] */                                                                                   \
		LRI(9, POSTED), /* [0x21] */                                                                                   \
		REG16(0x3a8),	/* [0x22] CTX_TIMESTAMP */                                                                     \
		REG16(0x3ac),	/* [0x24] CTX_TIMESTAMP_UDW */                                                                 \
		REG(0x108),		/* [0x26] INDIRECT_RING_STATE */                                                               \
		REG16(0x284),	/* [0x28] dummy reg */                                                                         \
		REG16(0x280),	/* [0x2a] CS_ACC_CTR_THOLD */                                                                  \
		REG16(0x27c),	/* [0x2c] CS_CTX_SYS_PASID */                                                                  \
		REG16(0x278),	/* [0x2e] CS_CTX_ASID */                                                                       \
		REG16(0x274),	/* [0x30] PTBP_UDW */                                                                          \
		REG16(0x270)	/* [0x32] PTBP_LDW */

static const u8 xe2_rcs_offsets[] = {XE2_CTX_COMMON,

									 NOP(2),		 /* [0x34] */
									 LRI(2, POSTED), /* [0x36] */
									 REG16(0x5a8),	 /* [0x37] CONTEXT_SCHEDULING_ATTRIBUTES */
									 REG16(0x5ac),	 /* [0x39] PREEMPTION_STATUS */

									 NOP(6),	 /* [0x41] */
									 LRI(1, 0),	 /* [0x47] */
									 REG(0x0c8), /* [0x48] R_PWR_CLK_STATE */

									 END};

static const u8 xe2_bcs_offsets[] = {XE2_CTX_COMMON,

									 NOP(4 + 8 + 1), /* [0x34] */
									 LRI(2, POSTED), /* [0x41] */
									 REG16(0x200),	 /* [0x42] BCS_SWCTRL */
									 REG16(0x204),	 /* [0x44] BLIT_CCTL */

									 END};

static const u8 *lrc_ptl_reg_offsets(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return xe2_rcs_offsets;
	case IEGD_ENGINE_CLASS_BLITTER:
		return xe2_bcs_offsets;
	default:
		return NULL;
	}
}

static u32 lrc_ptl_context_size(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return 4 * SZ_4K;
	case IEGD_ENGINE_CLASS_BLITTER:
		return 2 * SZ_4K;
	default:
		return 0;
	}
}

static u32 lrc_ptl_engine_state_size(enum iegd_engine_class class)
{
	u32 size = lrc_ptl_context_size(class);

	return size ? size - SZ_4K - (96 * sizeof(u32)) : 0;
}

static int lrc_ptl_mi_mode_value_slot(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
	case IEGD_ENGINE_CLASS_BLITTER:
		return 0x71;
	default:
		return -1;
	}
}

const struct iegd_lrc_ops iegd_lrc_ptl_ops = {
	.reg_offsets = lrc_ptl_reg_offsets,
	.context_size = lrc_ptl_context_size,
	.engine_state_size = lrc_ptl_engine_state_size,
	.mi_mode_value_slot = lrc_ptl_mi_mode_value_slot,
};
