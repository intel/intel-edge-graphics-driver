/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_LRC_PLATFORM_H
#define HAL_LRC_PLATFORM_H

#include "oal.h"
#include "iegd_ioctl.h"

/*
 * Encoding for the per-platform LRC register-state offset tables. Each byte is
 * a command (NOP / LRI group header) or a register offset; set_offsets() in
 * lrc.c is the decoder. These tables mirror the HW-defined context-image
 * layout, so register positions must match what the hardware saves/restores.
 * The macros expand at the tables' definition sites (lrc_ptl.c / lrc_tgl.c),
 * which include oal.h for BIT()/OAL_BUILD_BUG_ON_ZERO().
 */
#define NOP(x) (BIT(7) | (x))
#define LRI(count, flags) ((flags) << 6 | (count) | OAL_BUILD_BUG_ON_ZERO((count) >= BIT(6)))
#define POSTED BIT(0)
#define REG(x) (((x) >> 2) | OAL_BUILD_BUG_ON_ZERO((x) >= 0x200))
#define REG16(x) (((x) >> 9) | BIT(7) | OAL_BUILD_BUG_ON_ZERO((x) >= 0x10000)), (((x) >> 2) & 0x7f)
#define END 0

/**
 * struct iegd_lrc_ops - Platform-specific LRC operations
 * @reg_offsets: Return the register-state offset table for @class (RENDER or
 *               BLITTER), or NULL if the engine class is unsupported.
 * @context_size: Return the full LRC context size for @class, including HWSP.
 * @engine_state_size: Return the GuC engine-state size for @class, excluding
 *                     the HWSP and saved register state.
 * @mi_mode_value_slot: Return the MI_MODE value slot for @class, or -1 if that
 *                      engine context layout does not contain MI_MODE.
 */
struct iegd_lrc_ops
{
	const u8 *(*reg_offsets)(enum iegd_engine_class class);
	u32 (*context_size)(enum iegd_engine_class class);
	u32 (*engine_state_size)(enum iegd_engine_class class);
	int (*mi_mode_value_slot)(enum iegd_engine_class class);
};

#if IEGD_ENABLE_PTL
extern const struct iegd_lrc_ops iegd_lrc_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_lrc_ops iegd_lrc_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* HAL_LRC_PLATFORM_H */
