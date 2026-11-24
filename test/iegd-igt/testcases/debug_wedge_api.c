/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * @file debug_wedge_api.c
 * @brief API + functional tests for IEGD_IOCTL_DEBUG_WEDGE.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                              | Verifies                                 |
 * |----|-----|------------------------------------------------------|-----------------------------------------|
 * | 01 | P1  | subtest_01_debug_wedge_requires_privilege            | no CAP_SYS_ADMIN -> EPERM (gate)         |
 * | 02 | P1  | subtest_02_debug_wedge_blocks_then_recovers          | wedge -> submit EIO -> in-kernel recover |
 * | 03 | P2  | subtest_03_debug_wedge_repeated_wedge_ok             | repeated wedge accepted; still recovers  |
 * | 04 | P2  | subtest_04_debug_wedge_recovery_restores_io          | post-recovery submits are stable         |
 * | 05 | P1  | subtest_05_debug_wedge_is_device_wide                | wedge seen on unrelated fd; it recovers stably |
 * | 06 | P2  | subtest_06_debug_wedge_recover_cycles                | repeated wedge/recover cycles all recover|
 * | 07 | P1  | subtest_07_debug_wedge_display_context_survives      | flips survive wedge; exec on same fd recovers |
 *
 * IEGD_IOCTL_DEBUG_WEDGE is an argument-less (_IO) privileged ioctl: it declares
 * the device wedged so all submissions return -EIO, then schedules the in-kernel
 * GT-reset recovery worker (hal/hangcheck.c). Having no payload, it has no
 * buffer/field boundaries to validate; the only API contract is the CAP_SYS_ADMIN
 * gate (subtest_01). The remaining subtests cover its functional behaviour: the
 * wedge takes effect device-wide and the device recovers, repeatably.
 *
 * The privilege subtest temporarily drops CAP_SYS_ADMIN from its effective set to
 * exercise the gate even when run as root; the functional subtests require
 * CAP_SYS_ADMIN and SKIP without it.
 *
 * subtest_07 is the end-to-end use case: DEBUG_WEDGE only marks the GuC
 * submission path down (checked in hal/guc_submit.c); IEGD_IOCTL_PAGE_FLIP never
 * consults iegd_device_wedged() (ial/iegd_ioctl.c), so a real desktop's screen
 * must not go black just because a 3D submission hung. It runs both roles — the
 * scanout owner and the render submitter — on one fd, the way a compositor
 * actually would, and checks both halves of that contract.
 */

#include "core_exec_common.h"
#include "../lib/iegd_igt_core.h"
#include "../lib/iegd_igt_display.h"
#include "../lib/iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/*
 * Minimal mirror of the capget/capset UAPI (linux/capability.h) so this
 * userspace test does not include a kernel header. These are fixed kernel ABI
 * values and structs, consumed only by the SYS_capget/SYS_capset syscalls.
 */
#define IEGD_CAP_SYS_ADMIN 21
#define IEGD_LINUX_CAPABILITY_VERSION_3 0x20080522
#define IEGD_LINUX_CAPABILITY_U32S_3 2

struct iegd_cap_header
{
	uint32_t version;
	int pid;
};

struct iegd_cap_data
{
	uint32_t effective;
	uint32_t permitted;
	uint32_t inheritable;
};

/* CAP_SYS_ADMIN lives in the first 32-bit capability word (21 >> 5 == 0). */
#define CAP_SYS_ADMIN_WORD 0u
#define CAP_SYS_ADMIN_MASK (1u << (IEGD_CAP_SYS_ADMIN & 31))

/*
 * Toggle CAP_SYS_ADMIN in this thread's EFFECTIVE capability set, leaving it in
 * the PERMITTED set so the change is reversible. As uid 0 the effective set may
 * be any subset of permitted, so dropping and restoring both succeed. Returns 0
 * on success, -1 on error (errno set). On success, *had_effective (if non-NULL)
 * reports whether the cap was effective before the call.
 */
