/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 *
 * Tiger Lake PHY backends: the combo PHY (DDI-A to DDI-C) and the Dekel (DKL) PHY
 * with the FIA ownership handshake it needs.  Both are optional, selected by
 * IEGD_ENABLE_TGL_COMBO and IEGD_ENABLE_TGL_DKL; phy_tgl.c dispatches by port and
 * the stubs below stand in for one that is not built.
 *
 * Dekel scope: DisplayPort on a fixed connection only.  There is no hot-plug
 * mode switching, DP-alt or Thunderbolt-alt, USB or lane reversal.  The PHY
 * is kept out of TC-cold through PCODE while display uses it.
 *
 * IEGD numbers TGL DDI ports A=0, B=1, C=2, 3, 4.  Ports 0-2 use the combo PHY;
 * port 3 and above use the Dekel PHY.
 */

#ifndef _DISPLAY_TGL_PHY_H_
#define _DISPLAY_TGL_PHY_H_

#include "iegd.h"
#include "display/phy.h"

/** Number of combo PHY DDI ports on TGL (DDI-A/B/C). */
#define TGL_NUM_COMBO_PORTS 3u

/** First DDI port index that uses the Dekel PHY. */
#define TGL_FIRST_TC_PORT 3u

/** Dekel PHY ports TGL can have; the driver currently reaches the first two (DDI 3 and 4). */
#define TGL_NUM_TC_PORTS 6u

/**
 * tgl_port_is_tc - Check whether a TGL DDI port index uses the Dekel PHY
 * @port: DDI port index (0=A, 1=B, 2=C, 3 and 4 = Dekel)
 *
 * Return: true for Dekel PHY ports, false for combo PHY ports.
 */
static inline bool tgl_port_is_tc(u8 port) { return port >= TGL_FIRST_TC_PORT; }

/**
 * gen12_dp_vs_pe_to_index - Map DP training levels to a Gen12 signal-table index
 * @voltage_swing: Requested voltage swing level (0-3)
 * @pre_emphasis: Requested pre-emphasis level (0-3)
 *
 * Shared by the combo and DKL signal-level tables, which use the same
 * ten-entry layout.
 *
 * Return: Table index (0-9); invalid pairs use index 9.
 */
int gen12_dp_vs_pe_to_index(u8 voltage_swing, u8 pre_emphasis);

/** Users of a Dekel PHY that each need display to own it (bit mask). */
#define TGL_TC_USER_AUX BIT(0)
#define TGL_TC_USER_PHY BIT(1)

#if IEGD_ENABLE_TGL_COMBO

/* combo_tgl.c: combo PHY */

/** tgl_combo_phy_pre_init - Initialize combo PHY compensation before the power wells; returns 0. */
int tgl_combo_phy_pre_init(struct iegd_device *iegd_dev);

/** tgl_combo_phy_init - Select the DPLL and bring up a combo PHY; returns 0 or a negative errno. */
int tgl_combo_phy_init(const struct phy_config *config);

/** tgl_combo_phy_dp_set_signal_levels - Program combo PHY DP drive levels; returns 0 or -EINVAL. */
int tgl_combo_phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing, u8 pre_emphasis,
									   u8 lane_count, u32 link_rate_khz);

/** tgl_combo_phy_disable - Gate a combo PHY's port clock and release its DPLL. */
void tgl_combo_phy_disable(struct iegd_device *iegd_dev, u8 port);

#else /* !IEGD_ENABLE_TGL_COMBO */

static inline int tgl_combo_phy_pre_init(struct iegd_device *iegd_dev)
{
	UNUSED_VAR(iegd_dev);
	return 0;
}
static inline int tgl_combo_phy_init(const struct phy_config *config)
{
	UNUSED_VAR(config);
	return -EOPNOTSUPP;
}
static inline int tgl_combo_phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing,
													 u8 pre_emphasis, u8 lane_count, u32 link_rate_khz)
{
	UNUSED_VAR(iegd_dev);
	UNUSED_VAR(port);
	UNUSED_VAR(voltage_swing);
	UNUSED_VAR(pre_emphasis);
	UNUSED_VAR(lane_count);
	UNUSED_VAR(link_rate_khz);
	return -EOPNOTSUPP;
}
static inline void tgl_combo_phy_disable(struct iegd_device *iegd_dev, u8 port)
{
	UNUSED_VAR(iegd_dev);
	UNUSED_VAR(port);
}

#endif /* IEGD_ENABLE_TGL_COMBO */

#if IEGD_ENABLE_TGL_DKL

/* tc_tgl.c: PHY ownership and FIA lane programming */

