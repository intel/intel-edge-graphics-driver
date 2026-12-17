// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 Intel Corporation
 */

#ifndef _TGL_DISPLAY_REGS_H_
#define _TGL_DISPLAY_REGS_H_

#include "cmn_reg_defs.h"

/*
 * Gen12/TGL display register definitions.
 *
 * TGL-only register addresses are collected in this platform header;
 * registers proven identical across platforms live in cmn_display_regs.h
 * instead (prunable together with cmn_display_regs.h when only one
 * platform is kept).
 */

/* Power wells and fuses */
#define GEN12_PCH_RAWCLK_FREQ                   0xC6204
#define GEN12_SFUSE_STRAP                       0xC2014
#define   GEN12_SFUSE_STRAP_RAW_FREQUENCY       REG_BIT(8)
#define   GEN12_CNP_RAWCLK_DIV(value)           ((u32)(value) << 16)
#define   GEN12_CNP_RAWCLK_DEN(value)           ((u32)(value) << 26)
#define   GEN12_ICP_RAWCLK_NUM(value)           ((u32)(value) << 11)

#define GEN12_FUSE_STATUS                       0x42000
#define   GEN12_FUSE_PG0_DIST_STATUS            REG_BIT(27)
#define   GEN12_FUSE_PG_DIST_STATUS(pg)         REG_BIT(27 - (pg))

#define   GEN12_PW1_REQUEST                     REG_BIT(1)
#define   GEN12_PW1_STATE                       REG_BIT(0)
#define   GEN12_PW2_REQUEST                     REG_BIT(3)
#define   GEN12_PW2_STATE                       REG_BIT(2)
#define   GEN12_PW3_REQUEST                     REG_BIT(5)
#define   GEN12_PW3_STATE                       REG_BIT(4)
#define   GEN12_PW4_REQUEST                     REG_BIT(7)
#define   GEN12_PW4_STATE                       REG_BIT(6)
#define   GEN12_PW5_REQUEST                     REG_BIT(9)
#define   GEN12_PW5_STATE                       REG_BIT(8)

#define GEN12_PWR_WELL_CTL_DDI2                 0x45454
#define   GEN12_DDI_IO_A_REQUEST                REG_BIT(1)
#define   GEN12_DDI_IO_A_STATE                  REG_BIT(0)
#define   GEN12_DDI_IO_B_REQUEST                REG_BIT(3)
#define   GEN12_DDI_IO_B_STATE                  REG_BIT(2)
#define   GEN12_DDI_IO_C_REQUEST                REG_BIT(5)
#define   GEN12_DDI_IO_C_STATE                  REG_BIT(4)

#if IEGD_ENABLE_TGL_DKL
/* Dekel PHY DDI IO wells share PWR_WELL_CTL_DDI2: pw_idx 3 (TC1) .. 8 (TC6). */
#define   GEN12_DDI_IO_TC1_REQUEST              REG_BIT(7)
#define   GEN12_DDI_IO_TC1_STATE                REG_BIT(6)
#define   GEN12_DDI_IO_TC2_REQUEST              REG_BIT(9)
#define   GEN12_DDI_IO_TC2_STATE                REG_BIT(8)
#endif /* IEGD_ENABLE_TGL_DKL */

/* Uses cmn DBUF_CTL_S0/S1 and DBUF_POWER_REQUEST/STATE. */

#define GEN12_DC_STATE_EN                       0x45504
#define   GEN12_DC_STATE_DISABLE                0
#define GEN12_SOUTH_DSPCLK_GATE_D               0xC2020
#define   GEN12_PCH_DPMGUNIT_CLOCK_GATE_DISABLE REG_BIT(15)

#define GEN12_NDE_RSTWRN_OPT                    0x46408
#define   GEN12_RST_PCH_HANDSHAKE_EN            REG_BIT(4)

/* CDCLK: uses cmn CDCLK_CTL/CDCLK_PLL_ENABLE base addresses. */
#define   GEN12_CDCLK_FREQ_DECIMAL_MASK         REG_GENMASK(10, 0)


/* Combo PHY DPLL */
#define GEN12_DPLL0_ENABLE                      0x46010
#define GEN12_DPLL1_ENABLE                      0x46014
#define   GEN12_DPLL_ENABLE_BIT                 REG_BIT(31)
#define   GEN12_DPLL_LOCK                       REG_BIT(30)
#define   GEN12_DPLL_POWER_ENABLE               REG_BIT(27)
#define   GEN12_DPLL_POWER_STATE                REG_BIT(26)

