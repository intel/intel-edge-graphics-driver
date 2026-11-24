/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "display/gmbus_map.h"
#include "regs/cmn_gmbus_regs.h"

/* TGL exposes only 3 combo DDI ports; index 3 stays unsupported (0). */
static const u32 pin_map[MAX_DDI_PORTS] = {
	[0] = GMBUS_PIN_TGL_DDIA,
	[1] = GMBUS_PIN_TGL_DDIB,
	[2] = GMBUS_PIN_TGL_DDIC,
};

static const u32 *gmbus_pin_map_tgl(void) { return pin_map; }

const struct iegd_gmbus_map_ops iegd_gmbus_map_tgl_ops = {
	.pin_map = gmbus_pin_map_tgl,
};
