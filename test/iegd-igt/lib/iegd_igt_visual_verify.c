/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_visual_verify.c
 * @brief Implementation of the camera-based display-output verification helper.
 */

#include "iegd_igt_visual_verify.h"

#include "iegd_igt_core.h"
#include "iegd_igt_time.h"

#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* --------------------------------------------------------------------------
 * Display-output verification via the external capture pipeline.
 *
 * Locates tools/display_verify/visual_verify.sh relative to this test binary,
 * forwards the env-based camera config, and maps the helper's exit code to an
 * IGT result.
 * ------------------------------------------------------------------------ */

/* Locate tools/visual_verify.sh relative to the running binary (build/bin/..).
 * Writes the path into @p out (size @p n). Returns 0 on success, -1 otherwise. */
static int locate_verify_helper(char *out, size_t n)
{
	char exe[PATH_MAX];
	ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

	if (len <= 0) {
		return -1;
	}
	exe[len] = '\0';
	/* exe = <root>/build/bin/<test>; the helper is
	 * <root>/tools/display_verify/visual_verify.sh.
	 * dirname three times climbs bin -> build -> <root>. */
	char *bin_dir = dirname(exe);		// NOLINT(concurrency-mt-unsafe) /* .../build/bin */
	char *build_dir = dirname(bin_dir); // NOLINT(concurrency-mt-unsafe) /* .../build */
	char *root = dirname(build_dir);	// NOLINT(concurrency-mt-unsafe) /* .../<root> */
	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	int wrote = snprintf(out, n, "%s/tools/display_verify/visual_verify.sh", root);

	if (wrote < 0 || (size_t)wrote >= n) {
		return -1;
	}
	/* The helper is executed, so require it to be both readable and executable;
	 * checking R_OK alone yields a false positive on a present-but-non-executable
	 * script (the exec would then fail later). */
	return (access(out, R_OK | X_OK) == 0) ? 0 : -1;
}

