/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Common Display Register Definitions
 *
 * Registers in this file are used by the platform-independent display code
 * and are available whichever platform support is built. Registers that
 * only one platform defines stay in that platform's header, which this one
 * includes.
 */

#ifndef _CMN_DISPLAY_REGS_H_
#define _CMN_DISPLAY_REGS_H_

/* REG_* helpers and BIT() are defined by the common register definitions. */
#include "cmn_reg_defs.h"

/* DBUF (Display Buffer) Control Registers */
#define DBUF_CTL_S0 0x45008
#define DBUF_CTL_S1 0x44fe8

/* DBUF_CTL bits */
#define DBUF_POWER_REQUEST BIT(31)
#define DBUF_POWER_STATE BIT(30)

/* Power Well Control Registers */
#define PWR_WELL_CTL2 0x45404

/* Power well request/state bit helpers (HSW/Xe convention) */
#define PWR_WELL_CTL_REQ(pw_idx) BIT(((pw_idx) * 2) + 1)
#define PWR_WELL_CTL_STATE(pw_idx) BIT((pw_idx) * 2)

/* CDCLK_CTL (0x46000): base address only. Bit-level interpretation
 * (e.g. MDCLK source select) differs by platform generation. */
#define CDCLK_CTL 0x46000

/* CDCLK_PLL_ENABLE / BXT_DE_PLL_ENABLE (0x46070): base address only. */
#define CDCLK_PLL_ENABLE 0x46070

/*
 * Display Plane Registers
 */
#define _PLANE_BASE(pipe, plane) (0x70180 + ((pipe) * 0x1000) + ((plane) * 0x100))

#define PLANE_CTL(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x00)
#define PLANE_STRIDE(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x08)
#define PLANE_POS(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x0c)
#define PLANE_SIZE(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x10)
#define PLANE_SURF(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x1c)
#define PLANE_OFFSET(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x24)
#define PLANE_AUX_DIST(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x40)
#define PLANE_COLOR_CTL(pipe, plane) (_PLANE_BASE(pipe, plane) + 0x4c)
#define PLANE_WM_0(pipe, plane) (_PLANE_BASE(pipe, plane) + 0xc0)
#define PLANE_WM_N(pipe, plane, n) (_PLANE_BASE(pipe, plane) + 0xc0 + ((n) * 4))
#define PLANE_WM_TRANS(pipe, plane) (_PLANE_BASE(pipe, plane) + 0xe8)

/* Cursor watermarks (no cursor plane used; must be zeroed to disable) */
/* Levels are 4 bytes apart */
#define CUR_WM_N(pipe, n) (_PLANE_BASE(pipe, 0) - 0x40 + ((n) * 4))
#define CUR_WM_TRANS(pipe) (_PLANE_BASE(pipe, 0) - 0x18)

/* PLANE_CTL bits */
#define PLANE_ENABLE (1 << 31)
#define PLANE_FORMAT_XRGB8888 (4 << 24)
/* PLANE_CTL tiling mode bits [12:10] */
#define PLANE_TILING_NONE (0 << 10)
#define PLANE_TILING_X (1 << 10)
#define PLANE_TILING_4 (5 << 10) /* Tile-4 (XE_LPD+): 128B x 32 rows */
/* Flat-CCS render decompression: display engine reads compressed BO and
 * decompresses on-the-fly per PAT COMP_EN. Stable across Xe2/MTL/LNL/PTL. */
#define PLANE_CTL_RENDER_DECOMPRESSION_ENABLE (1 << 15)
#define PLANE_ALLOW_DB_STALL (1 << 3) /* AllowDbStall: stall DB updates — GOP always sets for active planes */

#define PLANE_COLOR_CTL_PLANE_GAMMA_DISABLE BIT(13) /* bypass plane gamma LUT */

#define PLANE_WM_EN REG_BIT(31)

/* Transcoder clock select registers (4-byte stride: A=0x46140, B=0x46144, C=0x46148, D=0x4614C) */
#define TRANS_CLK_SEL_A 0x46140

