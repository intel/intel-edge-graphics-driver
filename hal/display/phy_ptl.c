/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */
/*
 * Display PHY (Physical Layer) backend for PTL/WCL
 * C10 and C20 PHY and PLL initialization via the CX0 message bus, for HDMI
 * and DP outputs
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/phy.h"
#include "display/phy_platform.h"
#include "regs/cmn_display_regs.h"
#include "phy_ptl.h"

/*
 * Static forward declarations.
 *
 * Several functions near the top of the file (in their natural grouping) call
 * helpers that are defined further down.  Rather than reordering the entire
 * file, we forward-declare the helpers here.  All remain file-private.
 */
static int __intel_cx0_write_once(u8 port, u8 lane, u16 addr, u32 data, bool committed);
static int intel_cx0_wait_for_ack(u8 port, int command, int lane, u32 *val);
static int intel_cx0_rmw(u8 port, u8 lane_mask, u16 addr, u8 clear, u8 set, bool committed);
static int __intel_cx0_read(u8 port, int lane, u16 addr);
static int intel_c10_msgbus_access_begin(u8 port, u8 lane_mask);
static int intel_c10_msgbus_access_commit(u8 port, u8 lane_mask, bool master_lane);
static int intel_c10_pll_program(u8 port, bool is_dp, u32 clk_khz);
static int intel_c20_pll_program_dp(u8 port, u32 link_rate_khz);
static int c20_dp14_vs_pe_to_idx(u8 vs, u8 pe);
static int intel_cx0_powerdown_change_sequence(u8 port, u8 lane_mask, u8 state);
static void intel_cx0_setup_powerdown(u8 port);

struct c20_dp_signal_level;

struct iegd_phy_backend_ops
{
	const char *name;
	int (*program_pll)(u8 port, bool is_dp, u32 pxl_clk_khz, u32 link_rate_khz);
	int (*set_dp_signal_levels)(u8 port, const struct c20_dp_signal_level *lvl);
	void (*disable)(u8 port);
};

/*
 * C20 PHY SRAM indirect-write gateway registers (accessed via CX0 message bus).
 * To write a 16-bit value to a C20 SRAM address:
 *   1. write high byte of addr → PHY_C20_WR_ADDRESS_H (uncommitted)
 *   2. write low  byte of addr → PHY_C20_WR_ADDRESS_L (uncommitted)
 *   3. write high byte of data → PHY_C20_WR_DATA_H    (uncommitted)
 *   4. write low  byte of data → PHY_C20_WR_DATA_L    (committed)
 * Addresses sourced from i915 intel_cx0_phy_regs.h.
 */
#define PHY_C20_WR_ADDRESS_L 0xC02
#define PHY_C20_WR_ADDRESS_H 0xC03
#define PHY_C20_WR_DATA_L 0xC04
#define PHY_C20_WR_DATA_H 0xC05

/*
 * CX0 TX drive-strength override registers (PHY VDR mailbox address space).
 * Used to set DP voltage-swing and pre-emphasis levels during link training.
 *
 * From i915/intel_cx0_phy_regs.h:
 *   PHY_CX0_VDROVRD_CTL(lane, tx, ctrl) = 0xD80 + ((lane ^ tx) * 0x10) + ctrl
 *     ctrl 0 = pre_cursor, ctrl 1 = vswing, ctrl 2 = post_cursor
 *   PHY_C10_VDR_OVRD (0xD71): bit 0=TX1 enable, bit 2=TX2 enable
 */
#define PHY_CX0_VDROVRD_BASE 0xD80u
#define PHY_CX0_VDROVRD_CTL(lane, tx, ctrl) ((u16)(PHY_CX0_VDROVRD_BASE + (((lane) ^ (tx)) * 0x10u) + (ctrl)))
#define PHY_CX0_VDROVRD_LEVEL_MASK 0x3fu
#define PHY_C10_VDR_OVRD 0xD71u
#define PHY_C10_VDR_OVRD_TX1_EN 0x01u /* bit 0 */
#define PHY_C10_VDR_OVRD_TX2_EN 0x04u /* bit 2 */

/* Pre-calculated C10 PLL state for 640x480@60Hz HDMI (25.175 MHz) */
/* VERIFIED WORKING */
static const u32 c10_pll_25175[20] = {0x4, 0, 0xB2, 0, 0, 0, 0, 0, 0, 0x1, 0, 0, 0, 0, 0, 0xD, 0x6, 0x8F, 0x84, 0x23};
static const u32 c10_cmn_25175 = 0x1;
static const u32 c10_tx_25175 = 0x10;

/* Pre-calculated C10 PLL state for 1024x768@60Hz HDMI (65.0 MHz) */
/* VERIFIED WORKING */
static const u32 c10_pll_65000[20] = {0xF4, 0,	  0x66, 0,	  0,	0,	  0,	0,	  0,	0xFF,
									  0xFF, 0x55, 0xB5, 0x55, 0x55, 0x0B, 0x09, 0xCF, 0x84, 0x23};
static const u32 c10_cmn_65000 = 0x1;
static const u32 c10_tx_65000 = 0x10;

/* Pre-calculated C10 PLL state for 1280x720@60Hz HDMI (74.25 MHz) */
/* VERIFIED WORKING */
static const u32 c10_pll_74250[20] = {0xF4, 0, 0x7A, 0, 0, 0,	0,	 0,	  0x20, 0x1,
									  0,	0, 0x58, 0, 0, 0xB, 0x6, 0xF, 0x85, 0x23};
static const u32 c10_cmn_74250 = 0x1;
static const u32 c10_tx_74250 = 0x10;

/* Pre-calculated C10 PLL state for 1920x1080@60Hz HDMI (148.5 MHz) */
/* VERIFIED WORKING */
static const u32 c10_pll_148500[20] = {0xF4, 0, 0x7A, 0, 0, 0,	 0,	  0,   0x20, 0x1,
									   0,	 0, 0x58, 0, 0, 0xA, 0x6, 0xF, 0x85, 0x23};
static const u32 c10_cmn_148500 = 0x1;
static const u32 c10_tx_148500 = 0x10;

/*
 * C10 PLL state for 2560x1440@60Hz HDMI (241.5 MHz).
 * Source: Xe hardware trace, port B msgbus writes during active 2K HDMI session.
 * Verified against i915 reference mtl_c10_hdmi_241500 — all bytes match except
 * C08: i915 table has 0x20, Xe hardware writes 0x00. Hardware trace used as ground truth.
 * Uses a different VCO configuration from all other HDMI entries in this table.
 */
static const u32 c10_pll_241500[20] = {
	0x34, 0x00, /* C00 C01 */
	0xDA, 0x00, /* C02 C03 */
	0x00, 0x00, /* C04 C05 */
	0x00, 0x00, /* C06 C07 */
	0x00, 0xFF, /* C08 C09: C08=0x00 (Xe HW); i915 table has 0x20 — HW wins */
	0xFF, 0x00, /* C0A C0B */
	0xC8, 0x00, /* C0C C0D */
	0x00, 0x0A, /* C0E C0F */
	0x08, 0xCF, /* C10 C11 */
	0x84, 0x23, /* C12 C13 */
};
static const u32 c10_cmn_241500 = 0x1;
static const u32 c10_tx_241500 = 0x10;

/*
 * C10 PLL state for 3840x2160@30Hz HDMI (297.0 MHz).
 * DERIVED from the 148.5 MHz table: same VCO (multiplier, charge-pump, fracN);
 * only C0F differs — mpllb_tx_clk_div decremented from 0x0A (÷4 → 148.5 MHz)
 * to 0x09 (÷2 → 297.0 MHz).  The same ÷2 step is confirmed in Intel spec
 * between the 74.25 MHz and 148.5 MHz columns (C0F: 0x0B → 0x0A).
 * Timings for this mode captured from Xe hardware trace
 * (xe_hdmi_4k_traces_20260522_141018.txt): HTOTAL=4400, VTOTAL=2250,
 * HFP=176, HS=88, HBP=296, VFP=8, VS=10, VBP=72, +H/+V (CTA-861 VIC 95).
 * NOTE: hardware must be verified at 297 MHz once a suitable HDMI 2.0
 * cable/monitor is available.
 */
static const u32 c10_pll_297000[20] = {
	0xF4, 0x00, /* C00 C01 */
	0x7A, 0x00, /* C02 C03 */
	0x00, 0x00, /* C04 C05 */
	0x00, 0x00, /* C06 C07 */
	0x20, 0x01, /* C08 C09 */
	0x00, 0x00, /* C0A C0B */
	0x58, 0x00, /* C0C C0D */
	0x00, 0x09, /* C0E C0F: tx_clk_div=1 (÷2 → 297 MHz) */
	0x06, 0x0F, /* C10 C11 */
	0x85, 0x23, /* C12 C13 */
};
static const u32 c10_cmn_297000 = 0x1;
static const u32 c10_tx_297000 = 0x10;

/*
 * C10 PLL state for DP RBR (1.62 Gbps link symbol rate = 162000 kHz).
 *
 * Bytes match Linux kernel mtl_c10_dp_rbr (intel_cx0_phy.c).  The VCO band,
 * multiplier and fractional quotient differ from HBR/HBR2, and the MPLL TX
 * clock divider is /4 (pll[15]=0x02).
 *
 * CMN = 0x21 (DP mode bit set), TX = 0x10.
 */
static const u32 c10_pll_dp_rbr[20] = {
	0xB4, 0x00, /* C00 / C01 */
	0x30, 0x01, /* C02 / C03: MPLL multiplier */
	0x26, 0x0C, /* C04 / C05 */
	0x98, 0x46, /* C06 / C07 */
	0x01, 0x01, /* C08 / C09 */
	0x00, 0x00, /* C0A / C0B */
	0xC0, 0x00, /* C0C / C0D: MPLL fractional quotient */
	0x00, 0x02, /* C0E / C0F: MPLL TX clock divider = 4 → 1.62 Gbps */
	0x84, 0x4F, /* C10 / C11: MPLL cp_int / int_gs */
	0xE5, 0x23, /* C12 / C13: MPLL cp_prop / prop_gs / v2i */
};
static const u32 c10_cmn_dp_rbr = 0x21;
static const u32 c10_tx_dp_rbr = 0x10;

/*
 * C10 PLL state for DP HBR (2.7 Gbps link symbol rate = 270000 kHz).
 *
 * Bytes match Linux kernel mtl_c10_dp_hbr1 (intel_cx0_phy.c, struct
 * intel_c10pll_state).  PTL/WCL uses the same MTL C10 PLL programming
 * tables.  HBR1 and HBR2 differ only in pll[15] (TX clock divider):
 * HBR1 uses /2 (pll[15]=0x01) and HBR2 uses /1 (pll[15]=0x00); the
 * upstream 10 GHz VCO is identical, so all other fields are the same.
 *
 * The previous IEGD HBR table was a botched derivation from the
 * eDP r324 column (wrong VCO band, wrong multiplier, wrong fracn_quot,
 * wrong tx_clk_div) that left the line symbol rate far off 2.7 Gbps.
 * DP clock recovery could therefore never converge on this sink: the
 * link_status read back 00 00 80 (no CR_DONE) at every voltage swing.
 *
 * CMN = 0x21 (DP mode bit set), TX = 0x10.
 */
static const u32 c10_pll_dp_hbr[20] = {
	0xF4, 0x00, /* C00 / C01 */
	0xF8, 0x00, /* C02 / C03: MPLL multiplier */
	0x20, 0x0A, /* C04 / C05 */
	0x29, 0x10, /* C06 / C07 */
	0x01, 0x01, /* C08 / C09 */
	0x00, 0x00, /* C0A / C0B */
	0xA0, 0x00, /* C0C / C0D: MPLL fractional quotient */
	0x00, 0x01, /* C0E / C0F: MPLL TX clock divider = 1 → 2.7 Gbps */
	0x84, 0x4F, /* C10 / C11: MPLL cp_int / int_gs */
	0xE5, 0x23, /* C12 / C13: MPLL cp_prop / prop_gs / v2i */
};
static const u32 c10_cmn_dp_hbr = 0x21; /* DP mode bit set (vs 0x01 for HDMI) */
static const u32 c10_tx_dp_hbr = 0x10;