#define GEN12_DPLL0_CFGCR0                      0x164284
#define GEN12_DPLL0_CFGCR1                      0x164288
#define GEN12_DPLL1_CFGCR0                      0x16428c
#define GEN12_DPLL1_CFGCR1                      0x164290

#define   GEN12_DPLL_CFGCR0_DCO_INT_MASK        REG_GENMASK(9, 0)
#define   GEN12_DPLL_CFGCR0_HDMI_MODE           REG_BIT(30)

#define   GEN12_DPLL_CFGCR1_PDIV_2              (1u << 2)
#define   GEN12_DPLL_CFGCR1_PDIV_3              (2u << 2)
#define   GEN12_DPLL_CFGCR1_PDIV_5              (4u << 2)
#define   GEN12_DPLL_CFGCR1_PDIV_7              (8u << 2)
#define   GEN12_DPLL_CFGCR1_KDIV_1              (1u << 6)
#define   GEN12_DPLL_CFGCR1_KDIV_2              (2u << 6)
#define   GEN12_DPLL_CFGCR1_KDIV_3              (4u << 6)
#define   GEN12_DPLL_CFGCR1_QDIV_MODE           REG_BIT(9)
#define   GEN12_DPLL_CFGCR1_QDIV(q)             ((q) << 10)


#define GEN12_DSSM                              0x51004
#define   GEN12_DSSM_REF_FREQ_MASK              REG_GENMASK(31, 29)
#define   GEN12_DSSM_REF_FREQ_24                (0u << 29)
#define   GEN12_DSSM_REF_FREQ_19_2              (1u << 29)
#define   GEN12_DSSM_REF_FREQ_38_4              (2u << 29)

/* Transcoder timing and DDI control */
#define _GEN12_TRANS_BASE(pipe)                 (0x60000 + ((pipe) * 0x1000))

#define GEN12_TRANS_DDI_FUNC_CTL(pipe)          (_GEN12_TRANS_BASE(pipe) + 0x400)

#define   GEN12_TRANS_DDI_FUNC_ENABLE           REG_BIT(31)
#define   GEN12_TRANS_DDI_SELECT_FROM_PORT(port) (((u32)(port) + 1u) << 27)
#define   GEN12_TRANS_DDI_MODE_HDMI             (0u << 24)
#define   GEN12_TRANS_DDI_MODE_DP_SST           (2u << 24)
#define   GEN12_TRANS_DDI_BPC_8                 (0u << 20)
#define   GEN12_TRANS_DDI_PVSYNC                REG_BIT(17)
#define   GEN12_TRANS_DDI_PHSYNC                REG_BIT(16)
#define   GEN12_TRANS_DDI_PORT_WIDTH_MASK       REG_GENMASK(3, 1)
#define   GEN12_TRANS_DDI_PORT_WIDTH(width)     REG_FIELD_PREP(GEN12_TRANS_DDI_PORT_WIDTH_MASK, (width) - 1u)

#define GEN12_PIPE_MISC(pipe)                   (0x70030 + ((pipe) * 0x1000))
#define   GEN12_PIPE_MISC_BPC_MASK              REG_GENMASK(7, 5)
#define   GEN12_PIPE_MISC_BPC_8                 REG_FIELD_PREP(GEN12_PIPE_MISC_BPC_MASK, 0)
#define   GEN12_PIPE_MISC_PIXEL_ROUNDING_TRUNC  REG_BIT(8)

