/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * PTL/WCL Display Register Definitions
 * Register definitions specific to the PTL/WCL display engine:
 * - Power Wells (DBUF, DDI)
 * - PHY (C10 PHY, CX0 mailbox)
 * - Pipe and Transcoder extras
 * - DDI Buffer
 * - CDCLK
 *
 * Definitions shared with other platforms live in cmn_display_regs.h, which
 * includes this file when PTL support is built.
 */

#ifndef _PTL_DISPLAY_REGS_H_
#define _PTL_DISPLAY_REGS_H_

/* REG_BIT()/REG_GENMASK()/REG_FIELD_PREP()/REG_FIELD_GET() and their
 * 8/16/64-bit variants are defined once, canonically, in cmn_reg_defs.h. */
#include "cmn_reg_defs.h"

/* PLANE_CTL Tile-4 encoding (PTL/WCL). */
#define PLANE_TILING_4 (5 << 10)

/*
 * Power Well Registers
 */

/* DBUF (Display Buffer) Control Registers */
#define DBUF_CTL_S2 0x44300
#define DBUF_CTL_S3 0x44304

/* DBUF_CTL bits [18:16]: MinTrackerStateService — must equal MBUS_CTL_TRANS_THROTTLE_MIN */
#define DBUF_CTL_MIN_TRACKER_MASK REG_GENMASK(18, 16)
#define DBUF_CTL_MIN_TRACKER(x) REG_FIELD_PREP(DBUF_CTL_MIN_TRACKER_MASK, (x))

/*
 * Xe3LPD power well indices in PWR_WELL_CTL2.
 *
 * Hierarchy (Xe3LPD / PTL):
 *   PG0 (always on)
 *    └─ PG1/PW_1 (HW/DMC, always on) — owns DDI-A/B combo IO, Transcoder-A
 *        ├─ PW_A (idx 5) — Pipe A          [under PW_1, NOT PW_2]
 *        └─ PW_2 (idx 1) — TC1-TC4 lanes, Pipe C/D, VGA
 *            ├─ PW_B (idx 6) — Pipe B
 *            ├─ PW_C (idx 7) — Pipe C
 *            └─ PW_D (idx 8) — Pipe D
 *
 * There are NO per-DDI IO power wells on Xe3LPD; indices 5–8 gate
 * individual pipes, not DDI IO buffers.
 */
#define PWR_WELL_IDX_PW_1 0
#define PWR_WELL_IDX_PW_2 1
#define PWR_WELL_IDX_PW_A 5
#define PWR_WELL_IDX_PW_B 6
#define PWR_WELL_IDX_PW_C 7
#define PWR_WELL_IDX_PW_D 8

/* FUSE_STATUS: PG1 power-gate distribution done (PW_1 registers usable) */
#define PTL_FUSE_STATUS 0x42000
#define PTL_FUSE_PG1_DIST_STATUS REG_BIT(26)

/*
 * C10 PHY and CX0 Mailbox Registers
 */

/* C10 PHY register definitions */
#define PHY_C10_VDR_PLL(idx) (0xC00 + (idx))
#define PHY_C10_VDR_CMN(idx) (0xC20 + (idx))
#define C10_CMN3_TXVBOOST_MASK REG_GENMASK8(7, 5)
#define C10_CMN3_TXVBOOST(val) REG_FIELD_PREP8(C10_CMN3_TXVBOOST_MASK, val)
#define PHY_C10_VDR_TX(idx) (0xC30 + (idx))
#define C10_TX1_TERMCTL_MASK REG_GENMASK8(7, 5)
#define C10_TX1_TERMCTL(val) REG_FIELD_PREP8(C10_TX1_TERMCTL_MASK, val)
#define PHY_C10_VDR_CONTROL(idx) (0xC70 + (idx) - 1)
#define C10_VDR_CTRL_MSGBUS_ACCESS REG_BIT8(2)
#define C10_VDR_CTRL_MASTER_LANE REG_BIT8(1)
#define C10_VDR_CTRL_UPDATE_CFG REG_BIT8(0)
#define PHY_C10_VDR_CUSTOM_WIDTH 0xD02
#define C10_VDR_CUSTOM_WIDTH_MASK REG_GENMASK(1, 0)
#define C10_VDR_CUSTOM_WIDTH_8_10 REG_FIELD_PREP(C10_VDR_CUSTOM_WIDTH_MASK, 0)

