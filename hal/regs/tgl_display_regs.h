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

#endif /* _TGL_DISPLAY_REGS_H_ */