/**
 * tgl_tc_port_get - Take display ownership of a Dekel PHY for a user
 * @port: DDI port index (3 or 4)
 * @user: TGL_TC_USER_AUX or TGL_TC_USER_PHY
 *
 * Idempotent per user.  The first user of a port also has PCODE block TC-cold
 * (waking a PHY that is already in it) before the FIA is read, and the block
 * is lifted when the last user of the last port is dropped.  Fails without
 * touching anything else if the FIA still reads all-ones.
 *
 * Return: 0 on success, -EINVAL for a bad port, -EIO if PCODE cannot block
 * TC-cold or the PHY still reads all-ones.
 */
int tgl_tc_port_get(u8 port, u8 user);

/**
 * tgl_tc_port_put - Drop a user's claim; release PHY ownership with the last one
 * @port: DDI port index (3 or 4)
 * @user: TGL_TC_USER_AUX or TGL_TC_USER_PHY
 *
 * Ownership is released only if this driver was the one that took it.
 */
void tgl_tc_port_put(u8 port, u8 user);

/**
 * tgl_tc_port_set_lane_count - Program the FIA main-link lane assignment
 * @port: DDI port index (3 or 4)
 * @lane_count: 1, 2, or 4 lanes
 *
 * Return: 0 on success, -EINVAL for invalid input, -EIO if the PHY is in TC-cold.
 */
int tgl_tc_port_set_lane_count(u8 port, u8 lane_count);

/* dkl_tgl.c: Dekel PHY */

/**
 * tgl_dkl_phy_init - Bring up the DKL PHY PLL and clocks for a DDI
 * @config: PHY configuration (DisplayPort only)
 *
 * Return: 0 on success or a negative error code.
 */
int tgl_dkl_phy_init(const struct phy_config *config);

/**
 * tgl_dkl_phy_dp_set_signal_levels - Program DKL DP lane mode and drive levels
 * @iegd_dev: Device context
 * @port: DDI port index (3 or 4)
 * @voltage_swing: Voltage swing level (0-3)
 * @pre_emphasis: Pre-emphasis level (0-3)
 * @lane_count: 1, 2, or 4 lanes
 * @link_rate_khz: DP symbol clock in kHz (162000, 270000 or 540000)
 *
 * Return: 0 on success or a negative error code.
 */
int tgl_dkl_phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing, u8 pre_emphasis,
									 u8 lane_count, u32 link_rate_khz);

/**
 * tgl_dkl_phy_disable - Gate the clock, stop the PLL and release a Dekel PHY
 * @iegd_dev: Device context
 * @port: DDI port index (3 or 4)
 *
 * Does nothing for a port this driver never brought up.
 */
void tgl_dkl_phy_disable(struct iegd_device *iegd_dev, u8 port);

/**
 * tgl_dkl_wait_uc_health - Wait for the Dekel microcontroller to report healthy
 * @port: DDI port index (3 or 4)
 *
 * Needs PHY ownership.  A timeout is reported but is not fatal.
 *
 * Return: 0 when healthy, -ETIMEDOUT on timeout, -EIO if the PHY reads all-ones.
 */
int tgl_dkl_wait_uc_health(u8 port);

#else /* !IEGD_ENABLE_TGL_DKL */

static inline int tgl_tc_port_get(u8 port, u8 user)
{
	UNUSED_VAR(port);
	UNUSED_VAR(user);
	return -EOPNOTSUPP;
}
static inline void tgl_tc_port_put(u8 port, u8 user)
{
	UNUSED_VAR(port);
	UNUSED_VAR(user);
}
static inline int tgl_dkl_phy_init(const struct phy_config *config)
{
	UNUSED_VAR(config);
	return -EOPNOTSUPP;
}
static inline int tgl_dkl_phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing,
												   u8 pre_emphasis, u8 lane_count, u32 link_rate_khz)
{
	UNUSED_VAR(iegd_dev);
	UNUSED_VAR(port);
	UNUSED_VAR(voltage_swing);
	UNUSED_VAR(pre_emphasis);
	UNUSED_VAR(lane_count);
	UNUSED_VAR(link_rate_khz);
	return -EOPNOTSUPP;
}
static inline void tgl_dkl_phy_disable(struct iegd_device *iegd_dev, u8 port)
{
	UNUSED_VAR(iegd_dev);
	UNUSED_VAR(port);
}
static inline int tgl_dkl_wait_uc_health(u8 port)
{
	UNUSED_VAR(port);
	return -EOPNOTSUPP;
}

#endif /* IEGD_ENABLE_TGL_DKL */

#endif /* _DISPLAY_TGL_PHY_H_ */