/* C20 PHY VDR registers (mailbox address space, 8-bit values) */
/* 0xD00: custom SerDes rate / context-toggle register */
#define PHY_C20_VDR_CUSTOM_SERDES_RATE 0xD00
#define PHY_C20_CONTEXT_TOGGLE REG_BIT8(0) /* 0=ctx-A last-written; 1=ctx-B */
#define PHY_C20_IS_DP REG_BIT8(6)		   /* 1 = DP mode vs HDMI/FRL */
#define PHY_C20_DP_RATE_MASK REG_GENMASK8(4, 1)
#define PHY_C20_DP_RATE(val) REG_FIELD_PREP8(PHY_C20_DP_RATE_MASK, val)
/* 0xD02: custom data width (same address as C10; different semantics for C20) */
#define PHY_C20_VDR_CUSTOM_WIDTH 0xD02
#define PHY_C20_CUSTOM_WIDTH_MASK REG_GENMASK8(1, 0)
/* custom_width == 0 → 10-bit (DP 8b/10b); 1 → 20-bit (DP 128b/132b UHBR) */

/* M2P Message Bus Control */
#define _XELPDP_PORT_M2P_MSGBUS_CTL_USBC1_BASE 0x16F240

#define XELPDP_PORT_M2P_MSGBUS_CTL(port, lane)                                                                         \
	(USBC_REG_BASE(_XELPDP_PORT_M2P_MSGBUS_CTL_USBC1_BASE, XE2_PORT_IDX(port)) + ((lane) * 4))

#define XELPDP_PORT_M2P_TRANSACTION_PENDING REG_BIT(31)
#define XELPDP_PORT_M2P_COMMAND_TYPE_MASK REG_GENMASK(30, 27)
#define XELPDP_PORT_M2P_COMMAND_WRITE_UNCOMMITTED REG_FIELD_PREP(XELPDP_PORT_M2P_COMMAND_TYPE_MASK, 0x1)
#define XELPDP_PORT_M2P_COMMAND_WRITE_COMMITTED REG_FIELD_PREP(XELPDP_PORT_M2P_COMMAND_TYPE_MASK, 0x2)
#define XELPDP_PORT_M2P_COMMAND_READ REG_FIELD_PREP(XELPDP_PORT_M2P_COMMAND_TYPE_MASK, 0x3)
#define XELPDP_PORT_M2P_DATA_MASK REG_GENMASK(23, 16)
#define XELPDP_PORT_M2P_DATA(val) REG_FIELD_PREP(XELPDP_PORT_M2P_DATA_MASK, val)
#define XELPDP_PORT_M2P_TRANSACTION_RESET REG_BIT(15)
#define XELPDP_PORT_M2P_ADDRESS_MASK REG_GENMASK(11, 0)
#define XELPDP_PORT_M2P_ADDRESS(val) REG_FIELD_PREP(XELPDP_PORT_M2P_ADDRESS_MASK, val)

/* P2M Message Bus Status (offset +8 from M2P) */
#define XELPDP_PORT_P2M_MSGBUS_STATUS(port, lane)                                                                      \
	(USBC_REG_BASE(_XELPDP_PORT_M2P_MSGBUS_CTL_USBC1_BASE, XE2_PORT_IDX(port)) + ((lane) * 4) + 8)
#define XELPDP_PORT_P2M_RESPONSE_READY REG_BIT(31)
#define XELPDP_PORT_P2M_COMMAND_TYPE_MASK REG_GENMASK(30, 27)
#define XELPDP_PORT_P2M_COMMAND_READ_ACK 0x4
#define XELPDP_PORT_P2M_COMMAND_WRITE_ACK 0x5
#define XELPDP_PORT_P2M_DATA_MASK REG_GENMASK(23, 16)
#define XELPDP_PORT_P2M_ERROR_SET REG_BIT(15)
#define XELPDP_PORT_BUF_SOC_PHY_READY (1 << 24)

