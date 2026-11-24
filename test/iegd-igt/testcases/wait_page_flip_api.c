/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * @file wait_page_flip_api.c
 * @brief API contract tests for IEGD_IOCTL_WAIT_PAGE_FLIP.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                             | Verifies                              |
 * |----|-----|---------------------------------------------------|---------------------------------------|
 * | 01 | P2  | subtest_01_wait_page_flip_pipe_boundary           | pipe>IEGD_MAX_PIPE->EINVAL; ==MAX ok  |
 * | 02 | P2  | subtest_02_wait_page_flip_null_user_buf           | NULL ioctl buf -> EFAULT              |
 * | 03 | P1  | subtest_03_wait_page_flip_query_and_block_pipe0   | QUERY no-block+seq writeback; block TMO |
 * | 04 | P2  | subtest_04_wait_page_flip_sequence_nondecreasing  | sequence non-decreasing across QUERY  |
 * | 05 | P2  | subtest_05_wait_page_flip_invalid_flags           | flags & ~QUERY -> EINVAL              |
 * | 06 | P2  | subtest_06_wait_page_flip_all_pipes_query         | QUERY on every valid pipe succeeds    |
 * | 07 | P2  | subtest_07_wait_page_flip_concurrent_query        | concurrent QUERY is safe (stress)     |
 * | 08 | P1  | subtest_08_wait_page_flip_end_to_end_flip         | full pipeline: draw->flip->wait->readback |
 * | 09 | P1  | subtest_09_wait_page_flip_wakes_parked_waiter     | flip wakes a cross-thread blocking waiter |
 * | 10 | P2  | subtest_10_wait_page_flip_invalid_display_name    | invalid name -> EINVAL, no pipe fallback  |
 *
 * The driver (ial/iegd_ioctl.c) validates flags then pipe, and the QUERY path is
 * a lockless read of the per-pipe completed_seq with no display-active check — so
 * QUERY succeeds for any valid pipe regardless of connected hardware. The
 * blocking path (flags==0) waits on the pipe's vblank queue with a ~50 ms driver
 * timeout, or returns early once a PAGE_FLIP advances completed_seq.
 *
 * Subtests 01-07 cover the ioctl's argument and concurrency contract. Subtest 08
 * is the sole end-to-end pipeline test (bring-up -> draw -> flip -> wait ->
 * readback). Display bring-up is load-time only (module reload with display
 * params); there is no runtime INIT_DISPLAY ioctl.
 */

#include "../lib/iegd_igt_core.h"
#include "../lib/iegd_igt_display.h"
#include "../lib/iegd_igt_lib.h"
#include "iegd_ioctl.h"
#include "test/iegd_tiles_helper.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>

/* Concurrent-query stress dimensions. */
#define WAIT_PF_STRESS_THREADS 8
#define WAIT_PF_STRESS_ITERS 200

/* Bounds (ms) for the flags==0 blocking path: the driver waits ~50 ms, so a
 * timeout must take at least most of that (catches "returned instantly without
 * waiting") and must not run away (catches a broken/ignored timeout). */
#define WAIT_PF_BLOCK_MIN_MS 40
#define WAIT_PF_BLOCK_MAX_MS 5000

/* Elapsed wall-clock milliseconds between two CLOCK_MONOTONIC samples.
 * Normalise the nanosecond borrow so end->tv_nsec < start->tv_nsec does not
 * yield a negative/off-by-1000ms result. */
static long elapsed_ms(const struct timespec *start, const struct timespec *end)
{
	time_t sec = end->tv_sec - start->tv_sec;
	long nsec = end->tv_nsec - start->tv_nsec;

	if (nsec < 0) {
		sec -= 1;
		nsec += 1000000000L;
	}
	return (long)sec * 1000L + nsec / 1000000L;
}

/* subtest_09 wake path: the main thread issues the flip this long after the
 * worker starts, so the worker is parked in the blocking wait before the flip
 * lands (proving it takes the ISR-wakeup path, not the already-satisfied one).
 * The overall deadline bounds how long the worker retries the 50 ms driver wait
 * across successive vblanks. */
#define WAIT_PF_WAKE_DELAY_MS 30
#define WAIT_PF_WAKE_DEADLINE_MS 3000

