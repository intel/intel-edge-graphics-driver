/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_visual_verify.h
 * @brief Display-output verification via the external camera capture pipeline.
 *
 * Wraps tools/display_verify/visual_verify.sh: it captures the on-screen frame
 * with a bench camera and checks its dominant colour against an expected
 * pattern. This is a display-output check, not an IEGD ioctl — it issues no
 * ioctl and only forks the helper. A bench without a configured camera SKIPs so
 * a good render is never turned into a FAIL. Consumed by the render/flip tests.
 */
#ifndef IEGD_IGT_VISUAL_VERIFY_H
#define IEGD_IGT_VISUAL_VERIFY_H

#include "iegd_igt_core.h"
#include "iegd_ioctl.h"

/**
 * @brief Verify what a just-rendered frame actually shows on the monitor.
 *
 * Call this from a display testcase *after* it has rendered a known full-screen
 * colour (INIT_DISPLAY + ALLOC_GPUVM(SCANOUT) + fill + PAGE_FLIP) and is holding it
 * on screen. It drives the external capture pipeline
 * (tools/display_verify/visual_verify.sh), which provisions the NUC camera
 * endpoint if needed, pulls one frame, and compares its dominant colour to
 * @p pattern.
 *
 * Configuration is read from the environment so no test code changes when the
 * lab moves:
 *   IEGD_CAMERA_NUC_IP   NUC hosting the camera (unset -> manual verify / SKIP)
 *   IEGD_CAMERA_DEVICE   camera node on the NUC   (unset -> auto-detected on NUC)
 *   CAMERA_SSH_USER      SSH user for the NUC     (default intel)
 *   CAMERA_SSH_PASS      SSH password             (optional; else key-based)
 *   IEGD_CAMERA_DWELL    seconds to hold before capture (default 1.5)
 *
 * Result mapping (mirrors the helper's exit code):
 *   camera reachable + colour matches -> IEGD_IGT_RESULT_SUCCESS
 *   camera reachable + colour wrong    -> IEGD_IGT_RESULT_FAIL
 *   no camera configured / unreachable -> IEGD_IGT_RESULT_SKIP, and a
 *                                         "verify manually" notice is printed
 * so a lab without a camera never turns a good render into a FAIL.
 *
 * @param testcase Name used for the snapshot file (<testcase>.jpg, overwritten).
 *                 Pass NULL to use the currently-running subtest's name
 *                 automatically (recommended, so the file always matches).
 * @param pattern  Expected full-screen colour. The colour-keyable patterns
 *                 (RED, GREEN, BLUE, YELLOW, CYAN, MAGENTA) are auto-verified;
 *                 any other value (e.g. WHITE, BLACK) is accepted but yields
 *                 IEGD_IGT_RESULT_SKIP for manual verification.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_verify_snapshot(const char *testcase, const char *pattern);

/**
 * @brief PAGE_FLIP an already-painted buffer, hold it, then camera-verify.
 *
 * Common present+capture tail for every screen-render subtest: PAGE_FLIP
 * @p handle (EBUSY tolerated), best-effort WAIT_PAGE_FLIP on @p pipe (a vblank
 * timeout is tolerated too — the frame may already be on glass), hold
 * IEGD_FLIP_DWELL seconds (default 1.5, env-overridable) so the panel shows a
 * stable frame, then call iegd_igt_verify_snapshot(). Painting @p handle's
 * pixels is the caller's job: content varies per test, this only presents it.
 *
 * @param fd       Open scanout-owner fd.
 * @param handle   GPUVM handle already painted with the expected content.
 * @param pipe     Pipe the buffer was presented on.
 * @param snapname Snapshot file name (see iegd_igt_verify_snapshot()).
 * @param colour   Expected dominant colour (see iegd_igt_verify_snapshot()).
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_present_and_verify(int fd, u32 handle, u32 pipe, const char *snapname, const char *colour);

#endif /* IEGD_IGT_VISUAL_VERIFY_H */
