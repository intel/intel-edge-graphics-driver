/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_modes.h
 * @brief The driver's supported display resolutions, shared across testcases.
 *
 * Single source of truth mirroring g_supported_modes in hal/display_pipe.c.
 * Keep in sync when the driver's mode table changes: every entry here must pass
 * validate_mode() (never EINVAL) on every enabled protocol.
 *
 * Consumers: display_initialization.c (resolution sweep) and page_flip_api.c
 * (layout-mismatch subtest, which needs two supported modes with different
 * stride/tiling). Defining the table here means the "what modes exist" list lives
 * in one place and cannot drift between testcases.
 */
#ifndef IEGD_IGT_MODES_H
#define IEGD_IGT_MODES_H

#include "iegd_ioctl.h" /* u32 */

/** One driver-supported resolution. */
struct iegd_igt_mode
{
	u32 w;
	u32 h;
};

/*
 * Driver-supported resolutions, ascending. Marked static const in the header so
 * each translation unit that includes it gets its own copy; the list is tiny and
 * this keeps it header-only (no extra object to link). Unused-variable warnings
 * are suppressed for TUs that pull in the header but touch only some entries.
 */
static const struct iegd_igt_mode g_iegd_igt_supported_res[] __attribute__((unused)) = {
	{640, 480}, {1024, 768}, {1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160},
};

/** Number of entries in g_iegd_igt_supported_res. */
#define IEGD_IGT_SUPPORTED_RES_COUNT (sizeof(g_iegd_igt_supported_res) / sizeof(g_iegd_igt_supported_res[0]))

#endif /* IEGD_IGT_MODES_H */