/*
 * C10 PLL state for DP HBR2 (5.4 Gbps link symbol rate = 540000 kHz).
 *
 * Bytes match Linux kernel mtl_c10_dp_hbr2 (intel_cx0_phy.c, struct
 * intel_c10pll_state).  PTL/WCL uses the same MTL C10 PLL programming
 * tables.  The previous IEGD HBR2 table (derived from HBR by flipping
 * only C0F) had the wrong MPLL multiplier / fractional divider /
 * VCO-band settings — the PLL still locked close enough for DP clock
 * recovery to succeed on the link-training preamble, but channel
 * equalization could never converge because the bit clock was off.
 *
 * CMN = 0x21 (DP mode bit set), TX = 0x10.
 */
static const u32 c10_pll_dp_hbr2[20] = {
	0xF4, 0x00, /* C00 / C01 */
	0xF8, 0x00, /* C02 / C03: MPLL multiplier */
	0x20, 0x0A, /* C04 / C05 */
	0x29, 0x10, /* C06 / C07 */
	0x01, 0x01, /* C08 / C09 */
	0x00, 0x00, /* C0A / C0B */
	0xA0, 0x00, /* C0C / C0D: MPLL fractional quotient */
	0x00, 0x00, /* C0E / C0F: MPLL TX clock divider = 0 → 5.4 Gbps */
	0x84, 0x4F, /* C10 / C11: MPLL cp_int / int_gs */
	0xE5, 0x23, /* C12 / C13: MPLL cp_prop / prop_gs / v2i */
};
static const u32 c10_cmn_dp_hbr2 = 0x21;
static const u32 c10_tx_dp_hbr2 = 0x10;

/**
 * struct c10_phy_profile - C10 PLL profile for a specific pixel clock
 * @pixel_clock_khz: Target pixel clock in kHz (link symbol rate for DP profiles)
 * @is_dp: True for a DP link-rate profile, false for an HDMI pixel-clock profile
 * @pll_state: Register programming image for the PLL
 * @cmn_val: Common lane configuration value
 * @tx_val: TX lane configuration value
 * @mode_name: Human-readable mode name for logging
 */
struct c10_phy_profile
{
	u32 pixel_clock_khz;
	bool is_dp;
	const u32 *pll_state;
	u32 cmn_val;
	u32 tx_val;
	const char *mode_name;
};

static const struct c10_phy_profile c10_phy_profiles[] = {
	{
		/* VESA DMT 640x480@60 nominal clock */
		.pixel_clock_khz = 25175,
		.pll_state = c10_pll_25175,
		.cmn_val = c10_cmn_25175,
		.tx_val = c10_tx_25175,
		.mode_name = "640x480@60Hz",
	},
	{
		/* HDMI-compatible rounded variant for 640x480@60 */
		.pixel_clock_khz = 25200,
		.pll_state = c10_pll_25175,
		.cmn_val = c10_cmn_25175,
		.tx_val = c10_tx_25175,
		.mode_name = "640x480@60Hz",
	},
	{
		/* VESA DMT 1024x768@60 */
		.pixel_clock_khz = 65000,
		.pll_state = c10_pll_65000,
		.cmn_val = c10_cmn_65000,
		.tx_val = c10_tx_65000,
		.mode_name = "1024x768@60Hz",
	},
	{
		/* CTA-861 / HDMI 1280x720p60 */
		.pixel_clock_khz = 74250,
		.pll_state = c10_pll_74250,
		.cmn_val = c10_cmn_74250,
		.tx_val = c10_tx_74250,
		.mode_name = "1280x720@60Hz",
	},
	{
		/* CTA-861 / HDMI 1920x1080p60 */
		.pixel_clock_khz = 148500,
		.pll_state = c10_pll_148500,
		.cmn_val = c10_cmn_148500,
		.tx_val = c10_tx_148500,
		.mode_name = "1920x1080@60Hz",
	},
	{
		/* DP RBR — 1.62 Gbps link symbol rate (keyed by link_rate_khz) */
		.pixel_clock_khz = 162000,
		.is_dp = true,
		.pll_state = c10_pll_dp_rbr,
		.cmn_val = c10_cmn_dp_rbr,
		.tx_val = c10_tx_dp_rbr,
		.mode_name = "DP RBR 1.62Gbps",
	},
	{
		/* DP HBR — 2.7 Gbps link symbol rate (keyed by link_rate_khz) */
		.pixel_clock_khz = 270000,
		.is_dp = true,
		.pll_state = c10_pll_dp_hbr,
		.cmn_val = c10_cmn_dp_hbr,
		.tx_val = c10_tx_dp_hbr,
		.mode_name = "DP HBR 2.7Gbps",
	},
	{
		/* DP HBR2 — 5.4 Gbps link symbol rate (keyed by link_rate_khz) */
		.pixel_clock_khz = 540000,
		.is_dp = true,
		.pll_state = c10_pll_dp_hbr2,
		.cmn_val = c10_cmn_dp_hbr2,
		.tx_val = c10_tx_dp_hbr2,
		.mode_name = "DP HBR2 5.4Gbps",
	},
	{
		/* VESA CVT-RB 2560x1440@60 HDMI (241.5 MHz) */
		.pixel_clock_khz = 241500,
		.pll_state = c10_pll_241500,
		.cmn_val = c10_cmn_241500,
		.tx_val = c10_tx_241500,
		.mode_name = "2560x1440@60Hz",
	},
	{
		/* CTA-861 VIC 95 — 3840x2160@30Hz HDMI (297.0 MHz, derived) */
		.pixel_clock_khz = 297000,
		.pll_state = c10_pll_297000,
		.cmn_val = c10_cmn_297000,
		.tx_val = c10_tx_297000,
		.mode_name = "3840x2160@30Hz",
	}};

/**
 * struct c20_dp_sram_entry - C20 PHY SRAM address/value pair
 * @addr: SRAM offset to program
 * @val: Value to write at @addr
 *
 * Address constants (from SnpsPhyC20.h via Xe3PtlRegs.h):
 *   TX_CNTX_CFG_2=0xCF2C  TX_CNTX_CFG_1=0xCF2D  TX_CNTX_CFG_0=0xCF2E
 *   CMN_CNTX_CFG_3=0xCDA7 CMN_CNTX_CFG_2=0xCDA8 CMN_CNTX_CFG_1=0xCDA9 CMN_CNTX_CFG_0=0xCDAA
 *   MPLLB_CNTX_CFG_10=0xCB50 .. MPLLB_CNTX_CFG_0=0xCB5A
 */
struct c20_dp_sram_entry
{
	u16 addr;
	u16 val;
};

static const struct c20_dp_sram_entry c20_dp_hbr_cntx_a[] = {
	{0xCF2C, 0x0000}, /* TX_CNTX_CFG_2 */
	{0xCF2D, 0x4800}, /* TX_CNTX_CFG_1 */
	{0xCF2E, 0xBE88}, /* TX_CNTX_CFG_0 */
	{0xCDA7, 0x0000}, /* CMN_CNTX_CFG_3 */
	{0xCDA8, 0x0000}, /* CMN_CNTX_CFG_2 */
	{0xCDA9, 0x0005}, /* CMN_CNTX_CFG_1 */
	{0xCDAA, 0x0500}, /* CMN_CNTX_CFG_0 */
	{0xCB50, 0x0000}, /* MPLLB_CNTX_CFG_10 */
	{0xCB51, 0x0000}, /* MPLLB_CNTX_CFG_9  */
	{0xCB52, 0x5000}, /* MPLLB_CNTX_CFG_8  */
	{0xCB53, 0x0001}, /* MPLLB_CNTX_CFG_7  */
	{0xCB54, 0x2000}, /* MPLLB_CNTX_CFG_6  */
	{0xCB55, 0x3F81}, /* MPLLB_CNTX_CFG_5  */
	{0xCB56, 0x4B9A}, /* MPLLB_CNTX_CFG_4  */
	{0xCB57, 0xBFC1}, /* MPLLB_CNTX_CFG_3  */
	{0xCB58, 0xCC9C}, /* MPLLB_CNTX_CFG_2  */
	{0xCB59, 0x2110}, /* MPLLB_CNTX_CFG_1  */
	{0xCB5A, 0x308C}, /* MPLLB_CNTX_CFG_0  */
};

/*
 * Context-B mirror of c20_dp_hbr_cntx_a.  Identical values; B SRAM addresses
 * are offset from A: TX -4, CMN -5, MPLLB -12 (per SnpsPhyC20.h Xe3 enum).
 */
static const struct c20_dp_sram_entry c20_dp_hbr_cntx_b[] = {
	{0xCF28, 0x0000}, /* TX_CNTX_CFG_2  (B) */
	{0xCF29, 0x4800}, /* TX_CNTX_CFG_1  (B) */
	{0xCF2A, 0xBE88}, /* TX_CNTX_CFG_0  (B) */
	{0xCDA2, 0x0000}, /* CMN_CNTX_CFG_3 (B) */
	{0xCDA3, 0x0000}, /* CMN_CNTX_CFG_2 (B) */
	{0xCDA4, 0x0005}, /* CMN_CNTX_CFG_1 (B) */
	{0xCDA5, 0x0500}, /* CMN_CNTX_CFG_0 (B) */
	{0xCB44, 0x0000}, /* MPLLB_CNTX_CFG_10 (B) */
	{0xCB45, 0x0000}, /* MPLLB_CNTX_CFG_9  (B) */
	{0xCB46, 0x5000}, /* MPLLB_CNTX_CFG_8  (B) */
	{0xCB47, 0x0001}, /* MPLLB_CNTX_CFG_7  (B) */
	{0xCB48, 0x2000}, /* MPLLB_CNTX_CFG_6  (B) */
	{0xCB49, 0x3F81}, /* MPLLB_CNTX_CFG_5  (B) */
	{0xCB4A, 0x4B9A}, /* MPLLB_CNTX_CFG_4  (B) */
	{0xCB4B, 0xBFC1}, /* MPLLB_CNTX_CFG_3  (B) */
	{0xCB4C, 0xCC9C}, /* MPLLB_CNTX_CFG_2  (B) */
	{0xCB4D, 0x2110}, /* MPLLB_CNTX_CFG_1  (B) */
	{0xCB4E, 0x308C}, /* MPLLB_CNTX_CFG_0  (B) */
};

/**
 * find_c10_phy_profile - Look up a supported C10 clock profile
 * @is_dp: True to match DP link-rate profiles, false for HDMI pixel clocks
 * @clk_khz: Requested pixel clock (HDMI) or link symbol rate (DP) in kHz
 *
 * Return: Matching profile, or NULL if the clock is unsupported.
 */
static const struct c10_phy_profile *find_c10_phy_profile(bool is_dp, u32 clk_khz)
{
	int i = 0;

	for (i = 0; i < ARRAY_SIZE(c10_phy_profiles); i++) {
		if (c10_phy_profiles[i].is_dp == is_dp && c10_phy_profiles[i].pixel_clock_khz == clk_khz) {
			return &c10_phy_profiles[i];
		}
	}

	return NULL;
}

#define for_each_cx0_lane_in_mask(__lane_mask, __lane)                                                                 \
	for ((__lane) = 0; (__lane) < 2; (__lane)++)                                                                       \
	oal_for_each_if((__lane_mask) & BIT(__lane))

