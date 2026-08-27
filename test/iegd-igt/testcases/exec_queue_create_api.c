/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file exec_queue_create_api.c
 * @brief API contract tests for IEGD_IOCTL_EXEC_QUEUE_CREATE.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_exec_queue_create_engine_class_invalid            | bad engine_class -> EINVAL             |
 * | 02 | P2  | subtest_02_exec_queue_create_num_batchbuffers_out_of_range   | num_bbs 0 or >max -> EINVAL            |
 * | 03 | P2  | subtest_03_exec_queue_create_render_num_batchbuffers_gt1     | RENDER num_bbs=2 -> EINVAL             |
 * | 04 | P2  | subtest_04_exec_queue_create_null_user_buf                   | NULL ioctl buf -> EFAULT               |
 * | 05 | P1  | subtest_05_exec_queue_create_render_engine                   | RENDER create: id!=0                   |
 * | 06 | P1  | subtest_06_exec_queue_create_blitter_engine                  | BLITTER create: id!=0                  |
 */

#include "core_exec_common.h"
#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>

/**
 * @brief iegd_exec_queue_create.engine_class=IEGD_ENGINE_CLASS_MAX must be rejected with EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_exec_queue_create_engine_class_invalid(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_exec_queue_create args = {
		.engine_class = IEGD_ENGINE_CLASS_MAX,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &args);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected EXEC_QUEUE_CREATE to fail with invalid engine class, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for engine_class=MAX, got errno=%d", saved_errno);

	iegd_igt_info("engine_class=MAX correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_exec_queue_create.num_batchbuffers=0 and =EXEC_QUEUE_MAX_INSTANCE+1 must both be
 * rejected with EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_exec_queue_create_num_batchbuffers_out_of_range(void)
{
	int fd = -1;
	int ret1 = 0;
	int errno1 = 0;
	int ret2 = 0;
	int errno2 = 0;
	struct iegd_exec_queue_create args = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER,
		.num_batchbuffers = 0,
		.exec_queue_id = 0,
	};

	/* Case 1: num_batchbuffers=0 (below minimum) */
	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &args);
	errno1 = errno;
	iegd_igt_close_device(fd);

	if (ret1 < 0 && errno1 == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
	}

	/* Case 2: num_batchbuffers=EXEC_QUEUE_MAX_INSTANCE+1 (exceeds EXEC_QUEUE_MAX_INSTANCE) */
	args.num_batchbuffers = EXEC_QUEUE_MAX_INSTANCE + 1U;
	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &args);
	errno2 = errno;
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected EXEC_QUEUE_CREATE to fail with num_batchbuffers=0, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for num_batchbuffers=0, got errno=%d", errno1);

	IEGD_IGT_ASSERT(ret2 < 0, "expected EXEC_QUEUE_CREATE to fail with num_batchbuffers=%u, got ret=%d",
					EXEC_QUEUE_MAX_INSTANCE + 1U, ret2);
	IEGD_IGT_ASSERT_EQ(errno2, EINVAL, "expected EINVAL for num_batchbuffers=%u, got errno=%d",
					   EXEC_QUEUE_MAX_INSTANCE + 1U, errno2);

	iegd_igt_info("num_batchbuffers out-of-range (0 and %u) both correctly rejected with EINVAL",
				  EXEC_QUEUE_MAX_INSTANCE + 1U);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_exec_queue_create.num_batchbuffers=2 with RENDER engine must be rejected with EINVAL.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_exec_queue_create_render_num_batchbuffers_gt1(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_exec_queue_create args = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 2,
		.exec_queue_id = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &args);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected EXEC_QUEUE_CREATE to fail with RENDER num_batchbuffers=2, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for RENDER num_batchbuffers=2, got errno=%d", saved_errno);

	iegd_igt_info("RENDER num_batchbuffers=2 correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_EXEC_QUEUE_CREATE must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_exec_queue_create_null_user_buf(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_EXEC_QUEUE_CREATE correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_IOCTL_EXEC_QUEUE_CREATE with engine_class=RENDER, num_batchbuffers=1 succeeds;
 * exec_queue_id returned is non-zero.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_exec_queue_create_render_engine(void)
{
	int fd = -1;
	int ret = 0;
	int cleanup_ret = 0;
	u32 qid = 0;
	struct iegd_exec_queue_create args = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_exec_queue_create(fd, &args);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	qid = args.exec_queue_id;
	IEGD_IGT_ASSERT(qid != 0, "expected non-zero exec_queue_id after render create");
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, qid);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", qid);
		return cleanup_ret;
	}
	iegd_igt_info("render queue created and destroyed: exec_queue_id=%u", qid);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_IOCTL_EXEC_QUEUE_CREATE with engine_class=BLITTER succeeds;
 * exec_queue_id returned is non-zero.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_exec_queue_create_blitter_engine(void)
{
	int fd = -1;
	int ret = 0;
	int cleanup_ret = 0;
	u32 qid = 0;
	struct iegd_exec_queue_create args = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_exec_queue_create(fd, &args);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	qid = args.exec_queue_id;
	IEGD_IGT_ASSERT(qid != 0, "expected non-zero exec_queue_id for blitter queue");
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, qid);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", qid);
		return cleanup_ret;
	}
	iegd_igt_info("blitter queue created and destroyed: exec_queue_id=%u", qid);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_exec_queue_create_engine_class_invalid",
			.description = "engine_class=MAX must return EINVAL",
			.run = subtest_01_exec_queue_create_engine_class_invalid,
		},
		{
			.name = "subtest_02_exec_queue_create_num_batchbuffers_out_of_range",
			.description = "num_batchbuffers=0 and >max must both return EINVAL",
			.run = subtest_02_exec_queue_create_num_batchbuffers_out_of_range,
		},
		{
			.name = "subtest_03_exec_queue_create_render_num_batchbuffers_gt1",
			.description = "RENDER engine rejects num_batchbuffers=2 with EINVAL",
			.run = subtest_03_exec_queue_create_render_num_batchbuffers_gt1,
		},
		{
			.name = "subtest_04_exec_queue_create_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_04_exec_queue_create_null_user_buf,
		},
		{
			.name = "subtest_05_exec_queue_create_render_engine",
			.description = "Render queue with 1 batchbuffer slot succeeds; exec_queue_id is non-zero",
			.run = subtest_05_exec_queue_create_render_engine,
		},
		{
			.name = "subtest_06_exec_queue_create_blitter_engine",
			.description = "Blitter queue creation succeeds; exec_queue_id is non-zero",
			.run = subtest_06_exec_queue_create_blitter_engine,
		},
	};

	return iegd_igt_main("exec_queue_create_api", "API contract tests for IEGD_IOCTL_EXEC_QUEUE_CREATE", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
