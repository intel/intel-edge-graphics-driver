/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_exec_bounds.c
 * @brief Security bounds checking for IEGD_IOCTL_EXEC_BATCHBUFFER.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P1  | subtest_valid_exec_wait                                      | valid submit+wait baseline             |
 * | 02 | P2  | subtest_null_batch_handles                                   | NULL batch_handles -> EINVAL           |
 * | 03 | P2  | subtest_invalid_queue_id                                     | bad queue id -> EINVAL                 |
 * | 04 | P2  | subtest_invalid_bo_handle                                    | bad bo handle -> ENOENT                |
 * | 05 | P2  | subtest_zero_batch_handle                                    | zero batch handle -> EINVAL            |
 * | 06 | P2  | subtest_batch_handle_not_in_list                             | batch not in handles -> EINVAL         |
 */

#include "core_exec_common.h"
#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define EXEC_BO_SIZE 4096U

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief Open the device and create a render exec queue.
 *
 * @param fd_out       Output: open file descriptor (must be closed by caller)
 * @param queue_id_out Output: created exec queue ID
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int open_and_create_queue(int *fd_out, u32 *queue_id_out)
{
	struct iegd_exec_queue_create qcreate = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	int fd = -1;
	int ret = 0;
	int req_ret = 0;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &qcreate);
	if (ret < 0) {
		int saved = errno;
		iegd_igt_close_device(fd);
		if (saved == ENOTTY) {
			IEGD_IGT_SKIP("IEGD_IOCTL_EXEC_QUEUE_CREATE not available");
		}
		IEGD_IGT_FAIL("EXEC_QUEUE_CREATE failed: %s", iegd_igt_strerr(saved));
	}

	*fd_out = fd;
	*queue_id_out = qcreate.exec_queue_id;
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Destroy an exec queue and close the device fd.
 */
static void cleanup_queue(int fd, u32 queue_id)
{
	struct iegd_exec_queue_destroy destroy = {.exec_queue_id = queue_id};
	(void)ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
	iegd_igt_close_device(fd);
}

/* ------------------------------------------------------------------ */
/* Subtest: null batch_handles pointer is rejected                     */
/* ------------------------------------------------------------------ */