/* End-to-end pipeline geometry: a 256x64 region spans several X-tile and Tile4
 * columns/rows, so the pattern crosses tile boundaries where a detiler offset
 * bug would surface in the readback. It fits inside any supported mode. */
#define WAIT_PF_E2E_W 256U
#define WAIT_PF_E2E_H 64U

/* Per-pixel value that is unique and non-uniform, so a byte-exact readback
 * detects any positional or swizzle error. XRGB8888: the top byte is undefined
 * on scanout, hence the 0x00FFFFFF mask. */
static uint32_t wait_pf_pattern(uint32_t x, uint32_t y)
{
	return 0x00FFFFFFU & (((x * 2654435761U) ^ (y * 40503U)) | 1U);
}

/* Write the WAIT_PF_E2E_W x WAIT_PF_E2E_H pattern into a scanout mapping via the
 * tiling-aware accessor, read it back, and return the mismatch count — proving
 * the tiled CPU write is correct before the buffer is scanned out. */
static unsigned long wait_pf_draw_and_verify(void *map, uint32_t stride, uint32_t tiling)
{
	unsigned long mismatch = 0;
	uint32_t y = 0;

	for (y = 0; y < WAIT_PF_E2E_H; y++) {
		uint32_t x = 0;

		for (x = 0; x < WAIT_PF_E2E_W; x++) {
			put_pixel(map, x, y, stride, tiling, wait_pf_pattern(x, y));
		}
	}
	for (y = 0; y < WAIT_PF_E2E_H; y++) {
		uint32_t x = 0;

		for (x = 0; x < WAIT_PF_E2E_W; x++) {
			if ((get_pixel(map, x, y, stride, tiling) & 0x00FFFFFFU) != wait_pf_pattern(x, y)) {
				mismatch++;
			}
		}
	}
	return mismatch;
}

