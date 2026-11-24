/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file exec_queue_destroy_api.c
 * @brief API contract tests for IEGD_IOCTL_EXEC_QUEUE_DESTROY.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_exec_queue_destroy_id_zero                        | id=0 -> EINVAL                         |
 * | 02 | P2  | subtest_02_exec_queue_destroy_id_never_created               | never-created id -> EINVAL             |
 * | 03 | P2  | subtest_03_exec_queue_destroy_double_destroy                 | double-destroy -> EINVAL               |
 * | 04 | P2  | subtest_04_exec_queue_destroy_null_user_buf                  | NULL ioctl buf -> EFAULT               |
 * | 05 | P1  | subtest_05_exec_queue_destroy_after_create                   | create+destroy: success                |
 * | 06 | P2  | subtest_06_exec_queue_destroy_submit_after_destroy_rejected  | stale id rejected on submit            |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <stdint.h>
#include <sys/ioctl.h>

/**
 * @brief iegd_exec_queue_destroy.exec_queue_id=0 must be rejected with EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_exec_queue_destroy_id_zero(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_exec_queue_destroy args = {.exec_queue_id = 0};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &args);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_DESTROY", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected EXEC_QUEUE_DESTROY to fail with id=0, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for id=0, got errno=%d", saved_errno);

	iegd_igt_info("exec_queue_id=0 correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_IOCTL_EXEC_QUEUE_DESTROY with a never-created non-zero exec_queue_id must return EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_exec_queue_destroy_id_never_created(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_exec_queue_destroy args = {.exec_queue_id = 0xDEAD};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &args);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_DESTROY", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected EXEC_QUEUE_DESTROY to fail with never-created id=0xDEAD, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for never-created id=0xDEAD, got errno=%d", saved_errno);

	iegd_igt_info("never-created exec_queue_id=0xDEAD correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Second IEGD_IOCTL_EXEC_QUEUE_DESTROY with the same exec_queue_id must return an error.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_exec_queue_destroy_double_destroy(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_exec_queue_create create_args = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_queue_destroy destroy_args = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_exec_queue_create(fd, &create_args);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	destroy_args.exec_queue_id = create_args.exec_queue_id;

	ret = iegd_igt_exec_queue_destroy(fd, destroy_args.exec_queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy_args);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_DESTROY", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected double EXEC_QUEUE_DESTROY to fail, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL on double-destroy, got errno=%d", saved_errno);

	iegd_igt_info("double-destroy correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_EXEC_QUEUE_DESTROY must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_exec_queue_destroy_null_user_buf(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_DESTROY", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_EXEC_QUEUE_DESTROY correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_IOCTL_EXEC_QUEUE_CREATE followed by IEGD_IOCTL_EXEC_QUEUE_DESTROY on the returned id both succeed.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_exec_queue_destroy_after_create(void)
{
	int fd = -1;
	int ret = 0;
	struct iegd_exec_queue_create create_args = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_exec_queue_create(fd, &create_args);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = iegd_igt_exec_queue_destroy(fd, create_args.exec_queue_id);
	iegd_igt_close_device(fd);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	iegd_igt_info("create then destroy exec_queue_id=%u succeeded", create_args.exec_queue_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief After IEGD_IOCTL_EXEC_QUEUE_DESTROY, a batchbuffer submit with the stale exec_queue_id must be rejected.
 * @details The IAL removes the queue from its tracking table on destroy; a subsequent EXEC_BATCHBUFFER ioctl
 *          with the stale id is rejected with EINVAL before reaching the HAL engine-submit path.
 *          A real allocated GPUVM is used for batch_handles/gpuvm_handles so the stale-queue check is the first
 *          gate that fires, not a spurious ENOENT from an invalid GPUVM handle.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_exec_queue_destroy_submit_after_destroy_rejected(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 0, .flags = 0};
	u32 gpuvm_handle = 0;
	struct iegd_exec_queue_create create_args = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = 0,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
		.gpuvm_handles = 0,
		.gpuvm_handle_count = 1,
		.seqno = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	gpuvm_handle = gpuvm.handle;

	ret = iegd_igt_exec_queue_create(fd, &create_args);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, gpuvm_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = iegd_igt_exec_queue_destroy(fd, create_args.exec_queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, gpuvm_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	/* Use the real GPUVM handle so the stale-queue check is the first gate that fires (EINVAL),
	 * not a spurious ENOENT from an unallocated dummy handle value. */
	exec.exec_queue_id = create_args.exec_queue_id;
	exec.batch_handles = (u64)(uintptr_t)&gpuvm_handle;
	exec.gpuvm_handles = (u64)(uintptr_t)&gpuvm_handle;
	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	saved_errno = errno;
	iegd_igt_free_gpuvm(fd, gpuvm_handle);
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected submit to destroyed queue to fail, got ret=%d", ret);
	IEGD_IGT_ASSERT(saved_errno == EINVAL || saved_errno == ECANCELED,
					"expected EINVAL for stale exec_queue_id, got errno=%d", saved_errno);

	iegd_igt_info("submit to destroyed queue id=%u correctly rejected with EINVAL or ECANCELED",
				  create_args.exec_queue_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_exec_queue_destroy_id_zero",
			.description = "exec_queue_id=0 must return EINVAL",
			.run = subtest_01_exec_queue_destroy_id_zero,
		},
		{
			.name = "subtest_02_exec_queue_destroy_id_never_created",
			.description = "Never-created non-zero id must return EINVAL",
			.run = subtest_02_exec_queue_destroy_id_never_created,
		},
		{
			.name = "subtest_03_exec_queue_destroy_double_destroy",
			.description = "Second destroy of same id must return error",
			.run = subtest_03_exec_queue_destroy_double_destroy,
		},
		{
			.name = "subtest_04_exec_queue_destroy_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_04_exec_queue_destroy_null_user_buf,
		},
		{
			.name = "subtest_05_exec_queue_destroy_after_create",
			.description = "Create then destroy render queue succeeds",
			.run = subtest_05_exec_queue_destroy_after_create,
		},
		{
			.name = "subtest_06_exec_queue_destroy_submit_after_destroy_rejected",
			.description = "Submit to destroyed queue returns EINVAL",
			.run = subtest_06_exec_queue_destroy_submit_after_destroy_rejected,
		},
	};

	return iegd_igt_main("exec_queue_destroy_api", "API contract tests for IEGD_IOCTL_EXEC_QUEUE_DESTROY", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
