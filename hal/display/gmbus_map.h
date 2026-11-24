/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Per-platform DDC/GMBUS pin mappings.
 *
 * Each platform's pin table and ops instance live in its own
 * gmbus_map_<platform>.c.
 */

#ifndef _GMBUS_MAP_H_
#define _GMBUS_MAP_H_

#include "iegd.h"

/* Table has MAX_DDI_PORTS entries; a 0 entry means the port does not exist
 * on that platform (GMBUS_PIN_* values are all non-zero). */
struct iegd_gmbus_map_ops
{
	const u32 *(*pin_map)(void);
};

#endif /* _GMBUS_MAP_H_ */