/**
 * @brief Select PHY backend for a given device and port.
 * @param iegd_dev Pointer to the IEGD device structure.
 * @param port DDI port index.
 * @return Selected backend ID for the specified port.
 */
static enum iegd_phy_backend_id select_backend(const struct iegd_device *iegd_dev, u8 port)
{
	const struct iegd_display_phy_info *info = NULL;

	if (!iegd_dev || !iegd_dev->platform_desc) {
		return IEGD_PHY_BACKEND_INVALID;
	}
	info = iegd_dev->platform_desc->display_phy_info;

	if (!info || port >= ARRAY_SIZE(info->backend)) {
		return IEGD_PHY_BACKEND_INVALID;
	}

	return info->backend[port];
}

/**
 * iegd_port_is_c10 - Test whether a port uses the C10 PHY on the given platform
 * @iegd_dev: IEGD device
 * @port: DDI port number (0=A, 1=B, 2=TC1, 3=TC2)
 *
 * Returns true when the port is wired to the C10 (Synopsys) PHY on the
 * specified platform.  The boundary differs between PTL and WCL:
 *   PTL: port A only (0)
 *   WCL: ports A and B (0–1)
 *
 * Return: true if the port uses C10, false otherwise.
 */
bool iegd_port_is_c10(const struct iegd_device *iegd_dev, u8 port)
{
	return select_backend(iegd_dev, port) == IEGD_PHY_BACKEND_C10;
}

/**
 * iegd_port_is_c20 - Test whether a port uses the C20 PHY on the given platform
 * @iegd_dev: IEGD device
 * @port: DDI port number (0=A, 1=B, 2=TC1, 3=TC2)
 *
 * Return: true if the port uses C20, false otherwise.
 */
bool iegd_port_is_c20(const struct iegd_device *iegd_dev, u8 port)
{
	return select_backend(iegd_dev, port) == IEGD_PHY_BACKEND_C20;
}

/**
 * intel_cx0_get_pclk_refclk_request - Build refclk request bitmask for lanes
 * @lane_mask: Bitmask of CX0 lanes
 *
 * Return: Combined reference-clock request bits for the selected lanes.
 */
static u32 intel_cx0_get_pclk_refclk_request(u8 lane_mask)
{
	u32 val = 0;
	int lane = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane) { val |= XELPDP_LANE_PCLK_REFCLK_REQUEST(lane); }

	return val;
}

/**
 * intel_cx0_get_pclk_refclk_ack - Build refclk ACK bitmask for lanes
 * @lane_mask: Bitmask of CX0 lanes
 *
 * Return: Combined reference-clock acknowledgement bits for the selected lanes.
 */
static u32 intel_cx0_get_pclk_refclk_ack(u8 lane_mask)
{
	u32 val = 0;
	int lane = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane) { val |= XELPDP_LANE_PCLK_REFCLK_ACK(lane); }

	return val;
}

/**
 * intel_cx0_phy_lane_reset - Reset CX0 PHY lane
 * @port: DDI port number
 * @lane_reversal: Whether lane 1 supplies the reference clock instead of lane 0
 *
 * Return: 0 on success, -ETIMEDOUT if any poll step times out.
 */
static int intel_cx0_phy_lane_reset(u8 port, bool lane_reversal)
{
	int ret = 0;
	u32 ctl4 = 0;
	u8 owned_lane_mask = INTEL_CX0_BOTH_LANES;
	u8 lane_mask = lane_reversal ? INTEL_CX0_LANE1_MASK : INTEL_CX0_LANE0_MASK;
	u32 lane_pipe_reset = XELPDP_LANE_PIPE_RESET(0) | XELPDP_LANE_PIPE_RESET(1);
	u32 lane_phy_current_status = (XELPDP_LANE_PHY_CURRENT_STATUS(0) | XELPDP_LANE_PHY_CURRENT_STATUS(1));

	/*
	 * Clear any stale W1C timeout bits in PORT_BUF_CTL4 left over from a
	 * previous initialization.  These bits are set by HW on a powerdown-FSM
	 * timeout and persist across runs until SW writes 1 to clear them.
	 * Clearing them here ensures we can distinguish a new timeout from an old
	 * one.
	 */
	hal_read_reg(XELPDP_PORT_BUF_CTL4(port), &ctl4);
	if (ctl4 & (XELPDP_LANE0_POWERDOWN_FSM_TIMED_OUT | XELPDP_LANE1_POWERDOWN_FSM_TIMED_OUT)) {
		INFO("intel_cx0_phy_lane_reset: clearing stale PORT_BUF_CTL4 timeout bits (0x%x)\n", ctl4);
		hal_write_reg(XELPDP_PORT_BUF_CTL4(port),
					  ctl4 & (XELPDP_LANE0_POWERDOWN_FSM_TIMED_OUT | XELPDP_LANE1_POWERDOWN_FSM_TIMED_OUT));
	}

	if (hal_wait_for_set_reg(XELPDP_PORT_BUF_CTL1(port), XELPDP_PORT_BUF_SOC_PHY_READY,
							 XELPDP_PORT_BUF_SOC_READY_TIMEOUT_US)) {
		ERR("intel_cx0_phy_lane_reset: timeout waiting for PHY SOC ready\n");
		return -ETIMEDOUT;
	}

	hal_rmw_reg(XELPDP_PORT_BUF_CTL2(port), lane_pipe_reset, lane_pipe_reset);

	if (hal_wait_for_set_reg(XELPDP_PORT_BUF_CTL2(port), lane_phy_current_status, XELPDP_PORT_RESET_START_TIMEOUT_US)) {
		ERR("intel_cx0_phy_lane_reset: timeout waiting for PHY lane ready\n");
		return -ETIMEDOUT;
	}

	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port), intel_cx0_get_pclk_refclk_request(owned_lane_mask),
				intel_cx0_get_pclk_refclk_request(lane_mask));

	if (hal_wait_us(XELPDP_PORT_CLOCK_CTL(port), intel_cx0_get_pclk_refclk_ack(owned_lane_mask),
					intel_cx0_get_pclk_refclk_ack(lane_mask), XELPDP_REFCLK_ENABLE_TIMEOUT_US, NULL)) {
		ERR("intel_cx0_phy_lane_reset: timeout waiting for PHY refclk ack\n");
		return -ETIMEDOUT;
	}

	ret = intel_cx0_powerdown_change_sequence(port, INTEL_CX0_BOTH_LANES, XELPDP_P2_STATE_RESET);
	if (ret) {
		return ret;
	}

	intel_cx0_setup_powerdown(port);

	hal_rmw_reg(XELPDP_PORT_BUF_CTL2(port), lane_pipe_reset, 0);

	if (hal_wait_for_clear_reg(XELPDP_PORT_BUF_CTL2(port), lane_phy_current_status,
							   XELPDP_PORT_RESET_END_TIMEOUT_MS * 1000)) {
		ERR("intel_cx0_phy_lane_reset: timeout waiting for PHY lane ready\n");
		return -ETIMEDOUT;
	}

	return 0;
}

/**
 * intel_cx0_program_phy_lane - Program enabled/disabled PHY transmit lanes
 * @port: DDI port number
 * @lane_count: Number of active transmit lanes
 * @lane_reversal: Whether to enable transmit lanes in reverse order
 *
 * Return: 0 on success, negative error code on failure.
 */
static int intel_cx0_program_phy_lane(u8 port, int lane_count, bool lane_reversal)
{
	int i = 0;
	int ret = 0;
	u8 disables = 0;
	u8 owned_lane_mask = INTEL_CX0_BOTH_LANES;

	ret = intel_c10_msgbus_access_begin(port, owned_lane_mask);
	if (ret) {
		return ret;
	}

	if (lane_reversal) {
		disables = REG_GENMASK8(3, 0) >> lane_count;
	} else {
		disables = REG_GENMASK8(3, 0) << lane_count;
	}

	for (i = 0; i < 4; i++) {
		int tx = (i % 2) + 1;
		u8 lane_mask = i < 2 ? INTEL_CX0_LANE0_MASK : INTEL_CX0_LANE1_MASK;

		if (!(owned_lane_mask & lane_mask)) {
			continue;
		}

		ret = intel_cx0_rmw(port, lane_mask, PHY_CX0_TX_CONTROL(tx, 2), CONTROL2_DISABLE_SINGLE_TX,
							disables & BIT(i) ? CONTROL2_DISABLE_SINGLE_TX : 0, MB_WRITE_COMMITTED);
		if (ret) {
			return ret;
		}
	}

	return intel_c10_msgbus_access_commit(port, owned_lane_mask, false);
}

/**
 * intel_clear_response_ready_flag - Clear P2M response-ready and error flags
 * @port: DDI port number
 * @lane: CX0 lane index
 */
static void intel_clear_response_ready_flag(u8 port, u8 lane)
{
	hal_write_reg(XELPDP_PORT_P2M_MSGBUS_STATUS(port, lane),
				  XELPDP_PORT_P2M_RESPONSE_READY | XELPDP_PORT_P2M_ERROR_SET);
}

/**
 * intel_cx0_bus_reset - Reset CX0 message bus
 * @port: DDI port number
 * @lane: CX0 lane index
 */
static void intel_cx0_bus_reset(u8 port, u8 lane)
{
	hal_write_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_RESET);

	if (hal_wait_for_clear_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_RESET,
							   XELPDP_MSGBUS_TIMEOUT_MS * 1000)) {
		ERR("Failed to bring PHY to idle.\n");
		return;
	}

	hal_write_reg(XELPDP_PORT_P2M_MSGBUS_STATUS(port, lane),
				  XELPDP_PORT_P2M_RESPONSE_READY | XELPDP_PORT_P2M_ERROR_SET);
}

/**
 * __intel_cx0_write - Retry wrapper for one-lane mailbox writes
 * @port: DDI port number
 * @lane: CX0 lane index
 * @addr: PHY register address
 * @data: Value to write
 * @committed: Whether to request and validate a write acknowledgement
 *
 * Return: 0 on success, negative error code if all retries are exhausted.
 */
static int __intel_cx0_write(u8 port, u8 lane, u16 addr, u32 data, bool committed)
{
	int i = 0;
	int status = 0;

	/* 3 tries is assumed to be enough to write successfully */
	for (i = 0; i < 3; i++) {
		status = __intel_cx0_write_once(port, lane, addr, data, committed);

		if (status == 0) {
			return 0;
		}
	}

	ERR("PHY Write %04x failed after %d retries.\n", addr, i);
	return status;
}

/**
 * intel_cx0_write - Write mailbox data for each lane in a lane mask
 * @port: DDI port number
 * @lane_mask: Bitmask of CX0 lanes to update
 * @addr: PHY register address
 * @data: Value to write
 * @committed: Whether to request and validate write acknowledgements
 *
 * Return: 0 on success, negative error code from the first failing lane.
 */
static int intel_cx0_write(u8 port, u8 lane_mask, u16 addr, u32 data, bool committed)
{
	int lane = 0;
	int ret = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane)
	{
		ret = __intel_cx0_write(port, lane, addr, data, committed);
		if (ret) {
			return ret;
		}
	}

	return 0;
}

/**
 * __intel_cx0_write_once - Write to C10 PHY register via mailbox
 * @port: DDI port number
 * @lane: CX0 lane index
 * @addr: PHY register address
 * @data: Value to write
 * @committed: Whether to request and validate a write acknowledgement
 *
 * Return: 0 on success, negative error code on a transaction or ACK failure.
 */
