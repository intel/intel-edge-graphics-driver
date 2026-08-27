/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Xe Display Register Definitions
 * Register definitions for display subsystem components:
 * - Power Wells (DBUF, DDI)
 * - PHY (C10 PHY, CX0 mailbox)
 * - Pipe and Transcoder
 * - DDI Buffer
 * - Display Plane
 */

#ifndef _XE_DISPLAY_REGS_H_
#define _XE_DISPLAY_REGS_H_

/*
 * Wrappers over the generic fixed width BIT_U*() and GENMASK_U*()
 * implementations, for compatibility reasons with previous implementation.
 */
#ifndef REG_GENMASK
#define REG_GENMASK(high, low) GENMASK_U32(high, low)
#endif
#ifndef REG_GENMASK64
#define REG_GENMASK64(high, low) GENMASK_U64(high, low)
#endif
#ifndef REG_GENMASK16
#define REG_GENMASK16(high, low) GENMASK_U16(high, low)
#endif
#ifndef REG_GENMASK8
#define REG_GENMASK8(high, low) GENMASK_U8(high, low)
#endif

#ifndef REG_BIT
#define REG_BIT(n) BIT_U32(n)
#endif
#ifndef REG_BIT64
#define REG_BIT64(n) BIT_U64(n)
#endif
#ifndef REG_BIT16
#define REG_BIT16(n) BIT_U16(n)
#endif
#ifndef REG_BIT8
#define REG_BIT8(n) ((u8)(1U << (n)))
#endif

/*
 * Local integer constant expression version of is_power_of_2().
 */
#ifndef IS_POWER_OF_2
#define IS_POWER_OF_2(__x) ((__x) && (((__x) & ((__x) - 1)) == 0))
#endif

/**
 * REG_FIELD_PREP() - Prepare a u32 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to put in the field
 *
 * Local copy of FIELD_PREP() to generate an integer constant expression, force
 * u32 and for consistency with REG_FIELD_GET(), REG_BIT() and REG_GENMASK().
 *
 * @return: @__val masked and shifted into the field defined by @__mask.
 */
#ifndef REG_FIELD_PREP
#define REG_FIELD_PREP(__mask, __val)                                                                                  \
	((u32)((((typeof(__mask))(__val) << __builtin_ctz(__mask)) & (__mask)) +                                           \
		   BUILD_BUG_ON_ZERO(!__is_constexpr(__mask)) + BUILD_BUG_ON_ZERO((__mask) == 0 || (__mask) > U32_MAX) +       \
		   BUILD_BUG_ON_ZERO(!IS_POWER_OF_2((__mask) + (1ULL << __builtin_ctz(__mask)))) +                             \
		   BUILD_BUG_ON_ZERO(                                                                                          \
			   __builtin_choose_expr(__is_constexpr(__val), (~((__mask) >> __builtin_ctz(__mask)) & (__val)), 0))))
#endif

/**
 * REG_FIELD_PREP8() - Prepare a u8 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to put in the field
 *
 * Local copy of FIELD_PREP() to generate an integer constant expression, force
 * u8 and for consistency with REG_FIELD_GET8(), REG_BIT8() and REG_GENMASK8().
 *
 * @return: @__val masked and shifted into the field defined by @__mask.
 */
#define REG_FIELD_PREP8(__mask, __val)                                                                                 \
	((u8)((((typeof(__mask))(__val) << __builtin_ctz(__mask)) & (__mask)) +                                            \
		  BUILD_BUG_ON_ZERO(!__is_constexpr(__mask)) + BUILD_BUG_ON_ZERO((__mask) == 0 || (__mask) > U8_MAX) +         \
		  BUILD_BUG_ON_ZERO(!IS_POWER_OF_2((__mask) + (1ULL << __builtin_ctz(__mask)))) +                              \
		  BUILD_BUG_ON_ZERO(                                                                                           \
			  __builtin_choose_expr(__is_constexpr(__val), (~((__mask) >> __builtin_ctz(__mask)) & (__val)), 0))))