#define XELPDP_PORT_MSGBUS_TIMER_TIMED_OUT REG_BIT(31)
#define XELPDP_PORT_MSGBUS_TIMER_VAL_MASK REG_GENMASK(23, 0)
#define XELPDP_PORT_MSGBUS_TIMER_VAL ((u32)REG_FIELD_PREP(XELPDP_PORT_MSGBUS_TIMER_VAL_MASK, 0xa000))

/* Message Bus Timer */
#define _XELPDP_PORT_MSGBUS_TIMER_USBC1_BASE 0x16f258

#define XELPDP_PORT_MSGBUS_TIMER(port, lane)                                                                           \
	(USBC_REG_BASE(_XELPDP_PORT_MSGBUS_TIMER_USBC1_BASE, XE2_PORT_IDX(port)) + ((lane) * 4))

#define XELPDP_MSGBUS_TIMEOUT_MS 1
#define XELPDP_PCLK_PLL_ENABLE_TIMEOUT_US 3200
#define XELPDP_PCLK_PLL_DISABLE_TIMEOUT_US 20
#define XELPDP_PORT_BUF_SOC_READY_TIMEOUT_US 100
#define XELPDP_PORT_RESET_START_TIMEOUT_US 5
#define XELPDP_PORT_POWERDOWN_UPDATE_TIMEOUT_MS 2
#define XELPDP_PORT_RESET_END_TIMEOUT_MS 15
#define XELPDP_REFCLK_ENABLE_TIMEOUT_US 1

/* Timeout values */

/* PORT_CLOCK_CTL - Based on working DDI-B address 0x16FC60 */
#define _XELPDP_PORT_CLOCK_CTL_USBC1_BASE 0x16F260
#define XELPDP_PORT_CLOCK_CTL(port) (USBC_REG_BASE(_XELPDP_PORT_CLOCK_CTL_USBC1_BASE, XE2_PORT_IDX(port)))

#define XELPDP_LANE_PCLK_PLL_REQUEST(lane) REG_BIT(31 - ((lane) * 4))
#define XELPDP_LANE_PCLK_PLL_ACK(lane) REG_BIT(30 - ((lane) * 4))
#define XELPDP_LANE_PCLK_REFCLK_REQUEST(lane) REG_BIT(29 - ((lane) * 4))
#define XELPDP_LANE_PCLK_REFCLK_ACK(lane) REG_BIT(28 - ((lane) * 4))

/* PORT_BUF_CTL4 bits: W1C timeout status flags (set by HW, cleared by SW write-1) */
#define XELPDP_LANE0_POWERDOWN_FSM_TIMED_OUT REG_BIT(30)
#define XELPDP_LANE1_POWERDOWN_FSM_TIMED_OUT REG_BIT(14)

/*
 * DDI_BUF_CTL (a.k.a. DDI_CTL_DE on MTL+) bit definitions.
 * Names follow i915 intel_display_regs.h conventions.
 * PORT_WIDTH_MASK/4_LANES are the same bits as DDI_PORT_WIDTH_MASK/4_LANES above.
 * D2D_LINK_ENABLE / ENABLE are the same bits as XE2LPD_DDI_BUF_D2D_LINK_ENABLE /
 * DDI_BUF_ENABLE above; do not duplicate them.
 */
#define DDI_BUF_BYPASS_IDLE_STATUS                                                                                     \
	REG_BIT(6) /* bit 6: BypassIdleStatus (GOP Xe3PtlRegs); DDI_BUF_CTL_TC_PHY_OWNERSHIP in i915 */
#define DDI_BUF_PORT_REVERSAL REG_BIT(16) /* bit 16: i915 DDI_BUF_PORT_REVERSAL */
#define DDI_BUF_PORT_DATA_MASK REG_GENMASK(19, 18)
#define DDI_BUF_PORT_DATA_10BIT REG_FIELD_PREP(DDI_BUF_PORT_DATA_MASK, 0)

#define XELPDP_PORT_REVERSAL REG_BIT(16)