static int __intel_cx0_write_once(u8 port, u8 lane, u16 addr, u32 data, bool committed)
{
	u32 val = 0;
	int ack = 0;

	if (hal_wait_for_clear_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_PENDING,
							   XELPDP_MSGBUS_TIMEOUT_MS * 1000)) {
		INFO("PHY Timeout waiting for previous transaction to complete. Resetting the bus.\n");
		intel_cx0_bus_reset(port, lane);
		return -ETIMEDOUT;
	}

	hal_write_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_PENDING |
															  (committed ? XELPDP_PORT_M2P_COMMAND_WRITE_COMMITTED
																		 : XELPDP_PORT_M2P_COMMAND_WRITE_UNCOMMITTED) |
															  XELPDP_PORT_M2P_DATA(data) |
															  XELPDP_PORT_M2P_ADDRESS(addr));

	if (hal_wait_for_clear_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_PENDING,
							   XELPDP_MSGBUS_TIMEOUT_MS * 1000)) {
		INFO("PHY Timeout waiting for write to complete. Resetting the bus.\n");
		intel_cx0_bus_reset(port, lane);
		return -ETIMEDOUT;
	}

	if (committed) {
		ack = intel_cx0_wait_for_ack(port, XELPDP_PORT_P2M_COMMAND_WRITE_ACK, lane, &val);
		if (ack < 0) {
			return ack;
		}
	} else {
		hal_read_reg(XELPDP_PORT_P2M_MSGBUS_STATUS(port, lane), &val);

		if ((val & XELPDP_PORT_P2M_ERROR_SET)) {
			INFO("PHY Error occurred during write command.\n");
			intel_cx0_bus_reset(port, lane);
			return -EINVAL;
		}
	}

	intel_clear_response_ready_flag(port, lane);
	return 0;
}

/**
 * intel_cx0_phy_transaction_begin - Initialize CX0 message bus
 * @port: DDI port number
 *
 * Return: 0 after configuring message-bus timers for both lanes.
 */
static int intel_cx0_phy_transaction_begin(u8 port)
{
	u32 timer_addr_ln0 = XELPDP_PORT_MSGBUS_TIMER(port, 0);
	u32 timer_addr_ln1 = XELPDP_PORT_MSGBUS_TIMER(port, 1);

	INFO("CX0 msgbus setup: port=%u, timer_ln0=0x%x, timer_ln1=0x%x, val=0x%x\n", port, timer_addr_ln0, timer_addr_ln1,
		 XELPDP_PORT_MSGBUS_TIMER_VAL);

	/* Setup message bus timers for both lanes */
	hal_rmw_reg(timer_addr_ln0, XELPDP_PORT_MSGBUS_TIMER_VAL_MASK, XELPDP_PORT_MSGBUS_TIMER_VAL);
	hal_rmw_reg(timer_addr_ln1, XELPDP_PORT_MSGBUS_TIMER_VAL_MASK, XELPDP_PORT_MSGBUS_TIMER_VAL);

	INFO("CX0 message bus initialized for port %u\n", port);
	return 0;
}

/**
 * intel_c20_sram_write - Write a 16-bit value to a C20 PHY SRAM address
 * @port: DDI port number
 * @lane: CX0 lane index
 * @addr: C20 SRAM address
 * @data: 16-bit value to store
 *
 * Uses the four-step address/data gateway registers accessible via the
 * CX0 message bus.  The last write (DATA_L committed) triggers the actual
 * SRAM store.
 *
 * Return: 0 on success, negative error code from the first failing gateway write.
 */
static int intel_c20_sram_write(u8 port, u8 lane, u16 addr, u16 data)
{
	int ret = 0;

	ret = intel_cx0_write(port, BIT(lane), PHY_C20_WR_ADDRESS_H, addr >> 8, MB_WRITE_UNCOMMITTED);
	if (ret) {
		return ret;
	}

	ret = intel_cx0_write(port, BIT(lane), PHY_C20_WR_ADDRESS_L, addr & 0xff, MB_WRITE_UNCOMMITTED);
	if (ret) {
		return ret;
	}

	ret = intel_cx0_write(port, BIT(lane), PHY_C20_WR_DATA_H, data >> 8, MB_WRITE_UNCOMMITTED);
	if (ret) {
		return ret;
	}

	return intel_cx0_write(port, BIT(lane), PHY_C20_WR_DATA_L, data & 0xff, MB_WRITE_COMMITTED);
}

/**
 * intel_c20_pll_program_dp - Program C20 SRAM context with DP PLL coefficients
 * @port: DDI port number
 * @link_rate_khz: DP symbol clock in kHz (270000 = HBR supported)
 *
 * Implements the i915 intel_c20_pll_program() double-buffer protocol:
 *   1. Read PHY_C20_VDR_CUSTOM_SERDES_RATE bit 0 (CONTEXT_TOGGLE) to find
 *      which context was most recently written (0 = A, 1 = B).
 *   2. Write the 18-entry coefficient table to the OTHER (inactive) context.
 *   3. Write VDR custom-width = 0 (10-bit, DP 8b/10b) to both lanes.
 *   4. Write VDR serdes-rate = IS_DP | DP_RATE(1) and flip CONTEXT_TOGGLE
 *      to lane 0 — this atomically declares DP mode + activates the new context.
 *
 * Return: 0 on success, negative error code for an unsupported rate or bus failure.
 */
static int intel_c20_pll_program_dp(u8 port, u32 link_rate_khz)
{
	const struct c20_dp_sram_entry *tbl = NULL;
	int n = 0;
	int i = 0;
	int ret = 0;
	int raw = 0;
	bool cntx = false; /* current value of CONTEXT_TOGGLE bit */

	if (link_rate_khz != 270000) {
		ERR("iegd: unsupported DP link rate %u kHz\n", link_rate_khz);
		return -EINVAL;
	}

	n = ARRAY_SIZE(c20_dp_hbr_cntx_a); /* same count for both contexts */

	INFO("Programming C20 PHY for DP HBR (%u kHz)\n", link_rate_khz);

	/*
	 * 1. Read current context toggle (lane 0 is the master).
	 *    cntx=1 means context B was last written → write to context A next.
	 *    cntx=0 means context A was last written → write to context B next.
	 *    On failure fall back to writing context A (toggle=1 path).
	 */
	raw = __intel_cx0_read(port, 0, PHY_C20_VDR_CUSTOM_SERDES_RATE);
	cntx = (raw >= 0) ? !!(raw & PHY_C20_CONTEXT_TOGGLE) : true;
	tbl = cntx ? c20_dp_hbr_cntx_a : c20_dp_hbr_cntx_b;

	INFO("C20 ctx toggle=%d, writing context %c SRAM\n", cntx, cntx ? 'A' : 'B');
	INFO("C20 VDR serdes rate before: 0x%02x\n", raw >= 0 ? (u8)raw : 0xff);

	/* 2. Open msgbus access window for all SRAM writes and VDR commits. */
	ret = intel_c10_msgbus_access_begin(port, INTEL_CX0_BOTH_LANES);
	if (ret) {
		return ret;
	}

	/*
	 * 3. Clear MPLLB CAL_DONE banks 0-3 (addresses 0x303D..0x3040) and wait
	 *    4 ms.  This forces the MPLLB to recalibrate at the new frequency
	 *    after the context switch.  Required whenever reprogramming the MPLLB;
	 *    matches GOP ProgramSnpsC20PllClockDividers() for native connectors
	 *    and i915 intel_c20_pll_program() protocol-switch path.
	 *    Done inside the msgbus access window for consistency with the
	 *    coefficient writes that follow.
	 */
	for (i = 0; i < 4; i++) {
		ret = intel_c20_sram_write(port, 0, 0x303D + i, 0);
		if (ret) {
			return ret;
		}
	}
	oal_udelay(4000);

	/* 4. Write the 18 coefficient entries to the inactive context. */
	for (i = 0; i < n; i++) {
		ret = intel_c20_sram_write(port, 0, tbl[i].addr, tbl[i].val);
		if (ret) {
			goto out_commit;
		}
	}

out_commit:
	/* Always commit to release the msgbus access window, even on error.
	 * Use LANE0_MASK with master_lane=true: C20 SRAM writes target lane 0
	 * only, so lane 0 is the sole master.  Passing BOTH_LANES with
	 * master_lane=true would set MASTER_LANE on both lanes simultaneously,
	 * creating a dual-master conflict on the PHY message bus. */
	ret = intel_c10_msgbus_access_commit(port, INTEL_CX0_LANE0_MASK, true) ?: ret;
	if (ret) {
		return ret;
	}

	/* 5. Custom width = 0 (10-bit, DP 8b/10b) on both lanes. */
	ret = intel_cx0_rmw(port, INTEL_CX0_BOTH_LANES, PHY_C20_VDR_CUSTOM_WIDTH, PHY_C20_CUSTOM_WIDTH_MASK, 0,
						MB_WRITE_COMMITTED);
	if (ret) {
		return ret;
	}

	/*
	 * 6. Set IS_DP + DP_RATE(1) (=HBR 270 Mbps) and flip CONTEXT_TOGGLE
	 *    to make the new SRAM context live.  Written to both lanes.
	 */
	return intel_cx0_rmw(port, INTEL_CX0_BOTH_LANES, PHY_C20_VDR_CUSTOM_SERDES_RATE,
						 PHY_C20_IS_DP | PHY_C20_DP_RATE_MASK | PHY_C20_CONTEXT_TOGGLE,
						 PHY_C20_IS_DP | PHY_C20_DP_RATE(1) | (cntx ? 0 : PHY_C20_CONTEXT_TOGGLE), MB_WRITE_COMMITTED);
}

/*
 * MTL/WCL C20 DP 1.4 driver signal level table.
 * Index maps (VS, PE) pairs to PHY override values:
 *   [0] VS0/PE0, [1] VS0/PE1, [2] VS0/PE2, [3] VS0/PE3,
 *   [4] VS1/PE0, [5] VS1/PE1, [6] VS1/PE2,
 *   [7] VS2/PE0, [8] VS2/PE1,
 *   [9] VS3/PE0
 * Values from i915 _mtl_c20_trans_dp14[]: { vswing, pre_cursor, post_cursor }.
 */
/**
 * struct c20_dp_signal_level - C20 DP 1.4 signal-level override tuple
 * @vswing: Main cursor amplitude programmed into TX CONTROL3
 * @pre_cursor: Pre-cursor de-emphasis programmed into TX CONTROL2
 * @post_cursor: Post-cursor de-emphasis programmed into TX CONTROL4
 * @tx_swing: TX CONTROL8 bit 3 swing-current range selector
 * @tx_swing_level: TX CONTROL8 bits [7:4] swing-level selector
 */
struct c20_dp_signal_level
{
	u8 vswing;		   /* TX CONTROL3: main cursor amplitude */
	u8 pre_cursor;	   /* TX CONTROL2: pre-cursor de-emphasis */
	u8 post_cursor;	   /* TX CONTROL4: post-cursor de-emphasis */
	u8 tx_swing;	   /* TX CONTROL8 bit 3: TX swing current range (0=high-voltage, 1=normal) */
	u8 tx_swing_level; /* TX CONTROL8 bits[7:4]: TX swing level select (0-3) */
};

static const struct c20_dp_signal_level c20_dp14_signal_levels[] = {
	/* idx  VS  PE  vswing  pre  post  txswing txlevel */
	/* CONTROL2(pre) CONTROL3(main) CONTROL4(post) CONTROL8(txswing<<3|txlevel<<4) */
	/* Values match GOP Dp14VswingPreEmphTable in LtPhy.c (NVL/C20) */
	{21, 0, 0, 1, 0},  /* 0:  VS0/PE0  400mV 0dB   */
	{24, 0, 3, 1, 1},  /* 1:  VS0/PE1  400mV 3.5dB */
	{28, 0, 7, 1, 2},  /* 2:  VS0/PE2  400mV 6dB   */
	{35, 0, 13, 0, 3}, /* 3:  VS0/PE3  400mV 9.5dB */
	{27, 0, 0, 1, 1},  /* 4:  VS1/PE0  600mV 0dB   */
	{31, 0, 5, 1, 2},  /* 5:  VS1/PE1  600mV 3.5dB */
	{39, 0, 11, 0, 3}, /* 6:  VS1/PE2  600mV 6dB   */
	{35, 0, 0, 1, 2},  /* 7:  VS2/PE0  800mV 0dB   */
	{41, 0, 7, 0, 3},  /* 8:  VS2/PE1  800mV 3.5dB */
	{48, 0, 0, 0, 3},  /* 9:  VS3/PE0  1200mV 0dB  */
	{48, 0, 6, 0, 3},  /* 10: VS3/PE1  (non-compliant sink fallback) */
};

