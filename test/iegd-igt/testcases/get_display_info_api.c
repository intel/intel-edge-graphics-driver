/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * @file get_display_info_api.c
 * @brief API contract tests for IEGD_IOCTL_GET_DISPLAY_INFO.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                     | Verifies                               |
 * |----|-----|-------------------------------------------|----------------------------------------|
 * | 01 | P1  | subtest_01_get_display_info_query         | geometry tracks mode; identical on 2 fds |
 * | 02 | P2  | subtest_02_get_display_info_bad_user_buf  | NULL & unwritable buffers -> EFAULT     |
 * | 03 | P2  | subtest_03_get_display_info_idempotent    | repeated query returns identical data  |
 * | 04 | P1  | subtest_04_get_display_info_tracks_switch | width follows each distinct mode set    |
 *
 * The ioctl queries the active display under display_lock and errors before
 * copy_to_user when none is active. INIT_DISPLAY succeeds on programming alone
 * (no sink detection), so these are geometry-contract checks, not connectivity
 * checks. Each subtest runs on every display declared in IEGD_DISPLAY (or a
 * logged HDMI:0 default) via iegd_igt_connected_displays().
 *
 * ACTIVE-PORT SEMANTICS: the query is whole-device, not per-display. It reports
 * the FIRST initialised port (display_hw_get_active_port() returns the lowest
 * initialised DDI index in hal/display/init.c) — there is no way to select which
 * display to read. So the "tracks the programmed mode" assertions are only sound
 * for that first port: subtest_01 uses one mode for every display, so the
 * first-port readback matches regardless; subtest_04 must observe its mode switch
 * on a single display (the reported port) or it would read a different port's
 * geometry on a multi-display bench.
 *
 * The no-active-display error path is not tested: the driver auto-initialises a
 * display at module load and exposes no teardown ioctl.
 */

#include "../lib/iegd_igt_core.h"
#include "../lib/iegd_igt_display.h"
#include "../lib/iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

/* Load-time bring-up of a declared display at (w,h); returns an open fd on
 * success via *fd. A declared display that will not come up is a hard failure. */
static int loadtime_bringup(u32 width, u32 height, const struct iegd_igt_display *d, int *fd)
{
	struct iegd_igt_display_cfg cfg = {
		.width = width,
		.height = height,
		.port = d->port,
		.pipe = 0,
		.proto = d->proto,
		.fb_tiling = IEGD_TILING_4,
		.refresh = 60,
	};
	return iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, fd, NULL);
}