/* PIPE SPEC Defined Registers */
#define PHY_CX0_TX_CONTROL(tx, control) (0x400 + (((tx) - 1) * 0x200) + (control))
#define CONTROL2_DISABLE_SINGLE_TX REG_BIT(6)

/* Power state status - common masks (not lane-specific) */
#define XELPDP_LANE_POWERDOWN_NEW_STATE_MASK 0x0F /* Bits 3-0 */
#define XELPDP_POWER_STATE_READY_MASK 0xF0		  /* Bits 7-4 */
#define XELPDP_POWER_STATE_READY(val) (((val) & 0xF) << 4)

/* PLL Lane Staggering Delay - bits 15:8 */
#define XELPDP_PLL_LANE_STAGGERING_DELAY_MASK (0xFF << 8)
#define XELPDP_PLL_LANE_STAGGERING_DELAY(val) (((val) & 0xFF) << 8)

/* Power State Active - bits 3:0 */
#define XELPDP_POWER_STATE_ACTIVE_MASK 0x0F
#define XELPDP_POWER_STATE_ACTIVE(val) ((val) & 0xF)

#define _XE3_DDI_CLOCK_SELECT_MASK REG_GENMASK(16, 12)
#define XELPDP_DDI_CLOCK_SELECT_MASK _XE3_DDI_CLOCK_SELECT_MASK
#define XELPDP_DDI_CLOCK_SELECT_PREP(val) REG_FIELD_PREP(_XE3_DDI_CLOCK_SELECT_MASK, (val))

#define XELPDP_DDI_CLOCK_SELECT_MAXPCLK 0x8
#define XELPDP_DDI_CLOCK_SELECT_DIV18CLK 0x9
#define XELPDP_FORWARD_CLOCK_UNGATE REG_BIT(10)
#define XELPDP_LANE1_PHY_CLOCK_SELECT REG_BIT(8)
#define XELPDP_SSC_ENABLE_PLLA REG_BIT(1)
#define XELPDP_SSC_ENABLE_PLLB REG_BIT(0)

/* DDI Buffer Control */
#define _DDI_CLK_VALFREQ_A 0x64030
#define _DDI_CLK_VALFREQ_B 0x64130
#define _DDI_CLK_VALFREQ_USBC1 0x64330
#define _DDI_CLK_VALFREQ_USBC2 0x64430

/*
 * DDI_CLK_VALFREQ follows dedicated A/B instances plus TC/USBC instances.
 * With our local numbering (A=0, B=1, C=2, D=3), map C/D to USBC1/USBC2
 * respectively.
 */
#define DDI_CLK_VALFREQ_VALID_PORT(port) ((port) <= 3)
#define DDI_CLK_VALFREQ(port)                                                                                          \
	((port) == 0   ? _DDI_CLK_VALFREQ_A                                                                                \
	 : (port) == 1 ? _DDI_CLK_VALFREQ_B                                                                                \
	 : (port) == 2 ? _DDI_CLK_VALFREQ_USBC1                                                                            \
				   : _DDI_CLK_VALFREQ_USBC2)

/*
 * CX0 lane identifiers.
 *
 * INTEL_CX0_LANE0/1 are integer indices (0/1) used wherever a lane number is
 * plugged directly into an address formula, e.g.:
 *     XELPDP_PORT_M2P_MSGBUS_CTL(port, lane)  ->  base + (lane * 4)
 *
 * INTEL_CX0_LANE0_MASK/LANE1_MASK are single-bit bitmasks used with
 * for_each_cx0_lane_in_mask() or anywhere a lane_mask argument is expected.
 * The iterator converts a mask to indices 0/1 internally, so values like
 * INTEL_CX0_BOTH_LANES are safe to pass to for_each_cx0_lane_in_mask().
 *
 * New code taking a lane_mask should use the _MASK variants.  i915 uses
 * INTEL_CX0_LANE0 == BIT(0) throughout, but only because every i915 call site
 * goes through for_each_cx0_lane_in_mask first; our simplified driver has call
 * sites that pass the value directly as a register-address index.
 */
