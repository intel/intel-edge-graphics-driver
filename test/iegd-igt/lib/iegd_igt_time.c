/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_time.c
 * @brief Implementation of env-seconds parsing and timespec construction helpers.
 */
#include "iegd_igt_time.h"

#include <stdlib.h>

double iegd_igt_env_seconds(const char *name, double fallback)
{
	const char *v = getenv(name); // NOLINT(concurrency-mt-unsafe)
	double s = 0.0;

	if (!v || !*v) {
		return fallback;
	}
	s = strtod(v, NULL);
	return (s < 0.0) ? 0.0 : s;
}

struct timespec iegd_igt_seconds_to_timespec(double seconds)
{
	struct timespec ts;
	time_t sec = 0;
	long nsec = 0;

	if (seconds <= 0.0) {
		ts.tv_sec = 0;
		ts.tv_nsec = 0;
		return ts;
	}

	sec = (time_t)seconds;
	nsec = (long)((seconds - (double)sec) * 1e9);

	if (nsec >= 1000000000L) {
		sec += 1;
		nsec -= 1000000000L;
	}
	ts.tv_sec = sec;
	ts.tv_nsec = nsec;
	return ts;
}
