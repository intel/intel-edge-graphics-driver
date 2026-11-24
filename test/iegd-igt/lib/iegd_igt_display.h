/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_display.h
 * @brief Display bring-up, validation, teardown, and flip/stress scenario
 *        helpers (load-time only).
 *
 * Sits above iegd_igt_lib (ioctl wrappers) and iegd_igt_kmod (module
 * lifecycle), composing both.
 */
#ifndef IEGD_IGT_DISPLAY_H
#define IEGD_IGT_DISPLAY_H

#include "iegd_igt_core.h"
#include "iegd_ioctl.h"

/** Where a display gets configured from. */
enum iegd_igt_init_src
{
	IEGD_IGT_INIT_LOAD_TIME = 1, /**< module reload with display params (needs root) */
};

/** Requested display configuration (superset of both sources' knobs). */
struct iegd_igt_display_cfg
{
	u32 width;	   /**< pixels; 0 = EDID auto-detect (load-time only) */
	u32 height;	   /**< pixels; 0 = EDID auto-detect (load-time only) */
	u32 port;	   /**< DDI port 0-3 */
	u32 pipe;	   /**< pipe 0-3 */
	u32 proto;	   /**< enum iegd_display_proto */
	u32 fb_tiling; /**< 0=linear,1=xtile,2=tile4 (load-time only; ignored at runtime) */
	u32 refresh;   /**< Hz, 30 or 60 (load-time only; ignored at runtime) */
};

/** What the validator expects GET_DISPLAY_INFO to report. */
struct iegd_igt_display_expect
{
	u32 width;		  /**< expected active width; 0 = don't check */
	u32 height;		  /**< minimum expected height; 0 = don't check */
	int check_tiling; /**< when non-zero, require tiling == @ref tiling */
	u32 tiling;		  /**< expected tiling when @ref check_tiling is set */
};

/**
 * @brief Why a bring-up ended the way it did, so callers can apply their own
 *        policy (e.g. a declared-connected display that is DOWN is a FAIL).
 */
enum iegd_igt_bringup_verdict
{
	IEGD_IGT_BRINGUP_UP = 0,	/**< display came up */
	IEGD_IGT_BRINGUP_DOWN,		/**< accepted but did not come up (ETIMEDOUT/ENODEV) */
	IEGD_IGT_BRINGUP_PROTO_OFF, /**< protocol compiled out (EOPNOTSUPP) */
	IEGD_IGT_BRINGUP_NO_IOCTL,	/**< INIT_DISPLAY absent (ENOTTY) */
	IEGD_IGT_BRINGUP_REJECTED,	/**< valid request rejected (EINVAL) */
	IEGD_IGT_BRINGUP_NO_ROOT,	/**< load-time needs CAP_SYS_MODULE */
	IEGD_IGT_BRINGUP_NO_DEVICE, /**< device node unavailable */
	IEGD_IGT_BRINGUP_LOAD_FAIL, /**< module load/unload failed */
};

/**
 * @brief Configure a display from @p src and return an open device fd.
 *
 * LOAD_TIME: (root only) unloads, reloads iegd.ko with the @p cfg params, waits
 * for the node, and opens the device — the display is configured by the load.
 *
 * @param src        Configuration source
 * @param cfg        Requested configuration
 * @param fd_out     [out] open device fd on SUCCESS (caller closes via iegd_igt_teardown)
 * @param verdict    [out] why the bring-up ended (may be NULL); lets callers
 *                   escalate an otherwise-SKIP DOWN to FAIL for a declared display
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP (no root/hw/ioctl/proto), or _FAIL
 */
int iegd_igt_bringup(enum iegd_igt_init_src src, const struct iegd_igt_display_cfg *cfg, int *fd_out,
					 enum iegd_igt_bringup_verdict *verdict);

/**
 * @brief Validate the active display geometry.
 *
 * Reads GET_DISPLAY_INFO and checks geometry invariants (supported stride
 * alignment, XRGB8888 format, in-range tiling) plus any expectations in @p exp.
 * SKIPs when no display is active (EINVAL) or the ioctl is absent (ENOTTY).
 *
 * @param fd   Open device fd from iegd_igt_bringup()
 * @param exp  Expectations (may be NULL for invariant-only checks)
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_display_validate(int fd, const struct iegd_igt_display_expect *exp);

/**
 * @brief Check whether @p info reports one of the driver's supported modes.
 *
 * Width must match an entry in the shared mode table (iegd_igt_modes.h);
 * height must be at least that entry's height, since scanout height is
 * aligned up for tiling.
 *
 * @param info Geometry read back from GET_DISPLAY_INFO
 * @return 1 if @p info matches a supported mode, 0 otherwise
 */
int iegd_igt_is_supported_mode(const struct iegd_display_info *info);

/**
 * @brief Release a bring-up: close @p fd and, for LOAD_TIME, restore defaults.
 *
 * LOAD_TIME unloads the param-configured module and reloads iegd.ko with
 * defaults so the next subtest starts clean.
 *
 * @param src Source used for the matching iegd_igt_bringup()
 * @param fd  fd returned by iegd_igt_bringup() (may be < 0)
 */
void iegd_igt_teardown(enum iegd_igt_init_src src, int fd);

/**
 * @brief Flip @p iters times and confirm the vblank sequence advanced.
 *
 * Uses the shared QUERY→PAGE_FLIP→WAIT helper for each flip and checks the
 * completed-sequence counter advanced by at least @p iters (no dropped flips).
 * With @p iters == 1 this is the basic single-flip functional check; with a
 * large count it is the flip-storm stress body.
 *
 * @param fd    Open device fd with an active display
 * @param iters Number of back-to-back flips (>= 1)
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP (no scanout/ioctl), or _FAIL
 */
int iegd_igt_scn_flip_storm(int fd, unsigned int iters);

/**
 * @brief Queue two flips without waiting; the second must be 0 or EBUSY.
 *
 * A second PAGE_FLIP issued before the first latches must be rejected with
 * EBUSY (pending) — or succeed if the first already latched. Any other errno is
 * a failure. Drains the pending flip before returning.
 *
 * @param fd Open device fd with an active display
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_scn_flip_pending(int fd);

/**
 * @brief Allocate scanout GPUVMs until failure (or @p cap), free them, and recover.
 *
 * Confirms scanout-buffer exhaustion fails gracefully (sane errno) and that a
 * fresh allocation succeeds afterwards, proving no leak/wedge under pressure.
 *
 * @param fd  Open device fd with an active display
 * @param cap Upper bound on allocations to attempt
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_scn_buf_exhaustion(int fd, unsigned int cap);

/**
 * @brief Free a buffer while it is the live scanout — must not use-after-free.
 *
 * Flips to a scanout GPUVM, waits for the vblank latch (so the GPUVM is the live
 * scanout framebuffer), then frees its handle. The driver's internal scanout
 * reference must keep the buffer alive (CLOSE_GPUVM returns 0) or defensively
 * refuse (EBUSY); either way the pipeline must stay responsive and a subsequent
 * flip must still work.
 *
 * @param fd Open device fd with an active display
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_scn_free_in_use(int fd);

#endif /* IEGD_IGT_DISPLAY_H */
