/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * @file set_mode_api.c
 * @brief API contract tests for IEGD_IOCTL_SET_MODE.
 *
 * IEGD_IOCTL_SET_MODE is currently a driver stub: iegd_ioctl_set_mode() copies
 * the mode in, logs it, and returns 0 without validating parameters or setting a
 * mode (see the "TODO: Implement actual mode setting" in ial/iegd_ioctl.c).
 *
 * The one contract that is live regardless of the stub is the copy_from_user
 * boundary: a bad user pointer must fault with EFAULT before the handler reads
 * the mode. subtest_03 asserts that. The parameter-validation and mode-set
 * subtests have nothing to assert yet — their checks cannot fail and success is a
 * no-op — so they SKIP rather than report misleading passes. Re-enable those
 * assertions once the handler validates input and programs the mode.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                    | Verifies                       |
 * |----|-----|------------------------------------------|--------------------------------|
 * | 01 | P2  | subtest_01_set_mode_width_zero           | width=0 -> EINVAL (stub: SKIP) |
 * | 02 | P2  | subtest_02_set_mode_height_zero          | height=0 -> EINVAL (stub: SKIP)|
 * | 03 | P2  | subtest_03_set_mode_bad_user_buf         | NULL & unreadable buf -> EFAULT|
 * | 04 | P1  | subtest_04_set_mode_1920x1080_60hz_32bpp | valid mode accepted (stub:SKIP)|
 * | 05 | P2  | subtest_05_set_mode_repeated_calls_stable| repeated calls (stub: SKIP)    |
 * | 06 | P1  | subtest_06_set_mode_applied_reflected    | mode readback matches (stub:SKIP)|
 */

#include "../lib/iegd_igt_core.h"
#include "../lib/iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

/** Shared skip reason: SET_MODE has no real behaviour to assert against yet. */
#define SET_MODE_STUB_SKIP "IEGD_IOCTL_SET_MODE is a driver stub (no validation or mode-set implemented); skipping"

/**
 * @brief width=0 should be rejected with EINVAL once SET_MODE validates input.
 * @return IEGD_IGT_RESULT_SKIP (SET_MODE is a stub).
 */
static int subtest_01_set_mode_width_zero(void) { IEGD_IGT_SKIP(SET_MODE_STUB_SKIP); }

/**
 * @brief height=0 should be rejected with EINVAL once SET_MODE validates input.
 * @return IEGD_IGT_RESULT_SKIP (SET_MODE is a stub).
 */
static int subtest_02_set_mode_height_zero(void) { IEGD_IGT_SKIP(SET_MODE_STUB_SKIP); }

/**
 * @brief An invalid user buffer must return EFAULT.
 *
 * This contract is live even though SET_MODE is a stub: the handler's
 * copy_from_user() (ial/iegd_ioctl.c) runs before the unimplemented mode-set, so
 * a bad user pointer faults regardless. Exercises both a NULL pointer and a
 * mapped-but-unreadable (PROT_NONE) page; each must return EFAULT.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_set_mode_bad_user_buf(void)
{
	int fd = 0;
	int result = IEGD_IGT_RESULT_SUCCESS;
	void *bad = MAP_FAILED;
	void *cases[2] = {NULL, NULL};
	size_t i = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	cases[1] = (bad == MAP_FAILED) ? NULL : bad;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int ret = 0;
		int err = 0;

		if (i == 1 && bad == MAP_FAILED) {
			continue; /* PROT_NONE page unavailable; NULL case still covers the contract */
		}

		ret = ioctl(fd, IEGD_IOCTL_SET_MODE, cases[i]);
		err = (ret < 0) ? errno : 0;

		if (ret < 0 && err == ENOTTY) {
			result = IEGD_IGT_RESULT_SKIP;
			iegd_igt_skipf_reason(__FILE__, __LINE__, "IOCTL_ABSENT", "device does not expose IEGD_IOCTL_SET_MODE");
			break;
		}
		if (ret >= 0) {
			result = IEGD_IGT_RESULT_FAIL;
			iegd_igt_failf_reason(__FILE__, __LINE__, "INVALID_BUF_NOT_REJECTED",
								  "SET_MODE accepted an invalid user buffer (case %zu, ret=%d)", i, ret);
			break;
		}
		if (err != EFAULT) {
			result = IEGD_IGT_RESULT_FAIL;
			iegd_igt_failf_reason(__FILE__, __LINE__, "INVALID_BUF_WRONG_ERRNO",
								  "SET_MODE with an invalid buffer must return EFAULT, got errno=%d (case %zu)", err,
								  i);
			break;
		}
	}

	if (bad != MAP_FAILED) {
		munmap(bad, 4096);
	}
	iegd_igt_close_device(fd);

	if (result == IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_info("SET_MODE rejected invalid user buffers with EFAULT");
	}
	return result;
}

/**
 * @brief A valid 1920x1080@60 32bpp mode should be programmed once implemented.
 * @return IEGD_IGT_RESULT_SKIP (SET_MODE is a stub).
 */
static int subtest_04_set_mode_1920x1080_60hz_32bpp(void) { IEGD_IGT_SKIP(SET_MODE_STUB_SKIP); }

/**
 * @brief Repeated identical SET_MODE calls should remain stable once implemented.
 * @return IEGD_IGT_RESULT_SKIP (SET_MODE is a stub).
 */
static int subtest_05_set_mode_repeated_calls_stable(void) { IEGD_IGT_SKIP(SET_MODE_STUB_SKIP); }

/**
 * @brief A set mode must be reflected by GET_DISPLAY_INFO once implemented.
 *
 * Accepting a mode (subtest_04) is not proof it was programmed. This is the
 * end-to-end contract: after SET_MODE(WxH), GET_DISPLAY_INFO must report the
 * same geometry. The stub returns 0 without touching hardware or the reported
 * mode, so there is nothing to assert yet.
 *
 * @return IEGD_IGT_RESULT_SKIP (SET_MODE is a stub).
 */
static int subtest_06_set_mode_applied_reflected(void) { IEGD_IGT_SKIP(SET_MODE_STUB_SKIP); }

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_set_mode_width_zero",
			.description = "width=0 must return EINVAL (SKIP: SET_MODE stub)",
			.run = subtest_01_set_mode_width_zero,
		},
		{
			.name = "subtest_02_set_mode_height_zero",
			.description = "height=0 must return EINVAL (SKIP: SET_MODE stub)",
			.run = subtest_02_set_mode_height_zero,
		},
		{
			.name = "subtest_03_set_mode_bad_user_buf",
			.description = "invalid user buffer must return EFAULT",
			.run = subtest_03_set_mode_bad_user_buf,
		},
		{
			.name = "subtest_04_set_mode_1920x1080_60hz_32bpp",
			.description = "Valid 1920x1080 mode accepted (SKIP: SET_MODE stub)",
			.run = subtest_04_set_mode_1920x1080_60hz_32bpp,
		},
		{
			.name = "subtest_05_set_mode_repeated_calls_stable",
			.description = "Repeated SET_MODE calls succeed (SKIP: SET_MODE stub)",
			.run = subtest_05_set_mode_repeated_calls_stable,
		},
		{
			.name = "subtest_06_set_mode_applied_reflected",
			.description = "Set mode reflected by GET_DISPLAY_INFO (SKIP: SET_MODE stub)",
			.run = subtest_06_set_mode_applied_reflected,
		},
	};

	return iegd_igt_main("set_mode_api", "API contract tests for IEGD_IOCTL_SET_MODE", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
