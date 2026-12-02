/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Gen12 (TGL) LRC register-state context image layout.
 */
#include "oal.h"
#include "lrc_platform.h"

/* Shared Gen12 context-image head for the render (RCS) and copy (XCS) engines.
 * Distinct from Xe2: 13-register first group (no PRT_BB_STATE) and a different
 * LRI(9) set. Ported from xe's gen12 tables. */
#define GEN12_CTX_COMMON                                                                                               \
	NOP(1), LRI(13, POSTED), REG16(0x244), REG(0x034), REG(0x030), REG(0x038), REG(0x03c), REG(0x168), REG(0x140),     \
		REG(0x110), REG(0x1c0), REG(0x1c4), REG(0x1c8), REG(0x180), REG16(0x2b4),                                      \
                                                                                                                       \
		NOP(5), LRI(9, POSTED), REG16(0x3a8), REG16(0x28c), REG16(0x288), REG16(0x284), REG16(0x280), REG16(0x27c),    \
		REG16(0x278), REG16(0x274), REG16(0x270)

/* Gen12 render context image — common head plus the extended render-state tail
 * (not present on the copy engine). */
static const u8 gen12_rcs_offsets[] = {GEN12_CTX_COMMON,

									   LRI(3, POSTED),
									   REG(0x1b0),
									   REG16(0x5a8),
									   REG16(0x5ac),

									   NOP(6),
									   LRI(1, 0),
									   REG(0x0c8),
									   NOP(3 + 9 + 1),

									   LRI(51, POSTED),
									   REG16(0x588),
									   REG16(0x588),
									   REG16(0x588),
									   REG16(0x588),
									   REG16(0x588),
									   REG16(0x588),
									   REG(0x028),
									   REG(0x09c),
									   REG(0x0c0),
									   REG(0x178),
									   REG(0x17c),
									   REG16(0x358),
									   REG(0x170),
									   REG(0x150),
									   REG(0x154),
									   REG(0x158),
									   REG16(0x41c),
									   REG16(0x600),
									   REG16(0x604),
									   REG16(0x608),
									   REG16(0x60c),
									   REG16(0x610),
									   REG16(0x614),
									   REG16(0x618),
									   REG16(0x61c),
									   REG16(0x620),
									   REG16(0x624),
									   REG16(0x628),
									   REG16(0x62c),
									   REG16(0x630),
									   REG16(0x634),
									   REG16(0x638),
									   REG16(0x63c),
									   REG16(0x640),
									   REG16(0x644),
									   REG16(0x648),
									   REG16(0x64c),
									   REG16(0x650),
									   REG16(0x654),
									   REG16(0x658),
									   REG16(0x65c),
									   REG16(0x660),
									   REG16(0x664),
									   REG16(0x668),
									   REG16(0x66c),
									   REG16(0x670),
									   REG16(0x674),
									   REG16(0x678),
									   REG16(0x67c),
									   REG(0x068),
									   REG(0x084),
									   NOP(1),

									   END};

/* Gen12 XCS (copy/blitter) context image — just the common head. */
static const u8 gen12_xcs_offsets[] = {GEN12_CTX_COMMON,

									   END};

static const u8 *lrc_tgl_reg_offsets(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return gen12_rcs_offsets;
	case IEGD_ENGINE_CLASS_BLITTER:
		return gen12_xcs_offsets;
	default:
		return NULL;
	}
}

static u32 lrc_tgl_context_size(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return 14 * SZ_4K;
	case IEGD_ENGINE_CLASS_BLITTER:
		return 2 * SZ_4K;
	default:
		return 0;
	}
}

static u32 lrc_tgl_engine_state_size(enum iegd_engine_class class)
{
	u32 size = lrc_tgl_context_size(class);

	return size ? size - SZ_4K - (80 * sizeof(u32)) : 0;
}

static int lrc_tgl_mi_mode_value_slot(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return 0x61;
	case IEGD_ENGINE_CLASS_BLITTER:
	default:
		return -1;
	}
}

const struct iegd_lrc_ops iegd_lrc_tgl_ops = {
	.reg_offsets = lrc_tgl_reg_offsets,
	.context_size = lrc_tgl_context_size,
	.engine_state_size = lrc_tgl_engine_state_size,
	.mi_mode_value_slot = lrc_tgl_mi_mode_value_slot,
};
