/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_time.h
 * @brief Env-configurable seconds parsing and timespec construction helpers.
 */
#ifndef IEGD_IGT_TIME_H
#define IEGD_IGT_TIME_H

#include <time.h>

/**
 * @brief Seconds value from an env var, clamped to >= 0.
 * @param name     Env var name (e.g. "IEGD_MODESET_SETTLE")
 * @param fallback Value to use if @p name is unset or empty
 * @return parsed seconds, or @p fallback if unset/empty; never negative
 */
double iegd_igt_env_seconds(const char *name, double fallback);

/**
 * @brief Build a normalized struct timespec from a seconds value.
 *
 * Splits @p seconds into whole seconds and a nanosecond remainder. The
 * remainder is normalized into [0, 1e9) so the result is always valid input
 * for nanosleep(), even if the fractional multiply rounds up to 1e9.
 *
 * @param seconds Duration in seconds (fractional part becomes tv_nsec)
 * @return populated struct timespec
 */
struct timespec iegd_igt_seconds_to_timespec(double seconds);

#endif /* IEGD_IGT_TIME_H */