#define INTEL_CX0_LANE0 0
#define INTEL_CX0_LANE0_MASK BIT(0)
#define INTEL_CX0_LANE1_MASK BIT(1)
#define INTEL_CX0_BOTH_LANES (INTEL_CX0_LANE1_MASK | INTEL_CX0_LANE0_MASK)

/* Mailbox command types */
#define MB_WRITE_COMMITTED true
#define MB_WRITE_UNCOMMITTED false

#define PIPE_CONF 0x0008 /* Pipe configuration */

/* PIPE_MISC bits */
#define PIPE_MISC_BPC_MASK REG_GENMASK(7, 5)
#define PIPE_MISC_BPC_8 REG_FIELD_PREP(PIPE_MISC_BPC_MASK, 0)

/* PIPE_CHICKEN bits */
#define PIPE_CHICKEN_DISABLE_PIPE_UNDERRUN_RECOVERY REG_BIT(30)

/* PIPE_MBUS_DBOX_CTL fields (Xe3PtlRegs.h MBUS_DBOX_CTL_XE3_D) */
#define PIPE_MBUS_DBOX_A_CREDITS_MASK REG_GENMASK(3, 0)
#define PIPE_MBUS_DBOX_I_CREDITS_MASK REG_GENMASK(7, 5)
#define PIPE_MBUS_DBOX_B_CREDITS_MASK REG_GENMASK(12, 8)
#define PIPE_MBUS_DBOX_A_CREDITS_8 REG_FIELD_PREP(PIPE_MBUS_DBOX_A_CREDITS_MASK, 0x8)
#define PIPE_MBUS_DBOX_I_CREDITS_2 REG_FIELD_PREP(PIPE_MBUS_DBOX_I_CREDITS_MASK, 0x2)
#define PIPE_MBUS_DBOX_B_CREDITS_10 REG_FIELD_PREP(PIPE_MBUS_DBOX_B_CREDITS_MASK, 0xA)
/* B2B transaction regulation (TGL+; required on Xe3/PTL) */
#define PIPE_MBUS_DBOX_REGULATE_B2B_EN REG_BIT(16)
#define PIPE_MBUS_DBOX_B2B_DELAY_MASK REG_GENMASK(19, 17)
#define PIPE_MBUS_DBOX_B2B_DELAY(x) REG_FIELD_PREP(PIPE_MBUS_DBOX_B2B_DELAY_MASK, x)
#define PIPE_MBUS_DBOX_B2B_MAX_MASK REG_GENMASK(24, 20)
#define PIPE_MBUS_DBOX_B2B_MAX(x) REG_FIELD_PREP(PIPE_MBUS_DBOX_B2B_MAX_MASK, x)
/* Ring stop address and status — set by firmware at boot; must be re-written
 * after power-domain cycling (PTL: pipe A = ring stop 5, per GOP capture). */
#define PIPE_MBUS_DBOX_RING_STOP_ADDR_MASK REG_GENMASK(30, 27)
#define PIPE_MBUS_DBOX_RING_STOP_ADDR(x) REG_FIELD_PREP(PIPE_MBUS_DBOX_RING_STOP_ADDR_MASK, x)
#define PIPE_MBUS_DBOX_STATUS_ENABLE REG_BIT(31)
/* PTL hardware assigns ring stop 5 to pipe A.  Used when building the full
 * register value from scratch after power-domain cycling. */
#define PIPE_MBUS_DBOX_RING_STOP_PIPE_A 5

/*
 * DDI Buffer / DDI_CTL_DE Registers
 *
 * PTL register instances (from BSpec DDI_CTL_DE_INSTANCE_XE3_D):
 *   DDI_CTL_DE_A     0x64000  (our port A = 0)
 *   DDI_CTL_DE_B     0x64100  (our port B = 1)
 *   DDI_CTL_DE_USBC1 0x64300  (our port C = 2; NOTE: gap at 0x64200 — no such instance)
 *   DDI_CTL_DE_USBC2 0x64400  (our port D = 3)
 *   DDI_CTL_DE_USBC3 0x64500  (unused)
 *   DDI_CTL_DE_USBC4 0x64600  (unused)
 */