/**
 * REG_FIELD_GET() - Extract a u32 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to extract the bitfield value from
 *
 * Local copy: extract the u32 bitfield value defined by @__mask from @__val.
 * Uses __builtin_ctz() directly; no dependency on linux/bitfield.h.
 *
 * @return: Masked and shifted value of the field defined by @__mask in @__val.
 */
#ifndef REG_FIELD_GET
#define REG_FIELD_GET(__mask, __val) ((u32)(((__val) & (__mask)) >> __builtin_ctz(__mask)))
#endif /* REG_FIELD_GET */

/**
 * REG_FIELD_GET64() - Extract a u64 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to extract the bitfield value from
 *
 * Local copy: extract the u64 bitfield value defined by @__mask from @__val.
 * Uses __builtin_ctz() directly; no dependency on linux/bitfield.h.
 *
 * @return: Masked and shifted value of the field defined by @__mask in @__val.
 */
#define REG_FIELD_GET64(__mask, __val) ((u64)(((__val) & (__mask)) >> __builtin_ctz(__mask)))

/**
 * REG_FIELD_PREP16() - Prepare a u16 bitfield value
 * @__mask: shifted mask defining the field's length and position
 * @__val: value to put in the field
 *
 * Local copy of FIELD_PREP16() to generate an integer constant
 * expression, force u16 and for consistency with
 * REG_FIELD_GET16(), REG_BIT16() and REG_GENMASK16().
 *
 * @return: @__val masked and shifted into the field defined by @__mask.
 */
#define REG_FIELD_PREP16(__mask, __val)                                                                                \
	((u16)((((typeof(__mask))(__val) << __builtin_ctz(__mask)) & (__mask)) +                                           \
		   BUILD_BUG_ON_ZERO(!__is_constexpr(__mask)) + BUILD_BUG_ON_ZERO((__mask) == 0 || (__mask) > U16_MAX) +       \
		   BUILD_BUG_ON_ZERO(!IS_POWER_OF_2((__mask) + (1ULL << __builtin_ctz(__mask)))) +                             \
		   BUILD_BUG_ON_ZERO(                                                                                          \
			   __builtin_choose_expr(__is_constexpr(__val), (~((__mask) >> __builtin_ctz(__mask)) & (__val)), 0))))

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

/*
 * Power Well Registers
 */

/* DBUF (Display Buffer) Control Registers */
#define DBUF_CTL_S0 0x45008
#define DBUF_CTL_S1 0x44fe8
#define DBUF_CTL_S2 0x44300
#define DBUF_CTL_S3 0x44304

/* DBUF_CTL bits */
#define DBUF_POWER_REQUEST (1 << 31)
#define DBUF_POWER_STATE (1 << 30)
/* DBUF_CTL bits [18:16]: MinTrackerStateService — must equal MBUS_CTL_TRANS_THROTTLE_MIN */
#define DBUF_CTL_MIN_TRACKER_MASK REG_GENMASK(18, 16)
#define DBUF_CTL_MIN_TRACKER(x) REG_FIELD_PREP(DBUF_CTL_MIN_TRACKER_MASK, (x))

/* Power Well Control Registers */
#define PWR_WELL_CTL2 0x45404

/* Power well request/state bit helpers (HSW/Xe convention) */
#define PWR_WELL_CTL_REQ(pw_idx) (0x2 << ((pw_idx) * 2))
#define PWR_WELL_CTL_STATE(pw_idx) (0x1 << ((pw_idx) * 2))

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
#define PWR_WELL_IDX_PW_2 1
#define PWR_WELL_IDX_PW_A 5
#define PWR_WELL_IDX_PW_B 6
#define PWR_WELL_IDX_PW_C 7
#define PWR_WELL_IDX_PW_D 8

/* Timeout for power well enable (in microseconds) */
#define POWER_WELL_TIMEOUT_US 1000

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

