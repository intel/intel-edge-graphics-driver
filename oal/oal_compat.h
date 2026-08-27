/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef OAL_COMPAT_H
#define OAL_COMPAT_H

/*
 * Centralized Linux compatibility includes for HAL register definition
 * headers. This keeps OS-specific header dependencies in OAL.
 */
#include <linux/types.h>
#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/bitfield.h>
#include <linux/build_bug.h>
#include <linux/log2.h>
#include <linux/sizes.h>
#include <linux/pci_regs.h>
#include <asm/page.h>

#endif /* OAL_COMPAT_H */