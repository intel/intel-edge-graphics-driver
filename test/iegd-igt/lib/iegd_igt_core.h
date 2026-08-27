/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_core.h
 * @brief Core framework API for IEGD-IGT test binaries.
 *
 * Provides device open/close helpers, diagnostic logging, subtest result
 * codes, the subtest runner, and assertion/require macros used by all
 * test binaries in the iegd-igt suite.
 */
#ifndef IEGD_IGT_CORE_H
#define IEGD_IGT_CORE_H

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include "iegd_types.h"

/**
 * @brief Thread-safe errno-to-string helper.
 *
 * Uses strerror_r() instead of strerror() to satisfy the concurrency-mt-unsafe
 * clang-tidy check.  Two ABI variants exist: the GNU variant (selected by
 * _GNU_SOURCE on glibc) returns a char *, which may not be buf; the POSIX/XSI
 * variant (used by musl and others) returns int and always writes to buf.  The
 * wrapper normalises both to "return buf or the GNU pointer" so callers see a
 * consistent char * result.  The returned pointer is valid for the lifetime of
 * the compound-literal buffer provided by the IEGD_STRERR() macro, i.e. until
 * the end of the enclosing full expression.
 */
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
/* GNU strerror_r() returns char * (may differ from buf for static strings) */
static inline const char *iegd_strerror(int e, char *buf, size_t n) { return strerror_r(e, buf, n); }
#else
/* POSIX strerror_r() returns int; result is always in buf */
static inline const char *iegd_strerror(int e, char *buf, size_t n)
{
	(void)strerror_r(e, buf, n);
	return buf;
}
#endif

/** Drop-in thread-safe replacement for strerror() in diagnostic messages. */
#define IEGD_STRERR(e) iegd_strerror((e), (char[64]){'\0'}, 64U)

/**
 * @brief Kernel log evidence for a display-init testcase.
 */
struct iegd_igt_dmesg
{
	char testcase[64];
	char req[192];
	char line[512];
	int ioctl_status;
	u32 ioctl_width;
	u32 ioctl_height;
	u32 ioctl_stride;
	u32 ioctl_format;
	u32 ioctl_tiling;
	int result;
};

/**
 * @brief Capture the most relevant kernel log lines for a testcase.
 */
int iegd_igt_capture_dmesg(struct iegd_igt_dmesg *d);

/**
 * @brief Check whether captured dmesg evidence contains the expected markers.
 *
 * @param d             Captured dmesg data.
 * @param must_have     Required marker string; may be NULL.
 * @param must_not_have Forbidden marker string; may be NULL.
 * @return IEGD_IGT_RESULT_SUCCESS or IEGD_IGT_RESULT_FAIL.
 */
int iegd_igt_verify_dmesg(const struct iegd_igt_dmesg *d, const char *must_have, const char *must_not_have);

/**
 * @brief Find the most recent kernel log line containing an exact marker.
 *
 * @param marker        Exact substring to search for (e.g. "Pipe 2 enabled successfully").
 * @param line_out      Buffer to receive the matched line; cleared on no match.
 * @param line_out_size Size of @p line_out.
 * @return IEGD_IGT_RESULT_SUCCESS if found, IEGD_IGT_RESULT_FAIL otherwise.
 */
int iegd_igt_dmesg_find(const char *marker, char *line_out, size_t line_out_size);

/**
 * @brief Subtest result codes.
 *
 * Follows IGT convention: 0 = success, 1 = fail, 77 = skip.
 */
enum iegd_igt_result
{
	IEGD_IGT_RESULT_SUCCESS = 0, /**< Subtest passed */
	IEGD_IGT_RESULT_FAIL = 1,	 /**< Subtest failed */
	IEGD_IGT_RESULT_INVALID = 2, /**< Bad arguments or usage error */
	IEGD_IGT_RESULT_SKIP = 77,	 /**< Precondition not met; subtest skipped */
};

/**
 * @brief Descriptor for a single subtest within a test binary.
 */
struct iegd_igt_subtest
{
	const char *name;		 /**< Short unique name (used with --run-subtest) */
	const char *description; /**< Human-readable description (may be NULL) */
	int (*run)(void);		 /**< Subtest entry point; returns iegd_igt_result */
};

/**
 * @brief Get the current IEGD device path.
 *
 * Returns, in priority order:
 *   1. Path set by iegd_igt_set_device_path()
 *   2. IEGD_IGT_DEVICE environment variable
 *   3. The compiled-in default "/dev/iegd"
 *
 * @return Pointer to a null-terminated device path string. Do not free.
 */
const char *iegd_igt_device_path(void);

/**
 * @brief Override the device path used by all ioctl wrappers.
 *
 * @p device_path must remain valid for the lifetime of the test binary.
 * Do not pass a stack buffer or a string that may be freed.
 * Do not call setenv("IEGD_IGT_DEVICE") after calling this function.
 *
 * @param device_path Null-terminated device node path to use
 */
void iegd_igt_set_device_path(const char *device_path);

/**
 * @brief Open the IEGD device node for read/write access.
 * @return File descriptor on success, -1 on failure (errno set)
 */