/* TGL pipe runtime controls. */
#define GEN12_PIPE_CHICKEN(pipe)                (0x70038 + ((pipe) * 0x1000))
#define GEN12_PIPE_MBUS_DBOX_CTL(pipe)          (0x7003c + ((pipe) * 0x1000))
#define GEN12_WM_LINETIME(pipe)                 (0x45270 + ((pipe) * 4))
#define   GEN12_PIPE_CHICKEN_PER_PIXEL_ALPHA_BYPASS_EN       REG_BIT(7)
#define   GEN12_PIPE_CHICKEN_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU REG_BIT(15)
#define   GEN12_MBUS_DBOX_B2B_TRANSACTIONS_MAX_MASK          REG_GENMASK(24, 20)
#define   GEN12_MBUS_DBOX_B2B_TRANSACTIONS_MAX(x)            REG_FIELD_PREP(GEN12_MBUS_DBOX_B2B_TRANSACTIONS_MAX_MASK, x)
#define   GEN12_MBUS_DBOX_B2B_TRANSACTIONS_DELAY_MASK        REG_GENMASK(19, 17)
#define   GEN12_MBUS_DBOX_B2B_TRANSACTIONS_DELAY(x)          REG_FIELD_PREP(GEN12_MBUS_DBOX_B2B_TRANSACTIONS_DELAY_MASK, x)
#define   GEN12_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN       REG_BIT(16)
#define   GEN12_MBUS_DBOX_BW_CREDIT_MASK                     REG_GENMASK(15, 14)
#define   GEN12_MBUS_DBOX_BW_CREDIT(x)                       REG_FIELD_PREP(GEN12_MBUS_DBOX_BW_CREDIT_MASK, x)
#define   GEN12_MBUS_DBOX_B_CREDIT_MASK                       REG_GENMASK(12, 8)
#define   GEN12_MBUS_DBOX_B_CREDIT(x)                         REG_FIELD_PREP(GEN12_MBUS_DBOX_B_CREDIT_MASK, x)
#define   GEN12_MBUS_DBOX_I_CREDIT_MASK                       REG_GENMASK(7, 5)
#define   GEN12_MBUS_DBOX_I_CREDIT(x)                         REG_FIELD_PREP(GEN12_MBUS_DBOX_I_CREDIT_MASK, x)
#define   GEN12_MBUS_DBOX_A_CREDIT_MASK                       REG_GENMASK(3, 0)
#define   GEN12_MBUS_DBOX_A_CREDIT(x)                         REG_FIELD_PREP(GEN12_MBUS_DBOX_A_CREDIT_MASK, x)
#define   GEN12_HSW_LINETIME_MASK                             REG_GENMASK(8, 0)
#define   GEN12_HSW_LINETIME(x)                               REG_FIELD_PREP(GEN12_HSW_LINETIME_MASK, x)
#define   GEN12_WM_LINETIME_CALC(htotal, pxl_clk_khz)          ((u32)((((u64)(htotal) * 8 * 1000) + (pxl_clk_khz) - 1) / (pxl_clk_khz)))

/* DDI buffer control */
#define GEN12_DDI_BUF_CTL(port) (0x64000 + ((port) * 0x100))
#define   GEN12_DDI_BUF_IDLE_STATUS             REG_BIT(7)
#define   GEN12_DDI_BUF_PORT_WIDTH_MASK         REG_GENMASK(3, 1)
#define   GEN12_DDI_BUF_WIDTH_MASK              GEN12_DDI_BUF_PORT_WIDTH_MASK
#define   GEN12_DDI_BUF_PORT_WIDTH_1X           (0u << 1)
#define   GEN12_DDI_BUF_PORT_WIDTH_2X           (1u << 1)
#define   GEN12_DDI_BUF_PORT_WIDTH_4X           (3u << 1)

/* DDI AUX registers use the same 0x100-byte port stride as DDI_BUF_CTL. */
#define GEN12_DDI_AUX_CTL(port)                 (GEN12_DDI_BUF_CTL(port) + 0x10)
#define GEN12_DDI_AUX_DATA_0(port)              (GEN12_DDI_AUX_CTL(port) + 0x04)
#define GEN12_DDI_AUX_DATA_STRIDE               4
#define GEN12_DDI_AUX_CTL_DONE                 REG_BIT(30)
#define GEN12_DDI_AUX_CTL_TIMEOUT_ERROR        REG_BIT(28)
#define GEN12_DDI_AUX_TIMEOUT_MASK              REG_GENMASK(27, 26)
#define GEN12_DDI_AUX_TIMEOUT_4000US            REG_FIELD_PREP(GEN12_DDI_AUX_TIMEOUT_MASK, 3)
#define GEN12_DDI_AUX_CTL_RECEIVE_ERROR        REG_BIT(25)
#define GEN12_DDI_AUX_SYNC_PULSES_MASK          REG_GENMASK(4, 0)
#define GEN12_DDI_AUX_SYNC_PULSES(n)            REG_FIELD_PREP(GEN12_DDI_AUX_SYNC_PULSES_MASK, (n))
/* AUX channel owner: 1 = Thunderbolt IO, 0 = TC PHY (DP-alt or fixed connection); Type-C ports only. */
#define   GEN12_DDI_AUX_CTL_TBT_IO              REG_BIT(11)

/* Driver-owned AUX IO power control (PWR_WELL_CTL_AUX2). */
#define GEN12_PWR_WELL_CTL_AUX2                 0x45444
#define GEN12_AUX_IO_POWER_REQUEST(port)        REG_BIT(((port) * 2) + 1)
#define GEN12_AUX_IO_POWER_STATE(port)          REG_BIT((port) * 2)

/* Display planes */
#define PLANE_TILING_Y                         (4 << 10) /* Tile-Y legacy: 128B x 32 rows */

