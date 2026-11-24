/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _DISPLAY_POWER_PLATFORM_H_
#define _DISPLAY_POWER_PLATFORM_H_

#include "iegd.h"

/**
 * struct iegd_display_power_ops - Display power operations structure.
 * @brief Contains function pointers for initializing, finalizing, and controlling the power state
 *        of display components such as DBUF and DDI.
 * @init: Optional function pointer to initialize global display power; NULL
 *        when the platform needs no driver-side initialization.
 * @fini: Optional function pointer to release global display power; NULL
 *        when @init is NULL.
 * @enable_dbuf: Function pointer to enable the DBUF power.
 * @disable_dbuf: Function pointer to disable the DBUF power.
 * @prepare_ddi: Optional function pointer to enable the pipe power wells needed before
 *               PHY initialization; NULL when @enable_ddi does everything.
 * @enable_ddi: Function pointer to enable the DDI power for a given port/pipe; on platforms
 *              with @prepare_ddi it only enables DDI IO power.
 * @disable_ddi: Function pointer to disable the DDI and pipe power for a given port/pipe;
 *               shared wells are only released when @release_shared_wells is set.
 * @disable_all_ddi: Function pointer to release every DDI and pipe power request,
 *                   independent of port-to-pipe routing.
 * @pipe_powered: Optional function pointer reporting whether a pipe's registers are
 *                powered; NULL when they are always accessible to the driver.
 */
struct iegd_display_power_ops
{
	int (*init)(struct iegd_device *iegd_dev);
	void (*fini)(void);
	int (*enable_dbuf)(void);
	void (*disable_dbuf)(void);
	int (*prepare_ddi)(u8 port, u8 pipe);
	int (*enable_ddi)(u8 port, u8 pipe);
	void (*disable_ddi)(u8 port, u8 pipe, bool release_shared_wells);
	void (*disable_all_ddi)(void);
	bool (*pipe_powered)(u8 pipe);
};

#if IEGD_ENABLE_PTL
extern const struct iegd_display_power_ops iegd_display_power_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_display_power_ops iegd_display_power_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _DISPLAY_POWER_PLATFORM_H_ */