/* Compute TRANS_CLK_SEL register for any transcoder index (A–D) via 4-byte stride */
#define TRANS_CLK_SEL(trans) (TRANS_CLK_SEL_A + ((trans) * 4))

/* Transcoder clock select encoding */
#define TRANS_CLK_SEL_DISABLED (0x0 << 28)
#define TRANS_CLK_SEL_PORT(port) (((port) + 1) << 28)

/* DDI Buffer Registers */
#define DDI_BUF_ENABLE REG_BIT(31)

#define __MASKED_FIELD(mask, value) ((mask) << 16 | (value))
#define _MASKED_FIELD(mask, value)                                                                                     \
	({                                                                                                                 \
		if (__builtin_constant_p(mask))                                                                                \
			BUILD_BUG_ON_MSG(((mask) & 0xffff0000), "Incorrect mask");                                                 \
		if (__builtin_constant_p(value))                                                                               \
			BUILD_BUG_ON_MSG((value) & 0xffff0000, "Incorrect value");                                                 \
		if (__builtin_constant_p(mask) && __builtin_constant_p(value))                                                 \
			BUILD_BUG_ON_MSG((value) & ~(mask), "Incorrect value for mask");                                           \
		__MASKED_FIELD(mask, value);                                                                                   \
	})
#define _MASKED_BIT_ENABLE(a)                                                                                          \
	({                                                                                                                 \
		typeof(a) _a = (a);                                                                                            \
		_MASKED_FIELD(_a, _a);                                                                                         \
	})
#define _MASKED_BIT_DISABLE(a) (_MASKED_FIELD((a), 0))

/* Timeout for power well enable (in microseconds) */
#define POWER_WELL_TIMEOUT_US 1000

/* CX0 Message Bus Register Bases - Xe2/XELPDP */
/* These are the calculated base addresses for remapped ports on Xe2 (DISPLAY_VER >= 20) */

/*
 * Helper macro to remap port index for Xe2.
 *
 * This mirrors i915's __xe2lpd_port_idx() behavior for DISPLAY_VER >= 20,
 * where legacy DDI ports are folded into the TC range for CX0/XELPDP register
 * addressing.
 *
 * With our local port numbering (A=0, B=1, C=2, D=3):
 *   D(3) -> 3 (TC1)
 *   A(0) -> 7 (TC5)
 *   B(1) -> 8 (TC6)
 *   C(2) -> 9 (TC7)
 */
#define XE2_PORT_IDX(port) ((port) >= 3 ? (port) : (7 + (port)))

/*
 * Calculate base address using remapped index.
 *
 * USBC1 corresponds to index 3, so subtracting 3 normalizes the TC-based index
 * to a 0-based offset from USBC1 in 0x200-byte register blocks.
 */
#define USBC_REG_BASE(base_usbc1, port_idx) ((base_usbc1) + (((port_idx) - 3) * 0x200))

/*
 * DP AUX Channel registers (in PHY port block, same 0x200 stride as other port regs)
 * Xe3: PORT_AUX_CTL_A=0x16FA10, PORT_AUX_CTL_B=0x16FC10;
 *      USBC ports via USBC_REG_BASE with _PORT_AUX_CTL_USBC1_BASE.
 * PORT_AUX_DATA(port, n): n=0..4, each 4 bytes, starting at CTL+4.
 */
#define _PORT_AUX_CTL_USBC1_BASE 0x16F210
#define PORT_AUX_CTL(port) (USBC_REG_BASE(_PORT_AUX_CTL_USBC1_BASE, XE2_PORT_IDX(port)))
#define PORT_AUX_DATA(port, idx) (PORT_AUX_CTL(port) + 4 + ((idx) * 4)) /* idx 0..4 → offsets +4..+20 from CTL */

