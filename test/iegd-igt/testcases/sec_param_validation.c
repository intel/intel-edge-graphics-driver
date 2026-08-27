/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_param_validation.c
 * @brief Security parameter validation for ALLOC_BO.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_alloc_bo_zero_size                                   | size=0 -> EINVAL                       |
 * | 02 | P2  | subtest_alloc_bo_bad_alignment                               | non-pow2 align -> EINVAL               |
 * | 03 | P2  | subtest_alloc_bo_unknown_flags                               | unknown flags -> EINVAL                |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief Open device and call an ioctl; return the errno the kernel gave back.
 *
 * @param request  IOCTL command
 * @param arg      Pointer to argument struct
 * @param out_errno Output: errno on failure, 0 on success
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int ioctl_expect_errno(unsigned long request, void *arg, int *out_errno)
{
	int fd = -1;
	int ret = 0;
	int saved = 0;
	int req_ret = 0;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	ret = ioctl(fd, request, arg);
	saved = errno;
	iegd_igt_close_device(fd);

	*out_errno = (ret < 0) ? saved : 0;
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* ALLOC_BO parameter validation                                        */
/* ------------------------------------------------------------------ */

/**
 * @brief ALLOC_BO with size=0 must return EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_alloc_bo_zero_size(void)
{
	struct iegd_alloc_bo bo = {.size = 0, .vma_alignment = 0, .flags = 0};
	int obs_errno = 0;
	int ret = 0;

	ret = ioctl_expect_errno(IEGD_IOCTL_ALLOC_BO, &bo, &obs_errno);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL, "expected EINVAL for size=0, got errno=%d (%s)", obs_errno,
					   IEGD_STRERR(obs_errno));

	iegd_igt_info("ALLOC_BO correctly rejected size=0 with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief ALLOC_BO with non-power-of-two vma_alignment must return EINVAL.
 *
 * The PPGTT allocator requires power-of-two alignment.  Non-power-of-two
 * values must be caught before the allocation path is entered.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_alloc_bo_bad_alignment(void)
{
	/* 3 is not a power of two */
	struct iegd_alloc_bo bo = {.size = 4096, .vma_alignment = 3, .flags = 0};
	int obs_errno = 0;
	int ret = 0;

	ret = ioctl_expect_errno(IEGD_IOCTL_ALLOC_BO, &bo, &obs_errno);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL,
					   "expected EINVAL for vma_alignment=3 (not power-of-two), "
					   "got errno=%d (%s)",
					   obs_errno, IEGD_STRERR(obs_errno));

	iegd_igt_info("ALLOC_BO correctly rejected non-power-of-two alignment=3 with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief ALLOC_BO with unknown flags must return EINVAL.
 *
 * Only IEGD_ALLOC_WB (bit 0) is currently defined.  Unknown flag bits
 * must be rejected to prevent silent misinterpretation of future flags.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_alloc_bo_unknown_flags(void)
{
	struct iegd_alloc_bo bo = {.size = 4096, .vma_alignment = 0, .flags = 0xDEADBEEFU};
	int obs_errno = 0;
	int ret = 0;

	ret = ioctl_expect_errno(IEGD_IOCTL_ALLOC_BO, &bo, &obs_errno);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL, "expected EINVAL for flags=0xDEADBEEF, got errno=%d (%s)", obs_errno,
					   IEGD_STRERR(obs_errno));

	iegd_igt_info("ALLOC_BO correctly rejected unknown flags=0xDEADBEEF with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Main                                                                  */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[3] = {
		{
			.name = "alloc-bo-zero-size",
			.description = "ALLOC_BO size=0 must return EINVAL",
			.run = subtest_alloc_bo_zero_size,
		},
		{
			.name = "alloc-bo-bad-alignment",
			.description = "ALLOC_BO non-power-of-two vma_alignment must return EINVAL",
			.run = subtest_alloc_bo_bad_alignment,
		},
		{
			.name = "alloc-bo-unknown-flags",
			.description = "ALLOC_BO unknown flag bits must return EINVAL",
			.run = subtest_alloc_bo_unknown_flags,
		},
	};

	return iegd_igt_main("sec_param_validation", "IOCTL parameter validation — invalid inputs must be rejected",
						 subtests, 3, argc, argv);
}