/*
 * C10 PHY signal levels for DP RBR/HBR (PTL Dp14C10VswingPreEmphTable_RBR_HBR).
 * Source: Xe3/SnpsPhy.c in PTL GOP.  tx_swing fields unused (C10 has no CONTROL8).
 */
static const struct c20_dp_signal_level c10_dp14_signal_levels[] = {
	/* idx  VS  PE  vswing  pre  post */
	{26, 0, 0, 0, 0},  /* 0:  VS0/PE0  (LVL0/pre0) */
	{33, 0, 6, 0, 0},  /* 1:  VS0/PE1  (LVL0/pre1) */
	{38, 0, 11, 0, 0}, /* 2:  VS0/PE2  (LVL0/pre2) */
	{43, 0, 19, 0, 0}, /* 3:  VS0/PE3  (LVL0/pre3) */
	{39, 0, 0, 0, 0},  /* 4:  VS1/PE0  (LVL1/pre0) */
	{45, 0, 7, 0, 0},  /* 5:  VS1/PE1  (LVL1/pre1) */
	{46, 0, 13, 0, 0}, /* 6:  VS1/PE2  (LVL1/pre2) */
	{46, 0, 0, 0, 0},  /* 7:  VS2/PE0  (LVL2/pre0) */
	{55, 0, 7, 0, 0},  /* 8:  VS2/PE1  (LVL2/pre1) */
	{62, 0, 0, 0, 0},  /* 9:  VS3/PE0  (LVL3/pre0) */
	{62, 0, 0, 0, 0},  /* 10: VS3/PE1  (non-compliant fallback = VS3/PE0) */
};

/**
 * @brief C10 backend PLL programming entrypoint.
 * @param port DDI port index.
 * @param is_dp True for DP mode, false for HDMI mode.
 * @param pxl_clk_khz Pixel clock in kHz for HDMI mode.
 * @param link_rate_khz Link symbol clock in kHz for DP mode.
 * @return 0 on success, negative error code on failure.
 */
static int c10_backend_program_pll(u8 port, bool is_dp, u32 pxl_clk_khz, u32 link_rate_khz)
{
	return intel_c10_pll_program(port, is_dp, is_dp ? link_rate_khz : pxl_clk_khz);
}

/**
 * @brief C20 backend PLL programming entrypoint.
 * @param port DDI port index.
 * @param is_dp True for DP mode, false for HDMI mode.
 * @param pxl_clk_khz Pixel clock in kHz for HDMI mode.
 * @param link_rate_khz Link symbol clock in kHz for DP mode.
 * @return 0 on success, negative error code on failure.
 */
static int c20_backend_program_pll(u8 port, bool is_dp, u32 pxl_clk_khz, u32 link_rate_khz)
{
	if (is_dp) {
		return intel_c20_pll_program_dp(port, link_rate_khz);
	}

	/* C20 HDMI path still uses the C10-style VDR PLL programming sequence. */
	return intel_c10_pll_program(port, false, pxl_clk_khz);
}

/**
 * @brief Shared DP signal-level programming helper for PHY backends.
 * @param port DDI port index.
 * @param lvl Signal-level tuple to program.
 * @param msgbus_window True to wrap writes with C10 msgbus access begin/commit.
 * @param write_tx_control8 True to also program TX CONTROL8 (C20 path).
 * @return 0 on success, negative error code on failure.
 */
static int phy_dp_set_signal_levels_common(u8 port, const struct c20_dp_signal_level *lvl, bool msgbus_window,
										   bool write_tx_control8)
{
	int lane = 0;
	int tx = 0;
	int ret = 0;

	if (msgbus_window) {
		ret = intel_c10_msgbus_access_begin(port, INTEL_CX0_BOTH_LANES);
		if (ret) {
			return ret;
		}
	}

	for (lane = 0; lane < 2; lane++) {
		u8 lane_mask = BIT(lane);

		for (tx = 0; tx < 2; tx++) {
			u16 base = PHY_CX0_VDROVRD_CTL(lane, tx, 0);

			ret = intel_cx0_rmw(port, lane_mask, base + 0, PHY_CX0_VDROVRD_LEVEL_MASK,
								lvl->pre_cursor & PHY_CX0_VDROVRD_LEVEL_MASK, MB_WRITE_COMMITTED);
			if (ret) {
				goto out;
			}
			ret = intel_cx0_rmw(port, lane_mask, base + 1, PHY_CX0_VDROVRD_LEVEL_MASK,
								lvl->vswing & PHY_CX0_VDROVRD_LEVEL_MASK, MB_WRITE_COMMITTED);
			if (ret) {
				goto out;
			}
			ret = intel_cx0_rmw(port, lane_mask, base + 2, PHY_CX0_VDROVRD_LEVEL_MASK,
								lvl->post_cursor & PHY_CX0_VDROVRD_LEVEL_MASK, MB_WRITE_COMMITTED);
			if (ret) {
				goto out;
			}
		}

		if (write_tx_control8) {
			u8 ctrl8 = (u8)(((lvl->tx_swing_level & 0xFu) << 4) | ((lvl->tx_swing & 1u) << 3));

			ret = intel_cx0_rmw(port, lane_mask, PHY_CX0_TX_CONTROL(1, 8), 0xF8u, ctrl8, MB_WRITE_COMMITTED);
			if (ret) {
				goto out;
			}
		}
	}

	ret = intel_cx0_rmw(port, INTEL_CX0_BOTH_LANES, PHY_C10_VDR_OVRD, 0,
						PHY_C10_VDR_OVRD_TX1_EN | PHY_C10_VDR_OVRD_TX2_EN, MB_WRITE_COMMITTED);
out:
	if (msgbus_window) {
		ret = intel_c10_msgbus_access_commit(port, INTEL_CX0_BOTH_LANES, false) ?: ret;
	}

	return ret;
}

static void intel_c10_pll_disable(u8 port);

/**
 * @brief C10 backend DP signal-level programming entrypoint.
 * @param port DDI port index.
 * @param lvl Pre-resolved DP signal-level tuple to program.
 * @return 0 on success, negative error code on failure.
 */
static int c10_backend_set_dp_signal_levels(u8 port, const struct c20_dp_signal_level *lvl)
{
	return phy_dp_set_signal_levels_common(port, lvl, true, false);
}

/**
 * @brief C20 backend DP signal-level programming entrypoint.
 * @param port DDI port index.
 * @param lvl Pre-resolved DP signal-level tuple to program.
 * @return 0 on success, negative error code on failure.
 */
static int c20_backend_set_dp_signal_levels(u8 port, const struct c20_dp_signal_level *lvl)
{
	return phy_dp_set_signal_levels_common(port, lvl, false, true);
}

/**
 * @brief C10 backend PHY disable entrypoint.
 * @param port DDI port index.
 */
static void c10_backend_disable(u8 port) { intel_c10_pll_disable(port); }

/**
 * @brief C20 backend PHY disable entrypoint.
 * @param port DDI port index.
 *
 * Uses the common CX0 PLL/powerdown shutdown sequence for now.
 */
static void c20_backend_disable(u8 port) { intel_c10_pll_disable(port); }

static const struct iegd_phy_backend_ops phy_backend_ops[] = {
	[IEGD_PHY_BACKEND_C10] =
		{
			.name = "C10",
			.program_pll = c10_backend_program_pll,
			.set_dp_signal_levels = c10_backend_set_dp_signal_levels,
			.disable = c10_backend_disable,
		},
	[IEGD_PHY_BACKEND_C20] =
		{
			.name = "C20",
			.program_pll = c20_backend_program_pll,
			.set_dp_signal_levels = c20_backend_set_dp_signal_levels,
			.disable = c20_backend_disable,
		},
};

/**
 * @brief Resolve backend ops table from backend ID.
 * @param backend Backend identifier.
 * @return Backend ops if valid, otherwise NULL.
 */
static const struct iegd_phy_backend_ops *get_phy_backend_ops(enum iegd_phy_backend_id backend)
{
	if (backend >= ARRAY_SIZE(phy_backend_ops)) {
		return NULL;
	}

	if (!phy_backend_ops[backend].program_pll) {
		return NULL;
	}

	return &phy_backend_ops[backend];
}

/**
 * @brief Resolve active PHY backend ops for a platform/port pair.
 * @param iegd_dev Device providing the platform PHY information.
 * @param port DDI port index.
 * @return Resolved backend ops, or NULL if unsupported.
 */
static const struct iegd_phy_backend_ops *resolve_phy_backend(const struct iegd_device *iegd_dev, u8 port)
{
	enum iegd_phy_backend_id backend = IEGD_PHY_BACKEND_INVALID;

	backend = select_backend(iegd_dev, port);
	if (backend == IEGD_PHY_BACKEND_INVALID) {
		return NULL;
	}

	return get_phy_backend_ops(backend);
}

/**
 * c20_dp14_vs_pe_to_idx - Map DP voltage swing and pre-emphasis to a signal entry
 * @vs: Requested voltage swing level (0-3)
 * @pe: Requested pre-emphasis level (0-3)
 *
 * Return: Signal-table index; invalid pairs use maximum swing with no
 * pre-emphasis (index 9).
 */
static int c20_dp14_vs_pe_to_idx(u8 vs, u8 pe)
{
	static const int table[4][4] = {
		/* PE0  PE1  PE2  PE3 */
		{0, 1, 2, 3},	 /* VS0 */
		{4, 5, 6, -1},	 /* VS1 */
		{7, 8, -1, -1},	 /* VS2 */
		{9, 10, -1, -1}, /* VS3 (index 10 = honorary VS3/PE1) */
	};
	if (vs > 3 || pe > 3 || table[vs][pe] < 0) {
		return 9; /* fall back to max swing, no pre-emph */
	}
	return table[vs][pe];
}