/* PORT_AUX_CTL bits (from PORT_AUX_CTL_XE3_D) */
#define PORT_AUX_CTL_SEND_BUSY REG_BIT(31)	   /* initiate / busy */
#define PORT_AUX_CTL_DONE REG_BIT(30)		   /* sticky: transaction complete */
#define PORT_AUX_CTL_TIMEOUT_ERROR REG_BIT(28) /* sticky */
#define PORT_AUX_CTL_TIMEOUT_MASK REG_GENMASK(27, 26)
#define PORT_AUX_CTL_TIMEOUT_1600US REG_FIELD_PREP(PORT_AUX_CTL_TIMEOUT_MASK, 3)
#define PORT_AUX_CTL_RECEIVE_ERROR REG_BIT(25) /* sticky: corrupt reply */
#define PORT_AUX_CTL_MSG_SIZE_MASK REG_GENMASK(24, 20)
#define PORT_AUX_CTL_MSG_SIZE(n) REG_FIELD_PREP(PORT_AUX_CTL_MSG_SIZE_MASK, (n))
#define PORT_AUX_CTL_PHY_POWER_REQ REG_BIT(19)
#define PORT_AUX_CTL_PHY_POWER_STATE REG_BIT(18)
#define PORT_AUX_CTL_SYNC_PULSES_MASK REG_GENMASK(4, 0)
#define PORT_AUX_CTL_SYNC_PULSES(n) REG_FIELD_PREP(PORT_AUX_CTL_SYNC_PULSES_MASK, (n))

/* Port Buffer Control 1 - No lane parameter */
#define _XELPDP_PORT_BUF_CTL1_USBC1_BASE 0x16F200

#define XELPDP_PORT_BUF_CTL1(port) (USBC_REG_BASE(_XELPDP_PORT_BUF_CTL1_USBC1_BASE, XE2_PORT_IDX(port)))
#define XELPDP_PORT_BUF_CTL2(port) (USBC_REG_BASE(_XELPDP_PORT_BUF_CTL1_USBC1_BASE, XE2_PORT_IDX(port)) + 4)
#define XELPDP_PORT_BUF_CTL3(port) (USBC_REG_BASE(_XELPDP_PORT_BUF_CTL1_USBC1_BASE, XE2_PORT_IDX(port)) + 8)
#define XELPDP_PORT_BUF_CTL4(port) (USBC_REG_BASE(_XELPDP_PORT_BUF_CTL1_USBC1_BASE, XE2_PORT_IDX(port)) + 12)

#define XELPDP_PORT_BUF_CTL1_HDMI_FRL_SHIFTER_ENABLE REG_BIT(0)
#define XELPDP_PORT_BUF_CTL1_PORT_WIDTH_MASK (0x7 << 1)
#define XELPDP_PORT_BUF_CTL1_PORT_WIDTH(width)                                                                         \
	REG_FIELD_PREP(XELPDP_PORT_BUF_CTL1_PORT_WIDTH_MASK, ((width) == 3 ? 4 : (width) - 1))
#define XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X1 XELPDP_PORT_BUF_CTL1_PORT_WIDTH(1)
#define XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X2 XELPDP_PORT_BUF_CTL1_PORT_WIDTH(2)
#define XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X4 (0x3 << 1)
#define XELPDP_PORT_BUF_CTL1_IO_SELECT_MASK REG_BIT(11)
#define XELPDP_PORT_BUF_CTL1_IO_SELECT_NON_TBT 0
#define XELPDP_PORT_BUF_CTL1_PHY_MODE_MASK (0xF << 12)
#define XELPDP_PORT_BUF_CTL1_PHY_MODE_CUSTOM_SERDES (0x9 << 12)
#define XELPDP_PORT_BUF_CTL1_DATA_WIDTH_MASK (0x3 << 18)
#define XELPDP_PORT_BUF_CTL1_DATA_WIDTH_10BIT (0x0 << 18)
#define XELPDP_PORT_BUF_CTL1_PHY_LINK_RATE_MASK (0xF << 20)
#define XELPDP_PORT_BUF_CTL1_PHY_LINK_RATE_MSGBUS (0xF << 20)
#define XELPDP_PORT_BUF_PHY_IDLE REG_BIT(7)

