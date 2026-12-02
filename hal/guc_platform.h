/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef __IEGD_GUC_PLATFORM_H__
#define __IEGD_GUC_PLATFORM_H__

struct iegd_device;

/**
 * struct iegd_guc_ops - Platform-specific GuC operations
 * @init: Initialize GuC firmware (fetch, parse, load, boot)
 * @fini: Clean up GuC state and release resources
 * @reload: Reload GuC firmware after unload
 * @wopcm_reinit: Reinitialize WOPCM after GuC reset
 * @mocs_index: Return the uncached MOCS index for the GuC shim
 *
 * Each platform can provide platform-specific implementations for GuC
 * operations, allowing for flexible firmware loading and initialization.
 */
struct iegd_guc_ops
{
	int (*init)(struct iegd_device *dev);
	void (*fini)(struct iegd_device *dev);
	int (*reload)(struct iegd_device *dev);
	int (*wopcm_reinit)(struct iegd_device *dev);
	u32 (*mocs_index)(void);
};

/**
 * struct iegd_guc_fw_info - Platform-specific GuC firmware information
 * @path: Path to the GuC firmware binary for this platform.
 * @ops: Platform-specific GuC operation implementations.
 *
 * Each platform defines platform-specific GuC firmware configuration,
 * allowing firmware selection and operations to be isolated by platform.
 */
struct iegd_guc_fw_info
{
	const char *path;
	const struct iegd_guc_ops *ops;
};

#endif /* __IEGD_GUC_PLATFORM_H__ */
