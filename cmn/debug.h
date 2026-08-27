/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef _DEBUG_H
#define _DEBUG_H

#ifdef __KERNEL__
#include <linux/types.h>

/* External declaration of debug_enabled parameter from iegd_pci.c */
extern bool iegd_debug_enabled;

#define ERR(fmt, ...) pr_err(fmt, ##__VA_ARGS__)
#define IEGD_WARN(fmt, ...) pr_warn(fmt, ##__VA_ARGS__)
#define INFO(fmt, ...) pr_info(fmt, ##__VA_ARGS__)
#define DBG(fmt, ...)                                                                                                  \
	do {                                                                                                               \
		if (iegd_debug_enabled)                                                                                        \
			pr_info(fmt, ##__VA_ARGS__);                                                                               \
	} while (0)
#else
#include <stdio.h>

#define _PRINT(prefix, fmt, ...)                                                                                       \
	if (1) {                                                                                                           \
		printf("%s", prefix);                                                                                          \
		printf(fmt, ##__VA_ARGS__);                                                                                    \
		fflush(stdout);                                                                                                \
	}

#define ERR(fmt, ...) _PRINT("ERR: ", fmt, ##__VA_ARGS__)
#define IEGD_WARN(fmt, ...) _PRINT("WARN: ", fmt, ##__VA_ARGS__)
#define INFO(fmt, ...) _PRINT("", fmt, ##__VA_ARGS__)
#define DBG(fmt, ...) _PRINT("DBG: ", fmt, ##__VA_ARGS__)
#endif

#endif