/* Lane-specific bit definitions */
#define XELPDP_LANE_PIPE_RESET(lane) ((lane) == 0 ? (1U << 31) : (1U << 30))
#define XELPDP_LANE_PHY_CURRENT_STATUS(lane) ((lane) == 0 ? (1U << 29) : (1U << 28))
#define XELPDP_LANE_POWERDOWN_UPDATE(lane) ((lane) == 0 ? (1U << 25) : (1U << 24))

/* Power state control - lane-specific masks (bits 23-20 for lane 0, 19-16 for lane 1) */
#define XELPDP_LANE0_POWERDOWN_NEW_STATE_MASK (0xF << 20)
#define XELPDP_LANE1_POWERDOWN_NEW_STATE_MASK (0xF << 16)
#define XELPDP_LANE_POWERDOWN_NEW_STATE(lane, val) ((lane) == 0 ? (((val) & 0xF) << 20) : (((val) & 0xF) << 16))

/* PHY power states */
#define XELPDP_P0_STATE_ACTIVE 0x0
#define XELPDP_P2_STATE_READY 0x2
#define XELPDP_P2PG_STATE_DISABLE 0x9
#define XELPDP_P2_STATE_RESET 0x2

/*
 * Pipe and Transcoder Registers
 */

/* Pipe Timing Registers (base for Pipe A) */
#define PIPE_A_OFFSET 0x60000

/* Compute pipe base offset for any pipe (offset 0x1000 per pipe) */
#define PIPE_OFFSET(pipe) (PIPE_A_OFFSET + ((pipe) * 0x1000))

/* Helper: absolute address of the frame counter for a given pipe */

/* Pipe register offsets from base */
#define PIPE_HTOTAL 0x0000
#define PIPE_HBLANK 0x0004
#define PIPE_HSYNC 0x0008
#define PIPE_VTOTAL 0x000C
#define PIPE_VBLANK 0x0010
#define PIPE_VSYNC 0x0014
#define PIPE_SRCSZ 0x001C /* Source size: bits[28:16]=hactive-1, bits[12:0]=vactive-1 */
/* PIPE_MISC/CHICKEN/MBUS_DBOX live at 0x70000 (plane bank), not 0x60000 (trans bank).
 * Use 0x10000 offset trick (same as TRANS_CONF) so PIPE_OFFSET(n)+offset = 0x70000+... */
#define PIPE_ARB_CTL 0x10028	   /* 0x60000+0x10028 = 0x70028 */
#define PIPE_MISC2 0x1002C		   /* 0x60000+0x1002C = 0x7002C */
#define PIPE_MISC 0x10030		   /* 0x60000+0x10030 = 0x70030 */
#define PIPE_CHICKEN 0x10038	   /* 0x60000+0x10038 = 0x70038 */
#define PIPE_MBUS_DBOX_CTL 0x1003C /* 0x60000+0x1003C = 0x7003C */

/* WM_LINETIME registers */
#define WM_LINETIME_A 0x45270
#define WM_LINETIME(pipe) (WM_LINETIME_A + ((pipe) * 4))
#define HSW_LINETIME_MASK REG_GENMASK(8, 0)
#define HSW_LINETIME(x) REG_FIELD_PREP(HSW_LINETIME_MASK, (x))
/* ceiling-divide: roundup(htotal * 8 * 1000 / pxl_clk_khz) */
#define WM_LINETIME_CALC(htotal, pxl_clk_khz) ((u32)((((u64)(htotal) * 8 * 1000) + (pxl_clk_khz) - 1) / (pxl_clk_khz)))
/* Transcoder Timing Registers (base for Transcoder A) */
#define TRANS_A_OFFSET 0x60000

/* Compute transcoder base offset for any transcoder (offset 0x1000 per transcoder) */
#define TRANS_OFFSET(trans) (TRANS_A_OFFSET + ((trans) * 0x1000))