/* Combo PHY */
#define _GEN12_COMBO_PHY_BASE_A                 0x162000
#define _GEN12_COMBO_PHY_BASE_B                 0x06c000
#define _GEN12_COMBO_PHY_BASE_C                 0x160000

#define _GEN12_COMBO_PHY_BASE(port) \
	((port) == 0 ? _GEN12_COMBO_PHY_BASE_A : \
	 (port) == 1 ? _GEN12_COMBO_PHY_BASE_B : \
	 (port) == 2 ? _GEN12_COMBO_PHY_BASE_C : \
	               XE_REG_ADDR_MAX) /* out of range: no combo PHY at ports > 2 */

#define GEN12_PORT_CL_DW5(port)                 (_GEN12_COMBO_PHY_BASE(port) + 0x014)
#define   GEN12_CL_DW5_CL_POWER_DOWN_ENABLE     REG_BIT(4)
#define GEN12_PORT_CL_DW10(port)                (_GEN12_COMBO_PHY_BASE(port) + 0x028)
#define   GEN12_CL_DW10_PWR_DOWN_LN3            REG_BIT(7)
#define   GEN12_CL_DW10_PWR_DOWN_LN2            REG_BIT(6)
#define   GEN12_CL_DW10_PWR_DOWN_LN1            REG_BIT(5)
#define   GEN12_CL_DW10_PWR_DOWN_ALL            (0xfu << 4)

#define GEN12_PORT_COMP_DW0(port)               (_GEN12_COMBO_PHY_BASE(port) + 0x100)
#define   GEN12_COMP_INIT                       REG_BIT(31)
#define GEN12_PORT_COMP_DW1(port)               (_GEN12_COMBO_PHY_BASE(port) + 0x104)
#define   GEN12_COMP_DW1_PROCMON_MASK           ((0xffu << 16) | 0xffu)
#define GEN12_PORT_COMP_DW3(port)               (_GEN12_COMBO_PHY_BASE(port) + 0x10c)
#define   GEN12_VOLTAGE_INFO_MASK               REG_GENMASK(25, 24)
#define   GEN12_VOLTAGE_INFO_0_85V              (0u << 24)
#define   GEN12_VOLTAGE_INFO_0_95V              (1u << 24)
#define   GEN12_VOLTAGE_INFO_1_05V              (2u << 24)
#define   GEN12_PROCESS_INFO_MASK               REG_GENMASK(28, 26)
#define   GEN12_PROCESS_INFO_DOT_0              (0u << 26)
#define   GEN12_PROCESS_INFO_DOT_1              (1u << 26)
#define GEN12_PORT_COMP_DW8(port)               (_GEN12_COMBO_PHY_BASE(port) + 0x120)
#define   GEN12_IREFGEN                         REG_BIT(24)
#define GEN12_PORT_COMP_DW9(port)               (_GEN12_COMBO_PHY_BASE(port) + 0x124)
#define GEN12_PORT_COMP_DW10(port)              (_GEN12_COMBO_PHY_BASE(port) + 0x128)

#define GEN12_PORT_PCS_DW1_GRP(port)            (_GEN12_COMBO_PHY_BASE(port) + 0x604)
#define GEN12_PORT_PCS_DW1_LN0(port)            (_GEN12_COMBO_PHY_BASE(port) + 0x804)
#define   GEN12_DCC_MODE_SELECT_MASK            REG_GENMASK(21, 20)
#define   GEN12_RUN_DCC_ONCE                    (0u << 20)
#define   GEN12_PCS_DW1_COMMON_KEEPER_EN        REG_BIT(26)

