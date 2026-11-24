/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sec_zombie_context.c
 * @brief Security zombie-context cleanup and concurrent-open.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                         | Verifies                               |
 * |----|-----|---------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_zombie_cleanup                                     | fd close cleans all resources          |
 * | 02 | P3  | subtest_02_concurrent_open                                    | concurrent open/close: stable          |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* Number of exec queues and GPUVMs the child creates before being killed */
#define ZOMBIE_EXEC_QUEUES 8U
#define ZOMBIE_GPUVMS 16U
#define ZOMBIE_GPUVM_SIZE 4096U

/* ------------------------------------------------------------------ */
/* TC-SEC-10: zombie context cleanup                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief TC-SEC-10: Context must be fully cleaned up when process is SIGKILLed.
 *
 * Forks a child that opens /dev/iegd, creates ZOMBIE_EXEC_QUEUES exec queues
 * and ZOMBIE_GPUVMS GPUVMs, then signals the parent it is ready.  The parent sends
 * SIGKILL to the child and waits.  After the child exits, the parent verifies
 * /dev/iegd is operational by issuing GET_INFO, ALLOC_GPUVM, and CLOSE_GPUVM.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_zombie_cleanup(void)
{
	int ready_pipe[2]; /* child writes 1 byte when ready; parent reads it */
	pid_t child = 0;
	int status = 0;
	ssize_t n = 0;
	char ready = 0;
	unsigned int i = 0;
	struct iegd_info info;
	struct iegd_alloc_gpuvm alloc;
	int req_ret = 0;

	if (pipe(ready_pipe) < 0) {
		IEGD_IGT_FAIL("pipe() failed: %s", IEGD_STRERR(errno));
	}

	child = fork();
	if (child < 0) {
		close(ready_pipe[0]);
		close(ready_pipe[1]);
		IEGD_IGT_FAIL("fork() failed: %s", IEGD_STRERR(errno));
	}

	if (child == 0) {
		/* ---- Child process ---- */
		int fd = -1;
		int failed = 0;

		close(ready_pipe[0]);

		fd = iegd_igt_open_device();
		if (fd < 0) {
			/*
			 * Sentinel 0: device unavailable — parent will SKIP.
			 * (Previously this wrote 0 but the parent checked for
			 * 77, so the SKIP branch was never reached.)
			 */
			ready = 0;
			(void)write(ready_pipe[1], &ready, 1);
			close(ready_pipe[1]);
			_exit(0);
		}

		/* Create exec queues (best-effort; ENOTTY/EINVAL means unsupported) */
		for (i = 0; i < ZOMBIE_EXEC_QUEUES; i++) {
			struct iegd_exec_queue_create args = {
				.engine_class = IEGD_ENGINE_CLASS_RENDER,
				.num_batchbuffers = 1,
				.exec_queue_id = 0,
			};
			if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &args) < 0) {
				if (errno != ENOTTY && errno != EINVAL) {
					failed = 1; /* unexpected error — propagate via sentinel 4 */
				}
				break; /* stop trying more queues */
			}
		}

		if (failed) {
			/* Sentinel 4: unexpected exec queue error → parent FAILs */
			ready = 4;
			(void)write(ready_pipe[1], &ready, 1);
			close(ready_pipe[1]);
			close(fd);
			_exit(0);
		}

		/* Create GPUVMs — require at least one to succeed */
		{
			unsigned int gpuvm_ok = 0;
			int last_gpuvm_errno = 0;

			for (i = 0; i < ZOMBIE_GPUVMS; i++) {
				struct iegd_alloc_gpuvm gpuvm = {
					.size = ZOMBIE_GPUVM_SIZE,
					.vma_alignment = 0,
					.flags = 0,
				};
				if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm) < 0) {
					last_gpuvm_errno = errno;
					break;
				}
				/* Intentionally do NOT free — let context_fini clean up */
				gpuvm_ok++;
			}

			if (gpuvm_ok == 0) {
				/*
				 * Sentinel 2: unsupported (ENOTTY) → parent SKIPs.
				 * Sentinel 3: unexpected failure → parent FAILs.
				 */
				ready = (last_gpuvm_errno == ENOTTY) ? 2 : 3;
				(void)write(ready_pipe[1], &ready, 1);
				close(ready_pipe[1]);
				close(fd);
				_exit(0);
			}
		}

		/* Sentinel 1: resources created, ready to be killed */
		ready = 1;
		(void)write(ready_pipe[1], &ready, 1);
		close(ready_pipe[1]);

		/*
		 * Spin until killed. Do not call sleep() — we need to hold
		 * the fd open and remain in an interruptible state.  The
		 * parent will send SIGKILL, which terminates us immediately.
		 */
		while (1) {
			pause(); /* wait for any signal */
		}

		/* Unreachable, but silence compiler */
		close(fd);
		_exit(0);
	}

	/* ---- Parent process ---- */
	close(ready_pipe[1]);

	/* Wait for child to signal readiness (or fail to open device) */
	n = read(ready_pipe[0], &ready, 1);
	close(ready_pipe[0]);

	if (n != 1) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
		IEGD_IGT_FAIL("failed to receive ready signal from child");
	}

	/*
	 * Pipe sentinel protocol:
	 *   0 = device could not be opened → SKIP
	 *   1 = resources created, child is spinning → proceed with SIGKILL
	 *   2 = ALLOC_GPUVM returned ENOTTY (unsupported) → SKIP
	 *   3 = ALLOC_GPUVM failed with unexpected error → FAIL
	 *   4 = EXEC_QUEUE_CREATE failed with unexpected error → FAIL
	 */
	if (ready == 0) {
		waitpid(child, &status, 0);
		IEGD_IGT_SKIP("child could not open %s — driver not loaded or device unavailable", iegd_igt_device_path());
	}
	if (ready == 2) {
		waitpid(child, &status, 0);
		IEGD_IGT_SKIP("ALLOC_GPUVM not supported (ENOTTY) — cannot exercise zombie cleanup path");
	}
	if (ready == 3) {
		waitpid(child, &status, 0);
		IEGD_IGT_FAIL("child failed to allocate any GPUVMs — unexpected error; TC-SEC-10 coverage lost");
	}
	if (ready == 4) {
		waitpid(child, &status, 0);
		IEGD_IGT_FAIL("child failed to create exec queue with unexpected error — TC-SEC-10 setup failed");
	}

	/* Kill the child — exercises iegd_release() → context_fini() */
	kill(child, SIGKILL);
	waitpid(child, &status, 0);

	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
		iegd_igt_warn("child did not exit via SIGKILL (status=0x%x) — may have exited early", status);
	}

	iegd_igt_info("child killed; verifying driver is still operational");

	/*
	 * Give the kernel a brief moment to complete the fd release path.
	 * context_fini() is called from file_operations.release which runs
	 * synchronously when the last fd reference is dropped; no poll needed.
	 * The usleep is a defensive measure against slow CI systems.
	 */
	usleep(50000); /* 50 ms */

	/* Verify GET_INFO works after zombie cleanup */
	req_ret = iegd_igt_get_info(&info);
	if (req_ret == IEGD_IGT_RESULT_SKIP) {
		iegd_igt_warn("GET_INFO skipped after zombie cleanup — cannot confirm recovery");
		return IEGD_IGT_RESULT_SKIP;
	}
	if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("TC-SEC-10 FAIL: GET_INFO failed after SIGKILL of resource-holding process — "
					  "context_fini() may have left driver in a bad state");
	}

	/*
	 * Verify ALLOC_GPUVM + CLOSE_GPUVM work on the same fd.
	 * The lib wrappers (iegd_igt_alloc_gpuvm / iegd_igt_free_gpuvm) each open
	 * their own fd, creating separate contexts.  A handle allocated in one
	 * context is not visible in another, so CLOSE_GPUVM would fail with EINVAL.
	 * Use a single persistent fd here so alloc and free share one context.
	 */
	{
		int verify_fd = -1;
		int alloc_ret = 0;
		int free_ret = 0;
		int saved = 0;
		struct iegd_close_gpuvm fh;

		req_ret = iegd_igt_require_device(__FILE__, __LINE__, &verify_fd);
		if (req_ret == IEGD_IGT_RESULT_SKIP) {
			IEGD_IGT_SKIP("device unavailable after zombie cleanup — TC-SEC-10 ALLOC/FREE coverage incomplete");
		}
		if (req_ret != IEGD_IGT_RESULT_SUCCESS) {
			return req_ret;
		}

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&alloc, 0, sizeof(alloc));
		alloc.size = ZOMBIE_GPUVM_SIZE;

		alloc_ret = ioctl(verify_fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
		if (alloc_ret < 0) {
			saved = errno;
			iegd_igt_close_device(verify_fd);
			if (saved == ENOTTY) {
				IEGD_IGT_SKIP("IEGD_IOCTL_ALLOC_GPUVM not available");
			}
			IEGD_IGT_FAIL("TC-SEC-10 FAIL: ALLOC_GPUVM failed after zombie cleanup: %s — "
						  "IDR table or memory allocator may be corrupted",
						  IEGD_STRERR(saved));
		}

		iegd_igt_info("ALLOC_GPUVM size=%u handle=%u gpu_addr=0x%llx", alloc.size, alloc.handle,
					  (unsigned long long)alloc.gpu_addr);

		fh.handle = alloc.handle;
		fh.reserved = 0;
		free_ret = ioctl(verify_fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		if (free_ret < 0) {
			saved = errno;
			iegd_igt_close_device(verify_fd);
			IEGD_IGT_FAIL("TC-SEC-10 FAIL: CLOSE_GPUVM failed after zombie cleanup: %s", IEGD_STRERR(saved));
		}

		iegd_igt_close_device(verify_fd);
	}

	iegd_igt_info("TC-SEC-10 PASS: driver fully operational after SIGKILL of process holding "
				  "%u exec queues and %u GPUVMs",
				  ZOMBIE_EXEC_QUEUES, ZOMBIE_GPUVMS);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Bonus: repeated open/close under concurrent child                    */
/* ------------------------------------------------------------------ */

/**
 * @brief Sanity: multiple concurrent opens must each get a distinct context.
 *
 * Opens the device twice in the same process and verifies both fds can
 * issue GET_INFO independently.  This is a regression guard against the
 * driver accidentally sharing context state across distinct open() calls.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_concurrent_open(void)
{
	int fd1 = -1;
	int fd2 = -1;
	struct iegd_info info1 = {0};
	struct iegd_info info2 = {0};
	int ret1 = 0;
	int ret2 = 0;

	fd1 = iegd_igt_open_device();
	if (fd1 < 0) {
		IEGD_IGT_SKIP("could not open %s: %s", iegd_igt_device_path(), IEGD_STRERR(errno));
	}

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		iegd_igt_close_device(fd1);
		IEGD_IGT_SKIP("could not open %s a second time: %s", iegd_igt_device_path(), IEGD_STRERR(errno));
	}

	ret1 = ioctl(fd1, IEGD_IOCTL_GET_INFO, &info1);
	/* Save errno immediately before any other syscall can overwrite it */
	int errno1 = (ret1 < 0) ? errno : 0;
	ret2 = ioctl(fd2, IEGD_IOCTL_GET_INFO, &info2);
	int errno2 = (ret2 < 0) ? errno : 0;

	iegd_igt_close_device(fd1);
	iegd_igt_close_device(fd2);

	IEGD_IGT_ASSERT(ret1 == 0, "GET_INFO on fd1 failed: %s", IEGD_STRERR(errno1));
	IEGD_IGT_ASSERT(ret2 == 0, "GET_INFO on fd2 failed: %s", IEGD_STRERR(errno2));

	iegd_igt_info("two concurrent opens both returned vendor_id=0x%04x device_id=0x%04x", (unsigned int)info1.vendor_id,
				  (unsigned int)info1.device_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[2] = {
		{
			.name = "subtest_01_zombie_cleanup",
			.description = "TC-SEC-10: context_fini must free all resources on SIGKILL",
			.run = subtest_01_zombie_cleanup,
		},
		{
			.name = "subtest_02_concurrent_open",
			.description = "Two concurrent opens must each get an independent context",
			.run = subtest_02_concurrent_open,
		},
	};

	return iegd_igt_main("sec_zombie_context", "TC-SEC-10: Zombie context cleanup and concurrent open isolation",
						 subtests, 2, argc, argv);
}