int iegd_igt_open_device(void);

/**
 * @brief Close a file descriptor returned by iegd_igt_open_device().
 *
 * Safe to call with fd < 0 (no-op).
 *
 * @param fd File descriptor to close
 */
void iegd_igt_close_device(int fd);

/**
 * @brief Open the IEGD device and return a usable fd, or skip/fail.
 *
 * Maps errno to the appropriate subtest result:
 *   - ENOENT, ENODEV, ENXIO, EACCES, EPERM -> SKIP
 *   - Any other open failure -> FAIL
 *
 * Intended to be used only via the @ref IEGD_IGT_REQUIRE_DEVICE macro.
 *
 * @param file   Source file name (for diagnostic messages)
 * @param line   Source line number (for diagnostic messages)
 * @param fd_out Output: valid file descriptor on IEGD_IGT_RESULT_SUCCESS
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_require_device(const char *file, int line, int *fd_out);

/**
 * @brief Print an informational message to stdout.
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
void iegd_igt_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Print a warning message to stderr with "WARNING: " prefix.
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
void iegd_igt_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Print a failure message to stderr with file:line prefix.
 *
 * Intended to be used only via the @ref IEGD_IGT_FAIL macro.
 *
 * @param file Source file name
 * @param line Source line number
 * @param fmt  printf-style format string
 * @param ...  Format arguments
 */
void iegd_igt_failf(const char *file, int line, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/**
 * @brief Print a skip message to stdout with file:line prefix.
 *
 * Intended to be used only via the @ref IEGD_IGT_SKIP macro.
 *
 * @param file Source file name
 * @param line Source line number
 * @param fmt  printf-style format string
 * @param ...  Format arguments
 */
void iegd_igt_skipf(const char *file, int line, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/**
 * @brief Load the testbed config file (GIO-written) into the environment.
 *
 * Reads KEY=VALUE lines from IEGD_IGT_TESTBED_CONFIG (default
 * "testbed/testbed.config") and publishes each with setenv(..., overwrite=0), so
 * the live environment injected by GIO/CI/CLI overrides the file while every
 * test keeps reading config through its existing getenv() calls. A missing file
 * is not an error. Called automatically by iegd_igt_main() at startup.
 */
void iegd_igt_load_testbed(void);

/**
 * @brief Print a skip message tagged with a machine-readable reason code.
 *
 * Intended to be used only via the @ref IEGD_IGT_SKIP_REASON macro. Emits
 * "SKIP [file:line] reason=<CODE>: message" so reports can bucket skips by
 * sub-reason while still sharing exit code 77.
 *
 * @param file   Source file name
 * @param line   Source line number
 * @param reason Short UPPER_SNAKE reason code (no spaces)
 * @param fmt    printf-style format string
 * @param ...    Format arguments
 */
void iegd_igt_skipf_reason(const char *file, int line, const char *reason, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));

/**
 * @brief Print a failure message tagged with a machine-readable reason code.
 *
 * Intended to be used only via the @ref IEGD_IGT_FAIL_REASON macro. Emits
 * "FAIL [file:line] reason=<CODE>: message".
 *
 * @param file   Source file name
 * @param line   Source line number
 * @param reason Short UPPER_SNAKE reason code (no spaces)
 * @param fmt    printf-style format string
 * @param ...    Format arguments
 */
void iegd_igt_failf_reason(const char *file, int line, const char *reason, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));

/**
 * @brief Main entry point for IEGD-IGT test binaries.
 *
 * Parses arguments, selects and runs subtests, and returns an overall result.
 * Supported flags: --list-subtests, --run-subtest NAME, --device PATH, --help.
 * Note: --list-subtests takes priority over --run-subtest when both are given.
 *
 * @param test_name        Binary name for log output (typically argv[0])
 * @param test_description Suite description for log output (may be NULL)
 * @param subtests         Array of subtest descriptors
 * @param subtest_count    Number of entries in @p subtests
 * @param argc             Argument count from main()
 * @param argv             Argument vector from main()
 * @return IEGD_IGT_RESULT_SUCCESS if all ran subtests passed,
 *         IEGD_IGT_RESULT_SKIP    if all ran subtests were skipped,
 *         IEGD_IGT_RESULT_FAIL    if any subtest failed,
 *         IEGD_IGT_RESULT_INVALID on bad arguments
 */
int iegd_igt_main(const char *test_name, const char *test_description, const struct iegd_igt_subtest *subtests,
				  size_t subtest_count, int argc, char **argv);