/**
 * phy_dp_set_signal_levels_ptl - Program CX0 PHY TX drive strength for DP training
 * @iegd_dev: Pointer to the IEGD device structure.
 * @port: DDI port number
 * @vs:   Voltage swing level (0-3)
 * @pe:   Pre-emphasis level (0-3, subject to VS+PE ≤ 3)
 * @lane_count: Active lane count; unused because all transmitters are programmed
 * @link_rate_khz: DP symbol clock in kHz, used for C10 boost and termination
 *
 * Writes the VDROVRD (vendor-defined drive override) registers on both CX0
 * PHY lanes for all four DP sub-lanes, then enables the overrides via
 * PHY_C10_VDR_OVRD (0xD71).
 *
 * For C10 PHY (ports A/B), the writes must be wrapped in a VDR msgbus access
 * window: VDR_CONTROL1[2]=MSGBUS_ACCESS opens the window and
 * VDR_CONTROL1[0]=UPDATE_CFG commits the new values to the PHY.
 * Without this protocol the C10 PHY ignores the VDR override register writes.
 *
 * For C20/NVL PHY (ports TC1/TC2), TX CONTROL8 is additionally written to
 * program TxSwing amplitude; C10 PHY has no equivalent register.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int phy_dp_set_signal_levels_ptl(struct iegd_device *iegd_dev, u8 port, u8 vs, u8 pe, u8 lane_count,
										u32 link_rate_khz)
{
	const struct iegd_phy_backend_ops *backend = NULL;
	bool is_c10_backend = false;
	int idx = c20_dp14_vs_pe_to_idx(vs, pe);
	const struct c20_dp_signal_level *lvl = NULL;

	backend = resolve_phy_backend(iegd_dev, port);
	if (!backend || !backend->set_dp_signal_levels) {
		ERR("iegd: unsupported PHY backend for platform=%s port=%u\n", iegd_dev->platform_desc->name, port);
		return -EINVAL;
	}

	is_c10_backend = (backend == &phy_backend_ops[IEGD_PHY_BACKEND_C10]);
	lvl = is_c10_backend ? &c10_dp14_signal_levels[idx] : &c20_dp14_signal_levels[idx];

	DBG("iegd: PHY DDI-%c (%s/%s) signal levels: VS=%u PE=%u idx=%u vswing=%u pre=%u post=%u\n", 'A' + port,
		iegd_dev->platform_desc->name, backend->name, vs, pe, idx, lvl->vswing, lvl->pre_cursor, lvl->post_cursor);

	/*
	 * C10-specific: program TX voltage boost and TX termination control
	 * before VDROVRD writes (which happen inside the backend dispatch).
	 * Both fields gate the analog driver; a mis-set TERMCTL causes an
	 * impedance mismatch that prevents EQ convergence even when CR locks.
	 * Values are rate-dependent (i915 intel_c10_get_tx_vboost_lvl /
	 * intel_c10_get_tx_term_ctl, non-eDP path):
	 *   HBR2/HBR3 (>=540 MHz): vboost=5, termctl=5
	 *   HBR/RBR   (<540 MHz):  vboost=4, termctl=2
	 */
	if (is_c10_backend) {
		u8 tx_vboost = (link_rate_khz >= 540000) ? 5u : 4u;
		u8 tx_termctl = (link_rate_khz >= 540000) ? 5u : 2u;
		int ret = 0;

		ret = intel_c10_msgbus_access_begin(port, INTEL_CX0_BOTH_LANES);
		if (!ret) {
			ret = intel_cx0_rmw(port, INTEL_CX0_BOTH_LANES, PHY_C10_VDR_CMN(3), C10_CMN3_TXVBOOST_MASK,
								C10_CMN3_TXVBOOST(tx_vboost), MB_WRITE_UNCOMMITTED);
			if (!ret) {
				ret = intel_cx0_rmw(port, INTEL_CX0_BOTH_LANES, PHY_C10_VDR_TX(1), C10_TX1_TERMCTL_MASK,
									C10_TX1_TERMCTL(tx_termctl), MB_WRITE_COMMITTED);
			}
			ret = intel_c10_msgbus_access_commit(port, INTEL_CX0_BOTH_LANES, false) ?: ret;
		}
		if (ret) {
			return ret;
		}
	}

	return backend->set_dp_signal_levels(port, lvl);
}

/**
 * intel_c10_pll_program - Program C10 PHY PLL registers
 * @port: DDI port number
 * @is_dp: True to program a DP link rate, false for an HDMI pixel clock
 * @clk_khz: Requested HDMI pixel clock or DP link symbol rate in kHz
 *
 * Return: 0 on success, negative error code for an unsupported clock or bus failure.
 */
static int intel_c10_pll_program(u8 port, bool is_dp, u32 clk_khz)
{
	const struct c10_phy_profile *profile = NULL;
	int ret = 0;
	int i = 0;
	int n = 0;
	char supported[128] = {0};
	const u32 *pll_state = NULL;
	u32 cmn_val = 0;
	u32 tx_val = 0;
	const char *mode_name = NULL;

	profile = find_c10_phy_profile(is_dp, clk_khz);
	if (!profile) {
		for (i = 0; i < ARRAY_SIZE(c10_phy_profiles); i++) {
			if (c10_phy_profiles[i].is_dp != is_dp) {
				continue;
			}
			n += scnprintf(supported + n, sizeof(supported) - n, "%s%u", n ? ", " : "",
						   c10_phy_profiles[i].pixel_clock_khz);
			if (n >= sizeof(supported)) {
				break;
			}
		}

		ERR("iegd: Unsupported %s: %u kHz\n", is_dp ? "DP link rate" : "pixel clock", clk_khz);
		ERR("       Supported: %s kHz\n", supported);
		return -EINVAL;
	}

	pll_state = profile->pll_state;
	cmn_val = profile->cmn_val;
	tx_val = profile->tx_val;
	mode_name = profile->mode_name;

	INFO("Programming C10 PLL for %s (%u.%u MHz)\n", mode_name, clk_khz / 1000, (clk_khz % 1000) / 100);
	INFO("C10 PLL state: [0]=0x%x [2]=0x%x [8]=0x%x [9]=0x%x [12]=0x%x [15]=0x%x [16]=0x%x [17]=0x%x [18]=0x%x "
		 "[19]=0x%x\n",
		 pll_state[0], pll_state[2], pll_state[8], pll_state[9], pll_state[12], pll_state[15], pll_state[16],
		 pll_state[17], pll_state[18], pll_state[19]);

	/*
	 * Open the VDR register access window on both lanes.  PLL register
	 * writes go to lane 0 (all 20 C00-C13 entries) but CUSTOM_WIDTH is
	 * written to both lanes so both need the access gate open.  This
	 * matches i915 intel_c10_pll_program.
	 */
	ret = intel_c10_msgbus_access_begin(port, INTEL_CX0_BOTH_LANES);
	if (ret) {
		return ret;
	}

	/* Program PLL array - 20 registers */
	for (i = 0; i < 20; i++) {
		bool committed = ((i % 4) == 0);

		ret = intel_cx0_write(port, INTEL_CX0_LANE0_MASK, PHY_C10_VDR_PLL(i), pll_state[i], committed);
		if (ret) {
			return ret;
		}
	}

	/* Program CMN register */
	ret = intel_cx0_write(port, INTEL_CX0_LANE0_MASK, PHY_C10_VDR_CMN(0), cmn_val, MB_WRITE_COMMITTED);
	if (ret) {
		return ret;
	}

	/* Program TX register */
	ret = intel_cx0_write(port, INTEL_CX0_LANE0_MASK, PHY_C10_VDR_TX(0), tx_val, MB_WRITE_COMMITTED);
	if (ret) {
		return ret;
	}

	/*
	 * Custom width goes to both lanes (8b/10b for DP/eDP).
	 * GOP step 2: CUSTOM_WIDTH written to BOTH_LANES before commit.
	 */
	ret = intel_cx0_rmw(port, INTEL_CX0_BOTH_LANES, PHY_C10_VDR_CUSTOM_WIDTH, C10_VDR_CUSTOM_WIDTH_MASK,
						C10_VDR_CUSTOM_WIDTH_8_10, MB_WRITE_COMMITTED);
	if (ret) {
		return ret;
	}

	/*
	 * Commit with UPDATE_CFG + MASTER_LANE on lane 0 only.  The MASTER_LANE
	 * bit designates lane 0 as the PLL configuration master; setting it on
	 * lane 1 as well would create a dual-master conflict and is not done by
	 * GOP (ProgramSnpsCPllClockDividers step 4) or i915.
	 */
	ret = intel_c10_msgbus_access_commit(port, INTEL_CX0_LANE0_MASK, true);
	if (ret) {
		return ret;
	}

	INFO("C10 PLL programming complete\n");
	return 0;
}

/**
 * intel_cx0_get_powerdown_update - Build powerdown update bitmask for lanes
 * @lane_mask: Bitmask of CX0 lanes
 *
 * Return: Combined powerdown update bits for the selected lanes.
 */
static u32 intel_cx0_get_powerdown_update(u8 lane_mask)
{
	u32 val = 0;
	int lane = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane) { val |= XELPDP_LANE_POWERDOWN_UPDATE(lane); }

	return val;
}

/**
 * intel_cx0_get_powerdown_state - Build powerdown state field for lanes
 * @lane_mask: Bitmask of CX0 lanes
 * @state: Target lane powerdown state
 *
 * Return: Combined powerdown state fields for the selected lanes.
 */
static u32 intel_cx0_get_powerdown_state(u8 lane_mask, u8 state)
{
	u32 val = 0;
	int lane = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane) { val |= XELPDP_LANE_POWERDOWN_NEW_STATE(lane, state); }

	return val;
}

/**
 * intel_cx0_powerdown_change_sequence - Change PHY lane power state
 * @port: DDI port number
 * @lane_mask: Bitmask of lanes to transition (use INTEL_CX0_BOTH_LANES for all)
 * @state: Target powerdown state (e.g. XELPDP_P0_STATE_ACTIVE, XELPDP_P2_STATE_RESET)
 *
 * Return: 0 on success, -ETIMEDOUT if a lane msgbus or powerdown update poll
 * times out.
 */
static int intel_cx0_powerdown_change_sequence(u8 port, u8 lane_mask, u8 state)
{
	int lane = 0;
	int ret = 0;

	hal_rmw_reg(XELPDP_PORT_BUF_CTL2(port),
				intel_cx0_get_powerdown_state(INTEL_CX0_BOTH_LANES, XELPDP_LANE_POWERDOWN_NEW_STATE_MASK),
				intel_cx0_get_powerdown_state(lane_mask, state));

	for_each_cx0_lane_in_mask(lane_mask, lane)
	{
		if (hal_wait_for_clear_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_PENDING,
								   XELPDP_MSGBUS_TIMEOUT_MS * 1000)) {
			ERR("intel_cx0_powerdown_change_sequence: timeout waiting for PHY lane ready\n");
			intel_cx0_bus_reset(port, lane);
			ret = -ETIMEDOUT;
		}
	}

	if (ret) {
		return ret;
	}

	hal_rmw_reg(XELPDP_PORT_BUF_CTL2(port), intel_cx0_get_powerdown_update(INTEL_CX0_BOTH_LANES),
				intel_cx0_get_powerdown_update(lane_mask));

	if (hal_wait_for_clear_reg(XELPDP_PORT_BUF_CTL2(port), intel_cx0_get_powerdown_update(lane_mask),
							   XELPDP_PORT_POWERDOWN_UPDATE_TIMEOUT_MS * 1000)) {
		ERR("intel_cx0_powerdown_change_sequence: timeout waiting for PHY lane ready\n");
		return -ETIMEDOUT;
	}

	return 0;
}

/**
 * intel_cx0_setup_powerdown - Set PHY power state for both lanes
 * @port: DDI port number
 */
static void intel_cx0_setup_powerdown(u8 port)
{
	hal_rmw_reg(XELPDP_PORT_BUF_CTL2(port), XELPDP_POWER_STATE_READY_MASK,
				XELPDP_POWER_STATE_READY(XELPDP_P2_STATE_READY));

	hal_rmw_reg(XELPDP_PORT_BUF_CTL3(port), XELPDP_POWER_STATE_ACTIVE_MASK | XELPDP_PLL_LANE_STAGGERING_DELAY_MASK,
				XELPDP_POWER_STATE_ACTIVE(XELPDP_P0_STATE_ACTIVE) | XELPDP_PLL_LANE_STAGGERING_DELAY(0));
}

/**
 * intel_hdmi_is_frl - Check whether requested HDMI clock uses FRL mode
 * @clock: Link clock in kHz
 *
 * Return: true for a recognized FRL clock, false otherwise.
 */
static bool intel_hdmi_is_frl(u32 clock)
{
	switch (clock) {
	case 300000:  /* 3 Gbps */
	case 600000:  /* 6 Gbps */
	case 800000:  /* 8 Gbps */
	case 1000000: /* 10 Gbps */
	case 1200000: /* 12 Gbps */
		return true;
	default:
		return false;
	}
}

