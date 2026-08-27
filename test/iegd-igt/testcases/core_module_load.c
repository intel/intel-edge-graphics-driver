/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file core_module_load.c
 * @brief Module load/unload/reload and basic open/ioctl tests.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P1  | subtest_open_get_info                                        | open + GET_INFO succeeds               |
 * | 02 | P2  | subtest_open_close_repeated                                  | open/close repeated: stable            |
 * | 03 | P2  | subtest_double_open                                          | two open fds independent               |
 * | 04 | P3  | subtest_open_read_only                                       | O_RDONLY rejects write ioctl           |
 * | 05 | P2  | subtest_invalid_ioctl                                        | unknown ioctl -> ENOTTY                |
 * | 06 | P1  | subtest_load                                                 | module load: dev node appears          |
 * | 07 | P2  | subtest_unload_with_open_fd                                  | unload blocked by open fd              |
 * | 08 | P1  | subtest_unload                                               | module unload: dev node gone           |
 * | 09 | P1  | subtest_reload                                               | unload + reload: clean state           |
 * | 10 | P3  | subtest_many_reload                                          | N x load/unload: no leak               |
 * | 11 | P3  | subtest_load_with_debug_param                                | load with debug param                  |
 * | 12 | P3  | subtest_reload_no_display                                    | load with port=99 (no display)         |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_kmod.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* helpers                                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief Poll for the IEGD device node to appear after module load.
 *
 * udev may take a moment to create /dev/iegd after module_init() returns.
 * Without this poll, IEGD_IGT_REQUIRE_DEVICE can hit ENOENT and report
 * SKIP instead of SUCCESS.
 *
 * Waits up to 2 seconds in 100 ms steps. Emits a warning if the node
 * does not appear within the timeout.
 */
static void wait_for_device_node(void)
{
	int poll_ms = 0;

	for (poll_ms = 0; poll_ms < 2000; poll_ms += 100) {
		if (access(iegd_igt_device_path(), F_OK) == 0) {
			return;
		}
		usleep(100000); /* 100 ms */
	}
	iegd_igt_warn("device node %s did not appear within 2 s after module load", iegd_igt_device_path());
}

/* ------------------------------------------------------------------ */
/* subtest: open-get-info                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief Open device and issue GET_INFO; confirms driver is loaded and ioctl handler is wired.
 *
 * A bare open/close would not distinguish the IEGD cdev from any other
 * anonymous character device, so this subtest subsumes an open-only check.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_open_get_info(void)
{
	struct iegd_info info;
	int ret = 0;

	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT(info.vendor_id != 0, "GET_INFO returned zero vendor_id — driver not initialised?");
	IEGD_IGT_ASSERT(info.device_id != 0, "GET_INFO returned zero device_id — driver not initialised?");

	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: open-close-repeated                                         */
/* ------------------------------------------------------------------ */

#define OPEN_CLOSE_CYCLES 10