#define _XELPDP_PORT_CLOCK_CTL_USBC1_BASE 0x16F260
#define XELPDP_PORT_CLOCK_CTL(port) (USBC_REG_BASE(_XELPDP_PORT_CLOCK_CTL_USBC1_BASE, XE2_PORT_IDX(port)))

#define XELPDP_LANE_PCLK_PLL_REQUEST(lane) REG_BIT(31 - ((lane) * 4))
#define XELPDP_LANE_PCLK_PLL_ACK(lane) REG_BIT(30 - ((lane) * 4))
#define XELPDP_LANE_PCLK_REFCLK_REQUEST(lane) REG_BIT(29 - ((lane) * 4))
#define XELPDP_LANE_PCLK_REFCLK_ACK(lane) REG_BIT(28 - ((lane) * 4))

/* PORT_CLOCK_CTL - Based on working DDI-B address 0x16FC60 */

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

/* PORT_BUF_CTL4 bits: W1C timeout status flags (set by HW, cleared by SW write-1) */
#define XELPDP_LANE0_POWERDOWN_FSM_TIMED_OUT REG_BIT(30)
#define XELPDP_LANE1_POWERDOWN_FSM_TIMED_OUT REG_BIT(14)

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
#define PHY_CX0_TX_CONTROL(tx, control) (0x400 + ((tx) - 1) * 0x200 + (control))
#define CONTROL2_DISABLE_SINGLE_TX REG_BIT(6)

/* Lane-specific bit definitions */
#define XELPDP_LANE_PIPE_RESET(lane) ((lane) == 0 ? (1U << 31) : (1U << 30))
#define XELPDP_LANE_PHY_CURRENT_STATUS(lane) ((lane) == 0 ? (1U << 29) : (1U << 28))
#define XELPDP_LANE_POWERDOWN_UPDATE(lane) ((lane) == 0 ? (1U << 25) : (1U << 24))

/* Power state control - lane-specific masks (bits 23-20 for lane 0, 19-16 for lane 1) */
#define XELPDP_LANE0_POWERDOWN_NEW_STATE_MASK (0xF << 20)
#define XELPDP_LANE1_POWERDOWN_NEW_STATE_MASK (0xF << 16)
#define XELPDP_LANE_POWERDOWN_NEW_STATE(lane, val) ((lane) == 0 ? (((val) & 0xF) << 20) : (((val) & 0xF) << 16))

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

/* PHY power states */
#define XELPDP_P0_STATE_ACTIVE 0x0
#define XELPDP_P2_STATE_READY 0x2
#define XELPDP_P2PG_STATE_DISABLE 0x9
#define XELPDP_P2_STATE_RESET 0x2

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

/* WM_LINETIME registers */
#define WM_LINETIME_A 0x45270
#define WM_LINETIME(pipe) (WM_LINETIME_A + ((pipe) * 4))
#define HSW_LINETIME_MASK REG_GENMASK(8, 0)
#define HSW_LINETIME(x) REG_FIELD_PREP(HSW_LINETIME_MASK, (x))
/* ceiling-divide: roundup(htotal * 8 * 1000 / pxl_clk_khz) */
#define WM_LINETIME_CALC(htotal, pxl_clk_khz) ((u32)(((u64)(htotal) * 8 * 1000 + (pxl_clk_khz) - 1) / (pxl_clk_khz)))
/* Transcoder Timing Registers (base for Transcoder A) */
#define TRANS_A_OFFSET 0x60000

/* Transcoder clock select registers (4-byte stride: A=0x46140, B=0x46144, C=0x46148, D=0x4614C) */
#define TRANS_CLK_SEL_A 0x46140

/* Compute TRANS_CLK_SEL register for any transcoder index (A–D) via 4-byte stride */
#define TRANS_CLK_SEL(trans) (TRANS_CLK_SEL_A + ((trans) * 4))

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

/* TGL+ transcoder clock select encoding */
#define TGL_TRANS_CLK_SEL_DISABLED (0x0 << 28)
#define TGL_TRANS_CLK_SEL_PORT(port) (((port) + 1) << 28)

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
#define TRANS_DDI_MODE_SELECT_HDMI (0 << 24)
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