#define GEN12_PORT_TX_DW2_LN(port, lane)        (_GEN12_COMBO_PHY_BASE(port) + 0x888 + ((lane) * 0x100))
#define GEN12_PORT_TX_DW4_LN(port, lane)        (_GEN12_COMBO_PHY_BASE(port) + 0x890 + ((lane) * 0x100))
#define GEN12_PORT_TX_DW5_LN(port, lane)        (_GEN12_COMBO_PHY_BASE(port) + 0x894 + ((lane) * 0x100))
#define GEN12_PORT_TX_DW7_LN(port, lane)        (_GEN12_COMBO_PHY_BASE(port) + 0x89c + ((lane) * 0x100))
#define GEN12_PORT_TX_DW8_LN0(port)             (_GEN12_COMBO_PHY_BASE(port) + 0x8a0)
#define GEN12_PORT_TX_DW8_GRP(port)             (_GEN12_COMBO_PHY_BASE(port) + 0x6a0)
#define   GEN12_TX_DW2_SWING_SEL_UPPER_MASK     REG_BIT(15)
#define   GEN12_TX_DW2_SWING_SEL_UPPER(value)   REG_FIELD_PREP(GEN12_TX_DW2_SWING_SEL_UPPER_MASK, (value) >> 3)
#define   GEN12_TX_DW2_SWING_SEL_LOWER_MASK     REG_GENMASK(13, 11)
#define   GEN12_TX_DW2_SWING_SEL_LOWER(value)   REG_FIELD_PREP(GEN12_TX_DW2_SWING_SEL_LOWER_MASK, (value) & 0x7)
#define   GEN12_TX_DW2_RCOMP_SCALAR_MASK        REG_GENMASK(7, 0)
#define   GEN12_TX_DW2_RCOMP_SCALAR(value)      REG_FIELD_PREP(GEN12_TX_DW2_RCOMP_SCALAR_MASK, value)
#define   GEN12_TX_DW4_LOADGEN_SELECT           REG_BIT(31)
#define   GEN12_TX_DW4_POST_CURSOR_1_MASK       REG_GENMASK(17, 12)
#define   GEN12_TX_DW4_POST_CURSOR_1(value)     REG_FIELD_PREP(GEN12_TX_DW4_POST_CURSOR_1_MASK, value)
#define   GEN12_TX_DW4_POST_CURSOR_2_MASK       REG_GENMASK(11, 6)
#define   GEN12_TX_DW4_POST_CURSOR_2(value)     REG_FIELD_PREP(GEN12_TX_DW4_POST_CURSOR_2_MASK, value)
#define   GEN12_TX_DW4_CURSOR_COEFF_MASK        REG_GENMASK(5, 0)
#define   GEN12_TX_DW4_CURSOR_COEFF(value)      REG_FIELD_PREP(GEN12_TX_DW4_CURSOR_COEFF_MASK, value)
#define   GEN12_TX_DW5_TRAINING_EN               REG_BIT(31)
#define   GEN12_TX_DW5_TAP2_DISABLE              REG_BIT(30)
#define   GEN12_TX_DW5_TAP3_DISABLE              REG_BIT(29)
#define   GEN12_TX_DW5_CURSOR_PROGRAM            REG_BIT(26)
#define   GEN12_TX_DW5_COEFF_POLARITY            REG_BIT(25)
#define   GEN12_TX_DW5_SCALING_MODE_MASK         REG_GENMASK(20, 18)
#define   GEN12_TX_DW5_SCALING_MODE(value)      REG_FIELD_PREP(GEN12_TX_DW5_SCALING_MODE_MASK, value)
#define   GEN12_TX_DW5_RTERM_MASK                REG_GENMASK(5, 3)
#define   GEN12_TX_DW5_RTERM(value)             REG_FIELD_PREP(GEN12_TX_DW5_RTERM_MASK, value)
#define   GEN12_TX_DW7_N_SCALAR_MASK             REG_GENMASK(30, 24)
#define   GEN12_TX_DW7_N_SCALAR(value)          REG_FIELD_PREP(GEN12_TX_DW7_N_SCALAR_MASK, value)
#define   GEN12_TX_DW8_ODCC_CLK_SEL             REG_BIT(31)
#define   GEN12_TX_DW8_ODCC_CLK_DIV_SEL_MASK    REG_GENMASK(30, 29)
#define   GEN12_TX_DW8_ODCC_CLK_DIV_SEL_DIV2    (1u << 29)


#define GEN12_PORT_TX_DW5_GRP(port)             (_GEN12_COMBO_PHY_BASE(port) + 0x694)

#define GEN12_PHY_MISC_A                        0x64c00
#define GEN12_PHY_MISC_B                        0x64c04
#define GEN12_PHY_MISC(port)                    (((port) & 1u) ? GEN12_PHY_MISC_B : GEN12_PHY_MISC_A)
#define   GEN12_PHY_MISC_DE_IO_COMP_PWR_DOWN    REG_BIT(23)

#define GEN12_DPCLKA_CFGCR0                     0x164280
#define   GEN12_DPCLKA_CLK_SEL_SHIFT(port)      ((port) * 2)
#define   GEN12_DPCLKA_CLK_SEL_MASK(port)       (3u << GEN12_DPCLKA_CLK_SEL_SHIFT(port))
#define   GEN12_DPCLKA_CLK_SEL(dpll, port)      ((dpll) << GEN12_DPCLKA_CLK_SEL_SHIFT(port))
#define   GEN12_DPCLKA_CLK_OFF_A                REG_BIT(10)
#define   GEN12_DPCLKA_CLK_OFF_B                REG_BIT(11)
#define   GEN12_DPCLKA_CLK_OFF_C                REG_BIT(24)
#define   GEN12_DPCLKA_CLK_OFF(port) \
	((port) == 0 ? GEN12_DPCLKA_CLK_OFF_A : \
	 (port) == 1 ? GEN12_DPCLKA_CLK_OFF_B : \
	 (port) == 2 ? GEN12_DPCLKA_CLK_OFF_C : \
	               0)