/* Transcoder register offsets from base */
#define TRANS_HTOTAL 0x0000
#define TRANS_HBLANK 0x0004
#define TRANS_HSYNC 0x0008
#define TRANS_VTOTAL 0x000C
#define TRANS_VBLANK 0x0010
#define TRANS_VSYNC 0x0014
/*
 * TRANS_CONF is in the TRANSCONF bank (0x70008/0x71008/0x72008...), while
 * timing and DDI function control registers are in the 0x60000 bank.
 * Keep this as 0x10008 so TRANS_OFFSET(trans) + TRANS_CONF resolves to the
 * canonical TRANSCONF addresses.
 */
#define TRANS_CONF 0x10008
#define TRANS_DDI_FUNC_CTL 0x0400

/* TRANSCONF bits (0x70008/0x71008/0x72008) */
#define TRANSCONF_ENABLE (1 << 31)
#define TRANSCONF_STATE_ENABLE (1 << 30)

/* TRANS_DDI_FUNC_CTL bits */
#define TRANS_DDI_FUNC_ENABLE (1 << 31)
#define TRANS_DDI_SELECT_MASK (0xfU << 27)		/* bits [30:27]: DDI port select */
#define TRANS_DDI_MODE_SELECT_MASK (0x7U << 24) /* bits [26:24]: DDI mode select */
#define TRANS_DDI_SELECT_SHIFT 27
#define TRANS_DDI_SELECT_NONE (0x0 << TRANS_DDI_SELECT_SHIFT)
#define TRANS_DDI_SELECT_DDI_A (0x1 << TRANS_DDI_SELECT_SHIFT)
#define TRANS_DDI_SELECT_DDI_B (0x2 << TRANS_DDI_SELECT_SHIFT)
#define TRANS_DDI_SELECT_DDI_USBC1 (0x4 << TRANS_DDI_SELECT_SHIFT)
#define TRANS_DDI_SELECT_DDI_USBC2 (0x5 << TRANS_DDI_SELECT_SHIFT)
#define TRANS_DDI_SELECT_FROM_PORT(port)                                                                               \
	((port) == 0   ? TRANS_DDI_SELECT_DDI_A                                                                            \
	 : (port) == 1 ? TRANS_DDI_SELECT_DDI_B                                                                            \
	 : (port) == 2 ? TRANS_DDI_SELECT_DDI_USBC1                                                                        \
	 : (port) == 3 ? TRANS_DDI_SELECT_DDI_USBC2                                                                        \
				   : TRANS_DDI_SELECT_NONE)
#define TRANS_DDI_MODE_SELECT_DVI (1 << 24)
#define TRANS_DDI_MODE_SELECT_DP_SST (2 << 24)
#define TRANS_DDI_BPC_8 (0 << 20)
#define TRANS_DDI_PVSYNC (1 << 17)
#define TRANS_DDI_PHSYNC (1 << 16)
#define TRANS_DDI_PORT_WIDTH(lanes)                                                                                    \
	(((lanes) - 1) << 1) /* encodes lane_count-1 into bits[3:1], matching i915 TRANS_DDI_PORT_WIDTH() */

/*
 * DP Transport Control (per transcoder, 0x1000 stride from TRANS_OFFSET(trans))
 * Xe3: DP_TP_CTL_A=0x60540, B=0x61540, C=0x62540, D=0x63540
 * Note: 0x60400 is TRANS_DDI_FUNC_CTL_A — a common source of confusion.
 */
#define DP_TP_CTL 0x0540
#define DP_TP_CTL_ENABLE REG_BIT(31)
#define DP_TP_CTL_ENHANCED_FRAME_EN REG_BIT(18)
/* bits[10:8] = DP_LINK_TRAINING_ENABLE (Xe3 encoding from DP_LINK_TRAINING_ENABLE_ENUM_XE3_D) */
#define DP_TP_CTL_LINK_TRAIN_SHIFT 8
#define DP_TP_CTL_LINK_TRAIN_MASK REG_GENMASK(10, 8)
#define DP_TP_CTL_TPS1 (0 << DP_TP_CTL_LINK_TRAIN_SHIFT)   /* Training Pattern 1 */
#define DP_TP_CTL_TPS2 (1 << DP_TP_CTL_LINK_TRAIN_SHIFT)   /* Training Pattern 2 */
#define DP_TP_CTL_IDLE (2 << DP_TP_CTL_LINK_TRAIN_SHIFT)   /* Send Idle Pattern */
#define DP_TP_CTL_NORMAL (3 << DP_TP_CTL_LINK_TRAIN_SHIFT) /* Normal pixel data */
#define DP_TP_CTL_SCRAMBLE_DISABLE REG_BIT(7)			   /* disable scrambling during link training */

