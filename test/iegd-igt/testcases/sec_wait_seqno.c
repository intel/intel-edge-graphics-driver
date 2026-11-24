/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_wait_seqno.c
 * @brief Security WAIT_SEQNO parameter and isolation.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                         | Verifies                               |
 * |----|-----|---------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_seqno_zero                                         | seqno=0 -> EINVAL                      |
 * | 02 | P2  | subtest_02_invalid_queue_id                                   | bad queue id -> EINVAL                 |
 * | 03 | P2  | subtest_03_cross_context_isolation                            | fd1 seqno not waitable on fd2          |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>

/* ------------------------------------------------------------------ */
/* TC-SEC-12a: seqno=0 must be rejected                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-12: WAIT_SEQNO with seqno=0 must return -EINVAL.
 *
 * Seqno 0 is reserved as "not yet written" (the PPHWSP slot is zeroed at LRC
 * creation time; the driver fence counter starts at IEGD_FENCE_INITIAL_SEQNO).
 * Accepting 0 would always return success immediately, masking a missing
 * submission.  The driver must reject it.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_seqno_zero(void)
{
	int fd = -1;
	int req_ret = 0;
	int ret = 0;
	int saved = 0;
	struct iegd_exec_queue_create create_args;
	struct iegd_wait_seqno wait;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("device unavailable");
	}
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	/* Create an exec queue so we have a valid queue ID to pass */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&create_args, 0, sizeof(create_args));
	create_args.engine_class = IEGD_ENGINE_CLASS_RENDER;
	create_args.num_batchbuffers = 1;

	ret = iegd_igt_exec_queue_create(fd, &create_args);
	if (ret == IEGD_IGT_RESULT_SKIP) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("exec queue creation not available — cannot exercise WAIT_SEQNO");
	}
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&wait, 0, sizeof(wait));
	wait.exec_queue_id = create_args.exec_queue_id;
	wait.seqno = 0;		 /* reserved/invalid */
	wait.timeout_ns = 0; /* poll — don't block */

	ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
	saved = (ret < 0) ? errno : 0;

	(void)iegd_igt_exec_queue_destroy(fd, create_args.exec_queue_id);
	iegd_igt_close_device(fd);

	if (ret == 0) {
		IEGD_IGT_FAIL("TC-SEC-12 FAIL: WAIT_SEQNO(seqno=0) unexpectedly succeeded — "
					  "zero seqno must be rejected to prevent masking missing submissions");
	}
	if (saved == ENOTTY) {
		IEGD_IGT_SKIP("IEGD_IOCTL_WAIT_SEQNO not available");
	}

	IEGD_IGT_ASSERT_EQ(saved, EINVAL, "TC-SEC-12: seqno=0 expected EINVAL, got %s", IEGD_STRERR(saved));

	iegd_igt_info("TC-SEC-12 PASS: seqno=0 correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* TC-SEC-12b: invalid exec_queue_id must be rejected                   */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-12: WAIT_SEQNO with a non-existent exec_queue_id must return -EINVAL.
 *
 * Uses a large queue ID (0xFFFFFFFF) that is guaranteed not to exist in any
 * context's IDR.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_invalid_queue_id(void)
{
	int fd = -1;
	int req_ret = 0;
	int ret = 0;
	int saved = 0;
	struct iegd_wait_seqno wait;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("device unavailable");
	}
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&wait, 0, sizeof(wait));
	wait.exec_queue_id = 0xFFFFFFFFU;
	wait.seqno = 1;
	wait.timeout_ns = 0; /* poll */

	ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
	saved = (ret < 0) ? errno : 0;

	iegd_igt_close_device(fd);

	if (ret == 0) {
		IEGD_IGT_FAIL("TC-SEC-12 FAIL: WAIT_SEQNO with exec_queue_id=0xFFFFFFFF unexpectedly succeeded");
	}
	if (saved == ENOTTY) {
		IEGD_IGT_SKIP("IEGD_IOCTL_WAIT_SEQNO not available");
	}

	IEGD_IGT_ASSERT_EQ(saved, EINVAL, "TC-SEC-12: invalid queue ID expected EINVAL, got %s", IEGD_STRERR(saved));

	iegd_igt_info("TC-SEC-12 PASS: invalid exec_queue_id correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* TC-SEC-12c: cross-context isolation                                  */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-12: An exec queue from context A cannot be waited on by context B.
 *
 * Creates an exec queue on fd_a.  Attempts WAIT_SEQNO from fd_b using the
 * same exec_queue_id.  The IDR lookup in the driver is scoped to the calling
 * file's iegd_file_private, so the queue must not be found in fd_b's IDR and
 * the call must return -EINVAL.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_cross_context_isolation(void)
{
	int fd_a = -1;
	int fd_b = -1;
	int req_ret = 0;
	int ret = 0;
	int saved = 0;
	struct iegd_exec_queue_create create_args;
	struct iegd_wait_seqno wait;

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

	/* Create an exec queue in context A */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&create_args, 0, sizeof(create_args));
	create_args.engine_class = IEGD_ENGINE_CLASS_RENDER;
	create_args.num_batchbuffers = 1;

	ret = iegd_igt_exec_queue_create(fd_a, &create_args);
	if (ret == IEGD_IGT_RESULT_SKIP) {
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		IEGD_IGT_SKIP("exec queue creation not available");
	}
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd_b);
		iegd_igt_close_device(fd_a);
		return ret;
	}

	iegd_igt_info("context A created exec_queue_id=%u; attempting wait from context B", create_args.exec_queue_id);

	/* Attempt to wait on context A's queue ID from context B */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&wait, 0, sizeof(wait));
	wait.exec_queue_id = create_args.exec_queue_id;
	wait.seqno = 1;
	wait.timeout_ns = 0; /* poll — avoid blocking even if the lookup wrongly succeeds */

	ret = ioctl(fd_b, IEGD_IOCTL_WAIT_SEQNO, &wait);
	saved = (ret < 0) ? errno : 0;

	(void)iegd_igt_exec_queue_destroy(fd_a, create_args.exec_queue_id);
	iegd_igt_close_device(fd_b);
	iegd_igt_close_device(fd_a);

	if (ret == 0) {
		IEGD_IGT_FAIL("TC-SEC-12 FAIL: WAIT_SEQNO from context B on context A's exec queue succeeded — "
					  "exec queue IDR lookup must be scoped to the calling file's context");
	}
	if (saved == ENOTTY) {
		IEGD_IGT_SKIP("IEGD_IOCTL_WAIT_SEQNO not available");
	}

	IEGD_IGT_ASSERT_EQ(saved, EINVAL, "TC-SEC-12: cross-context wait expected EINVAL, got %s", IEGD_STRERR(saved));

	iegd_igt_info("TC-SEC-12 PASS: WAIT_SEQNO from context B on context A's queue correctly returned EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[3] = {
		{
			.name = "subtest_01_seqno_zero",
			.description = "TC-SEC-12: WAIT_SEQNO(seqno=0) must return EINVAL",
			.run = subtest_01_seqno_zero,
		},
		{
			.name = "subtest_02_invalid_queue_id",
			.description = "TC-SEC-12: WAIT_SEQNO with non-existent exec_queue_id must return EINVAL",
			.run = subtest_02_invalid_queue_id,
		},
		{
			.name = "subtest_03_cross_context_isolation",
			.description = "TC-SEC-12: exec queue from context A cannot be waited on from context B",
			.run = subtest_03_cross_context_isolation,
		},
	};

	return iegd_igt_main("sec_wait_seqno", "TC-SEC-12: WAIT_SEQNO input validation and context isolation", subtests, 3,
						 argc, argv);
}
