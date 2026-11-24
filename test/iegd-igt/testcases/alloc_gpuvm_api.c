/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file alloc_gpuvm_api.c
 * @brief API contract tests for IEGD_IOCTL_ALLOC_GPUVM.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_alloc_gpuvm_size_zero                             | size=0 -> EINVAL                       |
 * | 02 | P2  | subtest_02_alloc_gpuvm_vma_alignment_non_pow2                | non-pow2 align -> EINVAL               |
 * | 03 | P2  | subtest_03_alloc_gpuvm_null_user_buf                         | NULL ioctl buf -> EFAULT               |
 * | 04 | P2  | subtest_04_alloc_gpuvm_invalid_flags                         | unknown flag bits -> EINVAL            |
 * | 05 | P3  | subtest_05_alloc_gpuvm_pad_nonzero                           | pad!=0 -> EINVAL                       |
 * | 06 | P2  | subtest_06_alloc_gpuvm_vma_alignment_pow2_subpage            | sub-page pow2 align: success           |
 * | 07 | P1  | subtest_07_alloc_gpuvm_default                               | default params: success                |
 * | 08 | P2  | subtest_08_alloc_gpuvm_vma_alignment_page_aligned            | page-aligned gpu_addr: success         |
 * | 09 | P3  | subtest_09_alloc_gpuvm_pad_zero                              | pad=0: success                         |
 * | 10 | P2  | subtest_10_alloc_gpuvm_all_flag_combinations                 | WB/GLOBAL/COMPRESSED matrix verified   |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>

