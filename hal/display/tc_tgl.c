/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 *
 * Tiger Lake Dekel PHY ownership through the FIA (Flexible I/O Adapter).
 *
 * The Dekel PHY is shared with the USB and Thunderbolt hardware, so display must
 * set the DP PHY "not safe" bit in DFLEXDPCSSS to take it before touching the
 * Dekel PHY, and clear it again to give it back.  Mirrors i915 intel_tc.c
 * (icl_tc_phy_take_ownership, intel_tc_port_set_fia_lane_count) for a
 * fixed-connection port.
 *
 * While display holds any Dekel PHY it also asks PCODE to keep the PHYs out
 * of TC-cold (i915 tgl_tc_cold_request), so the driver does not depend on
 * firmware having done so.  An all-ones FIA read after that still aborts the
 * request.
 */

#include "oal.h"
#include "hal.h"
#include "display/tgl_phy.h"
#include "regs/cmn_display_regs.h"

#if IEGD_ENABLE_TGL_DKL

#define FIA_READ_TC_COLD 0xffffffffu

struct tgl_tc_state
{
	u8 users;	 /* TGL_TC_USER_* bits currently holding the PHY */
	bool we_own; /* this driver set the NOT_SAFE bit (and must clear it) */
};

/* Display bring-up and tear-down are serialized, as for the TGL power wells. */
static struct tgl_tc_state tc_state[TGL_NUM_TC_PORTS];

/* Dekel PHY ports holding the PCODE TC-cold block; one PCODE request covers all of them. */
static u8 tc_cold_block_refs;

/**
 * tc_cold_request - Ask PCODE to block or unblock TC-cold entry
 * @block: true to block TC-cold (and wake a PHY that is already in it), false to allow it again
 *
 * Sends the TGL_PCODE_TCCOLD mailbox command as i915 does: up to three
 * attempts, each bounded by a 500 us fast poll and a 20 ms sleeping poll.
 *
 * Return: 0 on success, -EIO if PCODE reports an error or a failed exit, -EAGAIN or
 * -ETIMEDOUT if the mailbox stays busy.
 */
static int tc_cold_request(bool block)
{
	int ret = -EAGAIN;
	int tries = 0;

	for (tries = 0; tries < 3; tries++) {
		u32 mbox = 0;
		u32 data = block ? GEN12_PCODE_TCCOLD_BLOCK_REQ : GEN12_PCODE_TCCOLD_UNBLOCK_REQ;

		hal_read_reg(GEN12_PCODE_MAILBOX, &mbox);
		if (mbox & GEN12_PCODE_READY) {
			ret = -EAGAIN;
		} else {
			hal_write_reg(GEN12_PCODE_DATA0, data);
			hal_write_reg(GEN12_PCODE_DATA1, 0);
			hal_write_reg(GEN12_PCODE_MAILBOX, GEN12_PCODE_READY | GEN12_PCODE_TCCOLD);
			ret = hal_wait_for_register(GEN12_PCODE_MAILBOX, GEN12_PCODE_READY, 0, 500, 20, &mbox);
			if (!ret && (mbox & GEN12_PCODE_ERROR_MASK)) {
				ret = -EIO;
			} else if (!ret) {
				hal_read_reg(GEN12_PCODE_DATA0, &data);
				ret = (block && (data & GEN12_PCODE_TCCOLD_EXIT_FAILED)) ? -EIO : 0;
			}
		}
		if (!ret) {
			break;
		}
		oal_msleep(1);
	}

	if (ret) {
		ERR("iegd: TGL TC-cold %sblock failed: %d\n", block ? "" : "un", ret);
	}
	return ret;
}

/**
 * tc_cold_block_get - Take a reference on the TC-cold block, requesting it for the first one
 *
 * Return: 0 on success or the error from tc_cold_request().
 */
static int tc_cold_block_get(void)
{
	int ret = 0;

	if (!tc_cold_block_refs) {
		ret = tc_cold_request(true);
		if (ret) {
			return ret;
		}
	}
	tc_cold_block_refs++;
	return 0;
}

/**
 * tc_cold_block_put - Drop a TC-cold block reference, lifting the block with the last one
 */
static void tc_cold_block_put(void)
{
	if (!tc_cold_block_refs) {
		return;
	}
	if (!--tc_cold_block_refs) {
		(void)tc_cold_request(false);
	}
}

/**
 * tc_fia_locate - Find the FIA instance and slot of a Dekel PHY port
 * @tc: Dekel port index (0 = DDI 3)
 * @fia: Receives the FIA instance
 * @idx: Receives the port's slot within that FIA
 *
 * Return: 0 on success, -EIO if the FIA reads all-ones (PHY in TC-cold).
 */
static int tc_fia_locate(u8 tc, u8 *fia, u8 *idx)
{
	u32 dpsp = 0;

	hal_read_reg(GEN12_FIA_DFLEXDPSP(0), &dpsp);
	if (dpsp == FIA_READ_TC_COLD) {
		return -EIO;
	}

	/* A modular FIA holds two TC ports per instance; otherwise FIA1 holds all of them. */
	if (dpsp & GEN12_FIA_MODULAR_MASK) {
		*fia = tc / 2;
		*idx = tc % 2;
	} else {
		*fia = 0;
		*idx = tc;
	}
	return 0;
}

/**
 * tc_release_ownership - Clear display's ownership bit unless the PHY is in TC-cold
 * @tc: Dekel port index (0 = DDI 3)
 * @fia: FIA instance
 * @idx: Port slot within the FIA
 *
 * Return: true if the bit was cleared, false if the register read all-ones.
 */
