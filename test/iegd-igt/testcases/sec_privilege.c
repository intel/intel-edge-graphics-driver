/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_privilege.c
 * @brief Security privilege check for /dev/iegd device node access.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                         | Verifies                               |
 * |----|-----|---------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_device_node_access_denied                          | non-root open(R/W/RW) -> EACCES        |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* UID/GID used for the dropped-privilege child; 65534 is 'nobody' on most systems */
#define NOBODY_UID 65534U
#define NOBODY_GID 65534U

/**
 * @brief Helper: fork a child that drops all privileges and attempts to open /dev/iegd.
 *
 * Forks a child process that:
 *   1. Calls setgroups(0, NULL) to clear all supplementary groups.
 *   2. Calls setresgid() to become gid=NOBODY_GID.
 *   3. Calls setresuid() to become uid=NOBODY_UID.
 *   4. Attempts open(device_path, flags).
 *   5. Writes the open() errno (0 on success, -1 on setresuid/setresgid failure)
 *      to a pipe and exits.
 *
 * @param flags           Access mode passed to open() (O_RDONLY, O_WRONLY, or O_RDWR)
 * @param open_errno_out  Output: errno from open() in child (0 = unexpectedly succeeded,
 *                        -1 = privilege drop failed — treat as SKIP)
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int try_open_as_nobody(int flags, int *open_errno_out)
{
	int pipefd[2];
	pid_t pid = 0;
	int child_errno = 0;
	int status = 0;
	ssize_t n = 0;
	const char *dev_path = iegd_igt_device_path();

	if (getuid() != 0) {
		iegd_igt_skipf(__FILE__, __LINE__, "requires root to fork and drop privileges; running as uid=%u", getuid());
		return IEGD_IGT_RESULT_SKIP;
	}

	if (pipe(pipefd) < 0) {
		IEGD_IGT_FAIL("pipe() failed: %s", IEGD_STRERR(errno));
	}

	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		IEGD_IGT_FAIL("fork() failed: %s", IEGD_STRERR(errno));
	}

	if (pid == 0) {
		/* Child: drop all supplementary groups, gid, then uid */
		int open_ret = 0;
		int open_err = 0;

		close(pipefd[0]);

		if (setgroups(0, NULL) < 0 || setresgid(NOBODY_GID, NOBODY_GID, NOBODY_GID) < 0 ||
			setresuid(NOBODY_UID, NOBODY_UID, NOBODY_UID) < 0) {
			child_errno = -1; /* sentinel: privilege drop failed */
			(void)write(pipefd[1], &child_errno, sizeof(child_errno));
			close(pipefd[1]);
			_exit(1);
		}

		open_ret = open(dev_path, flags);
		open_err = errno;
		if (open_ret >= 0) {
			close(open_ret);
		}

		child_errno = (open_ret < 0) ? open_err : 0;
		(void)write(pipefd[1], &child_errno, sizeof(child_errno));
		close(pipefd[1]);
		_exit(0);
	}

	/* Parent */
	close(pipefd[1]);
	n = read(pipefd[0], &child_errno, sizeof(child_errno));
	close(pipefd[0]);
	(void)waitpid(pid, &status, 0);

	if (n != (ssize_t)sizeof(child_errno)) {
		IEGD_IGT_FAIL("failed to read child result over pipe");
	}

	if (child_errno == -1) {
		iegd_igt_skipf(__FILE__, __LINE__,
					   "child could not drop privileges (setresuid/setresgid failed) — cannot test device node access");
		return IEGD_IGT_RESULT_SKIP;
	}

	/* If the device node is absent, skip rather than hard-failing with ENOENT/ENODEV */
	if (child_errno == ENOENT || child_errno == ENODEV || child_errno == ENXIO) {
		iegd_igt_skipf(__FILE__, __LINE__, "device node unavailable in child (errno=%d %s) — driver not loaded",
					   child_errno, IEGD_STRERR(child_errno));
		return IEGD_IGT_RESULT_SKIP;
	}

	*open_errno_out = child_errno;
	return IEGD_IGT_RESULT_SUCCESS;
}
/* ------------------------------------------------------------------ */
/* TC-SEC-03: ioctls inaccessible without device node access           */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-03: Unprivileged process cannot open /dev/iegd to issue any ioctl.
 *
 * Verifies that a process with no access to the device node (uid=65534,
 * no video group membership) cannot open /dev/iegd at all — gated by
 * device node DAC (RA-01). The ioctl path does not check the file's open
 * mode, so read-only, write-only, and read-write opens must all be denied.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_device_node_access_denied(void)
{
	static const struct
	{
		int flags;
		const char *name;
	} modes[] = {{O_RDONLY, "O_RDONLY"}, {O_WRONLY, "O_WRONLY"}, {O_RDWR, "O_RDWR"}};

	for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		int open_errno = 0;
		int ret = try_open_as_nobody(modes[i].flags, &open_errno);

		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}

		IEGD_IGT_ASSERT_EQ(open_errno, EACCES,
						   "TC-SEC-03 FAIL: expected EACCES opening %s %s as uid=%u, got errno=%d (%s) — "
						   "check device node permissions (expected crw-rw---- root:video or equivalent)",
						   iegd_igt_device_path(), modes[i].name, NOBODY_UID, open_errno, IEGD_STRERR(open_errno));
	}

	iegd_igt_info("TC-SEC-03 PASS: open(%s) denied with EACCES for O_RDONLY, O_WRONLY, and O_RDWR as uid=%u",
				  iegd_igt_device_path(), NOBODY_UID);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Main                                                                  */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[1] = {
		{
			.name = "subtest_01_device_node_access_denied",
			.description = "TC-SEC-03: ioctls inaccessible to unprivileged users via device node DAC",
			.run = subtest_01_device_node_access_denied,
		},
	};

	return iegd_igt_main("sec_privilege", "TC-SEC-03: /dev/iegd device node access denied to unprivileged users",
						 subtests, 1, argc, argv);
}