static int set_effective_cap_sys_admin(int enable, int *had_effective)
{
	struct iegd_cap_header hdr = {
		.version = IEGD_LINUX_CAPABILITY_VERSION_3,
		.pid = 0,
	};
	struct iegd_cap_data data[IEGD_LINUX_CAPABILITY_U32S_3] = {0};

	if (syscall(SYS_capget, &hdr, data) != 0) {
		return -1;
	}
	if (had_effective) {
		*had_effective = (data[CAP_SYS_ADMIN_WORD].effective & CAP_SYS_ADMIN_MASK) != 0;
	}
	if (enable) {
		data[CAP_SYS_ADMIN_WORD].effective |= (data[CAP_SYS_ADMIN_WORD].permitted & CAP_SYS_ADMIN_MASK);
	} else {
		data[CAP_SYS_ADMIN_WORD].effective &= ~CAP_SYS_ADMIN_MASK;
	}
	return (int)syscall(SYS_capset, &hdr, data);
}

/* Read whether CAP_SYS_ADMIN is currently effective. Returns 1/0, or -1 on error. */
static int cap_sys_admin_is_effective(void)
{
	struct iegd_cap_header hdr = {
		.version = IEGD_LINUX_CAPABILITY_VERSION_3,
		.pid = 0,
	};
	struct iegd_cap_data data[IEGD_LINUX_CAPABILITY_U32S_3] = {0};

	if (syscall(SYS_capget, &hdr, data) != 0) {
		return -1;
	}
	return (data[CAP_SYS_ADMIN_WORD].effective & CAP_SYS_ADMIN_MASK) != 0;
}

/*
 * Restore CAP_SYS_ADMIN to had_cap and verify it took. Subtests share one process
 * (no per-subtest fork), so a silent restore failure here would leave later
 * subtests unprivileged and SKIPping instead of running. Returns 0 verified,
 * else errno (or -1 if the restored state does not match had_cap).
 */
static int restore_cap_sys_admin(int had_cap)
{
	int now = 0;

	if (set_effective_cap_sys_admin(had_cap, NULL) != 0) {
		return errno;
	}
	now = cap_sys_admin_is_effective();
	if (now < 0) {
		return errno;
	}
	if ((now != 0) != (had_cap != 0)) {
		return -1;
	}
	return 0;
}

/* Bounded wait for the in-kernel wedge-recovery worker to restore the GPU. */
#define WEDGE_RECOVERY_TIMEOUT_S 20
#define WEDGE_RECOVERY_POLL_MS 200

/* Sequential fresh submits used to prove recovery is stable, not a one-shot. */
#define WEDGE_POST_RECOVERY_SUBMITS 3

/* Wedge/recover iterations for the stress subtest. */
#define WEDGE_STRESS_CYCLES 3

/* Flips attempted on the display context while the GuC submission path is wedged. */
#define WEDGE_DISPLAY_FLIPS_DURING_WEDGE 3

/**
 * @brief Raw EXEC_BATCHBUFFER submit that returns the ioctl errno (0 on success).
 *
 * Reports the raw errno so callers can tell the wedged-device signal (EIO) apart
 * from other failures, which the higher-level exec_submit_noop() helper hides.
 */
static int wedge_raw_submit(int fd, uint32_t eq_id, uint32_t bb_handle)
{
	struct iegd_exec_batchbuffer exec;
	uint32_t handles[1] = {bb_handle};

	memset(&exec, 0, sizeof(exec)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	exec.batch_handles = (u64)(uintptr_t)handles;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = eq_id;
	exec.gpuvm_handles = (u64)(uintptr_t)handles;
	exec.gpuvm_handle_count = 1;

	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec) == 0) {
		return 0;
	}
	return errno;
}

/**
 * @brief Attempt one fresh submit (new queue + GPUVM) and report the errno.
 *
 * GT-reset recovery invalidates the pre-wedge queue/GPUVM, so recovery is always
 * probed with freshly allocated resources.
 *
 * @return submit errno (0 on success), or -1 if the queue/GPUVM could not be set up.
 */