#if IEGD_ENABLE_TGL_DKL
/*
 * Dekel (DKL) PHY ports, FIA and clocking.  The hardware calls these ports TC1..TC6.
 *
 * IEGD numbers TGL DDI ports A=0, B=1, C=2, TC1=3, so the first Dekel port
 * has port index GEN12_TC_PORT_FIRST and index 0.  Only TC1 is
 * reachable through IEGD_MAX_PORT; the macros below accept TC1..TC6.
 */
#define GEN12_TC_PORT_FIRST                     3u
#define GEN12_TC_PORT(port)                     ((port) - GEN12_TC_PORT_FIRST)

/* Reference clock selection is shared with the combo DPLLs (GEN12_DSSM). */

/* TC PLLs: the enable register bits match GEN12_DPLLx_ENABLE. */
#define GEN12_MG_PLL_ENABLE(tc)                 (0x46030 + ((tc) * 4))

/* DDI clock mux.  TC ports select the MG (Dekel) PLL through DDI_CLK_SEL. */
#define GEN12_DDI_CLK_SEL(port)                 (0x46100 + ((port) * 4))
#define   GEN12_DDI_CLK_SEL_NONE                (0x0u << 28)
#define   GEN12_DDI_CLK_SEL_MG                  (0x8u << 28)
/* TC1-TC3 gate bits live in DPCLKA_CFGCR0 bits 12-14, TC4-TC6 in bits 21-23. */
#define   GEN12_DPCLKA_TC_CLK_OFF(tc)           (1u << ((tc) < 3 ? (tc) + 12 : (tc) - 3 + 21))

/* Dekel PHY: each PHY has a 4 KiB aperture; HIP_INDEX selects the 4 KiB bank. */
#define GEN12_DKL_PHY_BASE(tc)                  (0x168000 + ((tc) * 0x1000))
#define GEN12_DKL_BANK_SHIFT                    12
#define GEN12_DKL_BANK_OFFSET(off)              ((off) & ((1u << GEN12_DKL_BANK_SHIFT) - 1u))
#define GEN12_DKL_BANK_IDX(off)                 (((off) >> GEN12_DKL_BANK_SHIFT) & 0xfu)
#define GEN12_HIP_INDEX_REG(tc)                 ((tc) < 4 ? 0x1010A0 : 0x1010A4)
#define GEN12_HIP_INDEX_SHIFT(tc)               (8 * ((tc) % 4))
#define GEN12_HIP_INDEX_MASK(tc)                (0xffu << GEN12_HIP_INDEX_SHIFT(tc))
#define GEN12_HIP_INDEX_VAL(tc, bank)           ((u32)(bank) << GEN12_HIP_INDEX_SHIFT(tc))