/**
 * @brief iegd_alloc_gpuvm.size=0 must be rejected with EINVAL.
 *
 * All other fields are set to valid values (vma_alignment=4096, flags=IEGD_ALLOC_WB)
 * so that size=0 is the sole invalid input being tested.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_alloc_gpuvm_size_zero(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 0,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_WB,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ALLOC_GPUVM to fail with size=0, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for size=0, got errno=%d", saved_errno);

	iegd_igt_info("size=0 correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Non-power-of-2 vma_alignment values must be rejected with EINVAL.
 *
 * The driver checks (vma_alignment & (vma_alignment - 1)) != 0 and returns EINVAL.
 * Tests values: 3, 6, 7, 511, 4097. Note: 0 is excluded — the driver treats it as
 * "no alignment constraint" and normalises it to 1 internally (see subtest_07).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_alloc_gpuvm_vma_alignment_non_pow2(void)
{
	static const u32 invalid_alignments[] = {3, 6, 7, 511, 4097};
	size_t i = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(invalid_alignments) / sizeof(invalid_alignments[0]); i++) {
		int ret = 0;
		int saved_errno = 0;
		struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = invalid_alignments[i], .flags = IEGD_ALLOC_WB};

		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm);
		saved_errno = errno;
		if (ret < 0 && saved_errno == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
		}
		if (ret == 0) {
			ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
			if (ret != IEGD_IGT_RESULT_SUCCESS) {
				iegd_igt_warn("cleanup: free_gpuvm failed on unexpected alloc success for vma_alignment=%u",
							  invalid_alignments[i]);
			}
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("vma_alignment=%u: expected EINVAL but ioctl succeeded", invalid_alignments[i]);
		}
		if (saved_errno != EINVAL) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("vma_alignment=%u: expected EINVAL, got errno=%d", invalid_alignments[i], saved_errno);
		}
		iegd_igt_info("vma_alignment=%u (non-pow2): correctly rejected with EINVAL", invalid_alignments[i]);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_ALLOC_GPUVM must return EFAULT.
 *
 * Passes NULL instead of a valid struct iegd_alloc_gpuvm pointer. The kernel
 * copy_from_user() fails before any field validation and returns EFAULT.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_alloc_gpuvm_null_user_buf(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_ALLOC_GPUVM correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Unknown bits in iegd_alloc_gpuvm.flags must be rejected with EINVAL.
 *
 * The driver validates: flags & ~(IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL |
 * IEGD_ALLOC_BIND | IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED | IEGD_ALLOC_NO_VA)
 * must be zero.  Tests value: (1U << 6) — first bit beyond the six defined flags.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_alloc_gpuvm_invalid_flags(void)
{
	const u32 invalid_flags = (1U << 6);
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = invalid_flags,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ALLOC_GPUVM to fail with invalid flags=0x%x, got ret=%d", invalid_flags, ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for invalid flags=0x%x, got errno=%d", invalid_flags,
					   saved_errno);

	iegd_igt_info("flags=0x%x (unknown bit) correctly rejected with EINVAL", invalid_flags);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_alloc_gpuvm.pad != 0 must be rejected with EINVAL.
 *
 * The pad field is reserved for forward compatibility. The driver rejects
 * any non-zero value to prevent silently ignoring unknown extensions.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_alloc_gpuvm_pad_nonzero(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_WB,
		.pad = 1,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ALLOC_GPUVM to fail with pad=1, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for pad=1, got errno=%d", saved_errno);

	iegd_igt_info("pad=1 correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Power-of-2 sub-page vma_alignment values are accepted; gpu_addr is 4K-aligned.
 *
 * The driver only validates that vma_alignment is a power-of-2 (or zero). Values
 * below PAGE_SIZE (4096) are valid: the driver applies its 4K minimum alignment
 * internally, so gpu_addr is always page-aligned regardless of the requested
 * sub-page alignment.
 *
 * Tests values: 0, 1, 2, 512, 2048.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_alloc_gpuvm_vma_alignment_pow2_subpage(void)
{
	static const u32 subpage_alignments[] = {0, 1, 2, 512, 2048};
	size_t i = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(subpage_alignments) / sizeof(subpage_alignments[0]); i++) {
		struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = subpage_alignments[i], .flags = IEGD_ALLOC_WB};
		int ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);

		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd);
			return ret;
		}

		if ((gpuvm.gpu_addr % 4096) != 0) {
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("vma_alignment=%u: gpu_addr 0x%llx not 4K-aligned (driver default minimum)",
						  subpage_alignments[i], (unsigned long long)gpuvm.gpu_addr);
		}
		iegd_igt_info("vma_alignment=%u (pow2 sub-page): accepted; gpu_addr=0x%llx (4K-aligned)", subpage_alignments[i],
					  (unsigned long long)gpuvm.gpu_addr);
		ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("vma_alignment=%u: free_gpuvm failed", subpage_alignments[i]);
		}
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Minimal allocation using all default field values.
 *
 * size=4096 (one page), vma_alignment=0 (no constraint), flags=0
 * (write-combine caching, no global sharing — the driver default).
 * Verifies the happy path succeeds and the buffer can be freed.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_07_alloc_gpuvm_default(void)
{
	int fd = 0;
	int ret = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 0,
		.flags = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	iegd_igt_info("alloc_gpuvm: handle=%u gpu_addr=0x%llx", gpuvm.handle, (unsigned long long)gpuvm.gpu_addr);

	ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Page-aligned vma_alignment values succeed and gpu_addr honours the requested alignment.
 *
 * Values 4096 and 8192 are page-aligned powers-of-2 and must succeed.
 * The VAM allocates the GPU VA with the exact alignment requested, so gpu_addr
 * must satisfy gpu_addr % vma_alignment == 0.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_08_alloc_gpuvm_vma_alignment_page_aligned(void)
{
	static const u32 valid_alignments[] = {4096, 8192};
	size_t i = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(valid_alignments) / sizeof(valid_alignments[0]); i++) {
		struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = valid_alignments[i], .flags = IEGD_ALLOC_WB};
		int ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);

		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd);
			return ret;
		}

		if ((gpuvm.gpu_addr % valid_alignments[i]) != 0) {
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("vma_alignment=%u: gpu_addr 0x%llx is not aligned to requested alignment",
						  valid_alignments[i], (unsigned long long)gpuvm.gpu_addr);
		}
		iegd_igt_info("vma_alignment=%u: gpu_addr=0x%llx (aligned to %u)", valid_alignments[i],
					  (unsigned long long)gpuvm.gpu_addr, valid_alignments[i]);
		ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("vma_alignment=%u: free_gpuvm failed", valid_alignments[i]);
		}
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_alloc_gpuvm.pad=0 must be accepted (forward-compat reserved field).
 *
 * Explicitly sets pad to zero to document the contract that zero is the only
 * valid value. The driver enforces this for forward compatibility.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_09_alloc_gpuvm_pad_zero(void)
{
	int fd = 0;
	int ret = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_WB,
		.pad = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	iegd_igt_info("alloc_gpuvm with pad=0 succeeded: handle=%u gpu_addr=0x%llx", gpuvm.handle,
				  (unsigned long long)gpuvm.gpu_addr);

	ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief All valid non-scanout flag combinations exercise every relevant bit.
 *
 * Flag encoding for iegd_alloc_gpuvm.flags:
 *   bit0: 0 = wc (write-combine, default); 1 = wb (IEGD_ALLOC_WB)
 *   bit1: 0 = normal buffer;               1 = shared buffer (IEGD_ALLOC_GLOBAL)
 *   bit4: 0 = uncompressed;                1 = flat-CCS compressed
 *                                              (IEGD_ALLOC_COMPRESSED)
 *
 * Iterates 2^3 = 8 combinations of {WB, GLOBAL, COMPRESSED}.  BIND (bit2)
 * and SCANOUT (bit3) are covered by dedicated tests: SCANOUT requires an
 * active display and cannot be combined with WB/GLOBAL/BIND (see
 * iegd_ioctl_alloc_gpuvm validation).
 *
 * Verifies for each combination:
 *   - handle != 0: driver assigned a valid IDR handle
 *   - gpu_addr % 4096 == 0: VAM always returns a page-aligned address
 *   - global_handle != 0 iff IEGD_ALLOC_GLOBAL (bit1) is set
 *
 * If IEGD_ALLOC_COMPRESSED is rejected with EOPNOTSUPP (flat-CCS disabled
 * by BIOS), the compressed half of the matrix is skipped rather than
 * failed — the driver contract explicitly permits this return.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_10_alloc_gpuvm_all_flag_combinations(void)
{
	static const struct
	{
		u32 flags;
		int expect_global;
		const char *desc;
	} cases[] = {
		{0, 0, "flags=0x0 (wc, normal)"},
		{IEGD_ALLOC_WB, 0, "flags=0x1 (wb, normal)"},
		{IEGD_ALLOC_GLOBAL, 1, "flags=0x2 (wc, shared)"},
		{IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL, 1, "flags=0x3 (wb, shared)"},
		{IEGD_ALLOC_COMPRESSED, 0, "flags=0x10 (wc, normal, compressed)"},
		{IEGD_ALLOC_WB | IEGD_ALLOC_COMPRESSED, 0, "flags=0x11 (wb, normal, compressed)"},
		{IEGD_ALLOC_GLOBAL | IEGD_ALLOC_COMPRESSED, 1, "flags=0x12 (wc, shared, compressed)"},
		{IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL | IEGD_ALLOC_COMPRESSED, 1, "flags=0x13 (wb, shared, compressed)"},
	};
	size_t i = 0;
	int fd = 0;
	int compressed_skipped = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct iegd_alloc_gpuvm gpuvm = {
			.size = 4096,
			.vma_alignment = 4096,
			.flags = cases[i].flags,
		};
		int is_compressed = !!(cases[i].flags & IEGD_ALLOC_COMPRESSED);
		int ret = 0;
		int saved_errno = 0;

		/* Short-circuit remaining compressed cases once the driver has
		 * told us flat-CCS is unavailable — no point in re-issuing an
		 * ioctl that we know will fail with the same errno. */
		if (is_compressed && compressed_skipped) {
			iegd_igt_info("%s: skipped (flat-CCS unavailable)", cases[i].desc);
			continue;
		}

		/* Use the raw ioctl (rather than iegd_igt_alloc_gpuvm) so we can
		 * inspect errno and distinguish EOPNOTSUPP from a real failure —
		 * the helper treats any non-ENOTTY error as fatal. */
		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm);
		saved_errno = errno;

		if (ret < 0 && saved_errno == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
		}
		/* EOPNOTSUPP for a compressed request means BIOS disabled the
		 * flat-CCS metadata carveout (see iegd_ioctl_alloc_gpuvm).  This is
		 * a documented, supported outcome — skip the rest of the
		 * compressed matrix instead of failing the subtest. */
		if (ret < 0 && is_compressed && saved_errno == EOPNOTSUPP) {
			iegd_igt_info("%s: EOPNOTSUPP (flat-CCS disabled by BIOS) — skipping compressed cases", cases[i].desc);
			compressed_skipped = 1;
			continue;
		}
		if (ret < 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("%s: ALLOC_GPUVM failed: %s", cases[i].desc, iegd_igt_strerr(saved_errno));
		}

		if (gpuvm.handle == 0) {
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("%s: expected non-zero handle", cases[i].desc);
		}
		if ((gpuvm.gpu_addr % 4096) != 0) {
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("%s: gpu_addr 0x%llx not page-aligned", cases[i].desc, (unsigned long long)gpuvm.gpu_addr);
		}
		if (cases[i].expect_global && gpuvm.global_handle == 0) {
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("%s: expected non-zero global_handle", cases[i].desc);
		}
		if (!cases[i].expect_global && gpuvm.global_handle != 0) {
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("%s: expected global_handle=0, got %u", cases[i].desc, gpuvm.global_handle);
		}

		iegd_igt_info("%s: handle=%u gpu_addr=0x%llx global_handle=%u", cases[i].desc, gpuvm.handle,
					  (unsigned long long)gpuvm.gpu_addr, gpuvm.global_handle);
		ret = iegd_igt_free_gpuvm(fd, gpuvm.handle);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("%s: free_gpuvm failed", cases[i].desc);
		}
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		/* NEG: input validation — all must return EINVAL or EFAULT */
		{
			.name = "subtest_01_alloc_gpuvm_size_zero",
			.description = "size=0 must return EINVAL",
			.run = subtest_01_alloc_gpuvm_size_zero,
		},
		{
			.name = "subtest_02_alloc_gpuvm_vma_alignment_non_pow2",
			.description = "non-power-of-2 vma_alignment {3,6,7,511,4097} must return EINVAL",
			.run = subtest_02_alloc_gpuvm_vma_alignment_non_pow2,
		},
		{
			.name = "subtest_03_alloc_gpuvm_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_03_alloc_gpuvm_null_user_buf,
		},
		{
			.name = "subtest_04_alloc_gpuvm_invalid_flags",
			.description = "unknown flags bits must return EINVAL",
			.run = subtest_04_alloc_gpuvm_invalid_flags,
		},
		{
			.name = "subtest_05_alloc_gpuvm_pad_nonzero",
			.description = "pad!=0 must return EINVAL",
			.run = subtest_05_alloc_gpuvm_pad_nonzero,
		},
		/* POS: valid inputs — all must succeed */
		{
			.name = "subtest_06_alloc_gpuvm_vma_alignment_pow2_subpage",
			.description = "pow2 sub-page vma_alignment {0,1,2,512,2048}: accepted; gpu_addr 4K-aligned",
			.run = subtest_06_alloc_gpuvm_vma_alignment_pow2_subpage,
		},
		{
			.name = "subtest_07_alloc_gpuvm_default",
			.description = "default fields (size=4096, vma_alignment=0, flags=0) must succeed",
			.run = subtest_07_alloc_gpuvm_default,
		},
		{
			.name = "subtest_08_alloc_gpuvm_vma_alignment_page_aligned",
			.description =
				"vma_alignment {4096,8192} (page-aligned pow2) succeeds; gpu_addr honours requested alignment",
			.run = subtest_08_alloc_gpuvm_vma_alignment_page_aligned,
		},
		{
			.name = "subtest_09_alloc_gpuvm_pad_zero",
			.description = "pad=0 (reserved field zero) must succeed",
			.run = subtest_09_alloc_gpuvm_pad_zero,
		},
		/* RESP: response field contract */
		{
			.name = "subtest_10_alloc_gpuvm_all_flag_combinations",
			.description = "WB/GLOBAL/COMPRESSED 2^3 matrix: handle, gpu_addr, global_handle verified; "
						   "compressed cases skipped when flat-CCS unavailable",
			.run = subtest_10_alloc_gpuvm_all_flag_combinations,
		},
	};

	return iegd_igt_main("alloc_gpuvm_api", "API contract tests for IEGD_IOCTL_ALLOC_GPUVM", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
