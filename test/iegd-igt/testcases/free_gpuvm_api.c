/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file free_gpuvm_api.c
 * @brief API contract tests for IEGD_IOCTL_CLOSE_GPUVM.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_free_gpuvm_invalid_handle                         | handle=0 / unalloc -> EINVAL           |
 * | 02 | P2  | subtest_02_free_gpuvm_double_free                            | double-free -> EINVAL                  |
 * | 03 | P2  | subtest_03_free_gpuvm_null_user_buf                          | NULL ioctl buf -> EFAULT               |
 * | 04 | P3  | subtest_04_free_gpuvm_reserved_nonzero                       | reserved!=0 -> EINVAL                  |
 * | 05 | P1  | subtest_05_free_gpuvm_alloc_then_free                        | alloc then free: success               |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>

/**
 * @brief IEGD_IOCTL_CLOSE_GPUVM must return EINVAL for handles that were never validly allocated.
 *
 * Two distinct rejection paths are exercised on a fresh fd (IDR is empty):
 *  - handle=0: rejected by IEGD_HANDLE_IS_VALID (INVALID_HANDLE constant).
 *  - handle=4096: passes IEGD_HANDLE_IS_VALID (non-zero, page-aligned) but
 *    find_idr_node_by_handle returns NULL on the empty rbtree.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_free_gpuvm_invalid_handle(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_close_gpuvm boh = {.handle = 0, .reserved = 0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Path 1: handle=0 is INVALID_HANDLE, rejected before rbtree lookup */
	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
	saved_errno = errno;
	if (ret < 0 && saved_errno == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_CLOSE_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected CLOSE_GPUVM to fail with handle=0, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for handle=0, got errno=%d", saved_errno);
	iegd_igt_info("handle=0 correctly rejected with EINVAL");

	/* Path 2: page-aligned nonzero handle passes IEGD_HANDLE_IS_VALID but
	 * does not exist in the IDR (fresh fd, no allocations) — rbtree returns NULL */
	boh.handle = 4096;
	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret < 0, "expected CLOSE_GPUVM to fail with unallocated handle=4096, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for unallocated handle=4096, got errno=%d", saved_errno);
	iegd_igt_info("unallocated page-aligned handle=4096 correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Second IEGD_IOCTL_CLOSE_GPUVM with the same iegd_close_gpuvm.handle must return EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_free_gpuvm_double_free(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_close_gpuvm boh = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	boh.handle = gpuvm.handle;

	ret = iegd_igt_free_gpuvm(fd, boh.handle);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_CLOSE_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected double CLOSE_GPUVM to fail, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL on double-free, got errno=%d", saved_errno);
	iegd_igt_info("double-free correctly rejected with errno=%d", saved_errno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_CLOSE_GPUVM must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_free_gpuvm_null_user_buf(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_CLOSE_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_CLOSE_GPUVM correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_close_gpuvm.reserved=1 with a valid handle must be rejected with EINVAL.
 *
 * The reserved field is MBZ (must be zero) forward-compatibility space. The driver
 * must reject non-zero reserved values so future fields can be added without
 * silently breaking callers that pass garbage.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_free_gpuvm_reserved_nonzero(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	int free_ret = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 4096, .flags = IEGD_ALLOC_WB};
	struct iegd_close_gpuvm boh = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	boh.handle = gpuvm.handle;
	boh.reserved = 1;

	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
	saved_errno = errno;

	if (ret < 0 && saved_errno == ENOTTY) {
		/* ioctl not wired up — GPUVM is released on fd close */
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_CLOSE_GPUVM");
	}

	if (ret == 0) {
		/* CLOSE_GPUVM accepted reserved=1 — GPUVM is already freed, just close */
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("expected CLOSE_GPUVM to reject reserved=1 with EINVAL, but it succeeded");
	}

	/* rejected — reset reserved and free the GPUVM with a clean handle before closing */
	boh.reserved = 0;
	free_ret = iegd_igt_free_gpuvm(fd, boh.handle);
	iegd_igt_close_device(fd);
	if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL(
			"free_gpuvm failed after reserved=1 rejection: driver must not alter handle on EINVAL (MBZ-contract "
			"violated)");
	}
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for reserved=1, got errno=%d", saved_errno);

	iegd_igt_info("reserved=1 correctly rejected with EINVAL for handle=%u", boh.handle);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_IOCTL_ALLOC_GPUVM followed by IEGD_IOCTL_CLOSE_GPUVM with the returned handle both succeed.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_free_gpuvm_alloc_then_free(void)
{
	int fd = 0;
	int ret = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 4096, .flags = IEGD_ALLOC_WB};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
	iegd_igt_close_device(fd);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("CLOSE_GPUVM failed for handle=%u", gpuvm.handle);
	}

	iegd_igt_info("alloc then free handle=%u succeeded", gpuvm.handle);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_free_gpuvm_invalid_handle",
			.description = "handle=0 (INVALID_HANDLE) and page-aligned unallocated handle must return EINVAL",
			.run = subtest_01_free_gpuvm_invalid_handle,
		},
		{
			.name = "subtest_02_free_gpuvm_double_free",
			.description = "Second free of same handle must return EINVAL",
			.run = subtest_02_free_gpuvm_double_free,
		},
		{
			.name = "subtest_03_free_gpuvm_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_03_free_gpuvm_null_user_buf,
		},
		{
			.name = "subtest_04_free_gpuvm_reserved_nonzero",
			.description = "reserved=1 with valid handle must return EINVAL",
			.run = subtest_04_free_gpuvm_reserved_nonzero,
		},
		{
			.name = "subtest_05_free_gpuvm_alloc_then_free",
			.description = "Alloc then free with returned handle succeeds",
			.run = subtest_05_free_gpuvm_alloc_then_free,
		},
	};

	return iegd_igt_main("free_gpuvm_api", "API contract tests for IEGD_IOCTL_CLOSE_GPUVM", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
