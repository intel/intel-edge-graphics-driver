/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef HAL_DISPLAY_PHY_PTL_H
#define HAL_DISPLAY_PHY_PTL_H

#include "phy.h"

#define IEGD_PTL_MAX_DDI_PORTS 4

enum iegd_phy_backend_id
{
	IEGD_PHY_BACKEND_C10,
	IEGD_PHY_BACKEND_C20,
	IEGD_PHY_BACKEND_INVALID,
};

/**
 * struct iegd_display_phy_info - Per-port PHY backend assignment
 * @backend: PHY backend indexed by DDI port number
 */
struct iegd_display_phy_info
{
	enum iegd_phy_backend_id backend[IEGD_PTL_MAX_DDI_PORTS];
};

#endif /* HAL_DISPLAY_PHY_PTL_H */