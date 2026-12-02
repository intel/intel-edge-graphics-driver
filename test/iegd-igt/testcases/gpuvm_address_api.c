/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

/**
 * @file gpuvm_address_api.c
 * @brief Canonical GPUVA contract tests for ALLOC_GPUVM, IMPORT_GPUVM, and BIND_GPUVM.
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"
#include "iegd_platform_helper.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/ioctl.h>

#define GPUVA_LOW_48_MASK ((1ULL << 48) - 1)
#define GPUVA_SIGN_BIT (1ULL << 47)

static bool gpuva_is_upper_canonical(u64 gpu_addr) { return (gpu_addr & GPUVA_SIGN_BIT) && (gpu_addr >> 48) == 0xffff; }

static bool wb_pat_index_for_fd(int fd, u32 *pat_index)
{
	switch (iegd_platform_from_fd(fd)) {
	case IEGD_TEST_PLATFORM_TGL:
		*pat_index = 0;
		return true;
	case IEGD_TEST_PLATFORM_PTL:
	case IEGD_TEST_PLATFORM_WCL:
		*pat_index = 2;
		return true;
	default:
		return false;
	}
}

static int bind_gpuvm_at(int fd, u32 handle, u64 gpu_addr, u32 pat_index)
{
	struct iegd_bind_gpuvm args = {
		.handle = handle,
		.gpu_addr = gpu_addr,
		.pat_index = pat_index,
	};

	return ioctl(fd, IEGD_IOCTL_BIND_GPUVM, &args);
}

static int unbind_gpuvm(int fd, u32 handle)
{
	struct iegd_bind_gpuvm args = {
		.handle = handle,
		.flags = IEGD_BIND_UNBIND,
	};

	return ioctl(fd, IEGD_IOCTL_BIND_GPUVM, &args);
}

static bool bind_gpuvm_unavailable(int fd, u32 handle, u32 pat_index, int *saved_errno)
{
	int ret = bind_gpuvm_at(fd, handle, 1ULL << 48, pat_index);
	*saved_errno = errno;
	if (ret == 0) {
		if (unbind_gpuvm(fd, handle) < 0) {
			iegd_igt_warn("cleanup: BIND_GPUVM probe unbind failed (errno=%d)", errno);
		}
		return false;
	}
	return *saved_errno == ENOTTY || *saved_errno == EOPNOTSUPP;
}

static void close_gpuvm_quietly(int fd, u32 handle)
{
	if (handle && iegd_igt_free_gpuvm(fd, handle) != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: CLOSE_GPUVM failed for handle=%u", handle);
	}
}

static int subtest_01_alloc_address_canonical_bind(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	u32 pat_index = 0;
	bool explicitly_bound = false;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_WB,
	};
	int result = IEGD_IGT_RESULT_FAIL;
	const char *failure = NULL;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	if (!wb_pat_index_for_fd(fd, &pat_index)) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("could not determine WB PAT index for this platform");
	}

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	if (!gpuvm.gpu_addr) {
		if (bind_gpuvm_unavailable(fd, gpuvm.handle, pat_index, &saved_errno)) {
			failure = "BIND_GPUVM is unavailable";
			result = IEGD_IGT_RESULT_SKIP;
		} else {
			failure = "ALLOC_GPUVM returned no PPGTT address while BIND_GPUVM is available";
		}
		goto out;
	}
	if (!gpuva_is_upper_canonical(gpuvm.gpu_addr)) {
		failure = "ALLOC_GPUVM address is not sign-extended upper-half canonical";
		goto out;
	}

	ret = bind_gpuvm_at(fd, gpuvm.handle, gpuvm.gpu_addr, pat_index);
	saved_errno = errno;
	if (ret < 0 && (saved_errno == ENOTTY || saved_errno == EOPNOTSUPP)) {
		failure = "BIND_GPUVM is unavailable";
		result = IEGD_IGT_RESULT_SKIP;
		goto out;
	}
	if (ret < 0) {
		failure = "BIND_GPUVM rejected the canonical ALLOC_GPUVM address";
		goto out;
	}
	explicitly_bound = true;

	result = IEGD_IGT_RESULT_SUCCESS;

out:
	if (explicitly_bound && unbind_gpuvm(fd, gpuvm.handle) < 0) {
		iegd_igt_warn("cleanup: BIND_GPUVM unbind failed (errno=%d)", errno);
		result = IEGD_IGT_RESULT_FAIL;
	}
	close_gpuvm_quietly(fd, gpuvm.handle);
	iegd_igt_close_device(fd);
	if (result == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("%s", failure);
	}
	if (result != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("%s: gpu_addr=0x%llx errno=%d", failure ? failure : "cleanup failed",
					  (unsigned long long)gpuvm.gpu_addr, saved_errno);
	}
	iegd_igt_info("ALLOC_GPUVM canonical address 0x%llx successfully round-tripped through BIND_GPUVM",
				  (unsigned long long)gpuvm.gpu_addr);
	return IEGD_IGT_RESULT_SUCCESS;
}

static int subtest_02_import_address_canonical_bind(void)
{
	int exporter_fd = 0;
	int importer_fd = -1;
	int ret = 0;
	int saved_errno = 0;
	u32 pat_index = 0;
	bool explicitly_bound = false;
	struct iegd_alloc_gpuvm exported = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_GLOBAL | IEGD_ALLOC_WB,
	};
	struct iegd_import_gpuvm imported = {0};
	int result = IEGD_IGT_RESULT_FAIL;
	const char *failure = NULL;

	IEGD_IGT_REQUIRE_DEVICE(exporter_fd);
	if (!wb_pat_index_for_fd(exporter_fd, &pat_index)) {
		iegd_igt_close_device(exporter_fd);
		IEGD_IGT_SKIP("could not determine WB PAT index for this platform");
	}
	ret = iegd_igt_alloc_gpuvm(exporter_fd, &exported);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(exporter_fd);
		return ret;
	}
	if (!exported.gpu_addr) {
		bool bind_unavailable = bind_gpuvm_unavailable(exporter_fd, exported.handle, pat_index, &saved_errno);
		close_gpuvm_quietly(exporter_fd, exported.handle);
		iegd_igt_close_device(exporter_fd);
		if (bind_unavailable) {
			IEGD_IGT_SKIP("BIND_GPUVM is unavailable on exporter");
		}
		IEGD_IGT_FAIL("exporter ALLOC_GPUVM returned no PPGTT address while BIND_GPUVM is available (errno=%d)",
					  saved_errno);
	}

	importer_fd = iegd_igt_open_device();
	if (importer_fd < 0) {
		close_gpuvm_quietly(exporter_fd, exported.handle);
		iegd_igt_close_device(exporter_fd);
		if (errno == ENOENT || errno == ENODEV || errno == ENXIO) {
			IEGD_IGT_SKIP("could not open a second IEGD device fd for import");
		}
		IEGD_IGT_FAIL("could not open second IEGD fd: errno=%d", errno);
	}

	imported.global_handle = exported.global_handle;
	ret = ioctl(importer_fd, IEGD_IOCTL_IMPORT_GPUVM, &imported);
	saved_errno = errno;
	if (ret < 0) {
		failure = "IMPORT_GPUVM failed";
		if (saved_errno == ENOTTY || saved_errno == EOPNOTSUPP) {
			result = IEGD_IGT_RESULT_SKIP;
		}
		goto out;
	}
	if (!imported.handle || !imported.gpu_addr) {
		failure = "IMPORT_GPUVM returned an empty handle or GPUVA";
		goto out;
	}
	if (!gpuva_is_upper_canonical(imported.gpu_addr)) {
		failure = "IMPORT_GPUVM address is not sign-extended upper-half canonical";
		goto out;
	}

	ret = bind_gpuvm_at(importer_fd, imported.handle, imported.gpu_addr, pat_index);
	saved_errno = errno;
	if (ret < 0 && (saved_errno == ENOTTY || saved_errno == EOPNOTSUPP)) {
		failure = "BIND_GPUVM is unavailable";
		result = IEGD_IGT_RESULT_SKIP;
		goto out;
	}
	if (ret < 0) {
		failure = "BIND_GPUVM rejected the canonical IMPORT_GPUVM address";
		goto out;
	}
	explicitly_bound = true;
	result = IEGD_IGT_RESULT_SUCCESS;

out:
	if (explicitly_bound && unbind_gpuvm(importer_fd, imported.handle) < 0) {
		iegd_igt_warn("cleanup: imported BIND_GPUVM unbind failed (errno=%d)", errno);
		result = IEGD_IGT_RESULT_FAIL;
	}
	close_gpuvm_quietly(importer_fd, imported.handle);
	iegd_igt_close_device(importer_fd);
	close_gpuvm_quietly(exporter_fd, exported.handle);
	iegd_igt_close_device(exporter_fd);
	if (result == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("%s (errno=%d)", failure, saved_errno);
	}
	if (result != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("%s: gpu_addr=0x%llx errno=%d", failure ? failure : "cleanup failed",
					  (unsigned long long)imported.gpu_addr, saved_errno);
	}
	iegd_igt_info("IMPORT_GPUVM canonical address 0x%llx successfully round-tripped through BIND_GPUVM",
				  (unsigned long long)imported.gpu_addr);
	return IEGD_IGT_RESULT_SUCCESS;
}

static int subtest_03_bind_rejects_malformed_high_bits(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	u32 pat_index = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_WB,
	};
	struct iegd_bind_gpuvm bind = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	if (!wb_pat_index_for_fd(fd, &pat_index)) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("could not determine WB PAT index for this platform");
	}
	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	if (!gpuvm.gpu_addr) {
		bool bind_unavailable = bind_gpuvm_unavailable(fd, gpuvm.handle, pat_index, &saved_errno);
		close_gpuvm_quietly(fd, gpuvm.handle);
		iegd_igt_close_device(fd);
		if (bind_unavailable) {
			IEGD_IGT_SKIP("BIND_GPUVM is unavailable");
		}
		IEGD_IGT_FAIL("ALLOC_GPUVM returned no PPGTT address while BIND_GPUVM is available (errno=%d)", saved_errno);
	}

	bind.handle = gpuvm.handle;
	bind.pat_index = pat_index;
	bind.gpu_addr = (gpuvm.gpu_addr & GPUVA_LOW_48_MASK) | (1ULL << 48);
	ret = ioctl(fd, IEGD_IOCTL_BIND_GPUVM, &bind);
	saved_errno = errno;
	close_gpuvm_quietly(fd, gpuvm.handle);
	iegd_igt_close_device(fd);

	if (ret < 0 && (saved_errno == ENOTTY || saved_errno == EOPNOTSUPP)) {
		IEGD_IGT_SKIP("BIND_GPUVM is unavailable");
	}
	if (ret == 0) {
		IEGD_IGT_FAIL("BIND_GPUVM accepted malformed high bits (gpu_addr=0x%llx)", (unsigned long long)bind.gpu_addr);
	}
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for malformed high bits, got errno=%d", saved_errno);
	iegd_igt_info("BIND_GPUVM rejected malformed GPUVA high bits with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_alloc_address_canonical_bind",
			.description = "canonical ALLOC_GPUVM address round-trips through BIND_GPUVM",
			.run = subtest_01_alloc_address_canonical_bind,
		},
		{
			.name = "subtest_02_import_address_canonical_bind",
			.description = "canonical IMPORT_GPUVM address round-trips through BIND_GPUVM",
			.run = subtest_02_import_address_canonical_bind,
		},
		{
			.name = "subtest_03_bind_rejects_malformed_high_bits",
			.description = "BIND_GPUVM rejects malformed high address bits with EINVAL",
			.run = subtest_03_bind_rejects_malformed_high_bits,
		},
	};

	return iegd_igt_main("gpuvm_address_api", "Canonical GPUVA API contract tests", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv);
}