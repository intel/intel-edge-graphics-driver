/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "display/gmbus_map.h"
#include "regs/cmn_gmbus_regs.h"

static const u32 pin_map[MAX_DDI_PORTS] = {
	[0] = GMBUS_PIN_DDIA,
	[1] = GMBUS_PIN_DDIB,
	[2] = GMBUS_PIN_DDI_3,
	[3] = GMBUS_PIN_DDI_4,
};

static const u32 *gmbus_pin_map_ptl(void) { return pin_map; }

const struct iegd_gmbus_map_ops iegd_gmbus_map_ptl_ops = {
	.pin_map = gmbus_pin_map_ptl,
};
