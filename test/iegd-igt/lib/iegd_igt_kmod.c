/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "iegd_igt_kmod.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define IEGD_MODULE_SYSFS "/sys/module/" IEGD_MODULE_NAME

/* fallback path used when /proc/self/exe resolution fails; correct only
 * when CWD is test/iegd-igt/ (e.g. invoked via run-tests.sh) */
#define IEGD_KO_RELATIVE_TO_BIN "../../iegd.ko"

static const char *configured_ko_path;
/* Non-reentrant static buffer for the path computed by iegd_igt_ko_path(). */
static char resolved_ko_path[PATH_MAX];

/**
 * @brief Get the current path to iegd.ko.
 *
 * Resolves in priority order: programmatic override → IEGD_KO_PATH env var
 * → path relative to binary (/proc/self/exe). Makes the path correct
 * regardless of the caller's working directory.
 *
 * @return Null-terminated path to iegd.ko. Do not free.
 */
const char *iegd_igt_ko_path(void)
{
	const char *env = NULL;
	/* PATH_MAX - 16 guarantees room for "/iegd.ko" suffix in resolved_ko_path */
	char exe[PATH_MAX - 16];
	char *slash = NULL;
	ssize_t n = 0;

	if (configured_ko_path) {
		return configured_ko_path;
	}

	env = getenv("IEGD_KO_PATH"); /* NOLINT(concurrency-mt-unsafe) */
	if (env && env[0] != '\0') {
		return env;
	}

	/* resolve binary location via /proc/self/exe */
	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n > 0) {
		exe[n] = '\0';

		/* strip binary name → .../build/bin */
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
		}

		/* strip "bin" → .../build */
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
		}

		/* strip "build" → .../iegd-igt */
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
		}

		/* strip "iegd-igt" → .../test */
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
		}

		/* strip "test" → IEGD_DEV */
		slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
		}

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		snprintf(resolved_ko_path, sizeof(resolved_ko_path), "%s/iegd.ko", exe);

		/*
		 * Verify the computed path actually exists before committing to
		 * it.  If the directory layout does not match the expected depth
		 * the strip-loop above produces a wrong path; falling through to
		 * the CWD-relative fallback gives the caller a better error.
		 */
		if (access(resolved_ko_path, F_OK) == 0) {
			return resolved_ko_path;
		}

		iegd_igt_warn("iegd.ko not found at computed path %s, "
					  "falling back to CWD-relative path",
					  resolved_ko_path);
	}

	/* fallback: CWD-relative path (works when invoked from iegd-igt/) */
	return IEGD_KO_RELATIVE_TO_BIN;
}

/**
 * @brief Override the .ko path for all subsequent calls.
 * @param path Path string (must remain valid for lifetime of test)
 */
void iegd_igt_set_ko_path(const char *path) { configured_ko_path = path; }

/**
 * @brief Check whether the iegd kernel module is loaded.
 *
 * Probes /sys/module/iegd. Returns 1 if the sysfs entry exists, 0 otherwise.
 * Does not require root.
 *
 * @return 1 if loaded, 0 if not
 */
int iegd_igt_module_is_loaded(void) { return access(IEGD_MODULE_SYSFS, F_OK) == 0 ? 1 : 0; }

/**
 * @brief Load the iegd kernel module using finit_module(2).
 *
 * Opens the .ko file by path, passes the fd to finit_module, then closes it.
 * Skips automatically if the module is already loaded so the subtest is
 * safe to run regardless of initial state.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_module_load(void) { return iegd_igt_module_load_with_params(NULL); }

/**
 * @brief Unload the iegd kernel module using delete_module(2) with O_NONBLOCK.
 *
 * Fails immediately with EWOULDBLOCK if the module refcount is non-zero
 * rather than blocking. Skips automatically if the module is not loaded.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_module_unload(void)
{
	long ret = 0;
	int saved_errno = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required to unload the module (run as root)");
	}

	if (!iegd_igt_module_is_loaded()) {
		IEGD_IGT_SKIP("iegd module is not loaded");
	}

	/* delete_module(2) flag O_NONBLOCK: fail immediately with EWOULDBLOCK
	 * if the module refcount is non-zero, rather than blocking until idle */
	ret = syscall(SYS_delete_module, IEGD_MODULE_NAME, (unsigned int)O_NONBLOCK);
	saved_errno = errno;
	if (ret != 0) {
		IEGD_IGT_FAIL("unloading iegd failed: %s", iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("iegd module unloaded");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Ensure the iegd kernel module is loaded (idempotent).
 *
 * Unlike iegd_igt_module_load(), does not SKIP when the module is already
 * loaded — returns SUCCESS immediately. Use this in subtest setup blocks
 * that need a known-loaded state before cycling.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS on success (including already-loaded),
 *         IEGD_IGT_RESULT_SKIP if no root,
 *         IEGD_IGT_RESULT_FAIL if finit_module(2) fails
 */
int iegd_igt_module_ensure_loaded(void)
{
	int ret = 0;

	if (iegd_igt_module_is_loaded()) {
		return IEGD_IGT_RESULT_SUCCESS;
	}

	ret = iegd_igt_module_load();

	/*
	 * module_load() returns SKIP when the module was concurrently loaded
	 * between our is_loaded() check above and finit_module() (EEXIST race).
	 * In that case the module IS present, so honour ensure_loaded()'s
	 * contract and return SUCCESS rather than propagating the SKIP.
	 */
	if (ret == IEGD_IGT_RESULT_SKIP && iegd_igt_module_is_loaded()) {
		return IEGD_IGT_RESULT_SUCCESS;
	}

	return ret;
}
/**
 * @brief Load iegd.ko with explicit module parameters ("key=val ..." format).
 * NULL or empty @p params loads the module with no extra parameters.
 * iegd_igt_module_load() is implemented in terms of this function.
 * Module must not be loaded; call iegd_igt_module_unload() first.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_module_load_with_params(const char *params)
{
	const char *ko = iegd_igt_ko_path();
	const char *param_str = (params != NULL) ? params : "";
	int fd = 0;
	long ret = 0;
	int saved_errno = 0;

	if (iegd_igt_module_is_loaded()) {
		IEGD_IGT_SKIP("iegd module is already loaded");
	}

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required to load the module (run as root)");
	}

	fd = open(ko, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		IEGD_IGT_FAIL("cannot open %s: %s", ko, iegd_igt_strerr(errno));
	}

	/* flags=0: same behaviour as insmod — no special module init flags */
	ret = syscall(SYS_finit_module, fd, param_str, 0);
	saved_errno = errno;
	close(fd);

	if (ret != 0) {
		if (saved_errno == EEXIST) {
			IEGD_IGT_SKIP("iegd module was loaded concurrently — already present");
		}
		if (param_str[0] != '\0') {
			IEGD_IGT_FAIL("loading %s with params \"%s\" failed: %s", ko, param_str, iegd_igt_strerr(saved_errno));
		} else {
			IEGD_IGT_FAIL("loading %s failed: %s", ko, iegd_igt_strerr(saved_errno));
		}
	}

	if (param_str[0] != '\0') {
		iegd_igt_info("iegd module loaded from %s with params \"%s\"", ko, param_str);
	} else {
		iegd_igt_info("iegd module loaded from %s", ko);
	}
	return IEGD_IGT_RESULT_SUCCESS;
}