/**
 * @brief EXEC_BATCHBUFFER with batch_handles=0 (NULL pointer) must return EINVAL.
 *
 * The driver checks args->batch_handles before attempting copy_from_user.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_null_batch_handles(void)
{
	int fd = -1;
	u32 queue_id = 0;
	int ret = 0;
	struct iegd_exec_batchbuffer exec;
	int obs_errno = 0;

	ret = open_and_create_queue(&fd, &queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = 0; /* NULL pointer */
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = queue_id;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	obs_errno = (ret < 0) ? errno : 0;
	cleanup_queue(fd, queue_id);

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL, "expected EINVAL for null batch_handles pointer, got errno=%d (%s)",
					   obs_errno, iegd_igt_strerr(obs_errno));

	iegd_igt_info("EXEC_BATCHBUFFER correctly rejected null batch_handles with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Subtest: invalid exec queue ID                                       */
/* ------------------------------------------------------------------ */

/**
 * @brief EXEC_BATCHBUFFER with an invalid exec_queue_id must return EINVAL.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_invalid_queue_id(void)
{
	int fd = -1;
	u32 queue_id = 0;
	int ret = 0;
	u32 batch_handle_val = 1; /* arbitrary non-zero handle value */
	struct iegd_exec_batchbuffer exec;
	int obs_errno = 0;

	ret = open_and_create_queue(&fd, &queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = (u64)(uintptr_t)&batch_handle_val;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = 0xDEADBEEFU; /* invalid */

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	obs_errno = (ret < 0) ? errno : 0;
	cleanup_queue(fd, queue_id);

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL, "expected EINVAL for invalid exec_queue_id=0xDEADBEEF, got errno=%d (%s)",
					   obs_errno, iegd_igt_strerr(obs_errno));

	iegd_igt_info("EXEC_BATCHBUFFER correctly rejected invalid exec_queue_id with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Subtest: invalid BO handle in bo_handles                            */
/* ------------------------------------------------------------------ */

/**
 * @brief EXEC_BATCHBUFFER with an invalid BO handle in bo_handles must return ENOENT.
 *
 * Passes a BO handle that was never allocated in this context.
 * The driver's lookup_bos() must reject it with -ENOENT.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_invalid_bo_handle(void)
{
	int fd = -1;
	u32 queue_id = 0;
	int ret = 0;
	u32 invalid_handle = 0xDEADBEEFU;
	u32 batch_handle_val = 0xDEADBEEFU; /* same invalid handle */
	struct iegd_exec_batchbuffer exec;
	int obs_errno = 0;

	ret = open_and_create_queue(&fd, &queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = (u64)(uintptr_t)&batch_handle_val;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = queue_id;
	exec.bo_handles = (u64)(uintptr_t)&invalid_handle;
	exec.bo_handle_count = 1;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	obs_errno = (ret < 0) ? errno : 0;
	cleanup_queue(fd, queue_id);

	IEGD_IGT_ASSERT_EQ(obs_errno, ENOENT, "expected ENOENT for invalid BO handle 0xDEADBEEF, got errno=%d (%s)",
					   obs_errno, iegd_igt_strerr(obs_errno));

	iegd_igt_info("EXEC_BATCHBUFFER correctly rejected invalid BO handle with ENOENT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Subtest: zero batch handle entry                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief EXEC_BATCHBUFFER with batch_handles[0]==0 must return EINVAL.
 *
 * Handle 0 is never allocated (INVALID_HANDLE); the driver must reject it
 * before reaching the IDR lookup.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_zero_batch_handle(void)
{
	int fd = -1;
	u32 queue_id = 0;
	int ret = 0;
	u32 zero_handle = 0;
	struct iegd_exec_batchbuffer exec;
	int obs_errno = 0;

	ret = open_and_create_queue(&fd, &queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	/*
	 * batch_handles[0] == 0 is rejected before lookup_bos is called
	 * (handle 0 is never allocated — INVALID_HANDLE).  bo_handles is
	 * intentionally empty; the driver returns EINVAL before reaching it.
	 */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = (u64)(uintptr_t)&zero_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = queue_id;
	exec.bo_handles = 0;
	exec.bo_handle_count = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	obs_errno = (ret < 0) ? errno : 0;
	cleanup_queue(fd, queue_id);

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL, "expected EINVAL for batch_handles[0]==0, got errno=%d (%s)", obs_errno,
					   iegd_igt_strerr(obs_errno));

	iegd_igt_info("EXEC_BATCHBUFFER correctly rejected zero batch handle with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* TC-SEC-01: batch handle not in bo_handles submission list           */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-01: batch handle absent from bo_handles must return EINVAL.
 *
 * Allocates two BOs: one to include in bo_handles (to satisfy lookup_bos),
 * and one to use as the batch handle but intentionally omit from bo_handles.
 *
 * The driver must detect that the batch BO is not in the submission list and
 * return -EINVAL.  This closes the TC-SEC-01 security gap: without this check
 * a caller could reference a BO that is not bound to the PPGTT for this job,
 * executing from an unmapped address.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_batch_handle_not_in_list(void)
{
	int fd = -1;
	u32 queue_id = 0;
	int ret = 0;
	struct iegd_alloc_bo alloc_submitted = {.size = EXEC_BO_SIZE, .vma_alignment = 0, .flags = 0};
	struct iegd_alloc_bo alloc_batch = {.size = EXEC_BO_SIZE, .vma_alignment = 0, .flags = 0};
	u32 submitted_handle = 0;
	u32 batch_handle_val = 0;
	struct iegd_exec_batchbuffer exec;
	int obs_errno = 0;

	ret = open_and_create_queue(&fd, &queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	/* Allocate the BO that will be in bo_handles */
	if (ioctl(fd, IEGD_IOCTL_ALLOC_BO, &alloc_submitted) < 0) {
		int saved = errno;
		cleanup_queue(fd, queue_id);
		if (saved == ENOTTY) {
			IEGD_IGT_SKIP("IEGD_IOCTL_ALLOC_BO not available");
		}
		IEGD_IGT_FAIL("ALLOC_BO (submitted) failed: %s", iegd_igt_strerr(saved));
	}
	submitted_handle = alloc_submitted.handle;

	/* Allocate the batch BO — this will NOT be in bo_handles */
	if (ioctl(fd, IEGD_IOCTL_ALLOC_BO, &alloc_batch) < 0) {
		int saved = errno;
		struct iegd_bo_handle fh = {.handle = submitted_handle, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
		cleanup_queue(fd, queue_id);
		IEGD_IGT_FAIL("ALLOC_BO (batch) failed: %s", iegd_igt_strerr(saved));
	}
	batch_handle_val = alloc_batch.handle;

	iegd_igt_info("submitted_handle=%u  batch_handle=%u (not in bo_handles list)", submitted_handle, batch_handle_val);

	/*
	 * Submit with batch_handle pointing to alloc_batch, but bo_handles only
	 * contains submitted_handle.  The driver must return EINVAL because the
	 * batch BO is not in the submission list.
	 */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = (u64)(uintptr_t)&batch_handle_val;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = queue_id;
	exec.bo_handles = (u64)(uintptr_t)&submitted_handle;
	exec.bo_handle_count = 1;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	obs_errno = (ret < 0) ? errno : 0;

	{
		struct iegd_bo_handle fh1 = {.handle = submitted_handle, .reserved = 0};
		struct iegd_bo_handle fh2 = {.handle = batch_handle_val, .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_FREE_BO, &fh1);
		(void)ioctl(fd, IEGD_IOCTL_FREE_BO, &fh2);
	}
	cleanup_queue(fd, queue_id);

	IEGD_IGT_ASSERT_EQ(obs_errno, EINVAL,
					   "TC-SEC-01 FAIL: expected EINVAL when batch_handle=%u is absent from "
					   "bo_handles list (only submitted_handle=%u is present), got errno=%d (%s)",
					   batch_handle_val, submitted_handle, obs_errno, iegd_igt_strerr(obs_errno));

	iegd_igt_info("TC-SEC-01 PASS: EXEC_BATCHBUFFER correctly rejected batch handle "
				  "absent from submission list with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Subtest: valid submission executes and WAIT_SEQNO completes         */
/* ------------------------------------------------------------------ */

/**
 * @brief Baseline: a valid noop submission must succeed and WAIT_SEQNO must complete.
 *
 * Allocates a one-page noop batch BO (MI_NOOP + MI_BATCH_BUFFER_END), submits
 * it on a render exec queue, then waits for GPU completion via
 * IEGD_IOCTL_WAIT_SEQNO.  Establishes that the happy path works before the
 * subsequent rejection subtests are exercised.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_valid_exec_wait(void)
{
	int fd = -1;
	u32 queue_id = 0;
	struct iegd_alloc_bo alloc;
	uint64_t seqno = 0;
	struct iegd_wait_seqno wait;
	int ret = 0;
	int saved = 0;

	ret = open_and_create_queue(&fd, &queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	ret = exec_setup_noop_bb(fd, &alloc);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		cleanup_queue(fd, queue_id);
		return ret;
	}

	ret = exec_submit_noop(fd, queue_id, &alloc, &seqno);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		(void)iegd_igt_free_bo(fd, alloc.handle);
		cleanup_queue(fd, queue_id);
		return ret;
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&wait, 0, sizeof(wait));
	wait.exec_queue_id = queue_id;
	wait.seqno = (u32)seqno;
	wait.timeout_ns = 5LL * 1000000000LL; /* 5 s watchdog */

	ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
	saved = (ret < 0) ? errno : 0;

	(void)iegd_igt_free_bo(fd, alloc.handle);
	cleanup_queue(fd, queue_id);

	IEGD_IGT_ASSERT_EQ(saved, 0, "IEGD_IOCTL_WAIT_SEQNO failed: %s", iegd_igt_strerr(saved));
	IEGD_IGT_ASSERT(seqno != 0, "seqno must be non-zero after valid submission");

	iegd_igt_info("valid noop batch executed and waited: queue=%u seqno=%llu", queue_id, (unsigned long long)seqno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[6] = {
		{
			.name = "valid-exec-wait",
			.description = "valid noop submission must execute and WAIT_SEQNO must complete",
			.run = subtest_valid_exec_wait,
		},
		{
			.name = "null-batch-handles",
			.description = "EXEC_BATCHBUFFER batch_handles=0 (NULL ptr) must return EINVAL",
			.run = subtest_null_batch_handles,
		},
		{
			.name = "invalid-queue-id",
			.description = "EXEC_BATCHBUFFER invalid exec_queue_id must return EINVAL",
			.run = subtest_invalid_queue_id,
		},
		{
			.name = "invalid-bo-handle",
			.description = "EXEC_BATCHBUFFER invalid BO handle in bo_handles must return ENOENT",
			.run = subtest_invalid_bo_handle,
		},
		{
			.name = "zero-batch-handle",
			.description = "EXEC_BATCHBUFFER batch_handles[0]==0 must return EINVAL",
			.run = subtest_zero_batch_handle,
		},
		{
			.name = "batch-handle-not-in-list",
			.description = "TC-SEC-01: batch handle absent from bo_handles must return EINVAL",
			.run = subtest_batch_handle_not_in_list,
		},
	};

	return iegd_igt_main("sec_exec_bounds", "TC-SEC-01: handle-based batch buffer submission security validation",
						 subtests, 6, argc, argv);
}