#define DDI_BUF_CTL_A 0x64000	  /* DDI_CTL_DE_A     */
#define DDI_BUF_CTL_B 0x64100	  /* DDI_CTL_DE_B     */
#define DDI_BUF_CTL_USBC1 0x64300 /* DDI_CTL_DE_USBC1 (port C) */
#define DDI_BUF_CTL_USBC2 0x64400 /* DDI_CTL_DE_USBC2 (port D) */

/*
 * Map local port index to the correct DDI_CTL_DE register address.
 * There is NO instance at 0x64200; A/B are dedicated, C/D map to USBC1/USBC2.
 */
#define DDI_BUF_CTL(port)                                                                                              \
	((port) == 0   ? DDI_BUF_CTL_A                                                                                     \
	 : (port) == 1 ? DDI_BUF_CTL_B                                                                                     \
	 : (port) == 2 ? DDI_BUF_CTL_USBC1                                                                                 \
	 : (port) == 3 ? DDI_BUF_CTL_USBC2                                                                                 \
				   : 0)

/* DDI_BUF_CTL bits */
#define XE2LPD_DDI_BUF_D2D_LINK_ENABLE (1 << 29)
#define XE2LPD_DDI_BUF_D2D_LINK_STATE (1 << 28)
/* DDI_BUF_TRANS_SELECT: voltage-swing table index, bits[27:24].
 * Present only on pre-Gen10 hardware (i915 has_buf_trans_select = DISPLAY_VER < 10).
 * On PTL/Xe3 these bits are Reserved in DDI_CTL_DE; do NOT write them.
 * Signal levels are programmed via the C10/C20 PHY mailbox instead. */
#define DDI_BUF_TRANS_SELECT(n) ((n) << 24) /* legacy; Reserved on PTL */
#define DDI_PORT_WIDTH_MASK (0x7 << 1)
#define DDI_PORT_WIDTH_1_LANE (0 << 1)
#define DDI_PORT_WIDTH_2_LANES (1 << 1)
#define DDI_PORT_WIDTH_4_LANES (3 << 1)
/* DDI_HDMI_MODE / DDI_DP_MODE (bit 0 of DDI_CTL_DE) are legacy definitions.
 * Bit 0 is Reserved in DDI_CTL_DE_XE3_D (PTL/Xe3); neither i915 nor GOP PTL
 * writes it.  These macros are retained for reference only — do not use. */
#define DDI_HDMI_MODE (1 << 0) /* Reserved on PTL/Xe3 */
#define DDI_DP_MODE (0 << 0)   /* Reserved on PTL/Xe3 */

/* DDI Buffer enable timeout */
#define DDI_BUF_ENABLE_TIMEOUT_US 5000

/*
 * CDCLK (Core Display Clock) registers — PTL / Xe3LPD
 *
 * The display PLL (BXT_DE_PLL_ENABLE) generates a VCO from the 38.4 MHz
 * reference clock:
 *
 *   VCO = 38400 × ratio   (kHz)
 *
 * The VCO is then fed through the CD2X squash block which gates out
 * (16 - popcount(waveform)) cycles out of every 16, then halved by the
 * CD2X ÷2 stage:
 *
 *   CDCLK = VCO × popcount(waveform) / 16 / 2   (kHz)
 *
 * For PTL (DISPLAY_VER ≥ 30) the CD2X divider selector is always 1
 * (÷1 after the ÷2 already inherent in the CD2X block), and the pipe
 * field in CDCLK_CTL is absent.  CDCLK_CTL is therefore always:
 *   CDCLK_CTL_MDCLK_PLL_SEL  (bit 25 — use PLL as MDCLK source)
 *   CD2X divider = 0          (bits 23:22 = 00 → BXT_CDCLK_CD2X_DIV_SEL_1)
 *
 * Xe3LPD operating points (refclk = 38400 kHz):
 *   ratio=16, waveform=0xaaaa → CDCLK = 153 600 kHz (153.6 MHz)
 *   ratio=16, waveform=0xffff → CDCLK = 307 200 kHz (307.2 MHz)
 *   ratio=28, waveform=0xffff → CDCLK = 537 600 kHz (537.6 MHz)
 *   (and many steps in between — see ptl_cdclk_table in display_init.c)
 *
 * Minimum CDCLK for a given pixel clock (Xe3LPD formula, ppc=2):
 *   min_cdclk = ceil(pixel_clock / 2)
 *
 * After programming CDCLK, MBUS_CTL.TranslationThrottleMin (bits [15:13])
 * and DBUF_CTL_S*.MinTrackerStateService (bits [18:16]) must be updated to
 * reflect (MDCLK/CDCLK) - 1.  The ABOX uses TranslationThrottleMin
 * to pace display address-translation puts; if this field is left at the GOP
 * value (ratio 2:1 = 1) while CDCLK runs at a lower squashed frequency
 * (ratio 3:1 or 4:1), the ABOX over-speeds the DBUF fill path and causes
 * FIFO underruns on all modes that use a squash waveform.
 *   CDCLK 153.6–192 MHz (ratio 4:1, MDCLK 614.4 MHz): throttle_min = 3
 *   CDCLK 211.2–288 MHz (ratio 3:1, MDCLK 614.4 MHz): throttle_min = 2
 *   CDCLK 307.2–537.6 MHz (ratio 2:1, MDCLK = VCO/2): throttle_min = 1
 */