/**
 * @brief Validate both sides of the pipe range check.
 *
 * pipe > IEGD_MAX_PIPE must return EINVAL; pipe == IEGD_MAX_PIPE must be
 * accepted. Covering both edges catches an off-by-one (>= vs >) in the driver.
 * The valid QUERY reads completed_seq and has no hardware dependency, so it must
 * succeed outright — there is no no-display skip.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_wait_page_flip_pipe_boundary(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_page_flip_wait too_big = {
		.pipe = IEGD_MAX_PIPE + 1,
		.flags = IEGD_PAGE_FLIP_QUERY,
		.sequence = 0,
	};
	struct iegd_page_flip_wait max_valid = {
		.pipe = IEGD_MAX_PIPE,
		.flags = IEGD_PAGE_FLIP_QUERY,
		.sequence = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Just past the top: must be rejected with EINVAL. */
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &too_big);
	saved_errno = errno;
	if (ret < 0 && saved_errno == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected WAIT_PAGE_FLIP to fail with pipe=%u, got ret=%d", IEGD_MAX_PIPE + 1, ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for pipe out-of-range, got errno=%d", saved_errno);
	iegd_igt_info("pipe=%u correctly rejected with EINVAL", IEGD_MAX_PIPE + 1);

	/* At the top: must be accepted (QUERY is a non-blocking read). */
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &max_valid);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret == 0, "expected pipe=%u (== IEGD_MAX_PIPE) QUERY to succeed, got errno=%d", IEGD_MAX_PIPE,
					saved_errno);
	iegd_igt_info("pipe=%u (== IEGD_MAX_PIPE) correctly accepted", IEGD_MAX_PIPE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_WAIT_PAGE_FLIP must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_wait_page_flip_null_user_buf(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_WAIT_PAGE_FLIP correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief An invalid explicit display name must not fall back to a valid pipe.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_10_wait_page_flip_invalid_display_name(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_page_flip_wait wait_page_flip = {
		.pipe = 0,
		.display_name = "invalid-display",
		.flags = IEGD_PAGE_FLIP_QUERY,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait_page_flip);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected invalid display name to fail, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for invalid display name, got errno=%d", saved_errno);

	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief QUERY (non-blocking) and flags==0 (blocking) paths on pipe=0.
 *
 * Verifies four contract points on one fd:
 *   1. QUERY overwrites the caller's input sequence with completed_seq (it never
 *      blocks or compares against the input).
 *   2. flags==0 with an unreachable target and no pending flip blocks on the
 *      vblank queue and returns ETIMEDOUT after the driver's ~50 ms timeout.
 *   3. the timeout actually waits (elapsed is within a sane window), so a driver
 *      that returned ETIMEDOUT without blocking would be caught.
 *   4. sequence is written back even on the timeout path.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_wait_page_flip_query_and_block_pipe0(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	/* Sentinel input: QUERY must overwrite it, not honour it. */
	struct iegd_page_flip_wait pfw = {
		.pipe = 0,
		.flags = IEGD_PAGE_FLIP_QUERY,
		.sequence = 0xDEADBEEFULL,
	};
	u64 query_seq = 0;
	struct timespec start;
	struct timespec end;
	long block_ms = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw);
	saved_errno = errno;
	if (ret != 0) {
		iegd_igt_close_device(fd);
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
		IEGD_IGT_FAIL("WAIT_PAGE_FLIP QUERY failed: errno=%d", saved_errno);
	}
	IEGD_IGT_ASSERT(pfw.sequence != 0xDEADBEEFULL,
					"QUERY must overwrite the caller's input sequence with completed_seq, got 0x%" PRIx64,
					pfw.sequence);
	query_seq = pfw.sequence;
	iegd_igt_info("WAIT_PAGE_FLIP QUERY succeeded; sequence=%" PRIu64, query_seq);

	/* Blocking path: wait past an unreachable target with no flip queued -> ETIMEDOUT. */
	pfw.flags = 0;
	pfw.sequence = query_seq + 1000; /* target completed_seq cannot reach */
	clock_gettime(CLOCK_MONOTONIC, &start);
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw);
	saved_errno = errno;
	clock_gettime(CLOCK_MONOTONIC, &end);
	iegd_igt_close_device(fd);

	if (ret == 0) {
		/* A real vblank advanced completed_seq past the target: legal, not the path under test. */
		iegd_igt_info("blocking WAIT_PAGE_FLIP completed (vblank advanced); sequence=%" PRIu64, pfw.sequence);
		return IEGD_IGT_RESULT_SUCCESS;
	}
	if (saved_errno == EINTR) {
		IEGD_IGT_SKIP("blocking wait interrupted by signal (ERESTARTSYS)");
	}
	IEGD_IGT_ASSERT_EQ(saved_errno, ETIMEDOUT, "expected ETIMEDOUT on blocking wait with no vblank, got errno=%d",
					   saved_errno);

	/* The timeout must reflect a real wait, not an instant return. */
	block_ms = elapsed_ms(&start, &end);
	IEGD_IGT_ASSERT(block_ms >= WAIT_PF_BLOCK_MIN_MS && block_ms <= WAIT_PF_BLOCK_MAX_MS,
					"blocking wait took %ldms, expected %d..%dms (driver timeout is ~50ms)", block_ms,
					WAIT_PF_BLOCK_MIN_MS, WAIT_PF_BLOCK_MAX_MS);

	/* completed_seq is written back even on the timeout path. */
	IEGD_IGT_ASSERT(pfw.sequence >= query_seq,
					"sequence must be written back on timeout and be non-decreasing: query=%" PRIu64 " block=%" PRIu64,
					query_seq, pfw.sequence);

	iegd_igt_info("blocking WAIT_PAGE_FLIP timed out after %ldms as expected; sequence written back=%" PRIu64, block_ms,
				  pfw.sequence);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_page_flip_wait.sequence must be non-decreasing across consecutive QUERY calls.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_wait_page_flip_sequence_nondecreasing(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_page_flip_wait q1 = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
	struct iegd_page_flip_wait q2 = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &q1);
	saved_errno = errno;
	if (ret != 0) {
		iegd_igt_close_device(fd);
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
		IEGD_IGT_FAIL("first QUERY failed: errno=%d", saved_errno);
	}

	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &q2);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret == 0, "second QUERY failed: errno=%d", saved_errno);
	IEGD_IGT_ASSERT(q2.sequence >= q1.sequence, "sequence must be non-decreasing: q1=%" PRIu64 " q2=%" PRIu64,
					q1.sequence, q2.sequence);

	iegd_igt_info("sequence counter is non-decreasing: %" PRIu64 " -> %" PRIu64, q1.sequence, q2.sequence);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Undefined bits in flags must be rejected with EINVAL.
 *
 * The driver enforces (flags & ~IEGD_PAGE_FLIP_QUERY) == 0. Sweep a lone
 * undefined bit, a valid|undefined mix, and a high bit so a broken mask cannot
 * slip through. pipe=0 keeps flags the sole invalid input.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_wait_page_flip_invalid_flags(void)
{
	int fd = 0;
	static const u32 bad_flags[] = {
		(1U << 1),						  /* lone undefined bit */
		IEGD_PAGE_FLIP_QUERY | (1U << 1), /* valid bit | undefined bit */
		(1U << 31),						  /* high undefined bit */
	};
	size_t i = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); i++) {
		struct iegd_page_flip_wait pfw = {
			.pipe = 0,
			.flags = bad_flags[i],
			.sequence = 0,
		};
		int ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw);
		int saved_errno = errno;

		if (ret < 0 && saved_errno == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
		if (ret >= 0 || saved_errno != EINVAL) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("expected EINVAL for flags=0x%x, got ret=%d errno=%d", bad_flags[i], ret, saved_errno);
		}
		iegd_igt_info("flags=0x%x (undefined bits) correctly rejected with EINVAL", bad_flags[i]);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief QUERY succeeds on every valid pipe (0 .. IEGD_MAX_PIPE).
 *
 * subtest_01 only probes the extremes; this walks the full valid range so a pipe
 * mid-range that the driver mis-indexes (e.g. a per-pipe array sized wrong) is
 * caught. Every pipe's QUERY must succeed and write back a sequence.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_wait_page_flip_all_pipes_query(void)
{
	int fd = 0;
	u32 pipe = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (pipe = 0; pipe <= IEGD_MAX_PIPE; pipe++) {
		struct iegd_page_flip_wait pfw = {.pipe = pipe, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
		int ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw);
		int saved_errno = errno;

		if (ret < 0 && saved_errno == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
		if (ret != 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("QUERY on valid pipe=%u failed: errno=%d", pipe, saved_errno);
		}
		iegd_igt_info("pipe=%u QUERY ok; sequence=%" PRIu64, pipe, pfw.sequence);
	}

	iegd_igt_close_device(fd);
	iegd_igt_info("QUERY succeeded on all %u valid pipe(s)", IEGD_MAX_PIPE + 1);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* Per-thread state for the concurrent-query stress subtest. */
struct query_worker
{
	int fd;
	u32 pipe;
	int iters;
	int failed_errno; /* first failing errno, or 0 if all succeeded */
	u64 last_seq;	  /* last completed_seq this thread observed */
};

static void *query_worker_fn(void *arg)
{
	struct query_worker *w = arg;
	int i = 0;

	for (i = 0; i < w->iters; i++) {
		struct iegd_page_flip_wait pfw = {.pipe = w->pipe, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};

		if (ioctl(w->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw) != 0) {
			w->failed_errno = errno ? errno : -1;
			return NULL;
		}
		w->last_seq = pfw.sequence;
	}
	return NULL;
}

/**
 * @brief Stress: many threads issue QUERY on the same fd concurrently.
 *
 * QUERY is a lockless read of the per-pipe completed_seq. Hammering it from
 * several threads on a shared fd exercises the read path for crashes or error
 * returns under contention; every query on a valid pipe must succeed.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_07_wait_page_flip_concurrent_query(void)
{
	int fd = 0;
	pthread_t threads[WAIT_PF_STRESS_THREADS];
	struct query_worker workers[WAIT_PF_STRESS_THREADS];
	int started = 0;
	int i = 0;
	int result = IEGD_IGT_RESULT_SUCCESS;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Probe once so an absent ioctl SKIPs cleanly before spawning threads. */
	{
		struct iegd_page_flip_wait probe = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};

		if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &probe) != 0 && errno == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
	}

	for (i = 0; i < WAIT_PF_STRESS_THREADS; i++) {
		workers[i].fd = fd;
		workers[i].pipe = (u32)i % (IEGD_MAX_PIPE + 1); /* spread across valid pipes */
		workers[i].iters = WAIT_PF_STRESS_ITERS;
		workers[i].failed_errno = 0;
		workers[i].last_seq = 0;
		if (pthread_create(&threads[i], NULL, query_worker_fn, &workers[i]) != 0) {
			break; /* join whatever started, then report setup failure */
		}
		started++;
	}

	for (i = 0; i < started; i++) {
		pthread_join(threads[i], NULL);
	}

	if (started == 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("could not create stress threads");
	}

	for (i = 0; i < started; i++) {
		if (workers[i].failed_errno != 0) {
			result = IEGD_IGT_RESULT_FAIL;
			iegd_igt_warn("thread %d (pipe=%u) had a failing QUERY: errno=%d", i, workers[i].pipe,
						  workers[i].failed_errno);
		}
	}

	iegd_igt_close_device(fd);

	if (result != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("concurrent QUERY produced failures across %d thread(s)", started);
	}

	iegd_igt_info("concurrent QUERY safe: %d threads x %d iters all succeeded", started, WAIT_PF_STRESS_ITERS);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief End-to-end present pipeline: bring-up, draw, flip, blocking wait, readback.
 *
 * Steps: load-time bring-up on pipe 0 -> GET_DISPLAY_INFO -> ALLOC_GPUVM(SCANOUT) +
 * mmap + draw/verify -> QUERY completed_seq -> PAGE_FLIP -> blocking
 * WAIT_PAGE_FLIP, which must return 0 with an advanced sequence, not ETIMEDOUT.
 *
 * Requires a connected display and CAP_SYS_MODULE; SKIPs otherwise.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_08_wait_page_flip_end_to_end_flip(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	struct iegd_igt_display_cfg cfg = {0};
	struct iegd_display_info info = {0};
	struct iegd_alloc_gpuvm gpuvm = {0};
	struct iegd_page_flip flip = {0};
	struct iegd_page_flip_wait pfw = {0};
	void *map = MAP_FAILED;
	unsigned long mismatch = 0;
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	u64 pre_seq = 0;

	/* Use the raw enumerator (not iegd_igt_connected_displays, which synthesises a
	 * default HDMI:0 entry): a real flip needs an actually declared display, so 0
	 * declared must make this SKIP reachable. */
	count = iegd_igt_enumerate_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	if (count <= 0) {
		IEGD_IGT_SKIP("no connected display declared — cannot drive a real flip to advance completed_seq");
	}

	/* Bring up the first connected display on pipe 0 at a supported mode via a
	 * load-time module reload (there is no runtime INIT_DISPLAY ioctl). */
	cfg.width = 1920;
	cfg.height = 1080;
	cfg.port = displays[0].port;
	cfg.pipe = 0;
	cfg.proto = displays[0].proto;
	cfg.fb_tiling = 2;
	cfg.refresh = 60;

	ret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return ret;
	}

	/* Real scanout geometry: PAGE_FLIP requires the GPUVM stride/tiling to match. */
	if (iegd_igt_get_first_display(fd, &info) != 0) {
		saved_errno = errno;
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("GET_DISPLAY_INFO unavailable after bring-up (errno=%d)", saved_errno);
	}
	IEGD_IGT_ASSERT(info.width >= WAIT_PF_E2E_W && info.height >= WAIT_PF_E2E_H,
					"display %ux%u smaller than the %ux%u test pattern", info.width, info.height, WAIT_PF_E2E_W,
					WAIT_PF_E2E_H);

	/* Allocate a scanout GPUVM sized to the reported geometry. Compute in 64-bit so
	 * the u32 stride*height cannot wrap before assignment to the u32 gpuvm.size. */
	u64 sz64 = (u64)info.stride * (u64)info.height;
	IEGD_IGT_ASSERT(sz64 <= UINT32_MAX, "scanout size overflow: stride=%u height=%u", info.stride, info.height);
	gpuvm.size = (u32)sz64;
	gpuvm.flags = IEGD_ALLOC_SCANOUT;
	snprintf(gpuvm.display_name, sizeof(gpuvm.display_name), "%s", info.display_name);
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm) != 0) {
		saved_errno = errno;
		iegd_igt_close_device(fd);
		if (saved_errno == EACCES) {
			IEGD_IGT_SKIP("fd is not the scanout owner; cannot allocate a scanout GPUVM");
		}
		if (saved_errno == ENOTTY || saved_errno == ENODEV) {
			IEGD_IGT_SKIP("scanout allocation unavailable (errno=%d)", saved_errno);
		}
		IEGD_IGT_FAIL("ALLOC_GPUVM(SCANOUT) failed: errno=%d", saved_errno);
	}

	map = mmap(NULL, gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm.handle);
	if (map == MAP_FAILED) {
		saved_errno = errno;
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("cannot mmap scanout GPUVM to paint it (errno=%d)", saved_errno);
	}

	/* Draw the pattern and prove the tiled write landed before scanning it out. */
	mismatch = wait_pf_draw_and_verify(map, info.stride, info.tiling);
	if (mismatch != 0) {
		(void)munmap(map, gpuvm.size);
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("scanout readback mismatched in %lu pixel(s) — tiling=%u write is wrong", mismatch, info.tiling);
	}

	/* Snapshot completed_seq before the flip. */
	pfw.pipe = 0;
	pfw.flags = IEGD_PAGE_FLIP_QUERY;
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw) != 0) {
		saved_errno = errno;
		(void)munmap(map, gpuvm.size);
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("pre-flip QUERY failed: errno=%d", saved_errno);
	}
	pre_seq = pfw.sequence;

	/* Present the drawn buffer; it latches at the next vblank. EBUSY means a
	 * prior flip is still pending, so this one was not queued — without a queued
	 * flip there is nothing for the blocking wait below to observe, so SKIP
	 * rather than fail on the (legitimate) absence of a completion. */
	flip.handle = gpuvm.handle;
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) != 0) {
		saved_errno = errno;
		(void)munmap(map, gpuvm.size);
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_close_device(fd);
		if (saved_errno == EBUSY) {
			IEGD_IGT_SKIP("PAGE_FLIP returned EBUSY (prior flip still pending); no flip to wait on this cycle");
		}
		IEGD_IGT_FAIL("PAGE_FLIP of the drawn scanout buffer failed: errno=%d", saved_errno);
	}

	/* Blocking wait on the pre-flip sequence: a completed flip must advance
	 * completed_seq past it, so this returns 0 rather than ETIMEDOUT. */
	pfw.pipe = 0;
	pfw.flags = 0;
	pfw.sequence = pre_seq;
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw);
	saved_errno = errno;

	/* Content on the glass is now this buffer; confirm it survived the flip. */
	if (ret == 0) {
		mismatch = wait_pf_draw_and_verify(map, info.stride, info.tiling);
	}
	(void)munmap(map, gpuvm.size);
	(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
	iegd_igt_close_device(fd);

	if (ret != 0 && saved_errno == EINTR) {
		IEGD_IGT_SKIP("blocking wait interrupted by signal (ERESTARTSYS)");
	}
	IEGD_IGT_ASSERT(ret == 0, "blocking WAIT_PAGE_FLIP did not unblock after a real flip (errno=%d)", saved_errno);
	IEGD_IGT_ASSERT(pfw.sequence > pre_seq,
					"a completed flip must advance completed_seq: pre=%" PRIu64 " post=%" PRIu64, pre_seq,
					pfw.sequence);
	IEGD_IGT_ASSERT(mismatch == 0, "scanned-out buffer corrupted in %lu pixel(s) after flip", mismatch);

	iegd_igt_info("end-to-end present verified: drew %ux%u, flip advanced completed_seq %" PRIu64 " -> %" PRIu64
				  ", scanout content intact",
				  WAIT_PF_E2E_W, WAIT_PF_E2E_H, pre_seq, pfw.sequence);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* Shared state for the subtest_09 parked waiter. */
struct wake_waiter
{
	u64 target;	  /* block until completed_seq > target */
	u64 woke_seq; /* [out] completed_seq observed on wake */
	long wait_ms; /* [out] wall-clock time parked before returning */
	int ret;	  /* [out] final ioctl return (0 = woken) */
	int err;	  /* [out] errno when ret != 0 */
};

/*
 * Worker thread: park in the blocking WAIT_PAGE_FLIP until a flip issued by the
 * main thread advances completed_seq. completed_seq only moves on flip
 * completion (a bare vblank does not advance it — see subtest_03), so any return
 * of 0 here is an ISR wakeup, not a spurious one. The driver caps each wait at
 * ~50 ms, so retry across the deadline in case the flip lands after the first
 * window.
 */
static void *wake_waiter_fn(void *arg)
{
	struct wake_waiter *w = arg;
	struct iegd_page_flip_wait pfw = {.pipe = 0, .flags = 0};
	struct timespec start;
	struct timespec now;
	int fd = iegd_igt_open_device();

	if (fd < 0) {
		w->ret = -1;
		w->err = errno;
		return NULL;
	}

	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		pfw.sequence = w->target;
		w->ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw);
		w->err = (w->ret != 0) ? errno : 0;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (w->ret == 0 || w->err == EINTR) {
			break; /* woken by the flip, or interrupted by a signal */
		}
	} while (elapsed_ms(&start, &now) < WAIT_PF_WAKE_DEADLINE_MS); /* else: keep waiting past the ~50ms cap */

	w->woke_seq = pfw.sequence;
	w->wait_ms = elapsed_ms(&start, &now);
	iegd_igt_close_device(fd);
	return NULL;
}