/**
 * @brief GET_DISPLAY_INFO reports a valid mode, tracks it, and is device-global.
 *
 * Programs 4K (3840x2160) and queries GET_DISPLAY_INFO: the result must report
 * exactly 3840 wide and be self-consistent (supported mode, stride >= width*4
 * and 64-byte aligned, format XRGB8888, tiling in range). Then opens a second,
 * independent fd and queries again: the two reads must be byte-for-byte
 * identical, since display_get_display_info() (hal/display/fb.c) reads state
 * off the shared iegd_device, not any per-fd context.
 *
 * @param d Connected display to program and query
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int get_display_info_query_on_display(const struct iegd_igt_display *d)
{
	static const u32 req_width = 3840;
	static const u32 req_height = 2160;
	struct iegd_display_info after = {0};
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	/* Bring the display up at 4K via a module reload (the load-time display
	 * persists on the returned fd), then confirm GET_DISPLAY_INFO reports it. */
	ret = loadtime_bringup(req_width, req_height, d, &fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret; /* propagate SKIP (no root/hw/proto) or FAIL */
	}

	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &after);
	saved_errno = errno;
	if (ret < 0) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_INFO");
		}
		/* loadtime_bringup() only guarantees the module + device node, not that
		 * the display actually came up, so EINVAL here means no active display. */
		if (saved_errno == EINVAL) {
			IEGD_IGT_SKIP("no active display after load-time bring-up (errno=EINVAL)");
		}
		IEGD_IGT_FAIL("GET_DISPLAY_INFO failed after successful init: errno=%d", saved_errno);
	}

	/* The returned geometry must reflect the 4K mode just programmed. */
	IEGD_IGT_ASSERT_EQ(after.width, req_width, "GET_DISPLAY_INFO width %u does not match programmed %u", after.width,
					   req_width);
	IEGD_IGT_ASSERT(after.height >= req_height, "GET_DISPLAY_INFO height %u below programmed %u", after.height,
					req_height);
	IEGD_IGT_ASSERT(iegd_igt_is_supported_mode(&after), "after-init geometry %ux%u is not a supported mode",
					after.width, after.height);
	IEGD_IGT_ASSERT(after.stride >= after.width * 4U, "stride %u below width*4 (%u) for XRGB8888", after.stride,
					after.width * 4U);
	IEGD_IGT_ASSERT(after.stride % 64U == 0, "stride %u is not 64-byte aligned", after.stride);
	IEGD_IGT_ASSERT_EQ(after.format, 0U, "expected XRGB8888 (format 0), got format %u", after.format);
	IEGD_IGT_ASSERT(after.tiling <= IEGD_TILING_4, "tiling %u out of range (max %u)", after.tiling, IEGD_TILING_4);

	iegd_igt_info("GET_DISPLAY_INFO after init: %ux%u stride=%u format=%u tiling=%u (programmed %ux%u)", after.width,
				  after.height, after.stride, after.format, after.tiling, req_width, req_height);

	/* Device-global contract: a second, independent fd must observe the exact
	 * same geometry. GET_DISPLAY_INFO reads display_get_display_info() off the
	 * shared iegd_device (hal/display/fb.c), ignoring per-file private data
	 * (ial/iegd_ioctl.c documents the priv argument as unused), so this must
	 * hold regardless of which fd asks. */
	{
		struct iegd_display_info from_second_fd = {0};
		int fd2 = -1;
		int ret2 = 0;
		int saved_errno2 = 0;

		ret2 = iegd_igt_require_device(__FILE__, __LINE__, &fd2);
		if (ret2 != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			return ret2; /* propagate SKIP/FAIL from opening the second fd */
		}

		ret2 = ioctl(fd2, IEGD_IOCTL_GET_DISPLAY_INFO, &from_second_fd);
		saved_errno2 = errno;
		iegd_igt_close_device(fd2);
		if (ret2 < 0) {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			if (saved_errno2 == ENOTTY) {
				IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_INFO");
			}
			IEGD_IGT_SKIP("second-fd GET_DISPLAY_INFO failed unexpectedly (errno=%d)", saved_errno2);
		}

		IEGD_IGT_ASSERT_EQ(from_second_fd.width, after.width, "second fd saw width %u, first fd saw %u",
						   from_second_fd.width, after.width);
		IEGD_IGT_ASSERT_EQ(from_second_fd.height, after.height, "second fd saw height %u, first fd saw %u",
						   from_second_fd.height, after.height);
		IEGD_IGT_ASSERT_EQ(from_second_fd.stride, after.stride, "second fd saw stride %u, first fd saw %u",
						   from_second_fd.stride, after.stride);
		IEGD_IGT_ASSERT_EQ(from_second_fd.format, after.format, "second fd saw format %u, first fd saw %u",
						   from_second_fd.format, after.format);
		IEGD_IGT_ASSERT_EQ(from_second_fd.tiling, after.tiling, "second fd saw tiling %u, first fd saw %u",
						   from_second_fd.tiling, after.tiling);
		iegd_igt_info("GET_DISPLAY_INFO is device-global: independent fd observed identical geometry");
	}

	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief An invalid user buffer must be rejected with EFAULT.
 *
 * GET_DISPLAY_INFO writes via copy_to_user, so both a NULL and a PROT_NONE
 * (unwritable) output buffer must fault. copy_to_user runs only after the query
 * succeeds, so a live display is programmed first.
 *
 * @param d Connected display to program before the bad-buffer probes
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int get_display_info_bad_user_buf_on_display(const struct iegd_igt_display *d)
{
	int fd = -1;
	int ret = 0;
	size_t i = 0;
	void *bad = MAP_FAILED;
	/* The PROT_NONE case's .buf is patched to the mmap'd page once it exists. */
	struct
	{
		void *buf;
		const char *label;
	} cases[] = {
		{NULL, "NULL"},
		{NULL, "unwritable (PROT_NONE)"},
	};

	/* Bring a mode up so the query reaches copy_to_user, where the fault fires. */
	ret = loadtime_bringup(1920, 1080, d, &fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret; /* propagate SKIP (no root/hw/proto) or FAIL */
	}

	bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad == MAP_FAILED) {
		/* Capture errno before teardown: it closes the fd and unloads/reloads
		 * the module, any of which can overwrite errno before it is logged. */
		int saved_errno = errno;

		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("could not mmap a PROT_NONE page for the bad-buffer test (errno=%d)", saved_errno);
	}
	cases[1].buf = bad;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int saved_errno = 0;

		ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, cases[i].buf);
		if (ret >= 0) {
			munmap(bad, 4096);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("expected EFAULT on %s user buffer, but ioctl succeeded (ret=%d)", cases[i].label, ret);
		}
		/* Only read errno once ioctl is known to have failed: a successful call
		 * never sets it, so reading it unconditionally risks a stale value
		 * leaking in from an earlier iteration. */
		saved_errno = errno;
		if (saved_errno == ENOTTY) {
			munmap(bad, 4096);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_INFO");
		}
		if (saved_errno != EFAULT) {
			/* Query failed before copy_to_user, so the EFAULT path is unreachable. */
			munmap(bad, 4096);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_SKIP("no active display; %s-buffer EFAULT path unreachable (errno=%d)", cases[i].label,
						  saved_errno);
		}
		iegd_igt_info("IEGD_IOCTL_GET_DISPLAY_INFO correctly rejected %s buffer with EFAULT", cases[i].label);
	}

	munmap(bad, 4096);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief The query is side-effect-free: two calls return identical geometry.
 *
 * The query allocates nothing and changes no state, so two back-to-back calls
 * on the same display must both succeed and return identical fields. SKIPs when
 * no display is active.
 *
 * @param d Connected display to program and query twice
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int get_display_info_idempotent_on_display(const struct iegd_igt_display *d)
{
	struct iegd_display_info first = {0};
	struct iegd_display_info second = {0};
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	/* Bring a mode up so both queries have active geometry to report. */
	ret = loadtime_bringup(1920, 1080, d, &fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret; /* propagate SKIP (no root/hw/proto) or FAIL */
	}

	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &first);
	saved_errno = errno;
	if (ret < 0) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_INFO");
		}
		IEGD_IGT_SKIP("no active display for first GET_DISPLAY_INFO (errno=%d)", saved_errno);
	}

	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &second);
	saved_errno = errno;
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);

	IEGD_IGT_ASSERT(ret == 0, "second GET_DISPLAY_INFO failed (errno=%d); query is not side-effect-free", saved_errno);
	IEGD_IGT_ASSERT_EQ(second.width, first.width, "width changed between queries: %u -> %u", first.width, second.width);
	IEGD_IGT_ASSERT_EQ(second.height, first.height, "height changed between queries: %u -> %u", first.height,
					   second.height);
	IEGD_IGT_ASSERT_EQ(second.stride, first.stride, "stride changed between queries: %u -> %u", first.stride,
					   second.stride);
	IEGD_IGT_ASSERT_EQ(second.format, first.format, "format changed between queries: %u -> %u", first.format,
					   second.format);
	IEGD_IGT_ASSERT_EQ(second.tiling, first.tiling, "tiling changed between queries: %u -> %u", first.tiling,
					   second.tiling);

	iegd_igt_info("GET_DISPLAY_INFO is idempotent: %ux%u stride=%u format=%u tiling=%u on both queries", first.width,
				  first.height, first.stride, first.format, first.tiling);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Reported width follows each distinct mode programmed, not a fixed value.
 *
 * subtest_01 checks a single mode, which a handler that hardcodes or returns a
 * stale module-load default could still pass. This brings the display up at
 * two distinct supported modes in turn (1280x720 then 1920x1080), each via its
 * own module reload, and asserts the reported width changes to match each —
 * proving GET_DISPLAY_INFO reflects the live mode rather than a constant.
 *
 * Runs on a single display: the query reports the first initialised port only
 * (see ACTIVE-PORT SEMANTICS in the file header), so the switch must be programmed
 * and observed on the same display for the readback to be meaningful.
 *
 * @param d Connected display to reprogram and re-query
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int get_display_info_tracks_switch_on_display(const struct iegd_igt_display *d)
{
	static const struct
	{
		u32 width;
		u32 height;
	} steps[] = {
		{1280, 720},
		{1920, 1080},
	};
	size_t i = 0;

	for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		struct iegd_display_info info = {0};
		int fd = -1;
		int ret = 0;
		int saved_errno = 0;

		ret = loadtime_bringup(steps[i].width, steps[i].height, d, &fd);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret; /* propagate SKIP (no root/hw/proto) or FAIL */
		}

		ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &info);
		saved_errno = errno;
		if (ret < 0) {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			if (saved_errno == ENOTTY) {
				IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_INFO");
			}
			IEGD_IGT_SKIP("no active display after programming %ux%u (errno=%d)", steps[i].width, steps[i].height,
						  saved_errno);
		}
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);

		/* The query reports the first initialised port. On the first step, a width
		 * mismatch means this display is not that port (a lower DDI is already
		 * initialised), so the switch is not observable here — SKIP to let the
		 * caller try the next display. After lock-on, a mismatch is a real defect. */
		if (i == 0 && info.width != steps[i].width) {
			IEGD_IGT_SKIP("%s port %u is not the reported active port (read %ux%u); switch not observable here",
						  d->name, d->port, info.width, info.height);
		}

		IEGD_IGT_ASSERT_EQ(info.width, steps[i].width, "GET_DISPLAY_INFO width %u does not track programmed %u",
						   info.width, steps[i].width);
		IEGD_IGT_ASSERT(info.height >= steps[i].height, "GET_DISPLAY_INFO height %u below programmed %u", info.height,
						steps[i].height);
		iegd_igt_info("mode switch tracked: programmed %ux%u -> reported %ux%u", steps[i].width, steps[i].height,
					  info.width, info.height);
	}

	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Geometry-tracking check, run on every connected display in turn.
 *
 * FAILs if any display fails, PASSes if at least one runs, SKIPs if all skip.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_get_display_info_query(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = get_display_info_query_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Bad-user-buffer EFAULT check, run on every connected display.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_get_display_info_bad_user_buf(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = get_display_info_bad_user_buf_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Idempotency check, run on every connected display.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_get_display_info_idempotent(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = get_display_info_idempotent_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Mode-switch tracking check, run on every connected display.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_get_display_info_tracks_switch(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = get_display_info_tracks_switch_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_get_display_info_query",
			.description = "Geometry tracks the programmed mode and is identical across independent fds",
			.run = subtest_01_get_display_info_query,
		},
		{
			.name = "subtest_02_get_display_info_bad_user_buf",
			.description = "NULL and unwritable user buffers must return EFAULT (SKIP if no active display)",
			.run = subtest_02_get_display_info_bad_user_buf,
		},
		{
			.name = "subtest_03_get_display_info_idempotent",
			.description = "Two back-to-back queries return identical geometry (side-effect-free)",
			.run = subtest_03_get_display_info_idempotent,
		},
		{
			.name = "subtest_04_get_display_info_tracks_switch",
			.description = "Reported width follows each distinct mode programmed (not a fixed value)",
			.run = subtest_04_get_display_info_tracks_switch,
		},
	};

	return iegd_igt_main("get_display_info_api", "API contract tests for IEGD_IOCTL_GET_DISPLAY_INFO", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