/**
 * intel_program_port_clock_ctl - Program port clock mux/gating selection
 * @port: DDI port number
 * @link_clk_khz: Link clock in kHz
 * @lane_reversal: Whether lane 1 supplies the PHY clock instead of lane 0
 * @is_dp: true when driving a DP link; skips the FRL clock-select path
 */
static void intel_program_port_clock_ctl(u8 port, u32 link_clk_khz, bool lane_reversal, bool is_dp)
{
	u32 val = 0;

	hal_rmw_reg(XELPDP_PORT_BUF_CTL1(port), XELPDP_PORT_REVERSAL, lane_reversal ? XELPDP_PORT_REVERSAL : 0);

	if (lane_reversal) {
		val |= XELPDP_LANE1_PHY_CLOCK_SELECT;
	}

	val |= XELPDP_FORWARD_CLOCK_UNGATE;

	/* DP always uses the MAXPCLK clock path; HDMI with FRL uses DIV18CLK. */
	if (!is_dp && intel_hdmi_is_frl(link_clk_khz)) {
		val |= XELPDP_DDI_CLOCK_SELECT_PREP(XELPDP_DDI_CLOCK_SELECT_DIV18CLK);
	} else {
		val |= XELPDP_DDI_CLOCK_SELECT_PREP(XELPDP_DDI_CLOCK_SELECT_MAXPCLK);
	}

	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port),
				XELPDP_LANE1_PHY_CLOCK_SELECT | XELPDP_FORWARD_CLOCK_UNGATE | XELPDP_DDI_CLOCK_SELECT_MASK |
					XELPDP_SSC_ENABLE_PLLA | XELPDP_SSC_ENABLE_PLLB,
				val);
}

/**
 * intel_cx0_wait_for_ack - Wait for and validate mailbox ACK response
 * @port: DDI port number
 * @command: Expected response command type
 * @lane: CX0 lane index
 * @val: Receives response status, or timer status after a response timeout
 *
 * Return: 0 on success, -ETIMEDOUT on timeout, or -EINVAL for an invalid response.
 */
static int intel_cx0_wait_for_ack(u8 port, int command, int lane, u32 *val)
{
	int ret = 0;

	ret = hal_wait_ms(XELPDP_PORT_P2M_MSGBUS_STATUS(port, lane), XELPDP_PORT_P2M_RESPONSE_READY,
					  XELPDP_PORT_P2M_RESPONSE_READY, XELPDP_MSGBUS_TIMEOUT_MS, val);
	if (ret) {
		INFO("PHY Timeout waiting for message ACK. ret=%d\n", ret);

		hal_read_reg(XELPDP_PORT_MSGBUS_TIMER(port, lane), val);
		if (!(*val & XELPDP_PORT_MSGBUS_TIMER_TIMED_OUT)) {
			INFO("PHY Hardware did not detect a timeout\n");
		}

		intel_cx0_bus_reset(port, lane);
		return -ETIMEDOUT;
	}

	if ((*val) & XELPDP_PORT_P2M_ERROR_SET) {
		INFO("PHY Error occurred during %s command. Status: 0x%x\n",
			 command == XELPDP_PORT_P2M_COMMAND_READ_ACK ? "read" : "write", *val);
		intel_cx0_bus_reset(port, lane);
		return -EINVAL;
	}

	if (REG_FIELD_GET(XELPDP_PORT_P2M_COMMAND_TYPE_MASK, *val) != command) {
		INFO("PHY Not a %s response. MSGBUS Status: 0x%x.\n",
			 command == XELPDP_PORT_P2M_COMMAND_READ_ACK ? "read" : "write", *val);
		intel_cx0_bus_reset(port, lane);
		return -EINVAL;
	}
	return 0;
}

/**
 * __intel_cx0_read_once - Execute a single mailbox read transaction
 * @port: DDI port number
 * @lane: CX0 lane index
 * @addr: PHY register address
 *
 * Return: Register byte value on success, negative error code on failure.
 */
static int __intel_cx0_read_once(u8 port, u8 lane, u16 addr)
{
	int ack = 0;
	u32 val = 0;

	if (hal_wait_for_clear_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane), XELPDP_PORT_M2P_TRANSACTION_PENDING,
							   XELPDP_MSGBUS_TIMEOUT_MS * 1000)) {
		ERR("PHY Timeout waiting for previous transaction to complete. Reset the bus and retry.\n");
		intel_cx0_bus_reset(port, lane);
		return -ETIMEDOUT;
	}

	hal_write_reg(XELPDP_PORT_M2P_MSGBUS_CTL(port, lane),
				  XELPDP_PORT_M2P_TRANSACTION_PENDING | XELPDP_PORT_M2P_COMMAND_READ | XELPDP_PORT_M2P_ADDRESS(addr));

	ack = intel_cx0_wait_for_ack(port, XELPDP_PORT_P2M_COMMAND_READ_ACK, lane, &val);
	if (ack < 0) {
		return ack;
	}

	intel_clear_response_ready_flag(port, lane);
	return REG_FIELD_GET(XELPDP_PORT_P2M_DATA_MASK, val);
}

/**
 * __intel_cx0_read - Retry wrapper for one-lane mailbox reads
 * @port: DDI port number
 * @lane: CX0 lane index
 * @addr: PHY register address
 *
 * Return: The byte value read on success (>= 0), or a negative error code
 * on failure.
 *
 * Unlike the upstream i915/Xe driver, which returns u8 and silently returns 0
 * after retry exhaustion, this driver returns int and propagates the last
 * failure code to the caller.  A silent 0 return is indistinguishable from a
 * successful read of the value 0x00, which means a caller performing an RMW
 * would compute (0 & ~clear) | set and potentially clobber every bit not
 * covered by @set — writing garbage to a live PHY register.  Returning a
 * negative error code lets __intel_cx0_rmw (and any future callers) detect
 * the failure and abort rather than proceeding with corrupted data.
 */
static int __intel_cx0_read(u8 port, int lane, u16 addr)
{
	int i = 0;
	int status = 0;

	/* assert_dc_off(display); */

	/* 3 tries is assumed to be enough to read successfully */
	for (i = 0; i < 3; i++) {
		status = __intel_cx0_read_once(port, lane, addr);

		if (status >= 0) {
			return status;
		}
	}

	ERR("PHY Read %04x failed after %d retries.\n", addr, i);

	/* Return the last error code rather than 0 — see function doc comment. */
	return status;
}

/**
 * __intel_cx0_rmw - Read-modify-write helper for one lane mailbox register
 * @port: DDI port number
 * @lane: CX0 lane index
 * @addr: PHY register address
 * @clear: Bitmask to clear
 * @set: Bits to set
 * @committed: Whether to request and validate a write acknowledgement
 *
 * Return: 0 on success, negative error code if the read or write fails.
 *
 * Because __intel_cx0_read now returns int and propagates errors (unlike the
 * upstream i915/Xe driver which returns u8 and silently falls through to 0),
 * we can detect a failed read here and abort before attempting a write.  The
 * old i915 pattern would proceed with old == 0 on a read failure, computing
 * (0 & ~clear) | set, which could clobber every register bit not covered by
 * @set.  We treat a negative read result as a hard error.
 */
static int __intel_cx0_rmw(u8 port, u8 lane, u16 addr, u8 clear, u8 set, bool committed)
{
	int old = 0;
	u8 val = 0;

	old = __intel_cx0_read(port, lane, addr);
	if (old < 0) {
		return old;
	}

	val = ((u8)old & ~clear) | set;

	if (val != (u8)old) {
		return __intel_cx0_write(port, lane, addr, val, committed);
	}

	return 0;
}

/**
 * intel_cx0_rmw - Read-modify-write helper for all lanes in mask
 * @port: DDI port number
 * @lane_mask: Bitmask of CX0 lanes to update
 * @addr: PHY register address
 * @clear: Bitmask to clear
 * @set: Bits to set
 * @committed: Whether to request and validate write acknowledgements
 *
 * Return: 0 on success, negative error code from the first failing lane.
 */
static int intel_cx0_rmw(u8 port, u8 lane_mask, u16 addr, u8 clear, u8 set, bool committed)
{
	u8 lane = 0;
	int ret = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane)
	{
		ret = __intel_cx0_rmw(port, lane, addr, clear, set, committed);
		if (ret) {
			return ret;
		}
	}

	return 0;
}

/**
 * intel_c10_msgbus_access_begin - Enter C10 message bus access mode
 * @port: DDI port number
 * @lane_mask: Bitmask of CX0 lanes entering access mode
 *
 * Return: 0 on success, negative error code on failure.
 */
static int intel_c10_msgbus_access_begin(u8 port, u8 lane_mask)
{
	return intel_cx0_rmw(port, lane_mask, PHY_C10_VDR_CONTROL(1), 0, C10_VDR_CTRL_MSGBUS_ACCESS, MB_WRITE_COMMITTED);
}

/**
 * intel_c10_msgbus_access_commit - Commit C10 message bus access updates
 * @port: DDI port number
 * @lane_mask: Bitmask of CX0 lanes whose updates are committed
 * @master_lane: Whether to mark the updated lane as the PLL master
 *
 * Return: 0 on success, negative error code on failure.
 */
static int intel_c10_msgbus_access_commit(u8 port, u8 lane_mask, bool master_lane)
{
	u8 val = C10_VDR_CTRL_UPDATE_CFG;

	if (master_lane) {
		val |= C10_VDR_CTRL_MASTER_LANE;
	}

	return intel_cx0_rmw(port, lane_mask, PHY_C10_VDR_CONTROL(1), 0, val, MB_WRITE_COMMITTED);
}

/**
 * intel_cx0_get_pclk_pll_request - Build PLL request bitmask for lanes
 * @lane_mask: Bitmask of CX0 lanes
 *
 * Return: Combined PLL request bits for the selected lanes.
 */
static u32 intel_cx0_get_pclk_pll_request(u8 lane_mask)
{
	u32 val = 0;
	int lane = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane) { val |= XELPDP_LANE_PCLK_PLL_REQUEST(lane); }
	return val;
}

/**
 * intel_cx0_get_pclk_pll_ack - Build PLL ACK bitmask for lanes
 * @lane_mask: Bitmask of CX0 lanes
 *
 * Return: Combined PLL acknowledgement bits for the selected lanes.
 */
static u32 intel_cx0_get_pclk_pll_ack(u8 lane_mask)
{
	u32 val = 0;
	int lane = 0;

	for_each_cx0_lane_in_mask(lane_mask, lane) { val |= XELPDP_LANE_PCLK_PLL_ACK(lane); }
	return val;
}

/**
 * intel_c10_pll_disable - Disable C10 PLL and gate related clocks
 * @port: DDI port number
 */
static void intel_c10_pll_disable(u8 port)
{
	int ret = 0;

	if (!DDI_CLK_VALFREQ_VALID_PORT(port)) {
		ERR("DDI_CLK_VALFREQ unsupported for port %u\n", port);
		return;
	}

	intel_cx0_phy_transaction_begin(port);

	/* 1. Change owned PHY lane power to Disable state. */
	ret = intel_cx0_powerdown_change_sequence(port, INTEL_CX0_BOTH_LANES, XELPDP_P2PG_STATE_DISABLE);
	if (ret) {
		ERR("intel_c10_pll_disable: powerdown change sequence failed\n");
	}

	/*
	 * 2. Follow the Display Voltage Frequency Switching Sequence Before
	 * Frequency Change. We handle this step in bxt_set_cdclk().
	 */

	/*
	 * 3. Set PORT_CLOCK_CTL register PCLK PLL Request LN<Lane for maxPCLK>
	 * to "0" to disable PLL.
	 */
	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port),
				intel_cx0_get_pclk_pll_request(INTEL_CX0_BOTH_LANES) |
					intel_cx0_get_pclk_refclk_request(INTEL_CX0_BOTH_LANES),
				0);

	/* 4. Program DDI_CLK_VALFREQ to 0. */
	hal_write_reg(DDI_CLK_VALFREQ(port), 0);

	/*
	 * 5. Poll on PORT_CLOCK_CTL PCLK PLL Ack LN<Lane for maxPCLK**> == "0".
	 */
	if (hal_wait_for_clear_reg(XELPDP_PORT_CLOCK_CTL(port),
							   intel_cx0_get_pclk_pll_ack(INTEL_CX0_BOTH_LANES) |
								   intel_cx0_get_pclk_refclk_ack(INTEL_CX0_BOTH_LANES),
							   XELPDP_PCLK_PLL_DISABLE_TIMEOUT_US)) {
		INFO("Port PLL not unlocked\n");
	}

	/*
	 * 6. Follow the Display Voltage Frequency Switching Sequence After
	 * Frequency Change. We handle this step in bxt_set_cdclk().
	 */

	/* 7. Program PORT_CLOCK_CTL register to disable and gate clocks. */
	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port), XELPDP_DDI_CLOCK_SELECT_MASK, 0);
	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port), XELPDP_FORWARD_CLOCK_UNGATE, 0);
}

