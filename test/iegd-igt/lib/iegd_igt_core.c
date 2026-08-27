/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "iegd_igt_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/utsname.h>
#include <time.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define IEGD_IGT_VERSION "0.1"
#define IEGD_IGT_DEFAULT_DEVICE "/dev/iegd"

/*
 * Testbed config: a single KEY=VALUE file that describes the physical test-bed
 * (which monitors are connected, device node, camera NUC, credentials). The GIO
 * server writes this file; every test reads its values through the same getenv()
 * calls it already uses. Loaded once at startup by iegd_igt_load_testbed(): each
 * key is published with setenv(key, val, 0) so a value ALREADY in the real
 * environment (injected by GIO/CI/CLI) OVERRIDES the file — the file is the
 * default, the live environment wins.
 *
 * The path is fixed (this is the contract with GIO) but can be redirected for
 * dev/test via the IEGD_IGT_TESTBED_CONFIG environment variable.
 */
#ifndef IEGD_IGT_TESTBED_CONFIG
#define IEGD_IGT_TESTBED_CONFIG "testbed/testbed.config"
#endif

static const char *configured_device_path;
/* Name of the subtest currently executing; set by run_subtest() so helpers
 * (e.g. iegd_igt_verify_snapshot) can name artifacts after the real subtest. */
static const char *current_subtest_name;

const char *iegd_igt_current_subtest(void) { return current_subtest_name; }

/**
 * @brief Print a formatted message to a stream with optional prefix.
 * @param stream Output stream (stdout or stderr)
 * @param prefix Optional prefix string (may be NULL)
 * @param fmt printf-style format string
 * @param args va_list of arguments
 */
static void iegd_igt_vprint(FILE *stream, const char *prefix, const char *fmt, va_list args)
{
	if (prefix) {
		fputs(prefix, stream);
	}
	vfprintf(stream, fmt, args);
	fputc('\n', stream);
	fflush(stream);
}

/**
 * @brief Get the current IEGD device path.
 *
 * Returns the configured device path, the IEGD_IGT_DEVICE environment variable,
 * or the default device node path.
 * @return Path to the IEGD device node
 */
const char *iegd_igt_device_path(void)
{
	const char *device_path = NULL;

	if (configured_device_path) {
		return configured_device_path;
	}

	device_path = getenv("IEGD_IGT_DEVICE"); // NOLINT(concurrency-mt-unsafe)

	if (device_path && device_path[0] != '\0') {
		return device_path;
	}

	return IEGD_IGT_DEFAULT_DEVICE;
}

/**
 * @brief Override the device path used by all ioctl wrappers.
 * @param device_path Path string (must remain valid for lifetime of test)
 */
void iegd_igt_set_device_path(const char *device_path) { configured_device_path = device_path; }

/**
 * @brief Strip leading and trailing ASCII whitespace in place; returns @p s.
 */
static char *iegd_igt_trim(char *s)
{
	char *end = NULL;

	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
		s++;
	}
	end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
		*--end = '\0';
	}
	return s;
}

/**
 * @brief Compute the testbed config path relative to the running binary.
 *
 * Test binaries live at .../test/iegd-igt/build/bin/<name>; the testbed config
 * sits at .../test/iegd-igt/testbed/testbed.config. Resolve the executable via
 * /proc/self/exe and strip "<name>/bin/build" to reach the iegd-igt root, so the
 * config is found regardless of the caller's working directory.
 *
 * @param out  Buffer to receive the computed path.
 * @param len  Size of @p out.
 * @return true if a path was written and the file exists, false otherwise.
 */
static bool iegd_igt_binrel_testbed_path(char *out, size_t len)
{
	char exe[PATH_MAX];
	char *slash = NULL;
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

	if (n <= 0) {
		return false;
	}
	exe[n] = '\0';

	/* strip "<name>", "bin", "build" → .../test/iegd-igt */
	for (int i = 0; i < 3; i++) {
		slash = strrchr(exe, '/');
		if (!slash) {
			return false;
		}
		*slash = '\0';
	}

	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
	if ((size_t)snprintf(out, len, "%s/testbed/testbed.config", exe) >= len) {
		return false;
	}
	return access(out, F_OK) == 0;
}