/* Dekel register offsets: bank index in bits 15:12, offset within the aperture below. */
#define GEN12_DKL_LN_STRIDE                     0x1000 /* lane 1 is lane 0 + 0x1000 */
#define GEN12_DKL_DP_MODE_LN0                   0x00A0
#define   GEN12_DKL_DP_MODE_X2                  REG_BIT(7)
#define   GEN12_DKL_DP_MODE_X1                  REG_BIT(6)
#define GEN12_DKL_TX_DPCNTL0_LN0                0x02C0
#define GEN12_DKL_TX_DPCNTL1_LN0                0x02C4
#define   GEN12_DKL_TX_PRESHOOT_COEFF_MASK      (0x1fu << 13)
#define   GEN12_DKL_TX_PRESHOOT_COEFF(x)        ((u32)(x) << 13)
#define   GEN12_DKL_TX_DE_EMPHASIS_COEFF_MASK   (0x1fu << 8)
#define   GEN12_DKL_TX_DE_EMPHASIS_COEFF(x)     ((u32)(x) << 8)
#define   GEN12_DKL_TX_VSWING_CONTROL_MASK      (0x7u << 0)
#define   GEN12_DKL_TX_VSWING_CONTROL(x)        ((u32)(x) << 0)
#define GEN12_DKL_TX_DPCNTL2_LN0                0x02C8
#define   GEN12_DKL_TX_DP20BITMODE              REG_BIT(2)
#define GEN12_DKL_TX_PMD_LANE_SUS_LN0           0x0D00
#define GEN12_DKL_REFCLKIN_CTL                  0x212C
#define   GEN12_DKL_REFCLKIN_CTL_OD_2_MUX(x)    ((u32)(x) << 8)
#define   GEN12_DKL_REFCLKIN_CTL_OD_2_MUX_MASK  (0x7u << 8)
#define GEN12_DKL_CLKTOP2_HSCLKCTL              0x20D4
#define   GEN12_DKL_HSCLKCTL_CORE_INPUTSEL(x)   ((u32)(x) << 16)
#define   GEN12_DKL_HSCLKCTL_CORE_INPUTSEL_MASK (0x1u << 16)
#define   GEN12_DKL_HSCLKCTL_TLINEDRV_CLKSEL(x) ((u32)(x) << 14)
#define   GEN12_DKL_HSCLKCTL_TLINEDRV_CLKSEL_MASK (0x3u << 14)
#define   GEN12_DKL_HSCLKCTL_HSDIV_RATIO_MASK   (0x3u << 12)
#define   GEN12_DKL_HSCLKCTL_HSDIV_RATIO_2      (0u << 12)
#define   GEN12_DKL_HSCLKCTL_HSDIV_RATIO_3      (1u << 12)
#define   GEN12_DKL_HSCLKCTL_HSDIV_RATIO_5      (2u << 12)
#define   GEN12_DKL_HSCLKCTL_HSDIV_RATIO_7      (3u << 12)
#define   GEN12_DKL_HSCLKCTL_DSDIV_RATIO(x)     ((u32)(x) << 8)
#define   GEN12_DKL_HSCLKCTL_DSDIV_RATIO_MASK   (0xfu << 8)
#define GEN12_DKL_CLKTOP2_CORECLKCTL1           0x20D8
#define   GEN12_DKL_CORECLKCTL1_A_DIVRATIO(x)   ((u32)(x) << 8)
#define   GEN12_DKL_CORECLKCTL1_A_DIVRATIO_MASK (0xffu << 8)
#define GEN12_DKL_PLL_DIV0                      0x2200
#define   GEN12_DKL_PLL_DIV0_INTEG_COEFF(x)     ((u32)(x) << 16)
#define   GEN12_DKL_PLL_DIV0_INTEG_COEFF_MASK   (0x1fu << 16)
#define   GEN12_DKL_PLL_DIV0_PROP_COEFF(x)      ((u32)(x) << 12)
#define   GEN12_DKL_PLL_DIV0_PROP_COEFF_MASK    (0xfu << 12)
#define   GEN12_DKL_PLL_DIV0_FBPREDIV(x)        ((u32)(x) << 8)
#define   GEN12_DKL_PLL_DIV0_FBPREDIV_MASK      (0xfu << 8)
#define   GEN12_DKL_PLL_DIV0_FBDIV_INT(x)       ((u32)(x) << 0)
#define   GEN12_DKL_PLL_DIV0_FBDIV_INT_MASK     (0xffu << 0)
#define   GEN12_DKL_PLL_DIV0_MASK               (GEN12_DKL_PLL_DIV0_INTEG_COEFF_MASK | \
                                                 GEN12_DKL_PLL_DIV0_PROP_COEFF_MASK | \
                                                 GEN12_DKL_PLL_DIV0_FBPREDIV_MASK | \
                                                 GEN12_DKL_PLL_DIV0_FBDIV_INT_MASK)