static bool tc_release_ownership(u8 tc, u8 fia, u8 idx)
{
	u32 val = 0;

	hal_read_reg(GEN12_FIA_DFLEXDPCSSS(fia), &val);
	if (val == FIA_READ_TC_COLD) {
		return false;
	}
	hal_write_reg(GEN12_FIA_DFLEXDPCSSS(fia), val & ~GEN12_FIA_DP_PHY_MODE_STATUS_NOT_SAFE(idx));
	INFO("iegd: TGL TC%u PHY ownership released\n", tc + 1);
	return true;
}

int tgl_tc_port_get(u8 port, u8 user)
{
	struct tgl_tc_state *state = NULL;
	u32 val = 0;
	u8 tc = 0;
	u8 fia = 0;
	u8 idx = 0;
	int ret = 0;

	if (!tgl_port_is_tc(port) || GEN12_TC_PORT(port) >= TGL_NUM_TC_PORTS) {
		return -EINVAL;
	}
	tc = (u8)GEN12_TC_PORT(port);
	state = &tc_state[tc];

	/* The FIA reads all-ones in TC-cold, so the block has to come before any FIA access. */
	if (!state->users) {
		ret = tc_cold_block_get();
		if (ret) {
			return ret;
		}
	}

	if (tc_fia_locate(tc, &fia, &idx)) {
		ERR("iegd: TGL TC%u PHY still reads all-ones (TC-cold) with the block requested\n", tc + 1);
		ret = -EIO;
		goto err_unblock;
	}

	if (!state->users) {
		hal_read_reg(GEN12_FIA_DFLEXDPPMS(fia), &val);
		if (!(val & GEN12_FIA_DP_PHY_MODE_STATUS_COMPLETED(idx))) {
			/* A fixed-connection port proceeds regardless, as in i915. */
			IEGD_WARN("iegd: TGL TC%u PHY not reported ready by the IOM (DPPMS=0x%08x)\n", tc + 1, val);
		}

		hal_read_reg(GEN12_FIA_DFLEXDPCSSS(fia), &val);
		if (val == FIA_READ_TC_COLD) {
			ERR("iegd: TGL TC%u ownership register reads all-ones\n", tc + 1);
			ret = -EIO;
			goto err_unblock;
		}
		if (val & GEN12_FIA_DP_PHY_MODE_STATUS_NOT_SAFE(idx)) {
			/* Firmware already owns it for display; keep it that way on exit. */
			state->we_own = false;
		} else {
			hal_write_reg(GEN12_FIA_DFLEXDPCSSS(fia), val | GEN12_FIA_DP_PHY_MODE_STATUS_NOT_SAFE(idx));
			state->we_own = true;
		}
		hal_read_reg(GEN12_FIA_DFLEXDPSP(fia), &val);
		if (val == FIA_READ_TC_COLD) {
			/* The PHY went to TC-cold while it was being claimed: undo the claim. */
			if (state->we_own) {
				(void)tc_release_ownership(tc, fia, idx);
				state->we_own = false;
			}
			ERR("iegd: TGL TC%u PHY reads all-ones after ownership (TC-cold)\n", tc + 1);
			ret = -EIO;
			goto err_unblock;
		}
		INFO("iegd: TGL TC%u PHY %s (FIA%u slot %u, DFLEXDPSP=0x%08x)\n", tc + 1,
			 state->we_own ? "ownership taken" : "already owned by display", fia + 1, idx, val);
	}

	state->users |= user;
	return 0;

err_unblock:
	if (!state->users) {
		tc_cold_block_put();
	}
	return ret;
}

void tgl_tc_port_put(u8 port, u8 user)
{
	struct tgl_tc_state *state = NULL;
	u8 tc = 0;
	u8 fia = 0;
	u8 idx = 0;

	if (!tgl_port_is_tc(port) || GEN12_TC_PORT(port) >= TGL_NUM_TC_PORTS) {
		return;
	}
	tc = (u8)GEN12_TC_PORT(port);
	state = &tc_state[tc];

	if (!(state->users & user)) {
		return;
	}
	state->users &= (u8)~user;
	if (state->users) {
		return;
	}

	if (state->we_own && !tc_fia_locate(tc, &fia, &idx)) {
		(void)tc_release_ownership(tc, fia, idx);
	}
	state->we_own = false;
	tc_cold_block_put();
}

int tgl_tc_port_set_lane_count(u8 port, u8 lane_count)
{
	u32 val = 0;
	u32 lanes = 0;
	u8 tc = 0;
	u8 fia = 0;
	u8 idx = 0;

	if (!tgl_port_is_tc(port) || GEN12_TC_PORT(port) >= TGL_NUM_TC_PORTS ||
		(lane_count != 1 && lane_count != 2 && lane_count != 4)) {
		return -EINVAL;
	}
	tc = (u8)GEN12_TC_PORT(port);
	if (tc_fia_locate(tc, &fia, &idx)) {
		return -EIO;
	}

	/* No lane reversal: the VBT lane-reversal flag is not parsed for fixed-connection ports. */
	switch (lane_count) {
	case 1:
		lanes = GEN12_FIA_DPMLETC_ML0(idx);
		break;
	case 2:
		lanes = GEN12_FIA_DPMLETC_ML1_0(idx);
		break;
	default:
		lanes = GEN12_FIA_DPMLETC_ML3_0(idx);
		break;
	}

	hal_read_reg(GEN12_FIA_DFLEXDPMLE1(fia), &val);
	if (val == FIA_READ_TC_COLD) {
		return -EIO; /* the PHY went to TC-cold since the lookup; do not write back all-ones */
	}
	val &= ~GEN12_FIA_DPMLETC_MASK(idx);
	hal_write_reg(GEN12_FIA_DFLEXDPMLE1(fia), val | lanes);
	return 0;
}

#endif /* IEGD_ENABLE_TGL_DKL */