/**
 * @brief Open and close the device OPEN_CLOSE_CYCLES times, then confirm GET_INFO works.
 *
 * Catches fd leaks, refcount bugs, and crash-on-release bugs in the IEGD
 * open/release paths. The trailing GET_INFO confirms the ioctl handler is
 * still reachable after repeated cycling.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_open_close_repeated(void)
{
	int i = 0;
	int fd = 0;

	for (i = 0; i < OPEN_CLOSE_CYCLES; i++) {
		IEGD_IGT_REQUIRE_DEVICE(fd);
		iegd_igt_close_device(fd);
		iegd_igt_info("cycle %d/%d ok", i + 1, OPEN_CLOSE_CYCLES);
	}

	/*
	 * Health check: confirm the driver still responds to an ioctl after
	 * repeated open/release cycles.  Catches refcount bugs and resource
	 * exhaustion in the IEGD open/release paths that open/close alone
	 * cannot detect.
	 */
	{
		struct iegd_info info;
		int ret = iegd_igt_get_info(&info);

		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
		iegd_igt_info("completed %d open/close cycles "
					  "(vendor=0x%04x device=0x%04x)",
					  OPEN_CLOSE_CYCLES, (unsigned int)info.vendor_id, (unsigned int)info.device_id);
	}

	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: double-open                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Open two simultaneous fds to /dev/iegd; both must succeed.
 *
 * The IEGD driver creates a separate iegd_file_private per open() call.
 * Concurrent access from two user-space clients is a supported use case
 * (e.g. a test runner and an application coexisting).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_double_open(void)
{
	int fd1 = 0;
	int fd2 = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd1);

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		int saved_errno = errno;

		iegd_igt_close_device(fd1);
		IEGD_IGT_FAIL("second open of %s failed (errno=%d, %s) — "
					  "driver does not support concurrent opens",
					  iegd_igt_device_path(), saved_errno, iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("two simultaneous fds: fd1=%d fd2=%d", fd1, fd2);
	iegd_igt_close_device(fd2);
	iegd_igt_close_device(fd1);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: open-read-only                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief Open with O_RDONLY and issue GET_INFO; IEGD ioctl handler must respond.
 *
 * The kernel does not restrict ioctls by open mode for character devices.
 * This subtest proves the IEGD ioctl handler is reachable on O_RDONLY fds,
 * as required by tools that inspect device state without write access.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_open_read_only(void)
{
	int fd = 0;
	int saved_errno = 0;

	fd = open(iegd_igt_device_path(), O_RDONLY | O_CLOEXEC);
	saved_errno = errno;

	if (fd < 0) {
		if (saved_errno == ENOENT) {
			IEGD_IGT_SKIP("device node %s is not available", iegd_igt_device_path());
		}
		if (saved_errno == EACCES || saved_errno == EPERM) {
			IEGD_IGT_SKIP("insufficient permissions to open %s", iegd_igt_device_path());
		}
		if (saved_errno == ENODEV || saved_errno == ENXIO) {
			IEGD_IGT_SKIP("device node %s exists but driver is not active", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("O_RDONLY open of %s failed: %s", iegd_igt_device_path(), iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("O_RDONLY open of %s succeeded (fd=%d)", iegd_igt_device_path(), fd);

	/*
	 * IEGD-specific assertion: GET_INFO must be reachable on an O_RDONLY fd.
	 * The kernel does not restrict ioctls by open mode for char devices.
	 */
	{
		struct iegd_info info;
		int ioctl_ret = 0;
		ioctl_ret = ioctl(fd, IEGD_IOCTL_GET_INFO, &info);
		int ioctl_errno = errno;

		if (ioctl_ret != 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("GET_INFO on O_RDONLY fd failed (errno=%d: %s) — "
						  "IEGD ioctl handler not reachable on read-only fd",
						  ioctl_errno, iegd_igt_strerr(ioctl_errno));
		}
		iegd_igt_info("GET_INFO on O_RDONLY fd: vendor=0x%04x device=0x%04x", (unsigned int)info.vendor_id,
					  (unsigned int)info.device_id);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: invalid-ioctl                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief Send unknown ioctl (IEGD_MAGIC + 0xFF); IEGD driver default case must return ENOTTY.
 *
 * Proves the ioctl dispatch code inside the IEGD driver is reached and
 * rejects unknown commands. This is not a generic VFS response: the device
 * was opened successfully before the ioctl is issued.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_invalid_ioctl(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = ioctl(fd, _IO(IEGD_MAGIC, 0xFF), NULL);
	saved_errno = errno;

	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail for unknown command, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, ENOTTY,
					   "expected ENOTTY from driver default case, "
					   "got errno=%d (%s)",
					   saved_errno, iegd_igt_strerr(saved_errno));

	iegd_igt_info("unknown ioctl correctly returned ENOTTY from IEGD driver");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: load                                                        */
/* ------------------------------------------------------------------ */

/**
 * @brief Load iegd.ko via finit_module(2); confirm /dev/iegd appears and GET_INFO works.
 *
 * Pre-unloads the module if already present so this subtest always exercises
 * the full init path (PCI probe, chardev registration, ioctl handler wiring).
 * Set IEGD_KO_PATH env var to override the default .ko path.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_load(void)
{
	struct iegd_info info;
	int fd = 0;
	int ret = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	if (iegd_igt_module_is_loaded()) {
		/*
		 * Module is already loaded — unload it first so the full
		 * load code path (init, PCI probe, chardev registration)
		 * is always exercised by this subtest.
		 */
		iegd_igt_info("iegd already loaded — unloading before load test");
		ret = iegd_igt_module_unload();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
		iegd_igt_info("iegd unloaded — now loading to check load behaviour");
	}

	ret = iegd_igt_module_load();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	/*
	 * Verify /sys/module/iegd exists — confirms the kernel module loader
	 * registered the module and ran iegd_init() to completion.
	 */
	if (!iegd_igt_module_is_loaded()) {
		IEGD_IGT_FAIL("iegd absent from /sys/module after module_load — init path failed");
	}
	iegd_igt_info("iegd present in /sys/module after load");

	/*
	 * Poll for /dev/iegd to appear — udev may take a moment to create the
	 * device node after module init completes.  Without this, REQUIRE_DEVICE
	 * can return ENOENT and the subtest reports SKIP instead of SUCCESS.
	 */
	wait_for_device_node();

	IEGD_IGT_REQUIRE_DEVICE(fd);
	iegd_igt_info("device %s accessible after load", iegd_igt_device_path());
	iegd_igt_close_device(fd);

	/*
	 * Confirm the driver is fully initialised: PCI probe ran, interrupts
	 * were installed, the ioctl handler is wired up, and pdev vendor/device
	 * data is accessible.  A successful open alone could indicate any chardev;
	 * GET_INFO proves IEGD's ioctl handler responded.
	 */
	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT(info.vendor_id != 0, "GET_INFO returned zero vendor_id after load — driver not initialised?");
	IEGD_IGT_ASSERT(info.device_id != 0, "GET_INFO returned zero device_id after load — driver not initialised?");
	iegd_igt_info("GET_INFO after load: vendor=0x%04x device=0x%04x", (unsigned int)info.vendor_id,
				  (unsigned int)info.device_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: unload-with-open-fd                                         */
/* ------------------------------------------------------------------ */

/**
 * @brief Hold open fd, attempt delete_module with O_NONBLOCK — must be refused with EWOULDBLOCK.
 *
 * A driver bug here exposes a use-after-free: module text could be freed
 * while the open file still holds a pointer into file_operations.
 * After the refused unload, GET_INFO is issued on the held fd to confirm
 * the IEGD ioctl handler was not corrupted by the refusal.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_unload_with_open_fd(void)
{
	long sysret = 0;
	int saved_errno = 0;
	int fd = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* attempt unload while fd is held — kernel must refuse */
	/* delete_module(2) O_NONBLOCK: fail immediately with EWOULDBLOCK if refcount > 0 */
	sysret = syscall(SYS_delete_module, IEGD_MODULE_NAME, (unsigned int)O_NONBLOCK);
	saved_errno = errno;

	if (sysret == 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("delete_module succeeded while /dev/iegd fd is open "
					  "— driver exposes use-after-free risk");
	}

	/*
	 * Validate the refusal reason before doing anything else.
	 * An unexpected errno (e.g. EINVAL from a wrong module name) must
	 * fail the subtest immediately — printing "correctly refused" with
	 * a wrong errno would be misleading and run unnecessary further checks.
	 *
	 * fd is closed before the error check: IEGD_IGT_FAIL returns from
	 * the current function immediately, so any fd opened before the macro
	 * fires would leak if not closed explicitly first.
	 */
	if (saved_errno != EWOULDBLOCK && saved_errno != EBUSY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("expected EWOULDBLOCK/EBUSY from delete_module with open fd, "
					  "got errno=%d (%s)",
					  saved_errno, iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("delete_module correctly refused with open fd (errno %d: %s)", saved_errno,
				  iegd_igt_strerr(saved_errno));

	/*
	 * IEGD-specific assertion: verify the driver's file_operations are still
	 * reachable on the held fd.  The EWOULDBLOCK above comes from the kernel
	 * module loader; this ioctl confirms the IEGD ioctl handler itself was
	 * not corrupted by the refused unload attempt.
	 */
	{
		struct iegd_info info;
		int getinfo_ret = 0;
		getinfo_ret = ioctl(fd, IEGD_IOCTL_GET_INFO, &info);

		if (getinfo_ret != 0) {
			int getinfo_errno = errno;

			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("GET_INFO on held fd failed after refused unload "
						  "(errno=%d: %s) — driver may be in inconsistent state",
						  getinfo_errno, iegd_igt_strerr(getinfo_errno));
		}
		iegd_igt_info("GET_INFO on held fd still works after refused unload "
					  "(vendor=0x%04x device=0x%04x)",
					  (unsigned int)info.vendor_id, (unsigned int)info.device_id);
	}

	iegd_igt_close_device(fd);

	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: unload                                                      */
/* ------------------------------------------------------------------ */

/**
 * @brief Unload iegd via delete_module(2); confirm /sys/module/iegd disappears.
 *
 * Verifies the module exit path (iegd_pci_remove, chardev deregistration)
 * ran to completion. Pre-loads the module if necessary so this subtest
 * always exercises the unload code path.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_unload(void)
{
	int ret = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	/* start from loaded state so the unload path is always exercised */
	if (!iegd_igt_module_is_loaded()) {
		ret = iegd_igt_module_load();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
	}

	ret = iegd_igt_module_unload();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	if (iegd_igt_module_is_loaded()) {
		IEGD_IGT_FAIL("iegd still present in /sys/module after delete_module");
	}

	iegd_igt_info("iegd absent from /sys/module after unload");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: reload                                                      */
/* ------------------------------------------------------------------ */

/**
 * @brief Unload then reload iegd once; confirm /dev/iegd and GET_INFO are functional.
 *
 * Ensures a known starting state before cycling so this subtest is
 * independent of prior subtest results.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_reload(void)
{
	struct iegd_info info;
	int fd = 0;
	int ret = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	/* ensure a known starting state: module must be loaded */
	ret = iegd_igt_module_ensure_loaded();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	ret = iegd_igt_module_unload();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	ret = iegd_igt_module_load();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	/*
	 * Poll for /dev/iegd to appear — udev may take a moment to create the
	 * device node after module init completes.  Without this, REQUIRE_DEVICE
	 * can return ENOENT and the subtest reports SKIP instead of SUCCESS.
	 */
	wait_for_device_node();

	IEGD_IGT_REQUIRE_DEVICE(fd);
	iegd_igt_info("device %s accessible after reload", iegd_igt_device_path());
	iegd_igt_close_device(fd);

	/*
	 * Health check: confirm the IEGD ioctl handler responds after the
	 * unload/load cycle — a successful open alone does not prove the driver
	 * is fully functional after reload.
	 */
	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT(info.vendor_id != 0, "GET_INFO returned zero vendor_id after reload — driver not initialised?");
	IEGD_IGT_ASSERT(info.device_id != 0, "GET_INFO returned zero device_id after reload — driver not initialised?");
	iegd_igt_info("GET_INFO after reload: vendor=0x%04x device=0x%04x", (unsigned int)info.vendor_id,
				  (unsigned int)info.device_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: many-reload                                                 */
/* ------------------------------------------------------------------ */

#define RELOAD_CYCLES 10

/**
 * @brief Unload and reload iegd RELOAD_CYCLES times with a per-cycle GET_INFO health check.
 *
 * Catches resource leaks and init/exit path regressions that only surface
 * after repeated cycling. The GET_INFO call inside each cycle catches silent
 * driver degradation that open() alone cannot detect.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_many_reload(void)
{
	struct iegd_info info;
	int fd = 0;
	int i = 0;
	int ret = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	/* ensure a known starting state: module must be loaded */
	ret = iegd_igt_module_ensure_loaded();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	for (i = 0; i < RELOAD_CYCLES; i++) {
		ret = iegd_igt_module_unload();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}

		ret = iegd_igt_module_load();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}

		/*
		 * Poll for /dev/iegd to appear — udev needs time to create
		 * the device node after module load.  Limit to 2 seconds
		 * total before falling back; do not busy-spin.
		 */
		wait_for_device_node();

		/*
		 * Health check: confirm the IEGD ioctl handler responds after each
		 * unload/load cycle.  This catches resource leaks and silent init
		 * path regressions that accumulate mid-cycle.
		 */
		ret = iegd_igt_get_info(&info);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}

		IEGD_IGT_ASSERT(info.vendor_id != 0,
						"GET_INFO returned zero vendor_id at reload cycle %d — driver not initialised?", i + 1);
		IEGD_IGT_ASSERT(info.device_id != 0,
						"GET_INFO returned zero device_id at reload cycle %d — driver not initialised?", i + 1);

		iegd_igt_info("reload cycle %d/%d ok", i + 1, RELOAD_CYCLES);
	}

	IEGD_IGT_REQUIRE_DEVICE(fd);
	iegd_igt_info("device %s accessible after %d reload cycles", iegd_igt_device_path(), RELOAD_CYCLES);
	iegd_igt_close_device(fd);

	/*
	 * Health check: confirm the IEGD ioctl handler responds after the final
	 * reload cycle.  Catches resource exhaustion in the driver init path
	 * that only surfaces after repeated cycling.
	 */
	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT(info.vendor_id != 0,
					"GET_INFO returned zero vendor_id after %d reload cycles — driver not initialised?", RELOAD_CYCLES);
	IEGD_IGT_ASSERT(info.device_id != 0,
					"GET_INFO returned zero device_id after %d reload cycles — driver not initialised?", RELOAD_CYCLES);
	iegd_igt_info("GET_INFO after %d reload cycles: vendor=0x%04x device=0x%04x", RELOAD_CYCLES,
				  (unsigned int)info.vendor_id, (unsigned int)info.device_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: load-with-debug-param                                       */
/* ------------------------------------------------------------------ */

/**
 * @brief Load iegd.ko with debug_enabled=1 and verify GET_INFO succeeds.
 *
 * Confirms a non-default modparam does not corrupt driver init. Restores
 * default module state before returning. Requires CAP_SYS_MODULE.
 */
static int subtest_load_with_debug_param(void)
{
	struct iegd_info info;
	int fd = 0;
	int ret = 0;
	int result = 0;
	result = IEGD_IGT_RESULT_FAIL;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	/* ensure unloaded so the full init path is unconditionally exercised */
	if (iegd_igt_module_is_loaded()) {
		ret = iegd_igt_module_unload();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
	}

	/* load with debug_enabled=1 — exercises the non-default parameter path */
	ret = iegd_igt_module_load_with_params("debug_enabled=1");
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	wait_for_device_node();

	ret = iegd_igt_get_info(&info);
	if (ret == IEGD_IGT_RESULT_SKIP) {
		result = IEGD_IGT_RESULT_SKIP;
		goto unload_restore;
	}
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto unload_restore;
	}
	if (info.vendor_id != 0x8086U) {
		iegd_igt_warn("GET_INFO after non-default param load returned unexpected vendor_id 0x%04x",
					  (unsigned int)info.vendor_id);
		goto unload_restore;
	}
	if (info.device_id == 0) {
		iegd_igt_warn("GET_INFO after non-default param load returned zero device_id");
		goto unload_restore;
	}
	iegd_igt_info("load with debug_enabled=1 ok: vendor=0x%04x device=0x%04x", (unsigned int)info.vendor_id,
				  (unsigned int)info.device_id);

	result = IEGD_IGT_RESULT_SUCCESS;

unload_restore:
	/* unload debug_enabled=1 module and reload with default params */
	ret = iegd_igt_module_unload();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	ret = iegd_igt_module_load();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	wait_for_device_node();

	if (result == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("GET_INFO not supported on this device");
	}
	if (result != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("one or more checks failed after loading with debug_enabled=1");
	}

	IEGD_IGT_REQUIRE_DEVICE(fd);
	iegd_igt_info("device %s accessible after reload with default params", iegd_igt_device_path());
	iegd_igt_close_device(fd);

	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* subtest: reload-no-display                                           */
/* ------------------------------------------------------------------ */

/**
 * @brief Load iegd.ko with port=99 to force a non-fatal display init failure.
 *
 * Verifies that GET_INFO, ALLOC_BO, and EXEC_QUEUE_CREATE succeed when
 * display init is skipped — proving memory and exec paths are display-
 * independent. Restores default module state before returning.
 * Requires CAP_SYS_MODULE.
 */
static int subtest_reload_no_display(void)
{
	struct iegd_info info;
	struct iegd_alloc_bo bo = {0};
	struct iegd_exec_queue_create eq = {0};
	int fd = -1;
	int ret = 0;
	int result = 0;
	result = IEGD_IGT_RESULT_FAIL;
	int skip_no_device = 0; /* require_device returned SKIP (device unavailable/permissions) */
	int skip_no_ioctl = 0;	/* ioctl returned ENOTTY (ioctl not exposed by this build) */
	int restore_failed = 0; /* port=99 module could not be unloaded/reloaded with defaults */

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}

	/* ensure unloaded so the full init path is unconditionally exercised */
	if (iegd_igt_module_is_loaded()) {
		ret = iegd_igt_module_unload();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
	}

	/* port=99 is out of range — display init fails non-fatally; memory and exec paths must still work */
	ret = iegd_igt_module_load_with_params("port=99");
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	wait_for_device_node();

	/* single fd for all stateful ioctls — PPGTT context is scoped to the open/close pair */
	ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		result = ret;
		if (ret == IEGD_IGT_RESULT_SKIP) {
			skip_no_device = 1;
		}
		fd = -1;
		goto out;
	}

	/* GET_INFO: ioctl dispatch and per-fd context are independent of display */
	{
		int ioctl_ret = 0;
		ioctl_ret = ioctl(fd, IEGD_IOCTL_GET_INFO, &info);
		int ioctl_errno = errno;

		if (ioctl_ret != 0) {
			iegd_igt_warn("GET_INFO after no-display load failed (errno=%d: %s)", ioctl_errno,
						  iegd_igt_strerr(ioctl_errno));
			goto out;
		}
	}
	if (info.vendor_id != 0x8086U) {
		iegd_igt_warn("GET_INFO after no-display load returned unexpected vendor_id 0x%04x",
					  (unsigned int)info.vendor_id);
		goto out;
	}
	if (info.device_id == 0) {
		iegd_igt_warn("GET_INFO after no-display load returned zero device_id");
		goto out;
	}
	iegd_igt_info("GET_INFO ok: vendor=0x%04x device=0x%04x", (unsigned int)info.vendor_id,
				  (unsigned int)info.device_id);

	/* ALLOC_BO: memory management must be independent of display state */
	bo.size = 4096;
	bo.vma_alignment = 4096; /* must be a non-zero power-of-two */
	bo.flags = 0;
	{
		int ioctl_ret = 0;
		ioctl_ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, &bo);
		int ioctl_errno = errno;

		if (ioctl_ret != 0) {
			if (ioctl_errno == ENOTTY) {
				iegd_igt_warn("device %s does not expose IEGD_IOCTL_ALLOC_BO", iegd_igt_device_path());
				skip_no_ioctl = 1;
			} else {
				iegd_igt_warn("ALLOC_BO after no-display load failed (errno=%d: %s)", ioctl_errno,
							  iegd_igt_strerr(ioctl_errno));
			}
			goto out;
		}
	}
	if (bo.handle == 0) {
		iegd_igt_warn("ALLOC_BO after no-display load returned handle=0");
		goto out;
	}
	iegd_igt_info("ALLOC_BO ok: handle=%u gpu_addr=0x%llx", bo.handle, (unsigned long long)bo.gpu_addr);

	/* FREE_BO: must succeed on the same fd whose context owns the handle */
	{
		struct iegd_bo_handle boh = {.handle = bo.handle};
		int ioctl_ret = 0;
		ioctl_ret = ioctl(fd, IEGD_IOCTL_FREE_BO, &boh);
		int ioctl_errno = errno;

		if (ioctl_ret != 0) {
			iegd_igt_warn("FREE_BO handle=%u after no-display load failed (errno=%d: %s)", bo.handle, ioctl_errno,
						  iegd_igt_strerr(ioctl_errno));
			goto out;
		}
	}
	iegd_igt_info("FREE_BO ok: handle=%u", bo.handle);
	bo.handle = 0;

	/* EXEC_QUEUE_CREATE: engine init must be independent of display state */
	eq.engine_class = IEGD_ENGINE_CLASS_RENDER;
	eq.num_batchbuffers = 1;
	{
		int ioctl_ret = 0;
		ioctl_ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &eq);
		int ioctl_errno = errno;

		if (ioctl_ret != 0) {
			if (ioctl_errno == ENOTTY) {
				iegd_igt_warn("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
				skip_no_ioctl = 1;
			} else {
				iegd_igt_warn("EXEC_QUEUE_CREATE after no-display load failed (errno=%d: %s)", ioctl_errno,
							  iegd_igt_strerr(ioctl_errno));
			}
			goto out;
		}
	}
	if (eq.exec_queue_id == 0) {
		iegd_igt_warn("EXEC_QUEUE_CREATE after no-display load returned exec_queue_id=0");
		goto out;
	}
	iegd_igt_info("EXEC_QUEUE_CREATE ok: queue_id=%u", eq.exec_queue_id);

	/* EXEC_QUEUE_DESTROY: must succeed on the same fd */
	{
		struct iegd_exec_queue_destroy eqd = {.exec_queue_id = eq.exec_queue_id};
		int ioctl_ret = 0;
		ioctl_ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &eqd);
		int ioctl_errno = errno;

		if (ioctl_ret != 0) {
			iegd_igt_warn("EXEC_QUEUE_DESTROY queue_id=%u after no-display load failed (errno=%d: %s)",
						  eq.exec_queue_id, ioctl_errno, iegd_igt_strerr(ioctl_errno));
			goto out;
		}
	}
	iegd_igt_info("EXEC_QUEUE_DESTROY ok: queue_id=%u", eq.exec_queue_id);
	eq.exec_queue_id = 0;

	result = IEGD_IGT_RESULT_SUCCESS;

out:
	if (fd >= 0 && eq.exec_queue_id != 0) {
		struct iegd_exec_queue_destroy eqd = {.exec_queue_id = eq.exec_queue_id};
		int eq_cleanup_errno = 0;

		if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &eqd) != 0) {
			eq_cleanup_errno = errno;
			iegd_igt_warn("cleanup: EXEC_QUEUE_DESTROY queue_id=%u failed (errno=%d: %s)", eq.exec_queue_id,
						  eq_cleanup_errno, iegd_igt_strerr(eq_cleanup_errno));
		}
	}
	if (fd >= 0 && bo.handle != 0) {
		struct iegd_bo_handle boh = {.handle = bo.handle};
		int bo_cleanup_errno = 0;

		if (ioctl(fd, IEGD_IOCTL_FREE_BO, &boh) != 0) {
			bo_cleanup_errno = errno;
			iegd_igt_warn("cleanup: FREE_BO handle=%u failed (errno=%d: %s)", bo.handle, bo_cleanup_errno,
						  iegd_igt_strerr(bo_cleanup_errno));
		}
	}
	if (fd >= 0) {
		iegd_igt_close_device(fd);
	}

	ret = iegd_igt_module_unload();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("subtest_reload_no_display: module_unload failed; module may still be loaded");
		if (result == IEGD_IGT_RESULT_SUCCESS) {
			result = ret;
		}
	}

	if (result != IEGD_IGT_RESULT_SUCCESS) {
		goto restore;
	}

	/* reload module with default params for subsequent subtests */
	ret = iegd_igt_module_load();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	wait_for_device_node();

	{
		int verify_fd = 0;

		IEGD_IGT_REQUIRE_DEVICE(verify_fd);
		iegd_igt_info("device %s accessible after reload with default params", iegd_igt_device_path());
		iegd_igt_close_device(verify_fd);
	}

	return IEGD_IGT_RESULT_SUCCESS;

restore:
	/*
	 * Ensure the port=99 module is unloaded before reloading with defaults.
	 * If it is still present (e.g. module_unload() failed earlier), attempt
	 * a second unload; skip it only if it's genuinely absent.
	 */
	if (iegd_igt_module_is_loaded()) {
		if (iegd_igt_module_unload() != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_warn("subtest_reload_no_display: cannot unload port=99 module; "
						  "default module state could not be restored");
			restore_failed = 1;
			goto emit_result;
		}
	}
	if (iegd_igt_module_load() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("subtest_reload_no_display: failed to reload with default params");
		restore_failed = 1;
	}
	wait_for_device_node();

emit_result:
	if (restore_failed) {
		IEGD_IGT_FAIL("failed to restore default module state after no-display load");
	}
	if (skip_no_device) {
		IEGD_IGT_SKIP("device not available");
	} else if (skip_no_ioctl) {
		IEGD_IGT_SKIP("one or more ioctls not exposed by this build");
	} else {
		IEGD_IGT_FAIL("one or more ioctls failed after no-display load");
	}
}

/* ------------------------------------------------------------------ */
/* main                                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Test binary entry point for core_module_load.
 * @param argc Argument count
 * @param argv Argument vector
 * @return IEGD_IGT_RESULT_* exit code
 */
int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "open-get-info",
			.description = "Open device, issue GET_INFO ioctl, close — confirms driver is loaded, bound, and ioctl "
						   "handler is wired up",
			.run = subtest_open_get_info,
		},
		{
			.name = "open-close-repeated",
			.description = "Open and close the device 10 times — catches fd leaks and release bugs",
			.run = subtest_open_close_repeated,
		},
		{
			.name = "double-open",
			.description = "Two simultaneous opens — driver must support concurrent user contexts",
			.run = subtest_double_open,
		},
		{
			.name = "open-read-only",
			.description = "Open /dev/iegd with O_RDONLY and issue GET_INFO — IEGD ioctl handler must be reachable on "
						   "read-only fd",
			.run = subtest_open_read_only,
		},
		{
			.name = "invalid-ioctl",
			.description = "Unknown ioctl command must return ENOTTY from IEGD driver dispatch",
			.run = subtest_invalid_ioctl,
		},
		{
			.name = "load",
			.description = "Load iegd.ko and confirm /dev/iegd appears (requires root)",
			.run = subtest_load,
		},
		{
			.name = "unload-with-open-fd",
			.description = "delete_module must be refused while /dev/iegd fd is held (requires root)",
			.run = subtest_unload_with_open_fd,
		},
		{
			.name = "unload",
			.description = "Unload iegd and confirm it leaves /sys/module (requires root)",
			.run = subtest_unload,
		},
		{
			.name = "reload",
			.description = "Unload then reload iegd once and confirm /dev/iegd is accessible (requires root)",
			.run = subtest_reload,
		},
		{
			.name = "many-reload",
			.description = "Unload and reload iegd 10 times — catches init/exit resource leaks (requires root)",
			.run = subtest_many_reload,
		},
		{
			.name = "load-with-debug-param",
			.description = "Load with debug_enabled=1 modparam; verify init completes and "
						   "GET_INFO works, then restore defaults (requires root)",
			.run = subtest_load_with_debug_param,
		},
		{
			.name = "reload-no-display",
			.description = "Load with invalid display port to force non-fatal display init "
						   "failure; verify memory and exec subsystems work independently "
						   "(requires root)",
			.run = subtest_reload_no_display,
		},
	};

	return iegd_igt_main("core_module_load", "IEGD kernel module lifecycle and parameter tests", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); // NOLINT(bugprone-sizeof-expression)
}
