// clang-format off
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#ifndef _CMN_GMBUS_REGS_H_
#define _CMN_GMBUS_REGS_H_

#include "cmn_reg_defs.h"

/* Clock/Port Select Register */
#define GMBUS0				(0xC5100)
#define GMBUS_RATE_100KHZ		(0 << 8)

/* Command/Status Register */
#define GMBUS1				(0xC5104)
#define GMBUS_SW_RDY			REG_BIT(30)
#define GMBUS_CYCLE_STOP		(4 << 25)
#define GMBUS_CYCLE_NO_INDEX_STOP	(5 << 25)
#define GMBUS_BYTE_COUNT_SHIFT		(16)
#define GMBUS_SLAVE_ADDR_SHIFT		(1)
#define GMBUS_SLAVE_READ		(1 << 0)
#define GMBUS_SLAVE_WRITE		(0 << 0)

/* Status Register */
#define GMBUS2				(0xC5108)
#define GMBUS_HW_RDY			REG_BIT(11)
#define GMBUS_NAK			REG_BIT(10)
#define GMBUS_ACTIVE			REG_BIT(9)

/* Data Buffer Register */
#define GMBUS3				(0xC510C)

/* Interrupt Mask Register */
#define GMBUS4				(0xC5110)
#define GMBUS_NAK_EN			REG_BIT(3)
#define GMBUS_IDLE_EN			REG_BIT(2)
#define GMBUS_HW_RDY_EN			(1 << 0)

#if IEGD_ENABLE_PTL
#include "ptl_gmbus_regs.h"
#endif

#if IEGD_ENABLE_TGL
#include "tgl_gmbus_regs.h"
#endif

#endif /* _CMN_GMBUS_REGS_H_ */