static int wedge_fresh_submit(int fd)
{
	struct iegd_alloc_gpuvm bb = {0};
	uint32_t eq_id = 0;
	int err = 0;

	if (exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_id) != IEGD_IGT_RESULT_SUCCESS) {
		return -1; /* device still down */
	}
	if (exec_setup_noop_bb(fd, &bb) != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq_id);
		return -1;
	}

	err = wedge_raw_submit(fd, eq_id, bb.handle);
	(void)exec_free_gpuvm(fd, bb.handle);
	(void)exec_destroy_queue(fd, eq_id);
	return err;
}

/**
 * @brief Poll a fresh submit until the recovery worker restores the GPU.
 *
 * Recovery is asynchronous, so retry until a fresh submit succeeds or the
 * timeout expires. A submit issued mid-recovery blocks on the driver's
 * submit_wq (hal/guc_submit.c) and returns once recovery resolves.
 *
 * @return 1 if a fresh submit succeeded within the timeout, 0 otherwise.
 */
static int wedge_wait_for_recovery(int fd)
{
	struct timespec start;
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		struct timespec req = {.tv_sec = 0, .tv_nsec = (long)WEDGE_RECOVERY_POLL_MS * 1000000L};

		nanosleep(&req, NULL);

		if (wedge_fresh_submit(fd) == 0) {
			return 1;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while ((now.tv_sec - start.tv_sec) < WEDGE_RECOVERY_TIMEOUT_S);

	return 0;
}

/**
 * @brief Open the device, confirm it is healthy, then wedge it.
 *
 * Shared setup for the functional subtests. Classifies the privilege/absent
 * cases as SKIP. On any non-SUCCESS result the device is already closed.
 *
 * @param fd_out [out] open device fd on success (caller closes)
 * @return IEGD_IGT_RESULT_SUCCESS (device wedged), or _SKIP / _FAIL
 */
static int wedge_setup_and_wedge(int *fd_out)
{
	int fd = 0;
	int ret = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Baseline: a fresh submit must succeed before we wedge. wedge_fresh_submit()
	 * returns -1 when the queue/GPUVM could not be set up (not an errno), so report
	 * that case separately rather than printing a bogus "errno=-1". */
	err = wedge_fresh_submit(fd);
	if (err < 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("baseline submit could not be set up (queue/GPUVM alloc failed) — cannot exercise DEBUG_WEDGE");
	}
	if (err != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("baseline submit unavailable (errno=%d) — cannot exercise DEBUG_WEDGE", err);
	}

	/* Wedge the device. */
	ret = ioctl(fd, IEGD_IOCTL_DEBUG_WEDGE);
	err = (ret < 0) ? errno : 0;
	if (ret < 0 && err == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_DEBUG_WEDGE");
	}
	if (ret < 0 && err == EPERM) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("IEGD_IOCTL_DEBUG_WEDGE requires CAP_SYS_ADMIN");
	}
	if (ret != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("expected DEBUG_WEDGE to succeed for privileged caller, got ret=%d errno=%d", ret, err);
	}

	*fd_out = fd;
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief The privilege gate: a caller without CAP_SYS_ADMIN must get EPERM.
 *
 * DEBUG_WEDGE is a device-wide denial of service, so the driver restricts it to
 * CAP_SYS_ADMIN (ial/iegd_ioctl.c). The gate is checked against the caller's
 * EFFECTIVE capabilities at ioctl time, not against who opened the fd, so we can
 * exercise it even as root: open the device (needs the node), drop CAP_SYS_ADMIN
 * from our effective set, and confirm the ioctl is rejected with EPERM WITHOUT
 * wedging the device. The cap is only dropped from effective (kept in permitted)
 * and restored afterwards. SAFETY: the ioctl is issued only after verifying the
 * drop actually took effect — otherwise it would wedge the GPU.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_debug_wedge_requires_privilege(void)
{
	int fd = 0;
	int ret = 0;
	int err = 0;
	int had_cap = 0;
	int dropped = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Drop CAP_SYS_ADMIN from the effective set (reversible: kept in permitted). */
	if (set_effective_cap_sys_admin(0, &had_cap) != 0) {
		err = errno;
		iegd_igt_close_device(fd);
		iegd_igt_skipf_reason(__FILE__, __LINE__, "CAP_DROP_UNSUPPORTED",
							  "cannot drop CAP_SYS_ADMIN to observe the gate (capset errno=%d)", err);
		return IEGD_IGT_RESULT_SKIP;
	}

	/* SAFETY GATE: never issue the ioctl unless the cap is confirmed dropped.
	 * cap_sys_admin_is_effective() returns 1 (still effective), 0 (dropped), or
	 * -1 (capget failed). Both non-zero cases must SKIP without wedging, but they
	 * are distinct conditions and must not share the "still effective" reason. */
	dropped = cap_sys_admin_is_effective();
	if (dropped < 0) {
		int cap_errno = errno;
		int restore_err = restore_cap_sys_admin(had_cap);

		iegd_igt_close_device(fd);
		if (restore_err != 0) {
			/* Restore failed too: escalate to FAIL, don't mask a stuck-dropped
			 * cap as a SKIP. */
			IEGD_IGT_FAIL_REASON("CAP_RESTORE_FAILED",
								 "cap check failed (capget errno=%d) and restore also failed (err=%d)", cap_errno,
								 restore_err);
		}
		iegd_igt_skipf_reason(
			__FILE__, __LINE__, "CAP_CHECK_FAILED",
			"cannot verify CAP_SYS_ADMIN was dropped (capget errno=%d) — refusing to wedge the device", cap_errno);
		return IEGD_IGT_RESULT_SKIP;
	}
	if (dropped != 0) {
		int restore_err = restore_cap_sys_admin(had_cap);

		iegd_igt_close_device(fd);
		if (restore_err != 0) {
			/* Same escalation as above. */
			IEGD_IGT_FAIL_REASON("CAP_RESTORE_FAILED",
								 "cap still effective after drop (%d) and restore also failed (err=%d)", dropped,
								 restore_err);
		}
		iegd_igt_skipf_reason(__FILE__, __LINE__, "CAP_STILL_EFFECTIVE",
							  "CAP_SYS_ADMIN still effective after drop (%d) — refusing to wedge the device", dropped);
		return IEGD_IGT_RESULT_SKIP;
	}

	ret = ioctl(fd, IEGD_IOCTL_DEBUG_WEDGE);
	err = (ret < 0) ? errno : 0;

	/* Restore before anything else, to minimize the under-privileged window. */
	{
		int restore_err = restore_cap_sys_admin(had_cap);

		if (restore_err != 0) {
			/* ret == 0 means the gate is broken and the device is now wedged;
			 * recover it before FAILing so later subtests aren't left racing it. */
			if (ret == 0) {
				wedge_wait_for_recovery(fd);
			}
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL_REASON("CAP_RESTORE_FAILED", "restore after gate check failed (err=%d)", restore_err);
		}
	}

	/* Gate broken (ret == 0): device is wedged. Recover it before closing so the
	 * next subtest's baseline check doesn't race this wedge and SKIP wrongly. */
	if (ret == 0) {
		wedge_wait_for_recovery(fd);
	}
	iegd_igt_close_device(fd);

	if (ret < 0 && err == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_DEBUG_WEDGE");
	}
	IEGD_IGT_ASSERT(ret < 0,
					"DEBUG_WEDGE without CAP_SYS_ADMIN must be rejected, but it succeeded (ret=%d) — the GPU "
					"may now be wedged",
					ret);
	IEGD_IGT_ASSERT_EQ(err, EPERM, "DEBUG_WEDGE without CAP_SYS_ADMIN must return EPERM, got errno=%d", err);

	iegd_igt_info("DEBUG_WEDGE correctly rejected caller without CAP_SYS_ADMIN with EPERM");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Wedge takes effect (submit -> EIO), then the device recovers in-kernel.
 *
 * declare_wedged() schedules recovery immediately, so the post-wedge submit races
 * that worker: normally the wedge is seen as EIO, but a fast recovery can restore
 * the device first. Both are legal — EIO proves the wedge took effect; an
 * already-recovered submit means recovery won the race. Either way the device
 * must be functional at the end.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_debug_wedge_blocks_then_recovers(void)
{
	int fd = 0;
	int ret = 0;
	int err = 0;

	ret = wedge_setup_and_wedge(&fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	err = wedge_fresh_submit(fd);
	if (err == EIO) {
		iegd_igt_info("DEBUG_WEDGE took effect: submit correctly returned EIO");
		if (!wedge_wait_for_recovery(fd)) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("device did not recover from DEBUG_WEDGE within %ds (GT-reset recovery failed)",
						  WEDGE_RECOVERY_TIMEOUT_S);
		}
	} else if (err == 0) {
		/* Recovery already won the race, so the device is provably healthy here —
		 * calling wedge_wait_for_recovery() again would just re-sleep and re-submit
		 * redundantly. */
		iegd_igt_info("recovery worker won the race: device recovered before the wedge could be observed");
	} else {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("post-wedge submit returned unexpected errno=%d (expected EIO or a recovered 0)", err);
	}

	iegd_igt_close_device(fd);
	iegd_igt_info("device recovered after DEBUG_WEDGE: fresh submit succeeded");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Repeated DEBUG_WEDGE is accepted and the device still recovers.
 *
 * declare_wedged() guards on an atomic xchg, so a second wedge while already
 * wedged is an internal no-op that still returns 0. Issuing it twice must not
 * wedge recovery — the device must still come back. (The strict "no-op" cannot be
 * observed from userspace because recovery may clear the flag between calls, so
 * this verifies the observable contract: both calls succeed and recovery completes.)
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_debug_wedge_repeated_wedge_ok(void)
{
	int fd = 0;
	int ret = 0;
	int err = 0;

	ret = wedge_setup_and_wedge(&fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	ret = ioctl(fd, IEGD_IOCTL_DEBUG_WEDGE);
	err = (ret < 0) ? errno : 0;
	if (ret != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("second DEBUG_WEDGE must also succeed for a privileged caller, got ret=%d errno=%d", ret, err);
	}
	iegd_igt_info("repeated DEBUG_WEDGE accepted (ret=0 both times)");

	if (!wedge_wait_for_recovery(fd)) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("device did not recover after repeated DEBUG_WEDGE within %ds", WEDGE_RECOVERY_TIMEOUT_S);
	}

	iegd_igt_close_device(fd);
	iegd_igt_info("device recovered after repeated DEBUG_WEDGE");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief After recovery the device is stably functional, not one-shot.
 *
 * A single post-recovery submit only proves the wedged flag was cleared. This
 * issues several sequential fresh submits after recovery: all must succeed,
 * proving no queue kept a stale collateral WEDGED bit and that re-init left the
 * submission path healthy.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_debug_wedge_recovery_restores_io(void)
{
	int fd = 0;
	int ret = 0;
	int i = 0;

	ret = wedge_setup_and_wedge(&fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	if (!wedge_wait_for_recovery(fd)) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("device did not recover from DEBUG_WEDGE within %ds", WEDGE_RECOVERY_TIMEOUT_S);
	}

	for (i = 0; i < WEDGE_POST_RECOVERY_SUBMITS; i++) {
		int err = wedge_fresh_submit(fd);

		if (err != 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("post-recovery submit %d/%d failed (errno=%d) — recovery left the device unstable", i + 1,
						  WEDGE_POST_RECOVERY_SUBMITS, err);
		}
	}

	iegd_igt_close_device(fd);
	iegd_igt_info("post-recovery submits all succeeded (%d/%d) — device stably restored", WEDGE_POST_RECOVERY_SUBMITS,
				  WEDGE_POST_RECOVERY_SUBMITS);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief The wedge is device-wide: an unrelated second context sees it too, and
 *        stays stably recovered afterward, not just transiently unblocked.
 *
 * iegd_device_wedged() reads a device-level flag (hal/hangcheck.c), so a wedge
 * declared through one fd must affect submissions on any other fd, not just the
 * caller's. Models a real desktop with more than one GPU client sharing the
 * device: fd1 is the app whose own work actually hangs; fd2 is a second,
 * completely unrelated app (its own PPGTT context, per fd) that never touched
 * DEBUG_WEDGE. fd2 must see the same EIO-or-recovered contract fd1 does, then
 * keep submitting successfully afterward — proving the *other* app's session
 * comes back stably, not merely that one post-wedge probe happened to succeed.
 * (Two fds in one process is enough to model this: the driver's isolation unit
 * is the open fd/PPGTT context, not the process — see core_exec_concurrent.c's
 * idr-isolation subtest.)
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_debug_wedge_is_device_wide(void)
{
	int fd1 = 0;
	int fd2 = 0;
	int ret = 0;
	int err = 0;
	int i = 0;

	ret = wedge_setup_and_wedge(&fd1);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		iegd_igt_close_device(fd1);
		IEGD_IGT_SKIP("could not open a second /dev/iegd fd (errno=%d)", errno);
	}

	/* fd2 never issued the wedge, yet a device-wide wedge must reach it. */
	err = wedge_fresh_submit(fd2);
	if (err == EIO) {
		iegd_igt_info("wedge is device-wide: submit on an unrelated fd correctly returned EIO");
		if (!wedge_wait_for_recovery(fd2)) {
			iegd_igt_close_device(fd2);
			iegd_igt_close_device(fd1);
			IEGD_IGT_FAIL("device did not recover within %ds (observed via second fd)", WEDGE_RECOVERY_TIMEOUT_S);
		}
	} else if (err == 0) {
		/* Recovery already won the race, so fd2's submit already proves the device
		 * is healthy — calling wedge_wait_for_recovery() again would just re-sleep
		 * and re-submit redundantly. */
		iegd_igt_info("recovery won the race before fd2 could observe the wedge (device-wide effect not disproved)");
	} else {
		iegd_igt_close_device(fd2);
		iegd_igt_close_device(fd1);
		IEGD_IGT_FAIL("submit on second fd returned unexpected errno=%d (expected EIO or a recovered 0)", err);
	}

	/* The unrelated app's session must be stably recovered, not just unblocked
	 * once — same "not one-shot" contract as subtest_04/subtest_07, applied here
	 * to a context that never caused the hang. */
	for (i = 0; i < WEDGE_POST_RECOVERY_SUBMITS; i++) {
		err = wedge_fresh_submit(fd2);
		if (err != 0) {
			iegd_igt_close_device(fd2);
			iegd_igt_close_device(fd1);
			IEGD_IGT_FAIL("second fd's post-recovery submit %d/%d failed (errno=%d) — an app that never caused the "
						  "hang was left unstable by it",
						  i + 1, WEDGE_POST_RECOVERY_SUBMITS, err);
		}
	}

	iegd_igt_close_device(fd2);
	iegd_igt_close_device(fd1);
	iegd_igt_info(
		"device recovered; wedge scope confirmed device-wide, and the unrelated context stayed stable (%d/%d)",
		WEDGE_POST_RECOVERY_SUBMITS, WEDGE_POST_RECOVERY_SUBMITS);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Stress: repeated wedge/recover cycles must all recover.
 *
 * A single cycle proves recovery works once; this repeats wedge -> recover
 * WEDGE_STRESS_CYCLES times on one fd to catch a recovery worker that degrades
 * or leaks state across resets (e.g. a GT-reset count that eventually refuses to
 * recover). Every cycle must recover within the timeout.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_debug_wedge_recover_cycles(void)
{
	int fd = 0;
	int ret = 0;
	int cycle = 0;

	/* First cycle also opens the fd and runs the baseline health check. */
	ret = wedge_setup_and_wedge(&fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	for (cycle = 0; cycle < WEDGE_STRESS_CYCLES; cycle++) {
		int err = 0;

		if (!wedge_wait_for_recovery(fd)) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("cycle %d/%d: device did not recover within %ds", cycle + 1, WEDGE_STRESS_CYCLES,
						  WEDGE_RECOVERY_TIMEOUT_S);
		}
		iegd_igt_info("cycle %d/%d: recovered", cycle + 1, WEDGE_STRESS_CYCLES);

		/* Re-wedge for the next cycle (skip after the final recovery). */
		if (cycle + 1 < WEDGE_STRESS_CYCLES) {
			ret = ioctl(fd, IEGD_IOCTL_DEBUG_WEDGE);
			err = (ret < 0) ? errno : 0;
			if (ret != 0) {
				iegd_igt_close_device(fd);
				IEGD_IGT_FAIL("cycle %d/%d: re-wedge failed (ret=%d errno=%d)", cycle + 1, WEDGE_STRESS_CYCLES, ret,
							  err);
			}
		}
	}

	iegd_igt_close_device(fd);
	iegd_igt_info("stress: %d wedge/recover cycles all recovered", WEDGE_STRESS_CYCLES);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief End-to-end use case: a display+exec context (one fd, like a compositor)
 *        survives a wedge — the screen keeps flipping, exec recovers.
 *
 * DEBUG_WEDGE only marks the GuC submission path down (iegd_device_wedged() is
 * checked in hal/guc_submit.c); IEGD_IOCTL_PAGE_FLIP never checks it
 * (ial/iegd_ioctl.c). This puts both roles a real display server plays — scanout
 * owner and render submitter — on ONE fd, then exercises the full contract:
 * flips must keep completing throughout the wedge (screen stays alive), while
 * exec on that same context sees EIO and later recovers (render resumes). The
 * post-recovery check then repeats flip+submit WEDGE_POST_RECOVERY_SUBMITS
 * times rather than once, so recovery is proven stable, not one-shot — the same
 * insight subtest_04 applies to the exec-only path, applied here to the real
 * display+exec pipeline.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_07_debug_wedge_display_context_survives(void)
{
	struct iegd_igt_display displays[1] = {0};
	struct iegd_igt_flip_state flip = {0};
	struct iegd_igt_display_cfg cfg = {0};
	int fd = 0;
	int bret = 0;
	int ret = 0;
	int err = 0;
	int i = 0;

	if (iegd_igt_connected_displays(displays, 1) < 1) {
		IEGD_IGT_SKIP("no display declared to exercise the combined display+exec context");
	}

	cfg.width = 1920;
	cfg.height = 1080;
	cfg.port = displays[0].port;
	cfg.pipe = 0;
	cfg.proto = displays[0].proto;
	cfg.fb_tiling = 0;
	cfg.refresh = 60;

	bret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (bret != IEGD_IGT_RESULT_SUCCESS) {
		return bret;
	}

	/* Baseline: both roles must work before wedging anything. */
	ret = iegd_igt_page_flip_on_fd(fd, &flip);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return ret;
	}
	err = wedge_fresh_submit(fd);
	if (err != 0) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("baseline exec submit unavailable on the display context (err=%d)", err);
	}

	ret = ioctl(fd, IEGD_IOCTL_DEBUG_WEDGE);
	err = (ret < 0) ? errno : 0;
	if (ret < 0 && err == ENOTTY) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_DEBUG_WEDGE");
	}
	if (ret < 0 && err == EPERM) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("IEGD_IOCTL_DEBUG_WEDGE requires CAP_SYS_ADMIN");
	}
	if (ret != 0) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("expected DEBUG_WEDGE to succeed for privileged caller, got ret=%d errno=%d", ret, err);
	}

	/* Contract 1: the screen must not go dark. Flips are independent of the GuC
	 * submission path, so every one of these must complete despite the wedge. */
	for (i = 0; i < WEDGE_DISPLAY_FLIPS_DURING_WEDGE; i++) {
		ret = iegd_igt_page_flip_on_fd(fd, &flip);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_flip_state_cleanup(fd, &flip);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("flip %d/%d failed while the GuC submission path was wedged — the display path must stay "
						  "independent of it",
						  i + 1, WEDGE_DISPLAY_FLIPS_DURING_WEDGE);
		}
	}
	iegd_igt_info("display kept flipping through the wedge (%d/%d)", WEDGE_DISPLAY_FLIPS_DURING_WEDGE,
				  WEDGE_DISPLAY_FLIPS_DURING_WEDGE);

	/* Contract 2: exec on this same context must have seen the wedge (or already
	 * raced past it), then recover. */
	err = wedge_fresh_submit(fd);
	if (err != EIO && err != 0) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL(
			"post-wedge submit on the display context returned unexpected errno=%d (expected EIO or a recovered 0)",
			err);
	}
	if (!wedge_wait_for_recovery(fd)) {
		iegd_igt_flip_state_cleanup(fd, &flip);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("device did not recover within %ds (observed on the display context)", WEDGE_RECOVERY_TIMEOUT_S);
	}

	/* Real end-to-end proof: render and flip resume AND stay stable — not a
	 * one-shot recovery — on the very context that was wedged (same "not a
	 * one-shot" insight as subtest_04, applied here to the full display+exec
	 * pipeline instead of an exec-only fd). */
	for (i = 0; i < WEDGE_POST_RECOVERY_SUBMITS; i++) {
		ret = iegd_igt_page_flip_on_fd(fd, &flip);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_flip_state_cleanup(fd, &flip);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("post-recovery flip %d/%d failed on the display context", i + 1, WEDGE_POST_RECOVERY_SUBMITS);
		}
		err = wedge_fresh_submit(fd);
		if (err != 0) {
			iegd_igt_flip_state_cleanup(fd, &flip);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("post-recovery submit %d/%d failed on the display context (errno=%d)", i + 1,
						  WEDGE_POST_RECOVERY_SUBMITS, err);
		}
	}
	iegd_igt_info("post-recovery flip+submit stayed stable on the display context (%d/%d)", WEDGE_POST_RECOVERY_SUBMITS,
				  WEDGE_POST_RECOVERY_SUBMITS);

	iegd_igt_flip_state_cleanup(fd, &flip);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	iegd_igt_info("display+exec context recovered fully after DEBUG_WEDGE");
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_debug_wedge_requires_privilege",
			.description = "DEBUG_WEDGE without CAP_SYS_ADMIN must return EPERM (drops cap even as root)",
			.run = subtest_01_debug_wedge_requires_privilege,
		},
		{
			.name = "subtest_02_debug_wedge_blocks_then_recovers",
			.description = "DEBUG_WEDGE wedges device (submit->EIO) then in-kernel recovery restores it",
			.run = subtest_02_debug_wedge_blocks_then_recovers,
		},
		{
			.name = "subtest_03_debug_wedge_repeated_wedge_ok",
			.description = "repeated DEBUG_WEDGE is accepted and the device still recovers",
			.run = subtest_03_debug_wedge_repeated_wedge_ok,
		},
		{
			.name = "subtest_04_debug_wedge_recovery_restores_io",
			.description = "post-recovery submits are stable across several attempts",
			.run = subtest_04_debug_wedge_recovery_restores_io,
		},
		{
			.name = "subtest_05_debug_wedge_is_device_wide",
			.description = "a wedge declared on one fd is observed on an unrelated fd",
			.run = subtest_05_debug_wedge_is_device_wide,
		},
		{
			.name = "subtest_06_debug_wedge_recover_cycles",
			.description = "repeated wedge/recover cycles all recover (stress)",
			.run = subtest_06_debug_wedge_recover_cycles,
		},
		{
			.name = "subtest_07_debug_wedge_display_context_survives",
			.description = "display keeps flipping through the wedge; exec on the same fd recovers",
			.run = subtest_07_debug_wedge_display_context_survives,
		},
	};

	return iegd_igt_main("debug_wedge_api", "API + functional tests for IEGD_IOCTL_DEBUG_WEDGE", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