/**
 * @brief Log a failure message and return @c IEGD_IGT_RESULT_FAIL from the enclosing function.
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
#define IEGD_IGT_FAIL(fmt, ...)                                                                                        \
	do {                                                                                                               \
		iegd_igt_failf(__FILE__, __LINE__, fmt, ##__VA_ARGS__);                                                        \
		return IEGD_IGT_RESULT_FAIL;                                                                                   \
	} while (0)

/**
 * @brief Log a skip message and return @c IEGD_IGT_RESULT_SKIP from the enclosing function.
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
#define IEGD_IGT_SKIP(fmt, ...)                                                                                        \
	do {                                                                                                               \
		iegd_igt_skipf(__FILE__, __LINE__, fmt, ##__VA_ARGS__);                                                        \
		return IEGD_IGT_RESULT_SKIP;                                                                                   \
	} while (0)

/**
 * @brief Skip with a short machine-readable sub-reason code, then return SKIP.
 *
 * Use after actually attempting the operation, when the failure is a dependency
 * condition (not a bug) that should downgrade to a skip. The @p reason token is
 * a stable UPPER_SNAKE classifier a report can bucket on, e.g.:
 *   HW_NOT_CONNECTED      - the monitor is not wired per the bench config
 *   DRIVER_PROTO_DISABLED - the protocol is disabled in the running driver
 *   BUILD_PROTO_DISABLED  - the protocol was compiled out (EOPNOTSUPP)
 *   IOCTL_ABSENT          - the ioctl is not present in this driver (ENOTTY)
 *   VERIFY_MANUAL         - no camera/NUC reachable to confirm the panel
 *
 * @param reason Short UPPER_SNAKE reason code (no spaces)
 * @param fmt    printf-style format string
 * @param ...    Format arguments
 */
#define IEGD_IGT_SKIP_REASON(reason, fmt, ...)                                                                         \
	do {                                                                                                               \
		iegd_igt_skipf_reason(__FILE__, __LINE__, (reason), fmt, ##__VA_ARGS__);                                       \
		return IEGD_IGT_RESULT_SKIP;                                                                                   \
	} while (0)

/**
 * @brief Fail with a short machine-readable sub-reason code, then return FAIL.
 *
 * Use when a genuinely-expected condition did not hold — e.g. a display the
 * bench config declares connected did not come up (reason=DECLARED_HW_DOWN), or
 * a valid request was rejected (reason=VALID_REQUEST_REJECTED).
 *
 * @param reason Short UPPER_SNAKE reason code (no spaces)
 * @param fmt    printf-style format string
 * @param ...    Format arguments
 */
#define IEGD_IGT_FAIL_REASON(reason, fmt, ...)                                                                         \
	do {                                                                                                               \
		iegd_igt_failf_reason(__FILE__, __LINE__, (reason), fmt, ##__VA_ARGS__);                                       \
		return IEGD_IGT_RESULT_FAIL;                                                                                   \
	} while (0)

/**
 * @brief Assert a condition; call @ref IEGD_IGT_FAIL if false.
 * @param cond Condition to evaluate
 * @param fmt  Failure message format string
 * @param ...  Format arguments
 */
#define IEGD_IGT_ASSERT(cond, fmt, ...)                                                                                \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			IEGD_IGT_FAIL(fmt, ##__VA_ARGS__);                                                                         \
		}                                                                                                              \
	} while (0)

/**
 * @brief Assert equality; call @ref IEGD_IGT_FAIL if actual != expected.
 * @param actual    Observed value
 * @param expected  Expected value
 * @param fmt       Failure message format string
 * @param ...       Format arguments
 */
#define IEGD_IGT_ASSERT_EQ(actual, expected, fmt, ...) IEGD_IGT_ASSERT((actual) == (expected), fmt, ##__VA_ARGS__)

/**
 * @brief Assert inequality; call @ref IEGD_IGT_FAIL if actual == not_expected.
 * @param actual        Observed value
 * @param not_expected  Value that must not match
 * @param fmt           Failure message format string
 * @param ...           Format arguments
 */
#define IEGD_IGT_ASSERT_NE(actual, not_expected, fmt, ...)                                                             \
	IEGD_IGT_ASSERT((actual) != (not_expected), fmt, ##__VA_ARGS__)

/**
 * @brief Open the IEGD device into @p fd, or return skip/fail if unavailable.
 *
 * If the device cannot be opened the macro logs the reason and returns from
 * the enclosing function with the appropriate result code.
 *
 * @param fd lvalue (int) to receive the open file descriptor on success
 */
#define IEGD_IGT_REQUIRE_DEVICE(fd)                                                                                    \
	do {                                                                                                               \
		int _req_ret = iegd_igt_require_device(__FILE__, __LINE__, &(fd));                                             \
		if (_req_ret != IEGD_IGT_RESULT_SUCCESS)                                                                       \
			return _req_ret;                                                                                           \
	} while (0)

/**
 * @brief Return a human-readable string for an errno value.
 *
 * Thread-safe wrapper around strerror_r(). Returns a pointer to an
 * internal thread-local static buffer; valid until the next call on the
 * same thread.
 *
 * @param errnum errno value
 * @return Null-terminated error string. Do not free.
 */
const char *iegd_igt_strerr(int errnum);

/**
 * @brief Name of the subtest currently executing (set by the runner).
 *
 * Valid only while a subtest's run() function is on the stack; NULL otherwise.
 * Lets helpers name artifacts (e.g. camera snapshots) after the real subtest
 * rather than a hand-passed string. Do not free.
 *
 * @return The current subtest name, or NULL if none is running.
 */
const char *iegd_igt_current_subtest(void);

#endif /* IEGD_IGT_CORE_H */