int iegd_igt_verify_snapshot(const char *testcase, const char *pattern)
{
	char helper[PATH_MAX];
	/* All camera parameters come from the testbed config / environment (GIO
	 * injects them at runtime) — no hardcoded bench values. The password is NOT
	 * read here: it is passed through the inherited environment (CAMERA_SSH_PASS)
	 * to camera_service.sh, never placed on the command line. */
	const char *nuc_ip = getenv("IEGD_CAMERA_NUC_IP"); // NOLINT(concurrency-mt-unsafe)
	const char *device = getenv("IEGD_CAMERA_DEVICE"); // NOLINT(concurrency-mt-unsafe)
	const char *user = getenv("CAMERA_SSH_USER");	   // NOLINT(concurrency-mt-unsafe)
	const char *dwell = getenv("IEGD_CAMERA_DWELL");   // NOLINT(concurrency-mt-unsafe)
	int rc = 0;

	/* The camera host is the one hard requirement: without it there is nothing to
	 * capture from, and we will not invent a bench address. Absent -> SKIP so a
	 * bench without a configured camera never turns a good render into a FAIL.
	 * The device and SSH user are optional and passed through only when set;
	 * camera_service.sh auto-detects the camera and defaults the user otherwise. */
	if (!nuc_ip || !*nuc_ip) {
		IEGD_IGT_SKIP(
			"no camera NUC configured (set IEGD_CAMERA_NUC_IP in the testbed); verify display output manually");
	}

	/* Default the snapshot name to the running subtest, so the file is always
	 * named after the real testcase (<subtest>.jpg) rather than a hand-passed
	 * string that can drift. Callers may still pass an explicit name. */
	if (!testcase || !*testcase) {
		testcase = iegd_igt_current_subtest();
	}
	if (!testcase || !*testcase) {
		IEGD_IGT_FAIL("iegd_igt_verify_snapshot: no testcase name (pass one or run via the subtest runner)");
	}
	/* pattern is required by contract; an empty string would otherwise reach the
	 * helper and SKIP on "missing --pattern", masking the caller bug as a SKIP. */
	if (!pattern || !*pattern) {
		IEGD_IGT_FAIL("iegd_igt_verify_snapshot: no expected pattern (pass a colour, e.g. \"RED\")");
	}

	if (locate_verify_helper(helper, sizeof(helper)) != 0) {
		IEGD_IGT_SKIP("visual_verify.sh not found next to the test binary; verify manually");
	}

	/* Invoke the helper via fork + execv with an argv array — no shell. Each value
	 * is passed as its own argument, so shell metacharacters (including quotes) in
	 * env-provided config are inert: there is no command string to escape and no
	 * injection surface. Optional args (device, ssh-user, dwell) are appended only
	 * when configured, so the helper applies its own defaults (auto-detect /
	 * current user). The argv is sized for the fixed args plus the three optional
	 * pairs and the NULL terminator. */
	const char *argv[16];
	size_t argc = 0;

	argv[argc++] = helper;
	argv[argc++] = "--testcase";
	argv[argc++] = testcase;
	argv[argc++] = "--pattern";
	argv[argc++] = pattern;
	argv[argc++] = "--nuc-ip";
	argv[argc++] = nuc_ip;
	if (device && *device) {
		argv[argc++] = "--camera";
		argv[argc++] = device;
	}
	if (user && *user) {
		argv[argc++] = "--ssh-user";
		argv[argc++] = user;
	}
	if (dwell && *dwell) {
		argv[argc++] = "--dwell";
		argv[argc++] = dwell;
	}
	argv[argc] = NULL;

	iegd_igt_info("verifying display output via camera on %s (%s expected)", nuc_ip, pattern);

	pid_t pid = fork();

	if (pid < 0) {
		IEGD_IGT_SKIP("could not fork to launch visual_verify.sh; verify manually");
	}
	if (pid == 0) {
		/* Child: exec the helper. execv does not modify the strings, so the
		 * const-away cast is safe. On failure exit with the SKIP code so the
		 * parent maps a failed launch to SKIP, not FAIL. */
		execv(helper, (char *const *)argv);
		_exit(IEGD_IGT_RESULT_SKIP);
	}

	int wstatus = 0;

	if (waitpid(pid, &wstatus, 0) < 0) {
		IEGD_IGT_SKIP("could not wait for visual_verify.sh; verify manually");
	}
	rc = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;

	if (rc == IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_info("display output verified: %s shows %s", testcase, pattern);
		return IEGD_IGT_RESULT_SUCCESS;
	}
	if (rc == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("camera unreachable; display output must be verified manually");
	}
	IEGD_IGT_FAIL("display output mismatch: %s did not show %s on the monitor", testcase, pattern);
}

int iegd_igt_present_and_verify(int fd, u32 handle, u32 pipe, const char *snapname, const char *colour)
{
	struct iegd_page_flip flip = {.handle = handle};
	struct iegd_page_flip_wait query = {.pipe = pipe, .flags = IEGD_PAGE_FLIP_QUERY};
	struct iegd_page_flip_wait wait = {0};
	double dwell = iegd_igt_env_seconds("IEGD_FLIP_DWELL", 1.5);

	wait.pipe = pipe;

	/* Best-effort: snapshot completed_seq before flipping so the wait below actually
	 * blocks on the flip just queued, instead of possibly returning on an old one. */
	(void)ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &query);
	wait.sequence = query.sequence;

	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0 && errno != EBUSY) {
		int e = errno;

		if (e == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_PAGE_FLIP");
		}
		IEGD_IGT_FAIL("PAGE_FLIP failed before visual verify: %s", IEGD_STRERR(e));
	}
	(void)ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait); /* best-effort: tolerate vblank timeout */
	if (dwell > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(dwell);

		(void)nanosleep(&ts, NULL);
	}
	return iegd_igt_verify_snapshot(snapname, colour);
}