/*
 * DDI Buffer Registers
 */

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
	((port) == 0 ? DDI_BUF_CTL_A : (port) == 1 ? DDI_BUF_CTL_B : (port) == 2 ? DDI_BUF_CTL_USBC1 : DDI_BUF_CTL_USBC2)

/* DDI_BUF_CTL bits */
#define DDI_BUF_ENABLE (1 << 31)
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

/* VGA control */
#define VGA_CONTROL 0x41000
#define VGA_DISPLAY_DISABLE (1U << 31)

/* DDI Buffer enable timeout */
#define DDI_BUF_ENABLE_TIMEOUT_US 5000

/*
 * Display Plane Registers
 */

#define PLANE_CTL_1_A 0x70180

#define PLANE_COLOR_CTL_1_A 0x701cc					/* GLK+ plane gamma/CSC control */
#define PLANE_COLOR_CTL_PLANE_GAMMA_DISABLE BIT(13) /* bypass plane gamma LUT */

/* Compute plane registers for any pipe (offset 0x1000 per pipe) */
#define PLANE_CTL(pipe) (PLANE_CTL_1_A + ((pipe) * 0x1000))
#define PLANE_COLOR_CTL(pipe) (PLANE_COLOR_CTL_1_A + ((pipe) * 0x1000))
#define PLANE_SURF(pipe) (PLANE_SURF_1_A + ((pipe) * 0x1000))
#define PLANE_STRIDE(pipe) (PLANE_STRIDE_1_A + ((pipe) * 0x1000))
#define PLANE_SIZE(pipe) (PLANE_SIZE_1_A + ((pipe) * 0x1000))
#define PLANE_POS(pipe) (PLANE_POS_1_A + ((pipe) * 0x1000))

#define PLANE_SURF_1_A 0x7019C

#define PLANE_STRIDE_1_A 0x70188

#define PLANE_SIZE_1_A 0x70190

#define PLANE_POS_1_A 0x7018C

/* PLANE_AUX_DIST: distance to auxiliary (CCS/compression) surface; write 0 for no aux */
#define PLANE_AUX_DIST_1_A 0x701C0
#define PLANE_AUX_DIST(pipe) (PLANE_AUX_DIST_1_A + ((pipe) * 0x1000))

/* PLANE_OFFSET: source pixel offset within the surface (tiled modes only) */
#define PLANE_OFFSET_1_A 0x701A4
#define PLANE_OFFSET_1_B 0x711A4
#define PLANE_OFFSET_1_C 0x721A4
#define PLANE_OFFSET_1_D 0x731A4
#define PLANE_OFFSET(pipe) (PLANE_OFFSET_1_A + ((pipe) * 0x1000))

/* PLANE_CTL bits */
#define PLANE_ENABLE (1 << 31)
#define PLANE_FORMAT_XRGB8888 (4 << 24)
/* PLANE_CTL tiling mode bits [12:10] */
#define PLANE_TILING_NONE (0 << 10)
#define PLANE_TILING_X (1 << 10)
#define PLANE_TILING_4 (5 << 10)	  /* Tile-4 (XE_LPD+): 128B x 32 rows */
/* Flat-CCS render decompression: display engine reads compressed BO and
 * decompresses on-the-fly per PAT COMP_EN. Stable across Xe2/MTL/LNL/PTL. */
#define PLANE_CTL_RENDER_DECOMPRESSION_ENABLE (1 << 15)
#define PLANE_ALLOW_DB_STALL (1 << 3) /* AllowDbStall: stall DB updates — GOP always sets for active planes */

/*
 * Plane Watermark registers (plane 1 = primary, per-pipe).
 * PLANE_WM_0: WM level 0 (minimum latency tolerance).
 * PLANE_WM_SAGV: SAGV (System Agent Governor) watermark.
 * Per i915 skl_universal_plane_regs.h: bit[31]=EN, bits[26:14]=LINES, bits[12:0]=BLOCKS.
 */
