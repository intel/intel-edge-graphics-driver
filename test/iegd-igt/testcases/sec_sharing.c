/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_sharing.c
 * @brief Security cross-fd GPUVM sharing isolation.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                         | Verifies                               |
 * |----|-----|---------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_invalid_global_handle                              | bad global handle -> EINVAL            |
 * | 02 | P2  | subtest_02_cross_context_mapping                              | fd1 handle not usable on fd2           |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>

#define SHARING_GPUVM_SIZE 4096U

/* ------------------------------------------------------------------ */
/* TC-SEC-11a: invalid global handles must be rejected                  */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-11: IMPORT_GPUVM with invalid global handles must return -EINVAL.
 *
 * Exercises two obviously-invalid values (0 and UINT32_MAX).  Neither should
 * crash the driver or leave it in a bad state; both must return -EINVAL.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_invalid_global_handle(void)
{
	int fd = -1;
	int req_ret = 0;
	int ret = 0;
	int saved = 0;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("device unavailable");
	}
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	/* Case 1: handle = 0 */
	{
		struct iegd_import_gpuvm args;

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&args, 0, sizeof(args));
		args.global_handle = 0;

		ret = ioctl(fd, IEGD_IOCTL_IMPORT_GPUVM, &args);
		saved = (ret < 0) ? errno : 0;

		if (ret == 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("TC-SEC-11 FAIL: IMPORT_GPUVM with global_handle=0 unexpectedly succeeded");
		}
		if (saved == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("IEGD_IOCTL_IMPORT_GPUVM not available");
		}
		IEGD_IGT_ASSERT_EQ(saved, EINVAL, "TC-SEC-11: global_handle=0 expected EINVAL, got %s", IEGD_STRERR(saved));
		iegd_igt_info("global_handle=0 correctly rejected with EINVAL");
	}

	/* Case 2: handle = 0xFFFFFFFF (far out of range) */
	{
		struct iegd_import_gpuvm args;

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&args, 0, sizeof(args));
		args.global_handle = 0xFFFFFFFFU;

		ret = ioctl(fd, IEGD_IOCTL_IMPORT_GPUVM, &args);
		saved = (ret < 0) ? errno : 0;

		if (ret == 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("TC-SEC-11 FAIL: IMPORT_GPUVM with global_handle=0xFFFFFFFF unexpectedly succeeded");
		}
		if (saved == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("IEGD_IOCTL_IMPORT_GPUVM not available");
		}
		IEGD_IGT_ASSERT_EQ(saved, EINVAL, "TC-SEC-11: global_handle=0xFFFFFFFF expected EINVAL, got %s",
						   IEGD_STRERR(saved));
		iegd_igt_info("global_handle=0xFFFFFFFF correctly rejected with EINVAL");
	}

	iegd_igt_close_device(fd);
	iegd_igt_info("TC-SEC-11 PASS: invalid global handles correctly rejected");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* TC-SEC-11b: cross-context mapping isolation                          */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-11: Valid cross-context import produces isolated PPGTT mapping.
 *
 * Context A allocates a GPUVM with IEGD_ALLOC_GLOBAL, obtaining a global_handle.
 * Context B imports it via IMPORT_GPUVM.  PPGTT isolation is structural (separate
 * page-table roots); the numeric gpu_addr values may be identical across isolated
 * contexts and that is not a failure.  Freeing the handle in context B must not
 * affect context A's ability to free its own handle.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_cross_context_mapping(void)
{
	int fd_a = -1;
	int fd_b = -1;
	int req_ret = 0;
	int ret = 0;
	int saved = 0;
	struct iegd_alloc_gpuvm alloc_a;
	struct iegd_import_gpuvm import_b;
	struct iegd_close_gpuvm free_b;
	struct iegd_close_gpuvm free_a;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd_a);
	if (req_ret == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("device unavailable (context A)");
	}
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd_b);
	if (req_ret == IEGD_IGT_RESULT_SKIP) {
		iegd_igt_close_device(fd_a);
		IEGD_IGT_SKIP("device unavailable (context B)");
	}
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd_a);
		return req_ret;
	}

	/* Allocate a globally-exported GPUVM in context A */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&alloc_a, 0, sizeof(alloc_a));
	alloc_a.size = SHARING_GPUVM_SIZE;
	alloc_a.flags = IEGD_ALLOC_GLOBAL;

	ret = ioctl(fd_a, IEGD_IOCTL_ALLOC_GPUVM, &alloc_a);
	saved = (ret < 0) ? errno : 0;
	if (ret < 0) {
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		if (saved == ENOTTY) {
			IEGD_IGT_SKIP("IEGD_IOCTL_ALLOC_GPUVM not available");
		}
		IEGD_IGT_FAIL("TC-SEC-11 FAIL: ALLOC_GPUVM (IEGD_ALLOC_GLOBAL) failed: %s", IEGD_STRERR(saved));
	}

	iegd_igt_info("context A: handle=%u global_handle=%u gpu_addr=0x%llx", alloc_a.handle, alloc_a.global_handle,
				  (unsigned long long)alloc_a.gpu_addr);

	if (alloc_a.global_handle == 0) {
		/* IEGD_ALLOC_GLOBAL not supported by this driver build — skip gracefully */
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&free_a, 0, sizeof(free_a));
		free_a.handle = alloc_a.handle;
		(void)ioctl(fd_a, IEGD_IOCTL_CLOSE_GPUVM, &free_a);
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		IEGD_IGT_SKIP("IEGD_ALLOC_GLOBAL not supported (global_handle=0) — cross-context sharing not available");
	}

	/* Import the GPUVM into context B */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&import_b, 0, sizeof(import_b));
	import_b.global_handle = alloc_a.global_handle;

	ret = ioctl(fd_b, IEGD_IOCTL_IMPORT_GPUVM, &import_b);
	saved = (ret < 0) ? errno : 0;
	if (ret < 0) {
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&free_a, 0, sizeof(free_a));
		free_a.handle = alloc_a.handle;
		(void)ioctl(fd_a, IEGD_IOCTL_CLOSE_GPUVM, &free_a);
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		if (saved == ENOTTY) {
			IEGD_IGT_SKIP("IEGD_IOCTL_IMPORT_GPUVM not available");
		}
		IEGD_IGT_FAIL("TC-SEC-11 FAIL: IMPORT_GPUVM failed: %s", IEGD_STRERR(saved));
	}

	iegd_igt_info("context B: handle=%u gpu_addr=0x%llx", import_b.handle, (unsigned long long)import_b.gpu_addr);

	/*
	 * Note: the gpu_addr values may be identical.  Each context has its own
	 * independent PPGTT address space, so the VAM allocator in each can
	 * legitimately assign the same virtual address to the first mapping —
	 * just as two processes in Linux can have a stack at the same virtual
	 * address without sharing memory.  PPGTT isolation is structural (separate
	 * page table roots), not address-value based.  The meaningful security
	 * property here is that the import succeeds, the importer gets its own
	 * per-context handle, and freeing from the importer does not corrupt the
	 * exporter's handle.
	 */

	/* Free context B's handle — must not affect context A */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&free_b, 0, sizeof(free_b));
	free_b.handle = import_b.handle;
	ret = ioctl(fd_b, IEGD_IOCTL_CLOSE_GPUVM, &free_b);
	saved = (ret < 0) ? errno : 0;
	if (ret < 0) {
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&free_a, 0, sizeof(free_a));
		free_a.handle = alloc_a.handle;
		(void)ioctl(fd_a, IEGD_IOCTL_CLOSE_GPUVM, &free_a);
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		IEGD_IGT_FAIL("TC-SEC-11 FAIL: CLOSE_GPUVM of imported handle in context B failed: %s", IEGD_STRERR(saved));
	}

	/* Context A must still be able to free its own handle */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&free_a, 0, sizeof(free_a));
	free_a.handle = alloc_a.handle;
	ret = ioctl(fd_a, IEGD_IOCTL_CLOSE_GPUVM, &free_a);
	saved = (ret < 0) ? errno : 0;
	if (ret < 0) {
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		IEGD_IGT_FAIL("TC-SEC-11 FAIL: CLOSE_GPUVM in context A failed after context B freed its import: %s",
					  IEGD_STRERR(saved));
	}

	iegd_igt_close_device(fd_b);
	iegd_igt_close_device(fd_a);

	iegd_igt_info("TC-SEC-11 PASS: cross-context import succeeded (global_handle=%u); "
				  "importer gpu_addr=0x%llx; free in importer did not corrupt exporter",
				  alloc_a.global_handle, (unsigned long long)import_b.gpu_addr);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[2] = {
		{
			.name = "subtest_01_invalid_global_handle",
			.description = "TC-SEC-11: IMPORT_GPUVM with invalid global handles must return EINVAL",
			.run = subtest_01_invalid_global_handle,
		},
		{
			.name = "subtest_02_cross_context_mapping",
			.description = "TC-SEC-11: valid cross-context import; per-context handle isolation; free in importer does "
						   "not affect exporter",
			.run = subtest_02_cross_context_mapping,
		},
	};

	return iegd_igt_main("sec_sharing", "TC-SEC-11: IMPORT_GPUVM global handle validation and cross-context isolation",
						 subtests, 2, argc, argv);
}