/*
 * DP Transport Status (per transcoder, 0x1000 stride)
 * Xe3: DP_TP_STATUS_A=0x60544, B=0x61544, C=0x62544, D=0x63544
 */
#define DP_TP_STATUS 0x0544
#define DP_TP_STATUS_MIN_IDLES_SENT REG_BIT(25) /* sufficient idle patterns sent */

/*
 * VRR Control (per transcoder, 0x1000 stride)
 * Xe3: TRANS_VRR_CTL_A=0x60420, B=0x61420, C=0x62420, D=0x63420
 * Bit 31: VRR enable.  Must be cleared when reprogramming a transcoder
 * for a different resolution to prevent stale VMAX from a previous GOP
 * or Xe session from stretching vblank and corrupting sync timing.
 */
#define TRANS_VRR_CTL 0x0420

/*
 * Transcoder MSA Misc (per transcoder, 0x1000 stride)
 * Xe3: TRANS_MSA_MISC_A=0x60410, B=0x61410, C=0x62410, D=0x63410
 * Programs the DisplayPort Main Stream Attribute MISC0/MISC1 bytes.
 * Bit 0 must always be set for DP (sync clock = synchronous).
 */
#define TRANS_MSA_MISC 0x0410
#define TRANS_MSA_SYNC_CLK REG_BIT(0) /* MISC0[0]: sync clock (required) */
#define TRANS_MSA_8_BPC (1 << 5)	  /* MISC0[7:5]: 8 bpc */

/*
 * DP M/N and TU registers (per transcoder, 0x1000 stride)
 * Used to express the ratio of pixel clock to DP link bandwidth.
 * Xe3: PIPE_DATA_M1_A=0x60030, PIPE_DATA_N1_A=0x60034,
 *      PIPE_LINK_M1_A=0x60040, PIPE_LINK_N1_A=0x60044
 * PIPE_DATA_M1 bits[30:25] hold (TU_SIZE - 1); bits[24:0] hold the M value.
 */
#define PIPE_DATA_M1 0x0030
#define PIPE_DATA_N1 0x0034
#define PIPE_LINK_M1 0x0040
#define PIPE_LINK_N1 0x0044
#define PIPE_DATA_M_TU_MASK REG_GENMASK(30, 25) /* TU - 1 */
#define PIPE_M_VALUE_MASK REG_GENMASK(24, 0)

/* Timeout for pipe/transcoder enable */
#define PIPE_ENABLE_TIMEOUT_US 100000 /* 100ms; must cover at least one 60Hz frame (16.7ms) */

/* Settle time after DDI buffer enable before DP link training */
#define DP_LINK_SETTLE_MS 300 /* 300ms; allows CDR/HPD logic to stabilise */
/* Settle time between DP link training retry attempts */

/* VGA control */
#define VGA_CONTROL 0x41000
#define VGA_DISPLAY_DISABLE (1U << 31)

/*
 * Display Plane Registers
 */

/*
 * Plane Watermark registers (plane 1 = primary, per-pipe).
 * PLANE_WM_SAGV: SAGV (System Agent Governor) watermark.
 * Per i915 skl_universal_plane_regs.h:
 *   bit[31]=EN,          common across TGL/PTL
 *   bits[26:14]=LINES,   specific to PTL
 *   bits[12:0]=BLOCKS.   specific to PTL
 */
