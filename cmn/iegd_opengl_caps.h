/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef _IEGD_OPENGL_CAPS_H_
#define _IEGD_OPENGL_CAPS_H_

#include "iegd_ioctl.h"

/*
 * IEGD_ENABLE_OPENGL_FEATURES is always supplied by the build system (see
 * the top-level Makefile, which passes -DIEGD_ENABLE_OPENGL_FEATURES=<0|1>).
 * Mirrors the IEGD_ENABLE_HDMI/IEGD_ENABLE_DP pattern in iegd_display_caps.h:
 * a compile-time constant used in plain expressions rather than a
 * preprocessor conditional, so callers never need their own #if.
 */

/**
 * iegd_alloc_gpuvm_valid_flags_mask - IEGD_IOCTL_ALLOC_GPUVM flags accepted in this build
 *
 * Return: The full flag mask when built with IEGD_ENABLE_OPENGL_FEATURES,
 * otherwise the mask without IEGD_ALLOC_NO_VA.
 */
static inline u32 iegd_alloc_gpuvm_valid_flags_mask(void)
{
	u32 mask = IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL | IEGD_ALLOC_BIND | IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED;

	return IEGD_ENABLE_OPENGL_FEATURES ? (mask | IEGD_ALLOC_NO_VA) : mask;
}

/**
 * iegd_import_gpuvm_valid_flags_mask - IEGD_IOCTL_IMPORT_GPUVM flags accepted in this build
 *
 * Return: IEGD_BIND_NO_VA when built with IEGD_ENABLE_OPENGL_FEATURES,
 * otherwise 0 (no import flags accepted).
 */
static inline u32 iegd_import_gpuvm_valid_flags_mask(void) { return IEGD_ENABLE_OPENGL_FEATURES ? IEGD_BIND_NO_VA : 0; }

/**
 * iegd_page_flip_valid_flags_mask - IEGD_IOCTL_PAGE_FLIP flags accepted in this build
 *
 * Return: IEGD_PAGE_FLIP_ASYNC when built with IEGD_ENABLE_OPENGL_FEATURES,
 * otherwise 0 (synchronous flips only).
 */
static inline u32 iegd_page_flip_valid_flags_mask(void)
{
	return IEGD_ENABLE_OPENGL_FEATURES ? IEGD_PAGE_FLIP_ASYNC : 0;
}

/**
 * iegd_exec_batchbuffer_max_fences - max in-fences accepted on this build
 *
 * Return: IEGD_EXEC_MAX_FENCES when built with IEGD_ENABLE_OPENGL_FEATURES,
 * otherwise 0 (no in-fences accepted).
 */
static inline u32 iegd_exec_batchbuffer_max_fences(void)
{
	return IEGD_ENABLE_OPENGL_FEATURES ? IEGD_EXEC_MAX_FENCES : 0;
}

/**
 * iegd_exec_batchbuffer_valid_flags_mask - IEGD_IOCTL_EXEC_BATCHBUFFER flags accepted in this build
 *
 * Return: IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT when built with
 * IEGD_ENABLE_OPENGL_FEATURES, otherwise 0 (no flags accepted, since in-fences
 * are not supported).
 */
static inline u32 iegd_exec_batchbuffer_valid_flags_mask(void)
{
	return IEGD_ENABLE_OPENGL_FEATURES ? IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT : 0;
}

#endif /* _IEGD_OPENGL_CAPS_H_ */
