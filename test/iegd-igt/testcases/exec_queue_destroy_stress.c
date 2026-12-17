/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file exec_queue_destroy_stress.c
 * @brief Concurrent exec queue create/submit/destroy must not trigger a GT reset.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                          | Verifies                                          |
 * |----|-----|------------------------------------------------|---------------------------------------------------|
 * | 01 | P1  | subtest_01_concurrent_create_submit_destroy    | 16 threads x 100 cycles finish, no GT reset occurs |
 *
 * Regression test for a lost SCHED_CONTEXT_MODE_DONE. Queue teardown waits for the GuC's DONE for its own
 * context; when another thread's enable DONE overwrote it, the teardown timed out after 2 s and requested a GT
 * reset, and the resets could cascade until the device was declared wedged.
 *
 * Every thread owns an fd and a noop batch and repeats: create queue, submit, wait for the seqno, destroy.
 * The test fails if any step fails or the GT reset count (IEGD_IOCTL_GET_TELEMETRY) rose. On an unfixed driver it
 * failed in every trial on the system it was developed on (the trigger is a race, so that is not guaranteed); on a
 * fixed one any reset is a regression. Teardown is asynchronous, so it waits before the final read; see
 * STRESS_SETTLE_S for why that is long enough.
 *
 * SUBTESTS
 *   subtest_01_concurrent_create_submit_destroy
 */

#include "core_exec_common.h"
#include "iegd_ioctl.h"

#include <pthread.h>
#include <sys/ioctl.h>
#include <time.h>

#define STRESS_THREADS 16
#define STRESS_ITERATIONS 100
#define STRESS_WAIT_NS 5000000000LL
/*
 * Destroy is asynchronous, so the threads ending does not mean teardown has finished, and the driver offers no way to
 * ask. What this test guards is a lost SCHED_CONTEXT_MODE_DONE. That needs an enable DONE in flight to overwrite the
 * one a destroy waits for, so it can only happen while the threads are still submitting; the waiter then gives up after
 * the driver's 2 s SCHED_DONE bound and requests a reset. On an unfixed driver that reset came 2.04 s after the run
 * started, about 1.7 s after the threads ended, in 5 of 5 trials. Waiting 5 s covers that bound with a margin.
 */
#define STRESS_SETTLE_S 5

struct stress_worker
{
	pthread_t thread;
	int result; /* written by the worker, read after pthread_join() */
};

/** Create a queue, run the noop batch on it, wait for it, destroy the queue. */
static int stress_cycle(int fd, const struct iegd_alloc_gpuvm *bb)
{
	struct iegd_wait_seqno wait = {0};
	uint64_t seqno = 0;
	uint32_t eq_id = 0;
	int ret = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_id);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	ret = exec_submit_noop(fd, eq_id, bb, &seqno);
	if (ret == IEGD_IGT_RESULT_SUCCESS) {
		wait.exec_queue_id = eq_id;
		wait.seqno = (u32)seqno;
		wait.timeout_ns = STRESS_WAIT_NS;
		if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
			ret = IEGD_IGT_RESULT_FAIL;
		}
	}
	return exec_err_combine(ret, exec_destroy_queue(fd, eq_id));
}

static void *stress_worker_fn(void *arg)
{
	struct stress_worker *w = arg;
	struct iegd_alloc_gpuvm bb;
	int fd = iegd_igt_open_device();

	w->result = IEGD_IGT_RESULT_FAIL;
	if (fd < 0) {
		return NULL;
	}
	if (exec_setup_noop_bb(fd, &bb) == IEGD_IGT_RESULT_SUCCESS) {
		w->result = IEGD_IGT_RESULT_SUCCESS;
		for (int i = 0; i < STRESS_ITERATIONS && w->result == IEGD_IGT_RESULT_SUCCESS; i++) {
			w->result = stress_cycle(fd, &bb);
		}
		(void)exec_free_gpuvm(fd, bb.handle);
	}
	iegd_igt_close_device(fd);
	return NULL;
}

/**
 * @brief Many threads create, submit to and destroy queues at once; no GT reset may result.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_concurrent_create_submit_destroy(void)
{
	struct stress_worker workers[STRESS_THREADS] = {0};
	struct iegd_telemetry_snapshot_user before = {0};
	struct iegd_telemetry_snapshot_user after = {0};
	const struct timespec settle = {.tv_sec = STRESS_SETTLE_S};
	int started = 0;
	int failed = 0;
	int fd = -1;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	if (ioctl(fd, IEGD_IOCTL_GET_TELEMETRY, &before) < 0) {
		int err = errno;

		iegd_igt_close_device(fd);
		if (err == ENOTTY) {
			IEGD_IGT_SKIP("GET_TELEMETRY unavailable, so the GT reset count cannot be read");
		}
		IEGD_IGT_FAIL("GET_TELEMETRY failed: %s", iegd_igt_strerr(err));
	}

	for (int i = 0; i < STRESS_THREADS; i++) {
		if (pthread_create(&workers[i].thread, NULL, stress_worker_fn, &workers[i]) != 0) {
			break;
		}
		started++;
	}
	for (int i = 0; i < started; i++) {
		(void)pthread_join(workers[i].thread, NULL);
		failed += workers[i].result != IEGD_IGT_RESULT_SUCCESS;
	}

	(void)nanosleep(&settle, NULL);
	if (ioctl(fd, IEGD_IOCTL_GET_TELEMETRY, &after) < 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("GET_TELEMETRY failed after the run: %s", iegd_igt_strerr(errno));
	}
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT_EQ(started, STRESS_THREADS, "only %d of %d threads started", started, STRESS_THREADS);
	IEGD_IGT_ASSERT_EQ(failed, 0, "%d of %d threads hit a failed create/submit/wait/destroy", failed, STRESS_THREADS);
	IEGD_IGT_ASSERT_EQ(after.reset_count, before.reset_count, "GT reset count rose from %u to %u during teardown",
					   before.reset_count, after.reset_count);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_concurrent_create_submit_destroy",
			.description = "Concurrent queue create/submit/destroy causes no GT reset",
			.run = subtest_01_concurrent_create_submit_destroy,
		},
	};

	return iegd_igt_main("exec_queue_destroy_stress", "Stress test for concurrent exec queue teardown", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