#define PLANE_WM_SAGV(pipe, plane) (_PLANE_BASE(pipe, plane) + 0xd8)
#define PLANE_WM_SAGV_TRANS(pipe, plane) (_PLANE_BASE(pipe, plane) + 0xdc)
#define CUR_WM_SAGV(pipe) (_PLANE_BASE(pipe, 0) - 0x28)
#define CUR_WM_SAGV_TRANS(pipe) (_PLANE_BASE(pipe, 0) - 0x24)

#define PLANE_WM_IGNORE_LINES REG_BIT(29) /* Level 0: use blocks-only threshold */
#define PLANE_WM_LINES_MASK REG_GENMASK(26, 14)
#define PLANE_WM_BLOCKS_MASK REG_GENMASK(12, 0)

/*
 * DBUF memory latency registers (programmed by PCODE at boot).
 *
 * Each register holds two 13-bit latency values (in microseconds) for
 * consecutive LP levels.  The display engine uses these to determine how many
 * DBUF blocks are needed at each watermark level to survive the corresponding
 * memory power-state exit latency.
 *
 * On PTL/WCL the GOP programs only WM0 (using LATENCY_LP0 for the L0 value)
 * and SAGV_WM (using LATENCY_LP0 + LATENCY_SAGV).  WM levels 1-5 are left
 * disabled; the hardware does not permit deeper power states when no WM level
 * covers them.
 *
 * Bit layout (all four registers share the same structure):
 *   [12: 0] = latency for the lower-indexed LP level (μs)
 *   [28:16] = latency for the higher-indexed LP level (μs)
 *
 * Special case: if LATENCY_LP0 reads as 0 the PCODE did not populate it;
 * add 6 μs (SIX_MICROSECONDS) as a safe default (matching GOP behaviour).
 */
#define LATENCY_LP0_LP1 0x45780			   /* [12:0]=L0 μs,  [28:16]=L1 μs */
#define LATENCY_SAGV 0x4578C			   /* [12:0]=SAGV additional latency μs */
#define LATENCY_LP_MASK REG_GENMASK(12, 0) /* 13-bit latency field */
#define LATENCY_LP_HI_SHIFT 16

/*
 * PLANE_BUF_CFG: DBUF buffer allocation for the primary plane.
 * bits[28:16] = END (inclusive last block), bits[12:0] = START.
 * For single-display, allocate the full 2048-block DBUF to the plane.
 */
#define PLANE_BUF_CFG_1_A 0x7027c
#define PLANE_BUF_CFG(pipe) (PLANE_BUF_CFG_1_A + ((pipe) * 0x1000))
#define PLANE_BUF_END_MASK REG_GENMASK(28, 16)
#define PLANE_BUF_START_MASK REG_GENMASK(12, 0)

/* Pixel format constants */
#define BYTES_PER_PIXEL 4

/*
 * Pipe scaler registers (PS_CTRL / PS_WIN_SZ).
 * GOP may leave a scaler enabled from a previous mode (e.g. 1080p→720p DP).
 * We must disable it before enabling our pipe to avoid display corruption.
 *
 * PS_CTRL_1_A   = 0x68180  (pipe A, scaler 1)
 * PS_CTRL_1_B   = 0x68980  (pipe B, scaler 1)
 * PS_WIN_SZ_1_A = 0x68174
 * PS_WIN_SZ_1_B = 0x68974
 *
 * Only pipes A/B have scaler registers in this layout; do not derive a
 * pipe-C MMIO address via a generic stride — no scaler exists for pipe C
 * on WCL.  Use the per-pipe constants (PS_1A_x / PS_1B_x) directly at call
 * sites; do not add a parameterized macro that could silently map pipe=2
 * to pipe B.
 */
#define PS_1A_CTRL 0x68180
#define PS_1B_CTRL 0x68980

#define PS_1A_WIN_SZ 0x68174
#define PS_1B_WIN_SZ 0x68974

/* Include platform overlays after the shared register addresses and bit definitions. */
#if IEGD_ENABLE_PTL
#include "ptl_display_regs.h"
#endif

#if IEGD_ENABLE_TGL
#include "tgl_display_regs.h"
#endif

#endif /* _CMN_DISPLAY_REGS_H_ */
