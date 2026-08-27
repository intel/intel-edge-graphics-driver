/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Prints the current monotonic time in milliseconds to stdout.
 * Clock selection mirrors igt_gettime() from xe-igt lib/igt_core.c:
 *   CLOCK_MONOTONIC_RAW  (most precise, unaffected by NTP slew)
 *   CLOCK_MONOTONIC_COARSE (fast kernel-cached read)
 *   CLOCK_MONOTONIC        (standard POSIX fallback)
 * Used by run-tests.sh for portable millisecond-resolution timing.
 */

#include <stdio.h>
#include <time.h>

/**
 * @brief Attempt to read the given clock and store the result.
 * @param clk Clock ID to query (e.g. CLOCK_MONOTONIC_RAW)
 * @param ts  Output: timespec populated on success
 * @return 1 on success, 0 if clock_gettime() failed
 */
static int try_gettime(clockid_t clk, struct timespec *ts) { return clock_gettime(clk, ts) == 0; }

/**
 * @brief Print the current monotonic time in milliseconds to stdout.
 *
 * Clock selection order (mirrors igt_gettime() in xe-igt lib/igt_core.c):
 *   1. CLOCK_MONOTONIC_RAW    — most precise; unaffected by NTP slew
 *   2. CLOCK_MONOTONIC_COARSE — fast kernel-cached read
 *   3. CLOCK_MONOTONIC        — standard POSIX fallback
 *
 * Used by run-tests.sh for portable millisecond-resolution per-test timing.
 *
 * @return 0 on success, 1 if all clock_gettime() calls fail
 */
int main(void)
{
	struct timespec ts;
	long long ms;

#ifdef CLOCK_MONOTONIC_RAW
	if (try_gettime(CLOCK_MONOTONIC_RAW, &ts))
		goto done;
#endif
#ifdef CLOCK_MONOTONIC_COARSE
	if (try_gettime(CLOCK_MONOTONIC_COARSE, &ts))
		goto done;
#endif
	if (!try_gettime(CLOCK_MONOTONIC, &ts)) {
		fprintf(stderr, "iegd_igt_gettime: all clock_gettime() calls failed\n");
		return 1;
	}

done:
	ms = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
	printf("%lld\n", ms);
	return 0;
}