/* MBUS_CTL (0x4438c) - MBUS arbitration and ABOX throttle control */
#define MBUS_CTL 0x4438c
/* bits [15:13]: minimum delay ABOX inserts between translation puts
 * to the same pipe — must equal ceil(MDCLK / CDCLK) - 1 */
/* (non-integer ratios are rounded up; e.g. 614.4/268.8 ≈ 2.29 → ceil=3 → field value 2) */
#define MBUS_CTL_TRANS_THROTTLE_MIN_MASK REG_GENMASK(15, 13)
#define MBUS_CTL_TRANS_THROTTLE_MIN(x) REG_FIELD_PREP(MBUS_CTL_TRANS_THROTTLE_MIN_MASK, (x))

/* CDCLK_CTL (0x46000) */
#define CDCLK_CTL_MDCLK_PLL_SEL BIT(25) /* MDCLK source = CDCLK PLL */
/* bits 23:22 = 0 → CD2X ÷1 (required for PTL, DISPLAY_VER ≥ 30) */
#define CDCLK_CTL_VAL (CDCLK_CTL_MDCLK_PLL_SEL) /* always this on PTL */

/* CDCLK_SQUASH_CTL (0x46008) */
#define CDCLK_SQUASH_CTL 0x46008
#define CDCLK_SQUASH_ENABLE REG_BIT(31)
#define CDCLK_SQUASH_WINDOW_SIZE_MASK REG_GENMASK(27, 24)
#define CDCLK_SQUASH_WINDOW_SIZE(x) REG_FIELD_PREP(CDCLK_SQUASH_WINDOW_SIZE_MASK, (x))
#define CDCLK_SQUASH_WAVEFORM_MASK REG_GENMASK(15, 0)
#define CDCLK_SQUASH_WAVEFORM(x) REG_FIELD_PREP(CDCLK_SQUASH_WAVEFORM_MASK, (x))
/* Build a full CDCLK_SQUASH_CTL value: window is always 16 bits (0xf) */
#define CDCLK_SQUASH_CTL_VAL(waveform)                                                                                 \
	(CDCLK_SQUASH_ENABLE | CDCLK_SQUASH_WINDOW_SIZE(0xf) | CDCLK_SQUASH_WAVEFORM(waveform))

/* CDCLK_PLL_ENABLE / BXT_DE_PLL_ENABLE (0x46070) */
#define CDCLK_PLL_PLL_ENABLE BIT(31) /* enable the PLL */
#define CDCLK_PLL_LOCK BIT(30)		 /* PLL locked */
#define CDCLK_PLL_RATIO_MASK 0xffu	 /* bits [7:0]: VCO = 38400 × ratio kHz */

/* Reference clock (fixed by hardware strapping on PTL/WCL) */
#define CDCLK_REFCLK_KHZ 38400u

/* (MBUS_CTL at 0x4438c is defined above, in the CDCLK section) */

#endif /* _PTL_DISPLAY_REGS_H_ */
