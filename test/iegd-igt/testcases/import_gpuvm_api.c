/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file import_gpuvm_api.c
 * @brief API contract tests for IEGD_IOCTL_IMPORT_GPUVM.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_import_gpuvm_global_handle_zero                   | global_handle=0 -> EINVAL              |
 * | 02 | P2  | subtest_02_import_gpuvm_null_user_buf                        | NULL ioctl buf -> EFAULT               |
 * | 03 | P1  | subtest_03_import_gpuvm_global_alloc_then_import             | alloc fd1 + import fd2: success        |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>

/**
 * @brief iegd_import_gpuvm.global_handle=0 must be rejected with EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_import_gpuvm_global_handle_zero(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_import_gpuvm imp = {.global_handle = 0};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_IMPORT_GPUVM, &imp);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_IMPORT_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected IMPORT_GPUVM to fail with global_handle=0, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for global_handle=0, got errno=%d", saved_errno);
	iegd_igt_info("global_handle=0 correctly rejected with errno=%d", saved_errno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_IMPORT_GPUVM must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_import_gpuvm_null_user_buf(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_IMPORT_GPUVM, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_IMPORT_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_IMPORT_GPUVM correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_ALLOC_GLOBAL alloc on fd1 followed by IEGD_IOCTL_IMPORT_GPUVM on fd2 both succeed.
 *
 * Also verifies response fields:
 *   - handle != 0: driver assigned a valid per-context IDR handle
 *   - gpu_addr != 0: VAM mapped the buffer into the importer's PPGTT
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_import_gpuvm_global_alloc_then_import(void)
{
	int fd1 = 0;
	int fd2 = 0;
	int ret = 0;
	int free_ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_GLOBAL,
	};
	struct iegd_import_gpuvm imp = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd1);

	ret = iegd_igt_alloc_gpuvm(fd1, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd1);
		return ret;
	}

	if (gpuvm.global_handle == 0) {
		free_ret = iegd_igt_free_gpuvm(fd1, gpuvm.handle);
		iegd_igt_close_device(fd1);
		if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_warn("cleanup: free_gpuvm(fd1) failed after zero global_handle from IEGD_ALLOC_GLOBAL");
		}
		IEGD_IGT_FAIL("expected non-zero global_handle after IEGD_ALLOC_GLOBAL");
	}

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		saved_errno = errno;
		free_ret = iegd_igt_free_gpuvm(fd1, gpuvm.handle);
		iegd_igt_close_device(fd1);
		if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_warn("cleanup: free_gpuvm(fd1) failed while handling fd2 open failure");
		}
		if (saved_errno == ENOENT || saved_errno == ENODEV || saved_errno == ENXIO) {
			IEGD_IGT_SKIP("could not open second device fd (errno=%d)", saved_errno);
		}
		IEGD_IGT_FAIL("could not open second device fd: errno=%d", saved_errno);
	}

	imp.global_handle = gpuvm.global_handle;
	ret = ioctl(fd2, IEGD_IOCTL_IMPORT_GPUVM, &imp);
	saved_errno = errno;

	if (ret == 0) {
		if (imp.handle == 0 || imp.gpu_addr == 0) {
			(void)iegd_igt_free_gpuvm(fd2, imp.handle);
			iegd_igt_close_device(fd2);
			(void)iegd_igt_free_gpuvm(fd1, gpuvm.handle);
			iegd_igt_close_device(fd1);
			IEGD_IGT_FAIL("IMPORT_GPUVM returned handle=%u gpu_addr=0x%llx: expected both non-zero", imp.handle,
						  (unsigned long long)imp.gpu_addr);
		}
		free_ret = iegd_igt_free_gpuvm(fd2, imp.handle);
		iegd_igt_close_device(fd2);
		if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
			free_ret = iegd_igt_free_gpuvm(fd1, gpuvm.handle);
			if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
				iegd_igt_warn("cleanup: free_gpuvm(fd1) failed during fd2 free failure");
			}
			iegd_igt_close_device(fd1);
			return IEGD_IGT_RESULT_FAIL;
		}
	} else {
		iegd_igt_close_device(fd2);
		free_ret = iegd_igt_free_gpuvm(fd1, gpuvm.handle);
		if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_warn("cleanup: free_gpuvm(fd1) failed during IMPORT_GPUVM failure");
		}
		iegd_igt_close_device(fd1);
		if (ret < 0 && saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_IMPORT_GPUVM");
		}
		IEGD_IGT_FAIL("IMPORT_GPUVM failed: errno=%d", saved_errno);
	}

	free_ret = iegd_igt_free_gpuvm(fd1, gpuvm.handle);
	iegd_igt_close_device(fd1);
	if (free_ret != IEGD_IGT_RESULT_SUCCESS) {
		return free_ret;
	}

	iegd_igt_info("export (global_handle=%u) → import (handle=%u gpu_addr=0x%llx) succeeded", gpuvm.global_handle,
				  imp.handle, (unsigned long long)imp.gpu_addr);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_import_gpuvm_global_handle_zero",
			.description = "global_handle=0 must return EINVAL",
			.run = subtest_01_import_gpuvm_global_handle_zero,
		},
		{
			.name = "subtest_02_import_gpuvm_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_02_import_gpuvm_null_user_buf,
		},
		{
			.name = "subtest_03_import_gpuvm_global_alloc_then_import",
			.description = "GLOBAL alloc on fd1, import on fd2 succeeds; handle and gpu_addr non-zero",
			.run = subtest_03_import_gpuvm_global_alloc_then_import,
		},
	};

	return iegd_igt_main("import_gpuvm_api", "API contract tests for IEGD_IOCTL_IMPORT_GPUVM", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
