/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Shared platform capabilities for UMD and KMD.
 *
 * Capabilities are *architectural* (silicon-level) traits derived from the
 * platform, not runtime/BIOS state.  The KMD remains authoritative for
 * effective state that a static table cannot express: e.g. flat-CCS requires
 * both IEGD_CAP_FLAT_CCS here AND the BIOS carveout (iegd_dev->has_flat_ccs),
 * so IEGD_IOCTL_ALLOC_GPUVM may still return -EOPNOTSUPP on a capable part.
 *
 * This header is macro-only so it is safe to include from kernel TUs (no
 * file-scope tables that would trip -Wunused-const-variable).  The device-id
 * lookup table lives in the userspace helper (test/iegd_platform_helper.h),
 * built from the same pciids.h id lists so there is a single source of truth.
 */

#ifndef _IEGD_CAPS_H_
#define _IEGD_CAPS_H_

#include "iegd_ioctl.h" /* IEGD_TILING_* */

/**
 * Architectural platform capabilities (bitmask).
 *
 * The scannable/tiling modes occupy the low bits laid out as (1 << IEGD_TILING_*)
 * so a tiling is validated by testing its bit directly.  Feature caps sit above.
 * @IEGD_CAP_TILE_LINEAR: Linear scanout (universal).
 * @IEGD_CAP_TILE_X:      X-tiled scanout.
 * @IEGD_CAP_TILE_4:      Tile-4 (Tile-64 family) render + scanout (Xe2).
 * @IEGD_CAP_TILE_Y:      Tile-Y (Y-major) render + scanout (Gen12/TGL).
 * @IEGD_CAP_FLAT_CCS:    HW supports flat-CCS compression (subject to BIOS enable).
 *
 * Command-ISA generation (Gen12 vs Xe2) is not a cap here: userspace keys that
 * off the platform identity (device id), and the KMD off IEGD_CAP_FLAT_CCS.
 */
#define IEGD_CAP_TILE_LINEAR (1u << IEGD_TILING_LINEAR)
#define IEGD_CAP_TILE_X (1u << IEGD_TILING_X)
#define IEGD_CAP_TILE_4 (1u << IEGD_TILING_4)
#define IEGD_CAP_TILE_Y (1u << IEGD_TILING_Y)
#define IEGD_CAP_FLAT_CCS (1u << 4)

/* Per-platform capability sets — the single source of truth for both the
 * KMD platform descriptors and the UMD device-id table. */
#define IEGD_CAPS_TGL (IEGD_CAP_TILE_LINEAR | IEGD_CAP_TILE_X | IEGD_CAP_TILE_Y)
#define IEGD_CAPS_PTL (IEGD_CAP_TILE_LINEAR | IEGD_CAP_TILE_X | IEGD_CAP_TILE_4 | IEGD_CAP_FLAT_CCS)
#define IEGD_CAPS_WCL (IEGD_CAP_TILE_LINEAR | IEGD_CAP_TILE_X | IEGD_CAP_TILE_4 | IEGD_CAP_FLAT_CCS)

/**
 * @brief Default render-surface tiling for a capability set.
 *
 * Tile-Y on Gen12/TGL, Tile-4 on Xe2 (PTL/WCL); linear if neither bit is set.
 * This is also the default display scanout tiling (TGL scans out Tile-Y, Xe2
 * Tile-4). X-tiled scanout is an additional accepted mode, not the default.
 */
static inline u32 iegd_caps_default_tiling(u32 caps)
{
	if (caps & IEGD_CAP_TILE_Y) {
		return IEGD_TILING_Y;
	}
	if (caps & IEGD_CAP_TILE_4) {
		return IEGD_TILING_4;
	}
	return IEGD_TILING_LINEAR;
}

/**
 * @brief Whether @p tiling (IEGD_TILING_*) is a valid scanout mode for @p caps.
 *
 * Tiling caps are laid out as (1 << IEGD_TILING_*), so the mode is valid iff its
 * bit is set.
 */
static inline int iegd_caps_validate_tiling(u32 caps, u32 tiling)
{
	return tiling <= IEGD_TILING_Y && (caps & (1u << tiling)) != 0;
}

#endif /* _IEGD_CAPS_H_ */