/**
 * @brief Copy a short excerpt from the kernel log into a fixed-size buffer.
 */
static void iegd_igt_copy_log_excerpt(char *dst, size_t dst_size, const char *src)
{
	if (!dst || dst_size == 0) {
		return;
	}
	dst[0] = '\0';
	if (!src) {
		return;
	}
	if (dst_size > 1) {
		size_t n = strlen(src);
		if (n >= dst_size - 1) {
			n = dst_size - 1;
		}
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded copy */
		memcpy(dst, src, n);
		dst[n] = '\0';
	}
}

/**
 * @brief Capture the most relevant kernel log lines for a display-init testcase.
 */
int iegd_igt_capture_dmesg(struct iegd_igt_dmesg *dmesg)
{
	char command[256] = "dmesg -T 2>/dev/null | tail -n 200";
	char log_buffer[65536] = {0};
	char *log_line = NULL;
	char *matched_line = NULL;
	FILE *log_stream = NULL;
	size_t log_size = 0;

	if (!dmesg) {
		return IEGD_IGT_RESULT_FAIL;
	}
	dmesg->line[0] = '\0';
	/* NOLINTNEXTLINE(concurrency-mt-unsafe, cert-env33-c) */
	log_stream = popen(command, "r");
	if (!log_stream) {
		return IEGD_IGT_RESULT_FAIL;
	}
	while (fgets(log_buffer + log_size, (int)(sizeof(log_buffer) - log_size), log_stream) != NULL) {
		log_size = strlen(log_buffer);
		if (log_size >= sizeof(log_buffer) - 1) {
			break;
		}
	}
	pclose(log_stream);
	log_line = strtok(log_buffer, "\n"); // NOLINT(concurrency-mt-unsafe)
	while (log_line) {
		if (strstr(log_line, "Display config:") || strstr(log_line, "display initialization") ||
			strstr(log_line, "GET_DISPLAY_INFO") || strstr(log_line, "port=") || strstr(log_line, "pipe=")) {
			matched_line = log_line;
		}
		log_line = strtok(NULL, "\n"); // NOLINT(concurrency-mt-unsafe)
	}
	if (matched_line) {
		iegd_igt_copy_log_excerpt(dmesg->line, sizeof(dmesg->line), matched_line);
	} else {
		iegd_igt_copy_log_excerpt(dmesg->line, sizeof(dmesg->line), log_buffer);
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Find the most recent kernel log line containing an exact marker.
 *
 * Unlike iegd_igt_capture_dmesg() (which matches a fixed generic keyword set),
 * this searches for one specific marker string, so distinct hardware events
 * (e.g. "Pipe 2 enabled successfully" vs "DP link training complete") that
 * occur at different points in the log can each be confirmed precisely.
 */
int iegd_igt_dmesg_find(const char *marker, char *line_out, size_t line_out_size)
{
	char command[256] = "dmesg -T 2>/dev/null | tail -n 200";
	char log_buffer[65536] = {0};
	char *log_line = NULL;
	char *matched_line = NULL;
	FILE *log_stream = NULL;
	size_t log_size = 0;

	if (line_out && line_out_size > 0) {
		line_out[0] = '\0';
	}
	if (!marker || !*marker) {
		return IEGD_IGT_RESULT_FAIL;
	}
	/* NOLINTNEXTLINE(concurrency-mt-unsafe, cert-env33-c) */
	log_stream = popen(command, "r");
	if (!log_stream) {
		return IEGD_IGT_RESULT_FAIL;
	}
	while (fgets(log_buffer + log_size, (int)(sizeof(log_buffer) - log_size), log_stream) != NULL) {
		log_size = strlen(log_buffer);
		if (log_size >= sizeof(log_buffer) - 1) {
			break;
		}
	}
	pclose(log_stream);
	log_line = strtok(log_buffer, "\n"); // NOLINT(concurrency-mt-unsafe)
	while (log_line) {
		if (strstr(log_line, marker)) {
			matched_line = log_line;
		}
		log_line = strtok(NULL, "\n"); // NOLINT(concurrency-mt-unsafe)
	}
	if (!matched_line) {
		return IEGD_IGT_RESULT_FAIL;
	}
	iegd_igt_copy_log_excerpt(line_out, line_out_size, matched_line);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Validate that captured dmesg evidence contains the expected markers.
 */
int iegd_igt_verify_dmesg(const struct iegd_igt_dmesg *dmesg, const char *must_have, const char *must_not_have)
{
	char required_marker[512];
	char forbidden_marker[512];
	bool is_valid = true;

	if (!dmesg) {
		return IEGD_IGT_RESULT_FAIL;
	}
	if (must_have && *must_have) {
		char *copy = NULL;
		char *candidate = NULL;
		char *saveptr = NULL;
		bool found = false;

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded copy */
		snprintf(required_marker, sizeof(required_marker), "%s", must_have);
		copy = strdup(required_marker);
		if (!copy) {
			return IEGD_IGT_RESULT_FAIL;
		}
		for (candidate = strtok_r(copy, "|", &saveptr); candidate != NULL; candidate = strtok_r(NULL, "|", &saveptr)) {
			char *trimmed = iegd_igt_trim(candidate);
			if (*trimmed && strstr(dmesg->line, trimmed) != NULL) {
				found = true;
				break;
			}
		}
		free(copy);
		if (!found) {
			is_valid = false;
		}
	}
	if (must_not_have && *must_not_have) {
		char *copy = NULL;
		char *candidate = NULL;
		char *saveptr = NULL;

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded copy */
		snprintf(forbidden_marker, sizeof(forbidden_marker), "%s", must_not_have);
		copy = strdup(forbidden_marker);
		if (!copy) {
			return IEGD_IGT_RESULT_FAIL;
		}
		for (candidate = strtok_r(copy, "|", &saveptr); candidate != NULL; candidate = strtok_r(NULL, "|", &saveptr)) {
			char *trimmed = iegd_igt_trim(candidate);
			if (*trimmed && strstr(dmesg->line, trimmed) != NULL) {
				is_valid = false;
				break;
			}
		}
		free(copy);
	}
	return is_valid ? IEGD_IGT_RESULT_SUCCESS : IEGD_IGT_RESULT_FAIL;
}

void iegd_igt_load_testbed(void)
{
	const char *path = getenv("IEGD_IGT_TESTBED_CONFIG"); // NOLINT(concurrency-mt-unsafe)
	char binrel[PATH_MAX];
	char line[1024];
	FILE *fp = NULL;
	bool using_default = false;

	if (!path || !*path) {
		path = IEGD_IGT_TESTBED_CONFIG;
		using_default = true;
	}

	/* Plain "r": no O_CLOEXEC ('e') — that glibc extension is non-portable and
	 * unneeded here, as this fd is opened, fully read, and fclose()d within this
	 * function and never survives to a fork/exec. */
	fp = fopen(path, "r");
	if (!fp && using_default && iegd_igt_binrel_testbed_path(binrel, sizeof(binrel))) {
		/* CWD-relative default missed (test launched from elsewhere, e.g. the
		 * repo root); retry relative to the binary's own iegd-igt tree. */
		fp = fopen(binrel, "r");
		if (fp) {
			path = binrel;
		}
	}
	if (!fp) {
		iegd_igt_info("testbed config %s not found — using environment/defaults only", path);
		return;
	}

	while (fgets(line, sizeof(line), fp)) {
		char *key = NULL;
		char *val = NULL;
		char *eq = NULL;
		char *trimmed = iegd_igt_trim(line);

		if (*trimmed == '\0' || *trimmed == '#') {
			continue;
		}
		eq = strchr(trimmed, '=');
		if (!eq) {
			continue; /* not a KEY=VALUE line */
		}
		*eq = '\0';
		key = iegd_igt_trim(trimmed);
		val = iegd_igt_trim(eq + 1);

		if (val[0] == '"' || val[0] == '\'') {
			/* Quoted value: keep everything up to the matching closing quote
			 * (so a '#' inside the value survives); drop the quotes and any
			 * trailing inline comment after the close. */
			char quote = val[0];
			char *close = strchr(val + 1, quote);

			val++;
			if (close) {
				*close = '\0';
			}
		} else {
			/* Unquoted value: an inline "# comment" (preceded by whitespace, or
			 * at the start) ends the value. Strip it, then re-trim. */
			char *p = val;

			while (*p) {
				if (*p == '#' && (p == val || p[-1] == ' ' || p[-1] == '\t')) {
					*p = '\0';
					break;
				}
				p++;
			}
			val = iegd_igt_trim(val);
		}
		if (*key == '\0') {
			continue;
		}
		/* overwrite=0: the real environment (GIO/CI/CLI) wins over the file. */
		setenv(key, val, 0); // NOLINT(concurrency-mt-unsafe)
	}
	fclose(fp);
}

/**
 * @brief Open the IEGD device node for read/write access.
 * @return File descriptor on success, negative on failure
 */
int iegd_igt_open_device(void)
{
	const char *device_path = iegd_igt_device_path();
	int fd = open(device_path, O_RDWR | O_CLOEXEC);

	return fd;
}

/**
 * @brief Close an open IEGD device file descriptor.
 * @param fd File descriptor to close
 */
void iegd_igt_close_device(int fd)
{
	if (fd >= 0) {
		close(fd);
	}
}

/**
 * @brief Return a human-readable string for an errno value.
 *
 * Uses strerror_r() for thread safety. Falls back to a numeric string
 * if strerror_r() fails.
 */
const char *iegd_igt_strerr(int errnum)
{
	static __thread char buf[128];

#if defined(__GLIBC__) && defined(_GNU_SOURCE)
	/* GNU strerror_r returns char *, not int */
	char *msg = strerror_r(errnum, buf, sizeof(buf));

	if (!msg) {
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(buf, sizeof(buf), "errno %d", errnum);
		return buf;
	}
	if (msg != buf)
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(buf, sizeof(buf), "%s", msg);
	return buf;
#else
	if (strerror_r(errnum, buf, sizeof(buf)) != 0) {
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(buf, sizeof(buf), "errno %d", errnum);
	}
	return buf;
#endif
}

/**
 * @brief Open the IEGD device and return a valid fd or skip/fail.
 *
 * Handles all error/skip conditions and returns a valid fd in fd_out.
 * @param file Source file name (for error reporting)
 * @param line Source line number (for error reporting)
 * @param fd_out Output: file descriptor on success
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_require_device(const char *file, int line, int *fd_out)
{
	int fd = -1;

	if (!fd_out) {
		iegd_igt_failf(file, line, "iegd_igt_require_device: fd_out is NULL");
		return IEGD_IGT_RESULT_FAIL;
	}

	fd = iegd_igt_open_device();

	if (fd < 0) {
		if (errno == EACCES || errno == EPERM) {
			iegd_igt_skipf(file, line, "insufficient permissions to open %s", iegd_igt_device_path());
			return IEGD_IGT_RESULT_SKIP;
		}

		if (errno == ENOENT) {
			iegd_igt_skipf(file, line, "device node %s does not exist (iegd module not loaded?)",
						   iegd_igt_device_path());
			return IEGD_IGT_RESULT_SKIP;
		}

		if (errno == ENODEV) {
			iegd_igt_skipf(file, line, "device node %s exists but no driver is registered for it",
						   iegd_igt_device_path());
			return IEGD_IGT_RESULT_SKIP;
		}

		if (errno == ENXIO) {
			iegd_igt_skipf(file, line,
						   "device node %s exists but the character device is not active "
						   "(iegd module being unloaded?)",
						   iegd_igt_device_path());
			return IEGD_IGT_RESULT_SKIP;
		}

		{
			int saved_errno = errno;

			iegd_igt_failf(file, line, "failed to open %s: %s", iegd_igt_device_path(), iegd_igt_strerr(saved_errno));
		}
		return IEGD_IGT_RESULT_FAIL;
	}

	*fd_out = fd;
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Print an informational message to stdout.
 * @param fmt printf-style format string
 * @param ... Arguments
 */
void iegd_igt_info(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	iegd_igt_vprint(stdout, NULL, fmt, args);
	va_end(args);
}

/**
 * @brief Print a warning message to stderr with "WARNING:" prefix.
 * @param fmt printf-style format string
 * @param ... Arguments
 */
void iegd_igt_warn(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	iegd_igt_vprint(stderr, "WARNING: ", fmt, args);
	va_end(args);
}

/**
 * @brief Print a failure message to stderr with file/line info.
 * @param file Source file name
 * @param line Source line number
 * @param fmt printf-style format string
 * @param ... Arguments
 */
void iegd_igt_failf(const char *file, int line, const char *fmt, ...)
{
	va_list args;
	char location[512];

	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
	snprintf(location, sizeof(location), "FAIL [%s:%d]: ", file, line);
	va_start(args, fmt);
	iegd_igt_vprint(stderr, location, fmt, args);
	va_end(args);
}

/**
 * @brief Print a skip message to stdout with file/line info.
 * @param file Source file name
 * @param line Source line number
 * @param fmt printf-style format string
 * @param ... Arguments
 */
void iegd_igt_skipf(const char *file, int line, const char *fmt, ...)
{
	va_list args;
	char location[512];

	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
	snprintf(location, sizeof(location), "SKIP [%s:%d]: ", file, line);
	va_start(args, fmt);
	iegd_igt_vprint(stdout, location, fmt, args);
	va_end(args);
}

/**
 * @brief Print a skip message tagged with a short machine-readable reason code.
 *
 * Emits "SKIP [file:line] reason=<CODE>: message". The reason= token is a
 * stable, greppable classifier (e.g. HW_NOT_CONNECTED, DRIVER_PROTO_DISABLED,
 * BUILD_PROTO_DISABLED) so a report can bucket skips by sub-reason even though
 * every skip shares exit code 77. This does not itself decide to skip — the
 * caller attempts the operation first and only then classifies the outcome.
 *
 * @param file   Source file name
 * @param line   Source line number
 * @param reason Short UPPER_SNAKE reason code (no spaces)
 * @param fmt    printf-style format string
 * @param ...    Arguments
 */
void iegd_igt_skipf_reason(const char *file, int line, const char *reason, const char *fmt, ...)
{
	va_list args;
	char location[512];

	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
	snprintf(location, sizeof(location), "SKIP [%s:%d] reason=%s: ", file, line, reason ? reason : "UNSPECIFIED");
	va_start(args, fmt);
	iegd_igt_vprint(stdout, location, fmt, args);
	va_end(args);
}

/**
 * @brief Print a failure message tagged with a short machine-readable reason code.
 *
 * Emits "FAIL [file:line] reason=<CODE>: message". See iegd_igt_skipf_reason().
 *
 * @param file   Source file name
 * @param line   Source line number
 * @param reason Short UPPER_SNAKE reason code (no spaces)
 * @param fmt    printf-style format string
 * @param ...    Arguments
 */
void iegd_igt_failf_reason(const char *file, int line, const char *reason, const char *fmt, ...)
{
	va_list args;
	char location[512];

	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
	snprintf(location, sizeof(location), "FAIL [%s:%d] reason=%s: ", file, line, reason ? reason : "UNSPECIFIED");
	va_start(args, fmt);
	iegd_igt_vprint(stderr, location, fmt, args);
	va_end(args);
}

/**
 * @brief Print the IEGD-IGT version and system info banner.
 */
static void print_version_banner(void)
{
	struct utsname system_info;

	if (uname(&system_info) == 0) {
		iegd_igt_info("IGT-Version: iegd-igt %s (%s) (Linux: %s)", IEGD_IGT_VERSION, system_info.machine,
					  system_info.release);
		return;
	}

	iegd_igt_info("IGT-Version: iegd-igt %s", IEGD_IGT_VERSION);
}

/**
 * @brief Print usage/help text for the test binary.
 * @param progname Name of the program (argv[0])
 */
static void print_usage(const char *progname)
{
	printf("Usage: %s [--list-subtests] [--run-subtest NAME] [--device PATH] [--help]\n", progname);
	printf("  --list-subtests      Print supported subtests\n");
	printf("  --run-subtest NAME   Run only the named subtest\n");
	printf("  --device PATH        Override the IEGD device path\n");
	printf("  --help               Show this help text\n");
}

/**
 * @brief Print the list of supported subtest names.
 * @param subtests Array of subtest descriptors
 * @param subtest_count Number of subtests
 */
static void list_subtests(const struct iegd_igt_subtest *subtests, size_t subtest_count)
{
	size_t index = 0;

	for (index = 0; index < subtest_count; index++) {
		printf("%s\n", subtests[index].name);
	}
}

/**
 * @brief Compute the elapsed time in seconds between two timespecs.
 * @param start_time Start timestamp
 * @param end_time End timestamp
 * @return Elapsed time in seconds (fractional)
 */
static double elapsed_seconds(const struct timespec *start_time, const struct timespec *end_time)
{
	time_t seconds = end_time->tv_sec - start_time->tv_sec;
	long nanoseconds = end_time->tv_nsec - start_time->tv_nsec;

	if (nanoseconds < 0) {
		seconds -= 1;
		nanoseconds += 1000000000L;
	}

	return (double)seconds + ((double)nanoseconds / 1000000000.0);
}

/**
 * @brief Run a single subtest, timing its execution and logging result.
 * @param subtest Subtest descriptor
 * @return Subtest result code
 */
static int run_subtest(const struct iegd_igt_subtest *subtest)
{
	struct timespec start_time;
	struct timespec end_time;
	double runtime_seconds = 0.0;
	const char *result_string = "FAIL";
	int ret = 0;

	current_subtest_name = subtest->name;
	iegd_igt_info("Starting subtest: %s", subtest->name);
	if (subtest->description) {
		iegd_igt_info("Description: %s", subtest->description);
	}

	if (clock_gettime(CLOCK_MONOTONIC, &start_time) != 0) {
		start_time.tv_sec = start_time.tv_nsec = 0;
	}

	ret = subtest->run();

	if (clock_gettime(CLOCK_MONOTONIC, &end_time) != 0) {
		end_time = start_time;
	}
	runtime_seconds = elapsed_seconds(&start_time, &end_time);

	if (ret == IEGD_IGT_RESULT_SUCCESS) {
		result_string = "SUCCESS";
	} else if (ret == IEGD_IGT_RESULT_SKIP) {
		result_string = "SKIP";
	}

	iegd_igt_info("Subtest %s: %s (%.3fs)", subtest->name, result_string, runtime_seconds);

	current_subtest_name = NULL;
	return ret;
}

/**
 * @brief Main entry point for IEGD-IGT test binaries.
 *
 * Handles argument parsing, subtest selection, and result reporting.
 * @param test_name Name of the test binary (argv[0])
 * @param test_description Description of the test suite
 * @param subtests Array of subtest descriptors
 * @param subtest_count Number of subtests
 * @param argc Argument count
 * @param argv Argument vector
 * @return IEGD_IGT_RESULT_* code
 */
int iegd_igt_main(const char *test_name, const char *test_description, const struct iegd_igt_subtest *subtests,
				  size_t subtest_count, int argc, char **argv)
{
	const char *selected_subtest = NULL;
	bool listed = false;
	bool ran_any = false;
	bool saw_skip = false;
	bool saw_success = false;
	int status = 0;
	int ret = 0;
	size_t index = 0;

	if (argc < 1 || !argv) {
		iegd_igt_warn("iegd_igt_main: invalid argc/argv");
		return IEGD_IGT_RESULT_INVALID;
	}

	if (subtest_count == 0 || !subtests) {
		iegd_igt_warn("iegd_igt_main: no subtests registered");
		return IEGD_IGT_RESULT_INVALID;
	}

	for (index = 1; index < (size_t)argc; index++) {
		if (strcmp(argv[index], "--help") == 0) {
			print_usage(argv[0]);
			return IEGD_IGT_RESULT_SUCCESS;
		}

		if (strcmp(argv[index], "--list-subtests") == 0) {
			list_subtests(subtests, subtest_count);
			/*
			 * --list-subtests takes priority: if both --list-subtests and
			 * --run-subtest are given, the binary prints the list and exits
			 * without running anything.  selected_subtest is ignored.
			 */
			listed = true;
			continue;
		}

		if (strcmp(argv[index], "--run-subtest") == 0) {
			index++;
			if (index >= (size_t)argc) {
				print_usage(argv[0]);
				return IEGD_IGT_RESULT_INVALID;
			}

			selected_subtest = argv[index];
			continue;
		}

		if (strcmp(argv[index], "--device") == 0) {
			index++;
			if (index >= (size_t)argc) {
				print_usage(argv[0]);
				return IEGD_IGT_RESULT_INVALID;
			}

			iegd_igt_set_device_path(argv[index]);
			continue;
		}

		print_usage(argv[0]);
		return IEGD_IGT_RESULT_INVALID;
	}

	if (listed) {
		return IEGD_IGT_RESULT_SUCCESS;
	}

	/* Publish testbed config (GIO-written file) into the environment before any
	 * subtest reads config via getenv(). Done after --list-subtests so listing
	 * stays side-effect free. The live environment overrides the file. */
	iegd_igt_load_testbed();

	print_version_banner();
	iegd_igt_info("Test requirement: root access and a usable %s node", iegd_igt_device_path());
	if (test_description) {
		iegd_igt_info("Test: %s", test_description);
	}
	iegd_igt_info("Binary: %s", test_name);

	if (selected_subtest) {
		bool found = false;

		for (index = 0; index < subtest_count; index++) {
			if (strcmp(selected_subtest, subtests[index].name) == 0) {
				found = true;
				break;
			}
		}
		if (!found) {
			iegd_igt_warn("Unknown subtest requested: %s", selected_subtest);
			return IEGD_IGT_RESULT_INVALID;
		}
	}

	for (index = 0; index < subtest_count; index++) {
		if (selected_subtest && strcmp(selected_subtest, subtests[index].name) != 0) {
			continue;
		}

		ran_any = true;
		ret = run_subtest(&subtests[index]);
		if (ret == IEGD_IGT_RESULT_SUCCESS) {
			saw_success = true;
		} else if (ret == IEGD_IGT_RESULT_SKIP) {
			saw_skip = true;
		} else {
			status = IEGD_IGT_RESULT_FAIL; /* FAIL, INVALID, or any unexpected code */
		}
	}

	if (!ran_any) {
		iegd_igt_warn("No subtests executed.");
		return IEGD_IGT_RESULT_INVALID;
	}

	if (status == IEGD_IGT_RESULT_FAIL) {
		return status;
	}

	if (saw_success) {
		return IEGD_IGT_RESULT_SUCCESS;
	}

	if (saw_skip) {
		return IEGD_IGT_RESULT_SKIP;
	}

	return status;
}