/**
 * intel_c10_pll_enable - Enable C10/C20 PLL for HDMI or DP
 * @iegd_dev: Device context owning the PHY
 * @port: DDI port number
 * @pxl_clk_khz: Pixel clock kHz (for HDMI)
 * @lane_count: Number of active lanes
 * @is_dp: true selects the C20 DP SRAM programming path
 * @link_rate_khz: DP symbol clock kHz (ignored for HDMI)
 *
 * Return: 0 on success, negative error code on validation, programming, or lock failure.
 */
static int intel_c10_pll_enable(struct iegd_device *iegd_dev, u8 port, u32 pxl_clk_khz, u8 lane_count, bool is_dp,
								u32 link_rate_khz)
{
	const struct iegd_phy_backend_ops *backend = NULL;
	u32 port_clock_ctl = 0;
	int ret = 0;
	bool lane_reversal = false; /* TODO: Determine if lane reversal is needed based on port configuration */
	u8 maxpclk_lane = lane_reversal ? INTEL_CX0_LANE1_MASK : INTEL_CX0_LANE0_MASK;

	if (!DDI_CLK_VALFREQ_VALID_PORT(port)) {
		ERR("DDI_CLK_VALFREQ unsupported for port %u\n", port);
		return -EINVAL;
	}

	/* Initialize CX0 message bus */
	ret = intel_cx0_phy_transaction_begin(port);
	if (ret) {
		ERR("Failed to setup CX0 message bus\n");
		return ret;
	}

	/*
	 * 1. Program PORT_CLOCK_CTL REGISTER to configure
	 * clock muxes, gating and SSC
	 */
	intel_program_port_clock_ctl(port, is_dp ? link_rate_khz : pxl_clk_khz, lane_reversal, is_dp);

	/* 2. Bring PHY out of reset. */
	ret = intel_cx0_phy_lane_reset(port, lane_reversal);
	if (ret) {
		ERR("PHY lane reset failed\n");
		return ret;
	}

	/* 3. Change Phy power state to Ready.
	 * FUTURE TODO: For DP alt mode use only one lane.
	 */
	ret = intel_cx0_powerdown_change_sequence(port, INTEL_CX0_BOTH_LANES, XELPDP_P2_STATE_READY);
	if (ret) {
		ERR("PHY powerdown change sequence failed\n");
		return ret;
	}

	/*
	 * 4. Program PORT_MSGBUS_TIMER register's Message Bus Timer field to 0xA000.
	 *    (This is done inside intel_cx0_phy_transaction_begin(), since we would need
	 *    the right timer thresholds for readouts too.)
	 */

	/* 5. Program PHY internal PLL registers via platform/backend ops. */
	backend = resolve_phy_backend(iegd_dev, port);
	if (!backend || !backend->program_pll) {
		ERR("Unsupported PHY backend for platform=%s port=%u\n", iegd_dev->platform_desc->name, port);
		return -EINVAL;
	}

	DBG("Programming PHY backend %s on platform %s for DDI-%c\n", backend->name, iegd_dev->platform_desc->name,
		'A' + port);

	ret = backend->program_pll(port, is_dp, pxl_clk_khz, link_rate_khz);
	if (ret) {
		ERR("PHY PLL programming failed\n");
		return ret;
	}

	/*
	 * 6. Program the enabled and disabled owned PHY lane
	 * transmitters over message bus
	 */
	ret = intel_cx0_program_phy_lane(port, lane_count, lane_reversal);
	if (ret) {
		ERR("PHY lane programming failed\n");
		return ret;
	}

	/*
	 * 7. Follow the Display Voltage Frequency Switching - Sequence
	 * Before Frequency Change. We handle this step in bxt_set_cdclk().
	 */

	/*
	 * 8. Program DDI_CLK_VALFREQ to match intended DDI clock frequency.
	 *    For DP this is the link symbol rate; for HDMI it is the pixel clock.
	 */
	hal_write_reg(DDI_CLK_VALFREQ(port), is_dp ? link_rate_khz : pxl_clk_khz);

	INFO("DDI_CLK_VALFREQ set to %u kHz\n", is_dp ? link_rate_khz : pxl_clk_khz);

	/*
	 * 9. Set PORT_CLOCK_CTL register PCLK PLL Request
	 * LN<Lane for maxPCLK> to "1" to enable PLL.
	 *
	 * If the BIOS left the PLL already running (PLL_REQUEST/ACK still set),
	 * simply asserting the request again is a no-op and the PLL continues at
	 * the old frequency.  De-assert first to force a proper restart at the
	 * newly programmed SRAM frequency.
	 */
	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port), intel_cx0_get_pclk_pll_request(INTEL_CX0_BOTH_LANES), 0);

	if (hal_wait_for_clear_reg(XELPDP_PORT_CLOCK_CTL(port), intel_cx0_get_pclk_pll_ack(INTEL_CX0_BOTH_LANES),
							   XELPDP_PCLK_PLL_DISABLE_TIMEOUT_US)) {
		INFO("PLL deassert wait timed out — continuing\n");
	}

	hal_rmw_reg(XELPDP_PORT_CLOCK_CTL(port), intel_cx0_get_pclk_pll_request(INTEL_CX0_BOTH_LANES),
				intel_cx0_get_pclk_pll_request(maxpclk_lane));

	/* 10. Poll on PORT_CLOCK_CTL PCLK PLL Ack LN<Lane for maxPCLK> == "1". */
	hal_read_reg(XELPDP_PORT_CLOCK_CTL(port), &port_clock_ctl);

	INFO("PORT_CLOCK_CTL after PLL re-request = 0x%08x (addr=0x%x)\n", port_clock_ctl, XELPDP_PORT_CLOCK_CTL(port));

	if (hal_wait_us(XELPDP_PORT_CLOCK_CTL(port), intel_cx0_get_pclk_pll_ack(INTEL_CX0_BOTH_LANES),
					intel_cx0_get_pclk_pll_ack(maxpclk_lane), XELPDP_PCLK_PLL_ENABLE_TIMEOUT_US, &port_clock_ctl)) {
		ERR("Port PLL not locked (PORT_CLOCK_CTL=0x%08x)\n", port_clock_ctl);
		return -ETIMEDOUT;
	}

	hal_read_reg(XELPDP_PORT_CLOCK_CTL(port), &port_clock_ctl);

	if (!(port_clock_ctl & intel_cx0_get_pclk_pll_ack(maxpclk_lane))) {
		ERR("Port PLL ACK bit not set after wait (PORT_CLOCK_CTL=0x%08x)\n", port_clock_ctl);
		return -ETIMEDOUT;
	}

	INFO("C10 PLL locked (PORT_CLOCK_CTL=0x%08x)\n", port_clock_ctl);
	INFO("C10 PLL fully enabled with HDMI power toggle complete\n");
	return 0;
}

/**
 * phy_init_ptl - Initialize PHY and PLL for display output
 * @config: Device, port, protocol, clock, and lane configuration
 *
 * Return: 0 on success, negative error code for invalid input or PLL failure.
 */
static int phy_init_ptl(const struct phy_config *config)
{
	int ret = 0;

	if (!config) {
		ERR("Invalid PHY config\n");
		return -EINVAL;
	}

	if (!DDI_CLK_VALFREQ_VALID_PORT(config->port)) {
		ERR("Invalid port %u\n", config->port);
		return -EINVAL;
	}

	/*
	 * Validate lane_count before it reaches intel_cx0_program_phy_lane().
	 *
	 * That function uses lane_count directly in byte-width bit shifts:
	 *
	 *   disables = REG_GENMASK8(3, 0) >> lane_count;  // lane_reversal path
	 *   disables = REG_GENMASK8(3, 0) << lane_count;  // normal path
	 *
	 * REG_GENMASK8(3, 0) == 0x0F.  Each bit in `disables` maps to one of
	 * the four per-TX CONTROL2_DISABLE_SINGLE_TX bits in the PHY mailbox.
	 * A lane_count of 0 yields disables = 0x0F on both paths, which
	 * disables every transmitter and produces no display output.  Values
	 * that are not powers-of-two in {1, 2, 4} produce incorrect disable
	 * masks, enabling TXs for phantom lanes or disabling TXs that should
	 * be active.
	 *
	 * The upstream i915 driver does not validate lane_count here; it
	 * relies on the caller (DRM core connector probing) to supply a sane
	 * value.  This driver exposes phy_init() as a first-class API so the
	 * caller may be arbitrary userspace-driven kernel code, making
	 * explicit boundary validation necessary.
	 */
	if (config->lane_count != 1 && config->lane_count != 2 && config->lane_count != 4) {
		ERR("Invalid lane_count %u; must be 1, 2, or 4\n", config->lane_count);
		return -EINVAL;
	}

	if (config->is_dp) {
		INFO("Initializing PHY for DDI-%c (DP mode), %u lanes, link=%u kHz, VS=%u, PE=%u\n", 'A' + config->port,
			 config->lane_count, config->link_rate, config->voltage_swing, config->pre_emphasis);
	} else {
		INFO("Initializing PHY for DDI-%c (HDMI mode), %u lanes, %u kHz\n", 'A' + config->port, config->lane_count,
			 config->pxl_clk_khz);
	}

	ret = intel_c10_pll_enable(config->device, config->port, config->pxl_clk_khz, config->lane_count, config->is_dp,
							   config->link_rate);
	if (ret) {
		ERR("Failed to enable PHY PLL\n");
		return ret;
	}

	INFO("PHY initialization complete\n");
	return ret;
}

/**
 * phy_disable_ptl - Disable the platform-selected CX0 PHY backend
 * @iegd_dev: Device context owning the PHY.
 * @port: DDI port number.
 */
static void phy_disable_ptl(struct iegd_device *iegd_dev, u8 port)
{
	const struct iegd_phy_backend_ops *backend = NULL;

	if (!iegd_dev) {
		ERR("Cannot disable PHY without a device context\n");
		return;
	}

	INFO("Disabling PHY for DDI-%c\n", 'A' + port);

	backend = resolve_phy_backend(iegd_dev, port);
	if (!backend || !backend->disable) {
		ERR("Unsupported PHY backend for disable: platform=%s port=%u\n", iegd_dev->platform_desc->name, port);
		intel_c10_pll_disable(port);
		return;
	}

	DBG("Disabling PHY backend %s on platform %s for DDI-%c\n", backend->name, iegd_dev->platform_desc->name,
		'A' + port);
	backend->disable(port);
	INFO("PHY disabled\n");
}

const struct iegd_display_phy_ops iegd_display_phy_ptl_ops = {
	.phy_init = phy_init_ptl,
	.phy_dp_set_signal_levels = phy_dp_set_signal_levels_ptl,
	.phy_disable = phy_disable_ptl,
};