/**
 * @brief A flip from one thread wakes a blocking WAIT_PAGE_FLIP parked on another.
 *
 * Exercises the ISR wakeup path (ial/iegd_ioctl.c:
 * oal_wait_event_interruptible_timeout on the pipe wq): a worker thread parks
 * on the current sequence, then the main thread flips and must wake it with an
 * advanced sequence.
 *
 * Requires a connected display; SKIPs otherwise.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_09_wait_page_flip_wakes_parked_waiter(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	struct iegd_igt_display_cfg cfg = {0};
	struct iegd_display_info info = {0};
	struct iegd_alloc_gpuvm gpuvm = {0};
	struct iegd_page_flip flip = {0};
	struct iegd_page_flip_wait pfw = {0};
	struct wake_waiter w = {0};
	struct timespec req = {.tv_sec = 0, .tv_nsec = (long)WAIT_PF_WAKE_DELAY_MS * 1000000L};
	pthread_t tid = 0;
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	/* Use the raw enumerator (not iegd_igt_connected_displays, which synthesises a
	 * default HDMI:0 entry): waking a parked waiter needs an actually declared
	 * display, so 0 declared must make this SKIP reachable. */
	count = iegd_igt_enumerate_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	if (count <= 0) {
		IEGD_IGT_SKIP("no connected display declared — cannot flip to wake a parked waiter");
	}

	cfg.width = 1920;
	cfg.height = 1080;
	cfg.port = displays[0].port;
	cfg.pipe = 0;
	cfg.proto = displays[0].proto;
	cfg.fb_tiling = 2;
	cfg.refresh = 60;

	ret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return ret;
	}

	if (iegd_igt_get_first_display(fd, &info) != 0) {
		saved_errno = errno;
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("GET_DISPLAY_INFO unavailable after bring-up (errno=%d)", saved_errno);
	}

	/* Allocate the scanout the flip will present; content is irrelevant here.
	 * Compute in 64-bit so the u32 stride*height cannot wrap before assignment. */
	u64 sz64 = (u64)info.stride * (u64)info.height;
	IEGD_IGT_ASSERT(sz64 <= UINT32_MAX, "scanout size overflow: stride=%u height=%u", info.stride, info.height);
	gpuvm.size = (u32)sz64;
	gpuvm.flags = IEGD_ALLOC_SCANOUT;
	snprintf(gpuvm.display_name, sizeof(gpuvm.display_name), "%s", info.display_name);
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm) != 0) {
		saved_errno = errno;
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		if (saved_errno == EACCES) {
			IEGD_IGT_SKIP("fd is not the scanout owner; cannot allocate a scanout GPUVM");
		}
		if (saved_errno == ENOTTY || saved_errno == ENODEV) {
			IEGD_IGT_SKIP("scanout allocation unavailable (errno=%d)", saved_errno);
		}
		IEGD_IGT_FAIL("ALLOC_GPUVM(SCANOUT) failed: errno=%d", saved_errno);
	}

	/* Snapshot completed_seq; the waiter parks on exactly this value. */
	pfw.pipe = 0;
	pfw.flags = IEGD_PAGE_FLIP_QUERY;
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &pfw) != 0) {
		saved_errno = errno;
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("pre-flip QUERY failed: errno=%d", saved_errno);
	}
	w.target = pfw.sequence;

	if (pthread_create(&tid, NULL, wake_waiter_fn, &w) != 0) {
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("could not create waiter thread (errno=%d)", errno);
	}

	/* Let the waiter park in the blocking wait before the flip lands. */
	(void)nanosleep(&req, NULL);

	flip.handle = gpuvm.handle;
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) != 0) {
		saved_errno = errno;
		(void)pthread_join(tid, NULL);
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		/* EBUSY means the wake flip was not queued (a prior flip is still
		 * pending), so the parked waiter has nothing to wake it — SKIP rather
		 * than fail the wake assertion for a flip that never happened. */
		if (saved_errno == EBUSY) {
			IEGD_IGT_SKIP("PAGE_FLIP to wake the waiter returned EBUSY (prior flip still pending)");
		}
		IEGD_IGT_FAIL("PAGE_FLIP to wake the waiter failed: errno=%d", saved_errno);
	}

	(void)pthread_join(tid, NULL);
	(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);

	if (w.ret != 0 && w.err == EINTR) {
		IEGD_IGT_SKIP("parked waiter interrupted by signal (ERESTARTSYS)");
	}
	IEGD_IGT_ASSERT(w.ret == 0, "flip must wake the parked blocking waiter, but it returned errno=%d", w.err);
	IEGD_IGT_ASSERT(w.woke_seq > w.target,
					"waiter must wake with an advanced sequence: parked on %" PRIu64 ", woke at %" PRIu64, w.target,
					w.woke_seq);

	iegd_igt_info("flip woke parked waiter after %ldms: completed_seq %" PRIu64 " -> %" PRIu64, w.wait_ms, w.target,
				  w.woke_seq);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_wait_page_flip_pipe_boundary",
			.description = "pipe>IEGD_MAX_PIPE->EINVAL; pipe==IEGD_MAX_PIPE accepted",
			.run = subtest_01_wait_page_flip_pipe_boundary,
		},
		{
			.name = "subtest_02_wait_page_flip_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_02_wait_page_flip_null_user_buf,
		},
		{
			.name = "subtest_03_wait_page_flip_query_and_block_pipe0",
			.description = "QUERY no-block+seq writeback; flags==0 blocking path times out within bounds",
			.run = subtest_03_wait_page_flip_query_and_block_pipe0,
		},
		{
			.name = "subtest_04_wait_page_flip_sequence_nondecreasing",
			.description = "sequence counter is non-decreasing across queries",
			.run = subtest_04_wait_page_flip_sequence_nondecreasing,
		},
		{
			.name = "subtest_05_wait_page_flip_invalid_flags",
			.description = "flags with undefined bits must return EINVAL",
			.run = subtest_05_wait_page_flip_invalid_flags,
		},
		{
			.name = "subtest_06_wait_page_flip_all_pipes_query",
			.description = "QUERY succeeds on every valid pipe (0..IEGD_MAX_PIPE)",
			.run = subtest_06_wait_page_flip_all_pipes_query,
		},
		{
			.name = "subtest_07_wait_page_flip_concurrent_query",
			.description = "concurrent QUERY from many threads is safe (stress)",
			.run = subtest_07_wait_page_flip_concurrent_query,
		},
		{
			.name = "subtest_08_wait_page_flip_end_to_end_flip",
			.description = "full present pipeline: init->draw->flip->blocking wait->scanout readback",
			.run = subtest_08_wait_page_flip_end_to_end_flip,
		},
		{
			.name = "subtest_09_wait_page_flip_wakes_parked_waiter",
			.description = "a flip wakes a blocking waiter parked in another thread (ISR wakeup path)",
			.run = subtest_09_wait_page_flip_wakes_parked_waiter,
		},
		{
			.name = "subtest_10_wait_page_flip_invalid_display_name",
			.description = "invalid explicit display name must return EINVAL without pipe fallback",
			.run = subtest_10_wait_page_flip_invalid_display_name,
		},
	};

	return iegd_igt_main("wait_page_flip_api", "API contract tests for IEGD_IOCTL_WAIT_PAGE_FLIP", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
