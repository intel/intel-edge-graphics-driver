/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_resource_limits.c
 * @brief Security resource-limit enforcement (exec queue, GPUVM bytes).
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P3  | subtest_01_exec_queue_limit                                  | exec_queue create limit                |
 * | 02 | P3  | subtest_02_gpuvm_limit                                       | GPUVM bytes per ctx limit              |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Maximum iterations before declaring "no limit enforced".
 * Set to a value that is high enough to reach real driver limits but low
 * enough to avoid actually exhausting system memory during a test run.
 * The driver should enforce limits well below this value.
 */
#define EXEC_QUEUE_HARD_LIMIT 4096U
#define GPUVM_HARD_LIMIT 4096U

/* Allocation size per GPUVM in the GPUVM limit test: 1 MiB — large enough to
 * hit IEGD_MAX_GPUVM_BYTES_PER_CONTEXT (1 GiB) in 1024 iterations rather
 * than tens of thousands, keeping the test fast. */
#define GPUVM_LIMIT_TEST_SIZE (1U * 1024U * 1024U)

/* ------------------------------------------------------------------ */
/* TC-SEC-08: exec queue per-context limit                              */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-08: Per-context exec queue limit must be enforced.
 *
 * Creates exec queues in a loop using a single persistent fd (one context).
 * The driver must return EMFILE at or before EXEC_QUEUE_HARD_LIMIT.
 * After the loop, explicitly destroys all successfully created queues with
 * EXEC_QUEUE_DESTROY (so the fd can be closed cleanly), then verifies a
 * fresh open and GET_INFO succeeds.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_exec_queue_limit(void)
{
	int fd = -1;
	unsigned int created = 0;
	unsigned int i = 0;
	u32 *queue_ids = NULL;
	int limit_errno = 0;
	int req_ret = 0;
	struct iegd_info info;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	queue_ids = (u32 *)__builtin_alloca(EXEC_QUEUE_HARD_LIMIT * sizeof(u32));

	for (i = 0; i < EXEC_QUEUE_HARD_LIMIT; i++) {
		struct iegd_exec_queue_create args = {
			.engine_class = IEGD_ENGINE_CLASS_RENDER,
			.num_batchbuffers = 1,
			.exec_queue_id = 0,
		};
		int ret = 0;
		ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &args);
		if (ret < 0) {
			limit_errno = errno;
			if (limit_errno == ENOTTY) {
				iegd_igt_close_device(fd);
				IEGD_IGT_SKIP("IEGD_IOCTL_EXEC_QUEUE_CREATE not available");
			}
			created = i;
			break;
		}
		queue_ids[i] = args.exec_queue_id;
		created = i + 1;
	}

	iegd_igt_info("exec queue creation stopped after %u queues, errno=%d (%s)", created, limit_errno,
				  IEGD_STRERR(limit_errno));

	/* Destroy all queues we created so context teardown is clean */
	for (i = 0; i < created; i++) {
		struct iegd_exec_queue_destroy destroy = {.exec_queue_id = queue_ids[i]};
		(void)ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
	}

	iegd_igt_close_device(fd);

	if (limit_errno == 0) {
		IEGD_IGT_FAIL("TC-SEC-08 FAIL: no exec queue limit enforced after %u queues — "
					  "add a per-context exec queue count cap to the driver",
					  EXEC_QUEUE_HARD_LIMIT);
	}

	if (limit_errno == ENOMEM) {
		IEGD_IGT_SKIP("TC-SEC-08: got ENOMEM after %u queues — cannot distinguish cap from "
					  "memory pressure; re-run on a less loaded system",
					  created);
	}

	IEGD_IGT_ASSERT_EQ(limit_errno, EMFILE, "TC-SEC-08: expected EMFILE at per-context limit, got errno=%d (%s)",
					   limit_errno, IEGD_STRERR(limit_errno));

	if (created != IEGD_MAX_EXEC_QUEUES_PER_CONTEXT) {
		IEGD_IGT_FAIL("TC-SEC-08 FAIL: limit enforced at %u queues, expected exactly %u — "
					  "driver cap may be misconfigured",
					  created, IEGD_MAX_EXEC_QUEUES_PER_CONTEXT);
	}

	iegd_igt_info("driver enforced exec queue limit at %u queues with errno=%d (%s)", created, limit_errno,
				  IEGD_STRERR(limit_errno));

	/* Verify /dev/iegd is still responsive after resource exhaustion */
	req_ret = iegd_igt_get_info(&info);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("TC-SEC-08: device not responsive after exec queue exhaustion "
					  "(GET_INFO failed) — context cleanup may have left the device in a bad state");
	}

	iegd_igt_info("TC-SEC-08 PASS: limit enforced at %u queues; device remains responsive", created);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* TC-SEC-09: GPUVM per-context limit                                      */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-09: Per-context GPUVM committed-memory limit must be enforced.
 *
 * Allocates GPUVMs of GPUVM_LIMIT_TEST_SIZE in a loop using a single persistent fd.
 * The driver must return EMFILE when total committed bytes reach
 * IEGD_MAX_GPUVM_BYTES_PER_CONTEXT.  After the loop, frees all GPUVMs, then verifies
 * a fresh open and GET_INFO succeeds.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_gpuvm_limit(void)
{
	int fd = -1;
	unsigned int created = 0;
	unsigned int i = 0;
	u32 *handles = NULL;
	int limit_errno = 0;
	int req_ret = 0;
	struct iegd_info info;

	req_ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		return req_ret;
	}

	handles = (u32 *)__builtin_alloca(GPUVM_HARD_LIMIT * sizeof(u32));

	for (i = 0; i < GPUVM_HARD_LIMIT; i++) {
		struct iegd_alloc_gpuvm alloc = {
			.size = GPUVM_LIMIT_TEST_SIZE,
			.vma_alignment = 0,
			.flags = 0,
		};
		int ret = 0;
		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
		if (ret < 0) {
			limit_errno = errno;
			if (limit_errno == ENOTTY) {
				iegd_igt_close_device(fd);
				IEGD_IGT_SKIP("IEGD_IOCTL_ALLOC_GPUVM not available");
			}
			created = i;
			break;
		}
		handles[i] = alloc.handle;
		created = i + 1;
	}

	iegd_igt_info("GPUVM allocation stopped after %u GPUVMs (%llu bytes committed), errno=%d (%s)", created,
				  (unsigned long long)created * (unsigned long long)GPUVM_LIMIT_TEST_SIZE, limit_errno,
				  IEGD_STRERR(limit_errno));

	/* Free all GPUVMs we created */
	for (i = 0; i < created; i++) {
		struct iegd_close_gpuvm fh = {.handle = handles[i], .reserved = 0};
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
	}

	iegd_igt_close_device(fd);

	if (limit_errno == 0) {
		IEGD_IGT_FAIL("TC-SEC-09 FAIL: no GPUVM memory limit enforced after %u allocations (%llu bytes) — "
					  "add a per-context committed-bytes cap to the driver",
					  GPUVM_HARD_LIMIT, (unsigned long long)GPUVM_HARD_LIMIT * (unsigned long long)GPUVM_LIMIT_TEST_SIZE);
	}

	if (limit_errno == ENOMEM) {
		IEGD_IGT_SKIP("TC-SEC-09: got ENOMEM after %u GPUVMs — cannot distinguish cap from "
					  "memory pressure; re-run on a less loaded system",
					  created);
	}

	IEGD_IGT_ASSERT_EQ(limit_errno, EMFILE, "TC-SEC-09: expected EMFILE at per-context memory limit, got errno=%d (%s)",
					   limit_errno, IEGD_STRERR(limit_errno));

	{
		u64 expected_count = (u64)IEGD_MAX_GPUVM_BYTES_PER_CONTEXT / (u64)GPUVM_LIMIT_TEST_SIZE;
		if ((u64)created != expected_count) {
			IEGD_IGT_FAIL("TC-SEC-09 FAIL: limit enforced at %u GPUVMs (%llu bytes), "
						  "expected exactly %llu GPUVMs (%llu bytes) — "
						  "driver cap may be misconfigured",
						  created, (unsigned long long)created * (unsigned long long)GPUVM_LIMIT_TEST_SIZE,
						  (unsigned long long)expected_count, (unsigned long long)IEGD_MAX_GPUVM_BYTES_PER_CONTEXT);
		}
	}

	req_ret = iegd_igt_get_info(&info);
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("TC-SEC-09: device not responsive after GPUVM exhaustion "
					  "(GET_INFO failed) — context cleanup may have left the device in a bad state");
	}

	iegd_igt_info("TC-SEC-09 PASS: limit enforced at %u GPUVMs (%llu bytes); device remains responsive", created,
				  (unsigned long long)created * (unsigned long long)GPUVM_LIMIT_TEST_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[2] = {
		{
			.name = "subtest_01_exec_queue_limit",
			.description = "TC-SEC-08: Per-context exec queue limit must be enforced",
			.run = subtest_01_exec_queue_limit,
		},
		{
			.name = "subtest_02_gpuvm_limit",
			.description = "TC-SEC-09: Per-context GPUVM committed-memory limit must be enforced",
			.run = subtest_02_gpuvm_limit,
		},
	};

	return iegd_igt_main("sec_resource_limits", "TC-SEC-08/09: Per-context resource limits must prevent DoS", subtests,
						 2, argc, argv);
}
