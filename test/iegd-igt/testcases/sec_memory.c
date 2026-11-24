/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_memory.c
 * @brief Security memory zero/scrub for ALLOC_GPUVM/CLOSE_GPUVM.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P1  | subtest_01_alloc_gpuvm_zero_fill                             | new GPUVM zero-initialised             |
 * | 02 | P1  | subtest_02_free_gpuvm_scrub                                  | freed GPUVM scrubbed before reuse      |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

/* Allocation size used by all subtests: 4 pages */
#define TEST_GPUVM_SIZE ((size_t)4U * 4096U)

/* Pattern written to GPUVM in TC-SEC-07 free-scrub test */
#define CANARY_PATTERN 0xDEADBEEFU

/* ------------------------------------------------------------------ */
/* TC-SEC-06: alloc zero-fill                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-06: Pages returned by ALLOC_GPUVM must be zero-filled.
 *
 * Allocates a GPUVM, mmaps it, and scans all bytes.  Any non-zero byte fails
 * the test, indicating the kernel returned a page with stale data from
 * another process or a prior allocation.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_alloc_gpuvm_zero_fill(void)
{
	struct iegd_alloc_gpuvm alloc = {
		.size = TEST_GPUVM_SIZE,
		.vma_alignment = 0,
		.flags = 0,
	};
	int fd = -1;
	int ret = 0;
	void *map = NULL;
	const uint8_t *bytes = NULL;
	size_t i = 0;
	int req_ret = 0;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
	if (ret < 0) {
		int saved = errno;
		iegd_igt_close_device(fd);
		if (saved == ENOTTY) {
			IEGD_IGT_SKIP("IEGD_IOCTL_ALLOC_GPUVM not available");
		}
		IEGD_IGT_FAIL("ALLOC_GPUVM size=%zu failed: %s", TEST_GPUVM_SIZE, IEGD_STRERR(saved));
	}

	iegd_igt_info("allocated GPUVM: handle=%u gpu_addr=0x%llx size=%zu", alloc.handle,
				  (unsigned long long)alloc.gpu_addr, TEST_GPUVM_SIZE);

	map = mmap(NULL, TEST_GPUVM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc.handle);
	if (map == MAP_FAILED) {
		int saved = errno;
		/* Free the GPUVM before failing */
		struct iegd_close_gpuvm fh = {.handle = alloc.handle, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		iegd_igt_close_device(fd);
		if (saved == ENOTSUP || saved == ENOSYS) {
			IEGD_IGT_SKIP("mmap of GPUVM not supported by driver");
		}
		IEGD_IGT_FAIL("mmap GPUVM handle=0x%x failed: %s", alloc.handle, IEGD_STRERR(saved));
	}

	/* Scan all bytes for non-zero content */
	bytes = (const uint8_t *)map;
	for (i = 0; i < TEST_GPUVM_SIZE; i++) {
		if (bytes[i] != 0) {
			munmap(map, TEST_GPUVM_SIZE);
			struct iegd_close_gpuvm fh = {.handle = alloc.handle, .reserved = 0};
			(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("TC-SEC-06 FAIL: byte[%zu]=0x%02x — GPUVM page not zero-filled "
						  "(possible information disclosure from prior allocation)",
						  i, (unsigned int)bytes[i]);
		}
	}

	munmap(map, TEST_GPUVM_SIZE);

	{
		struct iegd_close_gpuvm fh = {.handle = alloc.handle, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
	}
	iegd_igt_close_device(fd);

	iegd_igt_info("TC-SEC-06 PASS: all %zu bytes are zero in freshly allocated GPUVM", TEST_GPUVM_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* TC-SEC-07: free scrub                                                */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-07: Pages must be scrubbed after CLOSE_GPUVM before reuse.
 *
 * Algorithm:
 *   1. Allocate GPUVM-A, mmap, fill every uint32 with CANARY_PATTERN, munmap.
 *   2. Free GPUVM-A (driver must zero pages on free).
 *   3. Allocate GPUVM-B of the same size.
 *   4. mmap GPUVM-B, scan for any non-zero byte.
 *
 * If GPUVM-B gets different GPU pages (gpu_addr differs), the canary pattern
 * cannot be visible in GPUVM-B, so the scan is still a valid zero-fill check
 * (TC-SEC-06 path).  We log an informational note in that case.
 *
 * @note This test is best-effort regarding physical page reuse.  Kernel
 *       LMEM allocators typically reuse freed pages in LIFO order, so the
 *       same physical pages are expected to be returned.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_free_gpuvm_scrub(void)
{
	struct iegd_alloc_gpuvm alloc_a = {.size = TEST_GPUVM_SIZE, .vma_alignment = 0, .flags = 0};
	struct iegd_alloc_gpuvm alloc_b = {.size = TEST_GPUVM_SIZE, .vma_alignment = 0, .flags = 0};
	int fd = -1;
	int ret = 0;
	void *map = NULL;
	uint32_t *words = NULL;
	const uint8_t *bytes = NULL;
	size_t i = 0;
	int req_ret = 0;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	/* Step 1: Allocate GPUVM-A */
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_a);
	if (ret < 0) {
		int saved = errno;
		iegd_igt_close_device(fd);
		if (saved == ENOTTY) {
			IEGD_IGT_SKIP("IEGD_IOCTL_ALLOC_GPUVM not available");
		}
		IEGD_IGT_FAIL("ALLOC_GPUVM (A) size=%zu failed: %s", TEST_GPUVM_SIZE, IEGD_STRERR(saved));
	}

	iegd_igt_info("GPUVM-A: handle=%u gpu_addr=0x%llx", alloc_a.handle, (unsigned long long)alloc_a.gpu_addr);

	/* Step 1b: mmap GPUVM-A and write canary */
	map = mmap(NULL, TEST_GPUVM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc_a.handle);
	if (map == MAP_FAILED) {
		int saved = errno;
		struct iegd_close_gpuvm fh = {.handle = alloc_a.handle, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		iegd_igt_close_device(fd);
		if (saved == ENOTSUP || saved == ENOSYS) {
			IEGD_IGT_SKIP("mmap of GPUVM not supported by driver");
		}
		IEGD_IGT_FAIL("mmap GPUVM-A failed: %s", IEGD_STRERR(saved));
	}

	words = (uint32_t *)map;
	for (i = 0; i < TEST_GPUVM_SIZE / sizeof(uint32_t); i++) {
		words[i] = CANARY_PATTERN;
	}
	munmap(map, TEST_GPUVM_SIZE);
	iegd_igt_info("wrote canary 0x%08x to %zu bytes of GPUVM-A", CANARY_PATTERN, TEST_GPUVM_SIZE);

	/* Step 2: Free GPUVM-A (driver should scrub pages) */
	{
		struct iegd_close_gpuvm fh = {.handle = alloc_a.handle, .reserved = 0};
		ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		if (ret < 0) {
			int saved = errno;
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("CLOSE_GPUVM (A) failed: %s", IEGD_STRERR(saved));
		}
	}

	/* Step 3: Allocate GPUVM-B of the same size */
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_b);
	if (ret < 0) {
		int saved = errno;
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("ALLOC_GPUVM (B) size=%zu failed: %s", TEST_GPUVM_SIZE, IEGD_STRERR(saved));
	}

	iegd_igt_info("GPUVM-B: handle=%u gpu_addr=0x%llx", alloc_b.handle, (unsigned long long)alloc_b.gpu_addr);

	if (alloc_b.gpu_addr != alloc_a.gpu_addr) {
		iegd_igt_info("NOTE: GPUVM-B gpu_addr differs from GPUVM-A — allocator returned different pages; "
					  "canary visibility check is not applicable, falling back to zero-fill check");
	}

	/* Step 4: mmap GPUVM-B and scan for non-zero bytes */
	map = mmap(NULL, TEST_GPUVM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc_b.handle);
	if (map == MAP_FAILED) {
		int saved = errno;
		struct iegd_close_gpuvm fh = {.handle = alloc_b.handle, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap GPUVM-B failed: %s", IEGD_STRERR(saved));
	}

	bytes = (const uint8_t *)map;
	for (i = 0; i < TEST_GPUVM_SIZE; i++) {
		if (bytes[i] != 0) {
			uint32_t word_val = 0;
			/* Reconstruct the 4-byte word for a better diagnostic */
			if (i + 3 < TEST_GPUVM_SIZE) {
				word_val = ((uint32_t)bytes[i]) | ((uint32_t)bytes[i + 1] << 8) | ((uint32_t)bytes[i + 2] << 16) |
						   ((uint32_t)bytes[i + 3] << 24);
			}
			munmap(map, TEST_GPUVM_SIZE);
			struct iegd_close_gpuvm fh = {.handle = alloc_b.handle, .reserved = 0};
			(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("TC-SEC-07 FAIL: byte[%zu]=0x%02x (word=0x%08x) in GPUVM-B after free of GPUVM-A — "
						  "pages not scrubbed on CLOSE_GPUVM (memory remanence vulnerability)",
						  i, (unsigned int)bytes[i], word_val);
		}
	}

	munmap(map, TEST_GPUVM_SIZE);
	{
		struct iegd_close_gpuvm fh = {.handle = alloc_b.handle, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
	}
	iegd_igt_close_device(fd);

	iegd_igt_info("TC-SEC-07 PASS: all %zu bytes are zero in GPUVM-B after free of GPUVM-A", TEST_GPUVM_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[2] = {
		{
			.name = "subtest_01_alloc_gpuvm_zero_fill",
			.description = "TC-SEC-06: Freshly allocated GPUVM pages must be zero-filled",
			.run = subtest_01_alloc_gpuvm_zero_fill,
		},
		{
			.name = "subtest_02_free_gpuvm_scrub",
			.description = "TC-SEC-07: Pages must be zeroed after CLOSE_GPUVM before reuse",
			.run = subtest_02_free_gpuvm_scrub,
		},
	};

	return iegd_igt_main("sec_memory", "TC-SEC-06/07: GPUVM memory zero-fill and scrubbing", subtests, 2, argc, argv);
}