#define PLANE_WM_1_A_0 0x70240
#define PLANE_WM_0(pipe) (PLANE_WM_1_A_0 + ((pipe) * 0x1000))
#define PLANE_WM_N(pipe, n) (PLANE_WM_1_A_0 + ((pipe) * 0x1000) + ((n) * 4))
#define PLANE_WM_SAGV_1_A 0x70258
#define PLANE_WM_SAGV_REG(pipe) (PLANE_WM_SAGV_1_A + ((pipe) * 0x1000))
#define PLANE_WM_SAGV_TRANS_1_A 0x7025c
#define PLANE_WM_SAGV_TRANS_REG(pipe) (PLANE_WM_SAGV_TRANS_1_A + ((pipe) * 0x1000))
#define PLANE_WM_TRANS_1_A 0x70268
#define PLANE_WM_TRANS_REG(pipe) (PLANE_WM_TRANS_1_A + ((pipe) * 0x1000))
#define PLANE_WM_NUM_LEVELS 6 /* levels 0..5 */
#define PLANE_WM_EN REG_BIT(31)
#define PLANE_WM_IGNORE_LINES REG_BIT(29) /* Level 0: use blocks-only threshold */
#define PLANE_WM_LINES_MASK REG_GENMASK(26, 14)
#define PLANE_WM_BLOCKS_MASK REG_GENMASK(12, 0)

/* Cursor watermarks (no cursor plane used; must be zeroed to disable) */
#define CUR_WM_0_1_A 0x70140
/* Levels 1-5 are 4 bytes apart starting from CUR_WM_0 */
#define CUR_WM_N_REG(pipe, n) (CUR_WM_0_1_A + ((pipe) * 0x1000) + ((n) * 4))
#define CUR_WM_NUM_LEVELS 6 /* levels 0..5 */
#define CUR_WM_SAGV_1_A 0x70158
#define CUR_WM_SAGV_REG(pipe) (CUR_WM_SAGV_1_A + ((pipe) * 0x1000))
#define CUR_WM_SAGV_TRANS_1_A 0x7015c
#define CUR_WM_SAGV_TRANS_REG(pipe) (CUR_WM_SAGV_TRANS_1_A + ((pipe) * 0x1000))
#define CUR_WM_TRANS_1_A 0x70168
#define CUR_WM_TRANS_REG(pipe) (CUR_WM_TRANS_1_A + ((pipe) * 0x1000))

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
#define LATENCY_LP2_LP3 0x45784			   /* [12:0]=L2 μs,  [28:16]=L3 μs */
#define LATENCY_LP4_LP5 0x45788			   /* [12:0]=L4 μs,  [28:16]=L5 μs */
#define LATENCY_SAGV 0x4578C			   /* [12:0]=SAGV additional latency μs */
#define LATENCY_LP_MASK REG_GENMASK(12, 0) /* 13-bit latency field */
#define LATENCY_LP_HI_SHIFT 16
#define LATENCY_DEFAULT_L0_US 6 /* fallback when PCODE reports 0 */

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

#define PS_SCALER_EN BIT(31)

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
#define CDCLK_CTL 0x46000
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
#define CDCLK_PLL_ENABLE 0x46070
#define CDCLK_PLL_PLL_ENABLE BIT(31)   /* enable the PLL */
#define CDCLK_PLL_LOCK BIT(30)		   /* PLL locked */
#define CDCLK_PLL_FREQ_REQ BIT(23)	   /* request freq change (crawl) */
#define CDCLK_PLL_FREQ_REQ_ACK BIT(22) /* freq change acknowledged */
#define CDCLK_PLL_RATIO_MASK 0xffu	   /* bits [7:0]: VCO = 38400 × ratio kHz */

/* Reference clock (fixed by hardware strapping on PTL/WCL) */
#define CDCLK_REFCLK_KHZ 38400u

/* (MBUS_CTL at 0x4438c is defined above, in the CDCLK section) */

#endif /* _XE_DISPLAY_REGS_H_ */