#define GEN12_DKL_PLL_DIV1                      0x2204
#define   GEN12_DKL_PLL_DIV1_IREF_TRIM(x)       ((u32)(x) << 16)
#define   GEN12_DKL_PLL_DIV1_IREF_TRIM_MASK     (0x1fu << 16)
#define   GEN12_DKL_PLL_DIV1_TDC_TARGET_CNT(x)  ((u32)(x) << 0)
#define   GEN12_DKL_PLL_DIV1_TDC_TARGET_CNT_MASK (0xffu << 0)
#define GEN12_DKL_PLL_SSC                       0x2210
#define   GEN12_DKL_PLL_SSC_IREF_NDIV_RATIO(x)  ((u32)(x) << 29)
#define   GEN12_DKL_PLL_SSC_IREF_NDIV_RATIO_MASK (0x7u << 29)
#define   GEN12_DKL_PLL_SSC_STEP_LEN(x)         ((u32)(x) << 16)
#define   GEN12_DKL_PLL_SSC_STEP_LEN_MASK       (0xffu << 16)
#define   GEN12_DKL_PLL_SSC_STEP_NUM(x)         ((u32)(x) << 11)
#define   GEN12_DKL_PLL_SSC_STEP_NUM_MASK       (0x7u << 11)
#define   GEN12_DKL_PLL_SSC_EN                  REG_BIT(9)
#define GEN12_DKL_PLL_BIAS                      0x2214
#define   GEN12_DKL_PLL_BIAS_FRAC_EN_H          REG_BIT(30)
#define   GEN12_DKL_PLL_BIAS_FBDIV_FRAC(x)      ((u32)(x) << 8)
#define   GEN12_DKL_PLL_BIAS_FBDIV_FRAC_MASK    (0x3fffffu << 8)
#define GEN12_DKL_PLL_TDC_COLDST_BIAS           0x2218
#define   GEN12_DKL_PLL_TDC_SSC_STEP_SIZE(x)    ((u32)(x) << 8)
#define   GEN12_DKL_PLL_TDC_SSC_STEP_SIZE_MASK  (0xffu << 8)
#define   GEN12_DKL_PLL_TDC_FEED_FWD_GAIN(x)    ((u32)(x) << 0)
#define   GEN12_DKL_PLL_TDC_FEED_FWD_GAIN_MASK  (0xffu << 0)
#define GEN12_DKL_CMN_UC_DW27                   0x236C
#define   GEN12_DKL_CMN_UC_DW27_UC_HEALTH       REG_BIT(15)

/*
 * PCODE mailbox, used to block the PHYs from entering TC-cold.  The registers
 * are outside the forcewake domain.
 */
#define GEN12_PCODE_MAILBOX                     0x138124
#define   GEN12_PCODE_READY                     REG_BIT(31)
#define   GEN12_PCODE_ERROR_MASK                0xffu
#define GEN12_PCODE_DATA0                       0x138128
#define GEN12_PCODE_DATA1                       0x13812c
#define GEN12_PCODE_TCCOLD                      0x26
#define   GEN12_PCODE_TCCOLD_EXIT_FAILED        REG_BIT(0)
#define   GEN12_PCODE_TCCOLD_BLOCK_REQ          0u
#define   GEN12_PCODE_TCCOLD_UNBLOCK_REQ        REG_BIT(0)

/*
 * Flexible I/O Adapter (FIA).  A non-modular FIA is one instance (FIA1) with
 * all TC ports; a modular FIA has one instance per two TC ports.  An all-ones
 * read means the PHY is in TC-cold.
 */
#define GEN12_FIA1_BASE                         0x163000
#define GEN12_FIA2_BASE                         0x16E000
#define GEN12_FIA3_BASE                         0x16F000
#define GEN12_FIA_BASE(fia)                     ((fia) == 0 ? GEN12_FIA1_BASE : \
                                                 (fia) == 1 ? GEN12_FIA2_BASE : GEN12_FIA3_BASE)
#define GEN12_FIA_DFLEXDPSP(fia)                (GEN12_FIA_BASE(fia) + 0x008A0)
#define   GEN12_FIA_MODULAR_MASK                REG_BIT(4)
#define   GEN12_FIA_TC_LIVE_STATE_TBT(idx)      REG_BIT((idx) * 8 + 6)
#define   GEN12_FIA_TC_LIVE_STATE_TC(idx)       REG_BIT((idx) * 8 + 5)
#define GEN12_FIA_DFLEXDPPMS(fia)               (GEN12_FIA_BASE(fia) + 0x00890)
#define   GEN12_FIA_DP_PHY_MODE_STATUS_COMPLETED(idx) REG_BIT(idx)
#define GEN12_FIA_DFLEXDPCSSS(fia)              (GEN12_FIA_BASE(fia) + 0x00894)
#define   GEN12_FIA_DP_PHY_MODE_STATUS_NOT_SAFE(idx)  REG_BIT(idx)
#define GEN12_FIA_DFLEXDPMLE1(fia)              (GEN12_FIA_BASE(fia) + 0x008C0)
#define   GEN12_FIA_DPMLETC_MASK(idx)           (0xfu << (4 * (idx)))
#define   GEN12_FIA_DPMLETC_ML0(idx)            (1u << (4 * (idx)))
#define   GEN12_FIA_DPMLETC_ML1_0(idx)          (3u << (4 * (idx)))
#define   GEN12_FIA_DPMLETC_ML3_0(idx)          (15u << (4 * (idx)))
#endif /* IEGD_ENABLE_TGL_DKL */

#endif /* _TGL_DISPLAY_REGS_H_ */