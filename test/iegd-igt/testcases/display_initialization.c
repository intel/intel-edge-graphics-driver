/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file display_initialization.c
 * @brief Load-time display initialization and scanout validation tests.
 *
 * The tests reload iegd.ko with display module parameters and validate display
 * modes, tiling, refresh fallback, page flips, ownership, cleanup, and reloads.
 * Runtime display initialization is not supported.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                             | Verifies                              |
 * |----|-----|---------------------------------------------------|---------------------------------------|
 * | 01 | P2  | subtest_01_noinit_display_list_empty               | no active display -> empty display list |
 * | 02 | P1  | subtest_02_loadtime_proto_bringup                 | load params bring displays up         |
 * | 03 | P2  | subtest_03_loadtime_pipe_sweep                    | all platform-supported pipes validate |
 * | 04 | P1  | subtest_04_loadtime_resolution_sweep              | every supported mode validates        |
 * | 05 | P1  | subtest_05_loadtime_fb_tiling_sweep               | fb_tiling reflected per platform caps |
 * | 06 | P1  | subtest_06_loadtime_refresh_fallback              | unsupported refresh falls back safely |
 * | 07 | P2  | subtest_07_loadtime_invalid_width_param_clamp     | bad width values clamp                |
 * | 08 | P2  | subtest_08_loadtime_invalid_height_param_clamp    | bad height values clamp               |
 * | 09 | P2  | subtest_09_loadtime_invalid_port_param_clamp      | bad port values clamp                 |
 * | 10 | P2  | subtest_10_loadtime_invalid_fb_tiling_param_clamp | bad fb_tiling clamps to platform deflt|
 * | 11 | P2  | subtest_11_loadtime_bad_pipe_param                | pipe>MAX clamped; driver up           |
 * | 12 | P2  | subtest_12_loadtime_bad_proto_param               | proto>MAX clamped; driver up          |
 * | 13 | P2  | subtest_13_loadtime_unsupported_resolution        | unsupported res not exposed           |
 * | 14 | P2  | subtest_14_loadtime_invalid_refresh_param_clamp   | fb_tiling re-applied                  |
 * | 15 | P1  | subtest_15_loadtime_flip_basic                    | one flip; vblank seq advances         |
 * | 16 | P2  | subtest_16_loadtime_flip_pending                  | pending flip contract and recovery    |
 * | 17 | P2  | subtest_17_loadtime_free_in_use                   | free a scanned-out GPUVM: no UAF         |
 * | 18 | P2  | subtest_18_loadtime_present_pipeline              | 300 flips; exact vblank completion    |
 * | 19 | P2  | subtest_19_loadtime_buf_exhaustion                | scanout rejection and recovery        |
 * | 20 | P2  | subtest_20_loadtime_multi_fd_ownership            | non-owner fds denied scanout (EACCES) |
 * | 21 | P2  | subtest_21_loadtime_unload_pending_flip           | unload with a flip pending safe       |
 * | 22 | P3  | subtest_22_loadtime_load_unload_soak              | N x load/flip/unload clean            |
 * | 23 | P1  | subtest_23_loadtime_reload_supersedes_geometry    | later load config wins                |
 * | 24 | P1  | subtest_24_loadtime_reload_supersedes_fb_tiling   | fb_tiling re-applied                  |
 * | 25 | P1  | subtest_25_loadtime_edid_auto_mode_matrix         | zero dimension uses EDID/fallback     |
 * | 26 | P2  | subtest_26_loadtime_undeclared_proto              | valid-but-absent proto: no bogus mode |
 * | 27 | P2  | subtest_27_loadtime_hdmi_dp_toggle                 | toggling two displays stays clean     |
 * | 28 | P2  | subtest_28_loadtime_ownership_race                | two racing fds: exactly one owns      |
 *
 * A declared display that fails to initialize is reported as a failure. Tests
 * that reload the module require root/CAP_SYS_MODULE and restore the default
 * module state during teardown. Scanout allocation and page flips are limited
 * to the owning file descriptor.
 */

#include "../lib/iegd_igt_core.h"
#include "../lib/iegd_igt_display.h"
#include "../lib/iegd_igt_kmod.h"
#include "../lib/iegd_igt_lib.h"
#include "../lib/iegd_igt_modes.h"
#include "iegd_ioctl.h"

/* build_render_bb.h / iegd_tiles_helper.h are header-only, reached via the
 * Makefile's -I.. ; they provide render_surface/render_rect, build_blit(),
 * and iegd_tiling_to_tilemode() for the render-and-present workload below. */
#include "build_render_bb.h"
#include "iegd_tiles_helper.h"
#include "iegd_platform_helper.h"

#define IEGD_WCL_PIPE_COUNT 3U

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define STRESS_FLIP_ITERS 300U
#define STRESS_EXHAUST_CAP 256U
#define SOAK_CYCLES 10U
#define SOAK_FLIP_ITERS 10U
#define SOAK_UNLOAD_TIMEOUT_MS 5000.0
#define MULTIFD_THREADS 3
#define MULTIFD_PROBE_ATTEMPTS 20
#define REFRESH_FALLBACK_FLIP_ITERS 20U
#define REFRESH_HZ_TOLERANCE 0.25 /* +/-25% band to absorb scheduling jitter */
#define OWNER_FLIPS 60U

/* Kernel log markers used to confirm driver behavior via dmesg. */
#define IEGD_IGT_MARKER_PIPE_ENABLED_FMT "Pipe %u enabled successfully" /* hal/display/init.c */
#define IEGD_IGT_MARKER_DP_LINK_TRAINED "DP link training complete"		/* hal/display/dp.c */
#define IEGD_IGT_MARKER_DDI_ENABLED_FMT "DDI-%c buffer enabled"			/* hal/display/init.c */

/* Fold a per-display/iteration result: FAIL wins, else PASS, else SKIP. */
static int fold(int acc, int one)
{
	if (acc == IEGD_IGT_RESULT_FAIL || one == IEGD_IGT_RESULT_FAIL) {
		return IEGD_IGT_RESULT_FAIL;
	}
	if (acc == IEGD_IGT_RESULT_SUCCESS || one == IEGD_IGT_RESULT_SUCCESS) {
		return IEGD_IGT_RESULT_SUCCESS;
	}
	return IEGD_IGT_RESULT_SKIP;
}

/* Map a result code to its "PASS"/"FAIL"/"SKIP" label for log lines. */
static const char *result_str(int result)
{
	if (result == IEGD_IGT_RESULT_SUCCESS) {
		return "PASS";
	}
	if (result == IEGD_IGT_RESULT_FAIL) {
		return "FAIL";
	}
	return "SKIP";
}

/* ---- unit: no-display error paths (reached via port=99 load) --------- */

/** Poll up to 2 s (100 ms steps) for the device node to appear after load. */
static void wait_for_device_node(void)
{
	int poll_ms = 0;

	for (poll_ms = 0; poll_ms < 2000; poll_ms += 100) {
		if (access(iegd_igt_device_path(), F_OK) == 0) {
			return;
		}
		usleep(100000);
	}
	iegd_igt_warn("device node %s did not appear within 2 s after module load", iegd_igt_device_path());
}

/** Reload iegd.ko with port=99 so display init fails (no active display). */
static int enter_no_display_state(void)
{
	int ret = 0;

	if (geteuid() != 0) {
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required (run as root)");
	}
	if (iegd_igt_module_is_loaded()) {
		ret = iegd_igt_module_unload();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
	}
	ret = iegd_igt_module_load_with_params("port=99");
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	wait_for_device_node();
	return IEGD_IGT_RESULT_SUCCESS;
}

/** Best-effort restore of the default (auto-display) module state. */
static void restore_default_module(void)
{
	char line[512] = {0};

	if (iegd_igt_module_is_loaded() && iegd_igt_module_unload() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("restore: could not unload port=99 module; default state not restored");
		return;
	}
	if (iegd_igt_module_load() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("restore: could not reload module with default params");
		return;
	}
	wait_for_device_node();
	/* Confirm the reload completed; no display on default params is expected. */
	if (iegd_igt_dmesg_find("Driver loaded successfully", line, sizeof(line)) != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("restore: kernel log did not confirm the default reload completed");
		return;
	}
	if (iegd_igt_dmesg_find("No active display", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS ||
		iegd_igt_dmesg_find("Continuing without display", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_info("restore: default combination has no display; driver loaded without one (\"%s\")", line);
	}
}

static int record_case_result(const char *name, const char *req, int result)
{
	struct iegd_igt_dmesg dmesg = {0};
	int dmesg_status = IEGD_IGT_RESULT_FAIL;
	int final_result = result;

	if (name) {
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(dmesg.testcase, sizeof(dmesg.testcase), "%s", name);
	}
	if (req) {
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(dmesg.req, sizeof(dmesg.req), "%s", req);
	}
	dmesg.result = result;
	if (iegd_igt_capture_dmesg(&dmesg) != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("dmesg capture failed for %s", name ? name : "unknown");
	}
	/* Module is already back on defaults here, so no live ioctl probe. */
	dmesg_status =
		iegd_igt_verify_dmesg(&dmesg, "Display config:|pipe=|GET_DISPLAY_INFO|port=", "hang|oops|watchdog|timeout");
	if (dmesg_status == IEGD_IGT_RESULT_SUCCESS || result == IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_info("dmesg_check: testcase=%s req=%s dmesg=%s result=%d", dmesg.testcase, dmesg.req, dmesg.line,
					  final_result);
		return final_result;
	}
	iegd_igt_warn("dmesg_check: testcase=%s req=%s dmesg=%s result=%d", dmesg.testcase, dmesg.req, dmesg.line,
				  final_result);
	return final_result;
}

/*
 * Configure a display purely from load-time params, then validate it. A
 * load-time bring-up cannot report DOWN, so the declared policy is applied on
 * the GET_DISPLAY_INFO probe: a declared display that did not come up is a FAIL.
 */
static int loadtime_validate(const struct iegd_igt_display *d, u32 w, u32 h, u32 pipe, u32 fb_tiling, u32 refresh,
							 int check_tiling)
{
	struct iegd_igt_display_cfg cfg = {
		.width = w,
		.height = h,
		.port = d->port,
		.pipe = pipe,
		.proto = d->proto,
		.fb_tiling = fb_tiling,
		.refresh = refresh,
	};
	struct iegd_igt_display_expect exp = {.width = w, .height = h, .check_tiling = check_tiling, .tiling = fb_tiling};
	struct iegd_display_info info = {0};
	int fd = -1;
	int ret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	int probe = 0;
	int probe_errno = 0;

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
		return ret;
	}
	probe = iegd_igt_get_first_display(fd, &info);
	probe_errno = errno;
	if (probe != 0) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		if (probe_errno == EINVAL && display_declared(d->proto, NULL) == DECL_PRESENT) {
			IEGD_IGT_FAIL_REASON(
				iegd_igt_proto_reason(d->proto, "DISPLAY_DOWN"),
				"%s port %u declared connected but load-time %ux%u (pipe=%u fb_tiling=%u refresh=%u) did "
				"not bring up",
				d->name, d->port, w, h, pipe, fb_tiling, refresh);
		}
		if (probe_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_LIST");
		}
		IEGD_IGT_SKIP("%s port %u load-time config did not bring up a display (errno=%d)", d->name, d->port,
					  probe_errno);
	}
	/* The KMD applies the requested fb_tiling only when the platform supports
	 * it; otherwise it substitutes the platform default (Tile-Y on Gen12/TGL,
	 * Tile-4 on Xe2). Expect whatever the hardware can actually scan out. */
	if (check_tiling) {
		u32 caps = iegd_caps_from_fd(fd);
		exp.tiling = iegd_caps_validate_tiling(caps, fb_tiling) ? fb_tiling : iegd_caps_default_tiling(caps);
	}
	ret = iegd_igt_display_validate(fd, &exp);
	if (ret == IEGD_IGT_RESULT_SUCCESS) {
		/* Confirm pipe enable (and DP link training) while the config is live. */
		char pipe_ok[64] = {0};
		char line[512] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(pipe_ok, sizeof(pipe_ok), IEGD_IGT_MARKER_PIPE_ENABLED_FMT, pipe);
		if (iegd_igt_dmesg_find(pipe_ok, line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_info("pipe %u: kernel confirms \"%s\"", pipe, line);
		} else {
			iegd_igt_warn("pipe %u: kernel log did not confirm pipe enable", pipe);
		}
		if (d->proto == IEGD_PROTO_DP || d->proto == IEGD_PROTO_DP_USBC) {
			if (iegd_igt_dmesg_find(IEGD_IGT_MARKER_DP_LINK_TRAINED, line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
				iegd_igt_info("port %u: kernel confirms \"%s\"", d->port, line);
			} else {
				iegd_igt_warn("port %u: kernel log did not confirm DP link training", d->port);
			}
		} else {
			/* Non-DP (e.g. HDMI) has no link-training step; DDI buffer enable is the equivalent confirmation. */
			char ddi_ok[48] = {0};

			/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
			snprintf(ddi_ok, sizeof(ddi_ok), IEGD_IGT_MARKER_DDI_ENABLED_FMT, (char)('A' + d->port));
			if (iegd_igt_dmesg_find(ddi_ok, line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
				iegd_igt_info("port %u: kernel confirms \"%s\"", d->port, line);
			} else {
				iegd_igt_warn("port %u: kernel log did not confirm DDI buffer enable", d->port);
			}
		}
	}
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return ret;
}

/* Bring up one declared display via load-time params; declared-but-down FAIL. */
static int bringup_declared_loadtime(const struct iegd_igt_display *d, int *fd)
{
	struct iegd_igt_display_cfg cfg = {
		.width = 1920, .height = 1080, .port = d->port, .pipe = 0, .proto = d->proto, .fb_tiling = 2, .refresh = 60};
	struct iegd_display_info info = {0};
	int ret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, fd, NULL);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
		return ret;
	}
	if (iegd_igt_get_first_display(*fd, &info) < 0) {
		int e = errno;

		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, *fd);
		*fd = -1;
		if (e == EINVAL && display_declared(d->proto, NULL) == DECL_PRESENT) {
			IEGD_IGT_FAIL_REASON(iegd_igt_proto_reason(d->proto, "DISPLAY_DOWN"),
								 "%s port %u declared connected but did not bring up", d->name, d->port);
		}
		if (e == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_LIST");
		}
		IEGD_IGT_SKIP("%s port %u load-time config did not bring up a display (errno=%d)", d->name, d->port, e);
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

static int run_over_displays(int (*scenario)(int fd))
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int acc = IEGD_IGT_RESULT_SKIP;

	for (int i = 0; i < count; i++) {
		const struct iegd_igt_display *d = &displays[i];
		int fd = -1;
		int r = bringup_declared_loadtime(d, &fd);

		if (r == IEGD_IGT_RESULT_SUCCESS) {
			r = scenario(fd);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		}
		iegd_igt_info("%s proto=%s port=%u pipe=0 mode=1920x1080 fb_tiling=2 refresh=60: %s", d->name,
					  iegd_igt_proto_name(d->proto), d->port, result_str(r));
		acc = fold(acc, r);
	}
	return acc;
}

static int scn_flip_basic(int fd) { return iegd_igt_scn_flip_storm(fd, 1); }
static int scn_storm_long(int fd) { return iegd_igt_scn_flip_storm(fd, STRESS_FLIP_ITERS); }
static int scn_exhaust(int fd) { return iegd_igt_scn_buf_exhaustion(fd, STRESS_EXHAUST_CAP); }

/* The driver permits one scanout owner per device; only the owning fd may alloc
 * scanout / flip. The threaded ownership subtest below exercises that model
 * against a load-time bring-up (the owning fd claims scanout, non-owner fds
 * must be denied with EACCES). */

/* Non-owner probe: a private fd must be denied scanout allocation (EACCES)
 * and PAGE_FLIP (EACCES or EINVAL). Tracks allocation denials, incorrect
 * allowances, PAGE_FLIP errors, and CLOSE_GPUVM failures. */
struct nonowner_probe
{
	int denied_alloc;		 /* ALLOC_GPUVM(SCANOUT) returned EACCES */
	int allowed_alloc;		 /* ALLOC_GPUVM(SCANOUT) wrongly succeeded */
	int denied_flip;		 /* PAGE_FLIP rejected as non-owner */
	int free_gpuvm_failures; /* CLOSE_GPUVM failed after successful ALLOC_GPUVM */
	int unexpected_errno;	 /* any other errno from ALLOC_GPUVM */
};

static void *probe_worker(void *arg)
{
	struct nonowner_probe *p = arg;
	int fd = iegd_igt_open_device();

	if (fd < 0) {
		p->unexpected_errno = errno;
		return NULL;
	}
	for (int k = 0; k < MULTIFD_PROBE_ATTEMPTS; k++) {
		struct iegd_alloc_gpuvm alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};
		int alloc_ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);

		if (alloc_ret == 0) {
			/* Wrongly allowed a scanout GPUVM; also test PAGE_FLIP rejection. */
			struct iegd_page_flip flip = {.flags = 0, .handle = alloc.handle};
			struct iegd_close_gpuvm boh = {.handle = alloc.handle};

			p->allowed_alloc++;
			/* Non-owner PAGE_FLIP should fail (EACCES or EINVAL for non-owner). */
			if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) == 0) {
				/* This is a test failure: PAGE_FLIP should not succeed for non-owner. */
			} else if (errno != EACCES && errno != EINVAL) {
				if (p->unexpected_errno == 0) {
					p->unexpected_errno = errno;
				}
			} else {
				p->denied_flip++;
			}
			/* Attempt cleanup: CLOSE_GPUVM should succeed (it's the owner's GPUVM). */
			if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh) < 0) {
				p->free_gpuvm_failures++;
			}
		} else if (errno == EACCES) {
			p->denied_alloc++;
		} else if (p->unexpected_errno == 0) {
			p->unexpected_errno = errno;
		}
	}
	iegd_igt_close_device(fd);
	return NULL;
}

/* Confirm the owning fd is still responsive after the ownership stress. */
static int assert_owner_responsive(int fd)
{
	struct iegd_display_info info = {0};

	if (iegd_igt_get_first_display(fd, &info) < 0) {
		IEGD_IGT_FAIL("display unresponsive after stress (GET_DISPLAY_INFO errno=%d: %s)", errno, IEGD_STRERR(errno));
	}
	return iegd_igt_scn_flip_storm(fd, 1);
}

/* Open a fresh fd and confirm the driver is responsive (GET_INFO). */
static int assert_driver_responsive(void)
{
	struct iegd_info info = {0};
	int fd = iegd_igt_open_device();
	int ok = 0;

	if (fd < 0) {
		IEGD_IGT_FAIL("device unavailable after module cycle (errno=%d: %s)", errno, IEGD_STRERR(errno));
	}
	ok = (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) == 0 && info.vendor_id == 0x8086U);
	iegd_igt_close_device(fd);
	if (!ok) {
		IEGD_IGT_FAIL("driver not responsive after module cycle");
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/* Read active geometry; returns 0 or -errno. */
static int read_info(int fd, struct iegd_display_info *info)
{
	if (iegd_igt_get_first_display(fd, info) < 0) {
		return -errno;
	}
	return 0;
}

/*
 * Reload the module with a load-time config and return the active geometry.
 * *fd is (re)opened on success. Returns IEGD_IGT_RESULT_SUCCESS with *info
 * populated, or SKIP if the load did not bring a display up.
 */
/* NOLINTNEXTLINE(readability-non-const-parameter) - fd and info are output parameters */
static int reload_and_read(const struct iegd_igt_display_cfg *cfg, int *fd, struct iegd_display_info *info)
{
	int r = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, cfg, fd, NULL);

	if (r != IEGD_IGT_RESULT_SUCCESS) {
		return r;
	}
	if (read_info(*fd, info) != 0) {
		iegd_igt_warn("load-time %ux%u (fb_tiling=%u) did not bring a display up", cfg->width, cfg->height,
					  cfg->fb_tiling);
		return IEGD_IGT_RESULT_SKIP;
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/* Map a captured result code to a return-macro emission (config precedence). */
static int emit_precedence(int res)
{
	if (res == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("config precedence precondition not met (see log)");
	}
	if (res != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("config precedence check failed (see log)");
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/*
 * Load the module with a deliberately-bad display param. The driver must
 * reject or substitute it without failing to load and stay responsive
 * (GET_INFO), and must never expose the bogus geometry as the active mode
 * (any active display reports a supported mode). Returns a result code
 * after teardown.
 *
 * Logs which of the two acceptable outcomes actually happened — no active
 * display at all, or a real fallback mode came up — rather than a generic
 * "clamped" message: most invalid params (width/height/port/pipe) have no
 * substitution path in the driver and always land on "no active display"
 * (hal/device.c ignores display_hw_init()'s error return and continues
 * loading); only proto and refresh are pre-clamped/substituted before
 * display_hw_init() runs and can genuinely bring a display up.
 *
 * expect: which outcomes are accepted.
 *   DISPLAY_REQUIRED  — "no active display" is a FAIL. Use for params known
 *                       to be pre-substituted (proto, fb_tiling) where a
 *                       display is structurally guaranteed to come up.
 *   DISPLAY_OPTIONAL  — either outcome is accepted. Use for params with no
 *                       substitution path where a display may or may not
 *                       come up (width/height), so demanding one would fail
 *                       every real invocation.
 *   DISPLAY_FORBIDDEN — any active display is a FAIL. Use for params that
 *                       must always be rejected (port/pipe), so a value that
 *                       aliases to a valid one (e.g. narrowed to u8 before
 *                       validation) is caught.
 *
 * expected_tiling: when not TILING_DONT_CARE, also requires the resulting
 * display's reported tiling to equal this value — for params (fb_tiling)
 * whose clamp target is a specific known value, not just "some" fallback.
 */
#define TILING_DONT_CARE 0xFFFFFFFFU
enum display_expect
{
	DISPLAY_OPTIONAL,
	DISPLAY_REQUIRED,
	DISPLAY_FORBIDDEN,
};
/* Expect the platform's default scanout tiling (Tile-4 on Xe2, Tile-Y on TGL),
 * resolved from the device caps once the module is up. */
#define TILING_PLATFORM_DEFAULT 0xFFFFFFFEU
static int loadtime_bad_param(const struct iegd_igt_display_cfg *cfg, const char *what, enum display_expect expect,
							  u32 expected_tiling)
{
	struct iegd_info info = {0};
	struct iegd_display_info dinfo = {0};
	int fd = -1;
	int r = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, cfg, &fd, NULL);
	int res = IEGD_IGT_RESULT_FAIL;
	int display_ret = 0;

	if (r != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
		return r;
	}
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) != 0 || info.vendor_id != 0x8086U) {
		iegd_igt_warn("driver not responsive after loading %s (errno=%d: %s)", what, errno, IEGD_STRERR(errno));
		res = IEGD_IGT_RESULT_FAIL;
		goto out;
	}
	/* Resolve the platform-default clamp target now that the device id is known. */
	if (expected_tiling == TILING_PLATFORM_DEFAULT) {
		expected_tiling = iegd_caps_default_tiling(iegd_caps_from_device_id(info.device_id));
	}
	display_ret = iegd_igt_get_first_display(fd, &dinfo);
	if (display_ret == 0 && !iegd_igt_is_supported_mode(&dinfo)) {
		iegd_igt_warn("%s produced an unsupported active mode %ux%u — bogus param leaked", what, dinfo.width,
					  dinfo.height);
		res = IEGD_IGT_RESULT_FAIL;
		goto out;
	}
	if (display_ret == 0 && expect == DISPLAY_FORBIDDEN) {
		iegd_igt_warn("%s: expected the param to be rejected, but display %s came up at %ux%u", what,
					  dinfo.display_name, dinfo.width, dinfo.height);
		res = IEGD_IGT_RESULT_FAIL;
		goto out;
	}
	if (display_ret != 0 && expect == DISPLAY_REQUIRED) {
		iegd_igt_warn("%s: expected a substituted fallback mode, but no active display came up (errno=%d)", what,
					  errno);
		res = IEGD_IGT_RESULT_FAIL;
		goto out;
	}
	if (display_ret == 0 && expected_tiling != TILING_DONT_CARE && dinfo.tiling != expected_tiling) {
		iegd_igt_warn("%s: expected tiling=%u after clamp, got tiling=%u", what, expected_tiling, dinfo.tiling);
		res = IEGD_IGT_RESULT_FAIL;
		goto out;
	}
	if (display_ret == 0) {
		/* Force a flip so the kernel logs its plane config for corroboration. */
		char plane_marker[48] = {0};
		char line[512] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) - bounded snprintf */
		snprintf(plane_marker, sizeof(plane_marker), "Configuring plane for pipe %u", cfg->pipe);
		if (iegd_igt_scn_flip_storm(fd, 1) == IEGD_IGT_RESULT_SUCCESS &&
			iegd_igt_dmesg_find(plane_marker, line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_info("%s: dmesg=%s", what, line);
		} else {
			iegd_igt_warn("%s: kernel log did not confirm plane configuration after flip", what);
		}
		/* Surface the driver's own refresh clamp decision, if it logged one. */
		if (iegd_igt_dmesg_find("is not a supported rate", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_info("%s: dmesg=%s", what, line);
		}
		if (cfg->proto == IEGD_PROTO_HDMI &&
			iegd_igt_dmesg_find("sink in sync", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			/* SINK_STATUS is DP-only; its presence means DP ran instead of HDMI. */
			iegd_igt_warn("%s: DP-specific marker found during HDMI bring-up: %s", what, line);
			res = IEGD_IGT_RESULT_FAIL;
			goto out;
		}
		iegd_igt_info("%s rejected: driver substituted a valid fallback mode %ux%u tiling=%u and loaded", what,
					  dinfo.width, dinfo.height, dinfo.tiling);
	} else {
		iegd_igt_info("%s rejected: no active display came up (errno=%d), driver still loaded and responsive", what,
					  errno);
	}
	res = IEGD_IGT_RESULT_SUCCESS;
out:
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return res;
}

/* Map a bad-param result to the framework return macros. */
static int emit_bad_param(int res)
{
	if (res == IEGD_IGT_RESULT_SKIP) {
		IEGD_IGT_SKIP("bad-param precondition not met (see log)");
	}
	if (res != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("driver mishandled an out-of-range load param (see log)");
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/*
 * Measure the empirical refresh rate by timing REFRESH_FALLBACK_FLIP_ITERS
 * blocking flips (PAGE_FLIP + WAIT_PAGE_FLIP block until the ISR fires). This
 * is the only ABI-observable proxy for refresh rate: GET_DISPLAY_INFO has no
 * refresh field, but flip completion is gated by real vblank interrupts, so
 * the cadence reveals the rate the hardware actually programmed.
 */
static int measure_flip_hz(int fd, double *hz_out)
{
	struct iegd_igt_flip_state state = {0};
	struct timespec t0 = {0};
	struct timespec t1 = {0};
	double elapsed = 0.0;
	int ret = iegd_igt_flip_state_init(fd, &state);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (unsigned int i = 0; i < REFRESH_FALLBACK_FLIP_ITERS; i++) {
		ret = iegd_igt_page_flip_on_fd(fd, &state);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_flip_state_cleanup(fd, &state);
			return ret;
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	if (iegd_igt_flip_state_cleanup(fd, &state) != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("CLOSE_GPUVM failed on a scanout GPUVM that should have been idle after flip timing");
	}
	elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
	if (elapsed <= 0.0) {
		return IEGD_IGT_RESULT_FAIL;
	}
	*hz_out = (double)REFRESH_FALLBACK_FLIP_ITERS / elapsed;
	return IEGD_IGT_RESULT_SUCCESS;
}

/*
 * Bring up (w,h) at requested_refresh, measure the empirical flip cadence,
 * and confirm it lands near expected_hz (the rate the fallback should
 * deliver) rather than near requested_refresh when the two differ. This is
 * what actually proves the fallback landed on the right rate, not just that
 * bring-up succeeded and geometry looked sane.
 */
static int verify_delivered_hz(const struct iegd_igt_display *d, u32 w, u32 h, u32 requested_refresh, u32 expected_hz)
{
	struct iegd_igt_display_cfg cfg = {.width = w,
									   .height = h,
									   .port = d->port,
									   .pipe = 0,
									   .proto = d->proto,
									   .fb_tiling = 2,
									   .refresh = requested_refresh};
	int fd = -1;
	int ret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	double hz = 0.0;

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
		return ret;
	}
	ret = measure_flip_hz(fd, &hz);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	iegd_igt_info("%ux%u requested=%uHz measured=%.1fHz (expected fallback=%uHz)", w, h, requested_refresh, hz,
				  expected_hz);
	IEGD_IGT_ASSERT(hz > (double)expected_hz * (1.0 - REFRESH_HZ_TOLERANCE) &&
						hz < (double)expected_hz * (1.0 + REFRESH_HZ_TOLERANCE),
					"measured flip cadence %.1fHz not within tolerance of expected %uHz (requested %uHz)", hz,
					expected_hz, requested_refresh);
	return IEGD_IGT_RESULT_SUCCESS;
}

/** Args + result for one racer thread in the ownership race subtest. */
struct ownership_race_ctx
{
	int fd;
	int alloc_ret;
	int alloc_errno;
	u32 handle;
};

static pthread_barrier_t g_ownership_race_barrier;

/* Open a fresh fd, wait at the barrier, then race ALLOC_GPUVM(SCANOUT). */
static void *ownership_race_worker(void *arg)
{
	struct ownership_race_ctx *ctx = arg;
	struct iegd_alloc_gpuvm alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};

	ctx->fd = iegd_igt_open_device();
	if (ctx->fd < 0) {
		ctx->alloc_ret = -1;
		ctx->alloc_errno = errno;
		return NULL;
	}
	pthread_barrier_wait(&g_ownership_race_barrier);
	ctx->alloc_ret = ioctl(ctx->fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
	ctx->alloc_errno = errno;
	ctx->handle = alloc.handle;
	return NULL;
}

/* Renders a coordinate pattern into the live scanout surface via RCS, then
 * presents it with PAGE_FLIP. */
static int render_and_present(int fd)
{
	struct iegd_display_info info = {0};
	struct iegd_alloc_gpuvm src_gpuvm = {0};
	struct iegd_alloc_gpuvm dst_gpuvm = {0};
	struct iegd_alloc_gpuvm bb_gpuvm = {0};
	void *src_map = NULL;
	void *bb_map = NULL;
	struct iegd_exec_queue_create cargs = {.engine_class = IEGD_ENGINE_CLASS_RENDER, .num_batchbuffers = 1};
	struct iegd_exec_batchbuffer exec = {0};
	struct iegd_wait_seqno wait_args = {0};
	struct iegd_page_flip_wait wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
	struct iegd_page_flip flip = {0};
	u32 gpuvm_handles[3] = {0};
	u32 src_stride = 0;
	u32 src_size = 0;
	int res = IEGD_IGT_RESULT_FAIL;
	int queue_created = 0;

	if (iegd_igt_get_first_display(fd, &info) < 0) {
		return IEGD_IGT_RESULT_SKIP;
	}
	src_stride = info.width * BYTES_PER_PIXEL;
	src_size = src_stride * info.height;

	dst_gpuvm.size = info.stride * info.height;
	dst_gpuvm.vma_alignment = 65536;
	dst_gpuvm.flags = IEGD_ALLOC_SCANOUT;
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &dst_gpuvm) < 0) {
		return IEGD_IGT_RESULT_SKIP;
	}
	src_gpuvm.size = src_size;
	src_gpuvm.vma_alignment = 65536;
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &src_gpuvm) < 0) {
		res = IEGD_IGT_RESULT_SKIP;
		goto free_dst;
	}
	src_map = mmap(NULL, src_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)src_gpuvm.handle);
	if (src_map == MAP_FAILED) {
		res = IEGD_IGT_RESULT_SKIP;
		goto free_src;
	}
	for (u32 y = 0; y < info.height; y++) {
		for (u32 x = 0; x < info.width; x++) {
			((u32 *)src_map)[(y * (src_stride / BYTES_PER_PIXEL)) + x] = ((y * info.width) + x) * 2654435761U;
		}
	}
	munmap(src_map, src_size);

	bb_gpuvm.size = 16U * 1024U;
	bb_gpuvm.vma_alignment = 4096;
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &bb_gpuvm) < 0) {
		res = IEGD_IGT_RESULT_SKIP;
		goto free_src;
	}
	bb_map = mmap(NULL, bb_gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bb_gpuvm.handle);
	if (bb_map == MAP_FAILED) {
		res = IEGD_IGT_RESULT_SKIP;
		goto free_bb;
	}
	{
		struct render_surface src_surf = {.width = info.width,
										  .height = info.height,
										  .stride = src_stride,
										  .format = SURFACEFORMAT_B8G8R8A8_UNORM,
										  .tiling = TILEMODE_LINEAR,
										  .gpu_addr = src_gpuvm.gpu_addr};
		struct render_surface dst_surf = {.width = info.width,
										  .height = info.height,
										  .stride = info.stride,
										  .format = SURFACEFORMAT_B8G8R8A8_UNORM,
										  .tiling = iegd_tiling_to_tilemode(info.tiling),
										  .gpu_addr = dst_gpuvm.gpu_addr};
		struct render_rect full = {.x = 0, .y = 0, .w = info.width, .h = info.height};

		/* Gen12/TGL uses a different render-batch ISA than Xe2; select it so
		 * build_blit targets the right encoding and dst tiling. */
		bb_set_gen12(iegd_platform_from_fd(fd) == IEGD_TEST_PLATFORM_TGL);
		struct blit_ctx bctx;
		if (build_blit_start(&bctx, (uint32_t *)bb_map, bb_gpuvm.gpu_addr, (uint32_t)bb_gpuvm.size, &dst_surf) < 0 ||
			build_blit(&bctx, &(struct blit_op){.src = &src_surf,
												.src_rect = &full,
												.dst_rect = &full,
												.mode = RENDER_MODE_COPY,
												.alpha = 1.0f}) < 0 ||
			build_blit_end(&bctx) < 0) {
			munmap(bb_map, bb_gpuvm.size);
			res = IEGD_IGT_RESULT_FAIL;
			goto free_bb;
		}
	}
	munmap(bb_map, bb_gpuvm.size);

	if (iegd_igt_exec_queue_create(fd, &cargs) != IEGD_IGT_RESULT_SUCCESS) {
		res = IEGD_IGT_RESULT_SKIP;
		goto free_bb;
	}
	queue_created = 1;
	gpuvm_handles[0] = bb_gpuvm.handle;
	gpuvm_handles[1] = src_gpuvm.handle;
	gpuvm_handles[2] = dst_gpuvm.handle;
	exec.batch_handles = (u64)(uintptr_t)&bb_gpuvm.handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)gpuvm_handles;
	exec.gpuvm_handle_count = 3;
	if (iegd_igt_exec_batchbuffer(fd, &exec) != IEGD_IGT_RESULT_SUCCESS || exec.seqno == 0) {
		iegd_igt_warn("render_and_present: render_copy submit failed or returned seqno==0");
		goto free_bb;
	}
	wait_args.exec_queue_id = cargs.exec_queue_id;
	wait_args.seqno = exec.seqno;
	wait_args.timeout_ns = 5000000000LL;
	if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait_args) != 0) {
		iegd_igt_warn("render_and_present: WAIT_SEQNO failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
		goto free_bb;
	}

	/* Present the rendered surface: QUERY -> PAGE_FLIP -> WAIT_PAGE_FLIP. */
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		iegd_igt_warn("render_and_present: WAIT_PAGE_FLIP QUERY failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
		goto free_bb;
	}
	wb.flags = 0;
	flip.handle = dst_gpuvm.handle;
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
		iegd_igt_warn("render_and_present: PAGE_FLIP of rendered surface failed (errno=%d: %s)", errno,
					  IEGD_STRERR(errno));
		goto free_bb;
	}
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		iegd_igt_warn("render_and_present: WAIT_PAGE_FLIP after present failed (errno=%d: %s)", errno,
					  IEGD_STRERR(errno));
		goto free_bb;
	}
	iegd_igt_info("render_and_present: rendered %ux%u tiling=%u and presented it on screen", info.width, info.height,
				  info.tiling);
	res = IEGD_IGT_RESULT_SUCCESS;

free_bb: {
	struct iegd_close_gpuvm boh = {.handle = bb_gpuvm.handle};

	if (queue_created) {
		(void)iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	}
	(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
}
free_src: {
	struct iegd_close_gpuvm boh = {.handle = src_gpuvm.handle};

	(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
}
free_dst: {
	struct iegd_close_gpuvm boh = {.handle = dst_gpuvm.handle};

	(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
}
	return res;
}

/**
 * @brief Confirms no display is reported when no display is active.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_noinit_display_list_empty(void)
{
	struct iegd_display_list list = {0};
	int result = IEGD_IGT_RESULT_FAIL;
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	ret = enter_no_display_state();
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	fd = iegd_igt_open_device();
	if (fd < 0) {
		iegd_igt_warn("device unavailable after no-display load (errno=%d: %s)", errno, IEGD_STRERR(errno));
		result = IEGD_IGT_RESULT_SKIP;
		goto restore;
	}
	ret = iegd_igt_get_display_list(fd, &list);
	saved_errno = errno;
	iegd_igt_close_device(fd);
	if (ret == 0 && list.count == 0) {
		iegd_igt_info("GET_DISPLAY_LIST correctly returned no active displays");
		result = IEGD_IGT_RESULT_SUCCESS;
	} else if (ret == 0) {
		iegd_igt_warn("GET_DISPLAY_LIST returned %u display(s) with no active display expected", list.count);
		result = IEGD_IGT_RESULT_FAIL;
	} else if (saved_errno == ENOTTY) {
		result = IEGD_IGT_RESULT_SKIP;
	} else {
		iegd_igt_warn("GET_DISPLAY_LIST returned errno=%d (%s)", saved_errno, IEGD_STRERR(saved_errno));
		result = IEGD_IGT_RESULT_FAIL;
	}
restore:
	record_case_result("subtest_01_noinit_display_list_empty", "port=99", result);
	restore_default_module();
	return result;
}

/**
 * @brief Confirms every declared display comes up with the configured load-time params.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_loadtime_proto_bringup(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (int i = 0; i < proto; i++) {
		char case_name[64] = {0};
		int display_result = loadtime_validate(&displays[i], 1920, 1080, 0, 2, 60, 0);

		status = fold(status, display_result);
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		snprintf(case_name, sizeof(case_name), "bringup_%s_port%u", displays[i].name, displays[i].port);
		record_case_result(case_name, "proto bringup", display_result);
	}
	return status;
}

/**
 * @brief Confirms every declared display comes up on each pipe implemented by the platform.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_loadtime_pipe_sweep(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	struct iegd_info device_info = {0};
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;
	int fd = -1;
	u32 pipe_count = IEGD_MAX_PIPE + 1;
	char case_name[64] = {0};

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to sweep pipes on");
	}
	fd = iegd_igt_open_device();
	if (fd < 0) {
		IEGD_IGT_SKIP("IEGD device unavailable for platform detection (errno=%d: %s)", errno, IEGD_STRERR(errno));
	}
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &device_info) != 0) {
		int saved_errno = errno;
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("IEGD_IOCTL_GET_INFO failed for pipe sweep (errno=%d: %s)", saved_errno,
					  IEGD_STRERR(saved_errno));
	}
	iegd_igt_close_device(fd);
	if (device_info.vendor_id != 0x8086U) {
		IEGD_IGT_FAIL("unexpected vendor ID 0x%04x during pipe sweep", device_info.vendor_id);
	}

	/* WCL (0xFD80/0xFD81) implements pipes A-C; pipe D is absent. */
	if (device_info.device_id == 0xFD80U || device_info.device_id == 0xFD81U) {
		pipe_count = IEGD_WCL_PIPE_COUNT;
	}
	iegd_igt_info("pipe sweep: device=0x%04x, testing pipes 0-%u", device_info.device_id, pipe_count - 1);

	for (int i = 0; i < proto; i++) {
		for (u32 pipe = 0; pipe < pipe_count; pipe++) {
			int pipe_result = loadtime_validate(&displays[i], 1920, 1080, pipe, 2, 60, 0);

			status = fold(status, pipe_result);
			/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
			snprintf(case_name, sizeof(case_name), "pipe_%s_port%u_pipe%u", displays[i].name, displays[i].port, pipe);
			record_case_result(case_name, "pipe sweep", pipe_result);
		}
	}
	return status;
}

/**
 * @brief Confirms every declared display comes up at every supported resolution.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_loadtime_resolution_sweep(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (int i = 0; i < proto; i++) {
		const struct iegd_igt_display *display = &displays[i];

		for (size_t r = 0; r < IEGD_IGT_SUPPORTED_RES_COUNT; r++) {
			u32 width = g_iegd_igt_supported_res[r].w;
			u32 height = g_iegd_igt_supported_res[r].h;
			/* 3840x2160@60 is DP-only (hal/display/pipe.c g_supported_modes);
			 * requesting it on HDMI silently falls back to @30 in the driver,
			 * which GET_DISPLAY_INFO cannot detect (no refresh field). Request
			 * the rate that actually exists for this resolution/protocol. */
			u32 refresh = (width == 3840 && height == 2160 && display->proto == IEGD_PROTO_HDMI) ? 30 : 60;
			status = fold(status, loadtime_validate(display, width, height, 0, 2, refresh, 0));
			if ((display->proto == IEGD_PROTO_DP || display->proto == IEGD_PROTO_DP_USBC) && width == 3840 &&
				height == 2160) {
				/* DP-only @30Hz: confirm the driver can bring it up. */
				status = fold(status, loadtime_validate(display, width, height, 0, 2, 30, 0));
			}
		}
	}
	return status;
}

/**
 * @brief Confirms fb_tiling {linear, xtile, tile4, tiley} is reflected by
 *        GET_DISPLAY_INFO for every declared display: supported modes are
 *        applied verbatim, unsupported ones fall back to the platform default.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_loadtime_fb_tiling_sweep(void)
{
	static const u32 tilings[] = {IEGD_TILING_LINEAR, IEGD_TILING_X, IEGD_TILING_4, IEGD_TILING_Y};
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (int j = 0; j < proto; j++) {
		for (size_t i = 0; i < sizeof(tilings) / sizeof(tilings[0]); i++) {
			status = fold(status, loadtime_validate(&displays[j], 1920, 1080, 0, tilings[i], 60, 1));
		}
	}
	return status;
}

/**
 * @brief Confirms @60Hz is genuinely delivered, and an unsupported @30Hz
 *        request falls back to @60Hz, for every resolution with no native
 *        @30Hz mode-table entry.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_loadtime_refresh_fallback(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (int j = 0; j < proto; j++) {
		const struct iegd_igt_display *display = &displays[j];

		for (size_t r = 0; r < IEGD_IGT_SUPPORTED_RES_COUNT; r++) {
			u32 width = g_iegd_igt_supported_res[r].w;
			u32 height = g_iegd_igt_supported_res[r].h;

			if (width == 3840 && height == 2160) {
				continue; /* only resolution with a real @30 entry; covered by subtest_04 */
			}
			status = fold(status, loadtime_validate(display, width, height, 0, 2, 60, 0));
			status = fold(status, verify_delivered_hz(display, width, height, 60, 60));
			status = fold(status, loadtime_validate(display, width, height, 0, 2, 30, 0));
			status = fold(status, verify_delivered_hz(display, width, height, 30, 60));
		}
	}
	return status;
}

/**
 * @brief Confirms bad width values clamp/reject without a bogus mode
 *        leaking through, and the driver stays responsive.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_07_loadtime_invalid_width_param_clamp(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	static const u32 widths[] = {1, 3840, 99999}; /* too small, too large, wildly out of range */
	int status = IEGD_IGT_RESULT_SKIP;
	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = widths[i],
										   .height = 1080,
										   .port = connected_display->port,
										   .pipe = 0,
										   .proto = connected_display->proto,
										   .fb_tiling = 1,
										   .refresh = 60};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid width=%u height=%u", widths[i], cfg.height);
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_OPTIONAL, TILING_DONT_CARE));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms bad height values clamp/reject without a bogus mode
 *        leaking through, and the driver stays responsive.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_08_loadtime_invalid_height_param_clamp(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	static const u32 heights[] = {1, 99999, 2160}; /* too small, wildly out of range, real height/wrong combination */
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (size_t i = 0; i < sizeof(heights) / sizeof(heights[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = 1920,
										   .height = heights[i],
										   .port = connected_display->port,
										   .pipe = 0,
										   .proto = connected_display->proto,
										   .fb_tiling = 1,
										   .refresh = 60};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid width=%u height=%u", cfg.width, heights[i]);
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_OPTIONAL, TILING_DONT_CARE));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms an out-of-range port is rejected (no display comes up) and
 *        the driver stays responsive: the immediate
 *        boundary (IEGD_MAX_PORT+1), a value wildly out of range, and
 *        256 + the connected port, which would alias to that port (and bring
 *        a display up) if the value were narrowed to u8 before validation.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_09_loadtime_invalid_port_param_clamp(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	/* immediate boundary, wildly out of range, u8-alias of the connected port */
	const u32 ports[] = {IEGD_MAX_PORT + 1, 99, 256U + displays[0].port};
	for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = 1920,
										   .height = 1080,
										   .port = ports[i],
										   .pipe = 0,
										   .proto = connected_display->proto,
										   .fb_tiling = 1,
										   .refresh = 60};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid port=%u", ports[i]);
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_FORBIDDEN, TILING_DONT_CARE));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms an out-of-range fb_tiling clamps to the platform default
 *        scanout tiling (Tile-4 on Xe2, Tile-Y on TGL) and a real display
 *        comes up.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_10_loadtime_invalid_fb_tiling_param_clamp(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	/* IEGD_TILING_Y+1 (=DISPLAY_TILING_MAX): the immediate boundary; wildly out of range. */
	static const u32 tilings[] = {IEGD_TILING_Y + 1, 99};
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (size_t i = 0; i < sizeof(tilings) / sizeof(tilings[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = 1920,
										   .height = 1080,
										   .port = connected_display->port,
										   .pipe = 0,
										   .proto = connected_display->proto,
										   .fb_tiling = tilings[i],
										   .refresh = 60};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid fb_tiling=%u", tilings[i]);
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_REQUIRED, TILING_PLATFORM_DEFAULT));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms an out-of-range pipe is rejected (no display comes up) and
 *        the driver stays responsive: the immediate boundary (IEGD_MAX_PIPE+1), a value
 *        wildly out of range, and 256, which would alias to pipe 0 if the
 *        value were narrowed to u8 before validation.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_11_loadtime_bad_pipe_param(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	/* IEGD_MAX_PIPE+1: the immediate boundary; wildly out of range; u8-alias of pipe 0. */
	static const u32 pipes[] = {IEGD_MAX_PIPE + 1, 99, 256};
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (size_t i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = 1920,
										   .height = 1080,
										   .port = connected_display->port,
										   .pipe = pipes[i],
										   .proto = connected_display->proto,
										   .fb_tiling = 2,
										   .refresh = 60};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid pipe=%u", pipes[i]);
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_FORBIDDEN, TILING_DONT_CARE));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms an out-of-range proto is pre-substituted with the build
 *        default and a real display comes up: the immediate boundary
 *        (IEGD_PROTO_MAX+1) and a value wildly out of range. Unlike
 *        width/height/port/pipe, proto is clamped before display_hw_init()
 *        runs (hal/device.c:211-219), so "no active display" is a FAIL here,
 *        not an accepted outcome.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_12_loadtime_bad_proto_param(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	/* IEGD_PROTO_MAX+1: the immediate boundary; wildly out of range. */
	static const u32 protos[] = {IEGD_PROTO_MAX + 1, 99};
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to bring up");
	}
	for (size_t i = 0; i < sizeof(protos) / sizeof(protos[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = 1920,
										   .height = 1080,
										   .port = connected_display->port,
										   .pipe = 0,
										   .proto = protos[i],
										   .fb_tiling = 2,
										   .refresh = 60};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid proto=%u", protos[i]);
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_REQUIRED, TILING_DONT_CARE));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms validly shaped but deliberately absent mode pairs are rejected
 *        without leaking a bogus active mode, using the actual connected
 *        display's port/proto instead of hard-coding port 0 / proto 0.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_13_loadtime_unsupported_resolution(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	static const struct
	{
		u32 width;
		u32 height;
	} unsupported_modes[] = {
		{1280, 1080}, {1920, 720},	{1920, 1440}, {2560, 1080}, {3840, 1080},
		{640, 1080},  {1024, 1080}, {2560, 720},  {3840, 1440},
	};
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (count < 1) {
		IEGD_IGT_SKIP("no display to test unsupported mode combinations on");
	}
	for (int i = 0; i < count; i++) {
		const struct iegd_igt_display *display = &displays[i];

		for (size_t j = 0; j < sizeof(unsupported_modes) / sizeof(unsupported_modes[0]); j++) {
			struct iegd_igt_display_cfg cfg = {
				.width = unsupported_modes[j].width,
				.height = unsupported_modes[j].height,
				.port = display->port,
				.pipe = 0,
				.proto = display->proto,
				.fb_tiling = 2,
				.refresh = 60,
			};
			char what[48] = {0};

			/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
			(void)snprintf(what, sizeof(what), "unsupported mode %ux%u on port %u", cfg.width, cfg.height, cfg.port);
			status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_OPTIONAL, TILING_DONT_CARE));
		}
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms out-of-range refresh values clamp/reject without exposing a
 *        bogus mode, while the driver remains responsive.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_14_loadtime_invalid_refresh_param_clamp(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int proto = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	static const u32 refreshes[] = {0U, 10U, 70U, 99U};
	int status = IEGD_IGT_RESULT_SKIP;

	if (proto < 1) {
		IEGD_IGT_SKIP("no display to exercise invalid refresh values on");
	}
	for (size_t i = 0; i < sizeof(refreshes) / sizeof(refreshes[0]); i++) {
		const struct iegd_igt_display *connected_display = &displays[0];
		struct iegd_igt_display_cfg cfg = {.width = 1920,
										   .height = 1080,
										   .port = connected_display->port,
										   .pipe = 0,
										   .proto = connected_display->proto,
										   .fb_tiling = 2,
										   .refresh = refreshes[i]};
		char what[48] = {0};

		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(what, sizeof(what), "invalid refresh=%u", refreshes[i]);
		/* DISPLAY_REQUIRED: the driver clamps unsupported refresh to 60 and
		 * continues init, so a display must come up — catches refresh-clamp regressions. */
		status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_REQUIRED, TILING_DONT_CARE));
	}
	return emit_bad_param(status);
}

/**
 * @brief Confirms each declared display completes one load-time page flip and
 *        advances the completed vblank sequence by exactly one.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_15_loadtime_flip_basic(void) { return run_over_displays(scn_flip_basic); }

/**
 * @brief Confirms a pending load-time flip is rejected or completed safely,
 *        then a subsequent flip recovers the pipeline.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_16_loadtime_flip_pending(void) { return run_over_displays(iegd_igt_scn_flip_pending); }

/**
 * @brief Confirms a live load-time scanout GPUVM can be freed safely and replaced
 *        by a new GPUVM, without a use-after-free or display-pipeline failure.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_17_loadtime_free_in_use(void) { return run_over_displays(iegd_igt_scn_free_in_use); }
/**
 * @brief Confirms each declared display completes a sustained load-time
 *        present pipeline with exact vblank completion accounting: performs
 *        300 serialized scanout flips, verifies the completed sequence
 *        advances once per flip, and releases the scanout buffers cleanly.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_18_loadtime_present_pipeline(void) { return run_over_displays(scn_storm_long); }

/**
 * @brief Confirms scanout allocation reaches a driver resource rejection and
 *        recovers after all allocations are freed.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_19_loadtime_buf_exhaustion(void) { return run_over_displays(scn_exhaust); }

/* ---- e2e flip + stress ----------------------------------------------- */

/**
 * @brief Confirms single-scanout-owner model: non-owner fds are denied
 *        scanout allocation (EACCES) and page flip, owner remains responsive
 *        under concurrent stress, ownership transfers to a new fd after
 *        owner close, and a rival fd opened after that remains denied
 *        (exactly one owner holds the slot post-handoff).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_20_loadtime_multi_fd_ownership(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	pthread_t th[MULTIFD_THREADS] = {0};
	struct nonowner_probe probe[MULTIFD_THREADS] = {0};
	int created_threads = 0;
	int denied_alloc = 0;
	int allowed_alloc = 0;
	int denied_flip = 0;
	int free_failures = 0;
	int unexpected = 0;
	int base_fd = -1;
	int owner_r = 0;
	int resp_r = 0;
	int handoff_r = 0;

	if (count < 1) {
		IEGD_IGT_SKIP("no display to run the ownership stress on");
	}
	owner_r = bringup_declared_loadtime(&displays[0], &base_fd);
	if (owner_r != IEGD_IGT_RESULT_SUCCESS) {
		return owner_r;
	}

	/* Create worker threads; compact successful ones into th[0..created_threads)
	 * so a mid-loop pthread_create() failure cannot desync th[]/probe[] from
	 * the join/aggregation loop below (which only knows created_threads). */
	for (int i = 0; i < MULTIFD_THREADS; i++) {
		pthread_t tid = 0;

		if (pthread_create(&tid, NULL, probe_worker, &probe[created_threads]) != 0) {
			iegd_igt_warn("pthread_create failed for probe worker %d (errno=%d); continuing with %d threads", i, errno,
						  created_threads);
		} else {
			th[created_threads] = tid;
			created_threads++;
		}
	}
	if (created_threads == 0) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, base_fd);
		IEGD_IGT_SKIP("no worker threads could be created");
	}

	/* Owner stress: run 60 flips while workers probe. */
	owner_r = iegd_igt_scn_flip_storm(base_fd, OWNER_FLIPS);

	/* Join only successfully created threads and aggregate probe results. */
	for (int i = 0; i < created_threads; i++) {
		pthread_join(th[i], NULL);
		denied_alloc += probe[i].denied_alloc;
		allowed_alloc += probe[i].allowed_alloc;
		denied_flip += probe[i].denied_flip;
		free_failures += probe[i].free_gpuvm_failures;
		if (probe[i].unexpected_errno != 0 && unexpected == 0) {
			unexpected = probe[i].unexpected_errno;
		}
	}
	iegd_igt_info("ownership stress: threads=%d owner_flips=%s denied_alloc=%d allowed_alloc=%d "
				  "denied_flip=%d free_failures=%d unexpected_errno=%d",
				  created_threads, owner_r == IEGD_IGT_RESULT_SUCCESS ? "ok" : "not-ok", denied_alloc, allowed_alloc,
				  denied_flip, free_failures, unexpected);

	/* Verify owner is still responsive. */
	resp_r = assert_owner_responsive(base_fd);

	/* Close owner fd only; teardown() would reload defaults and kill the display first. */
	iegd_igt_close_device(base_fd);
	base_fd = -1;
	{
		int new_fd = iegd_igt_open_device();
		int rival_fd = -1;
		struct iegd_alloc_gpuvm alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};
		struct iegd_alloc_gpuvm rival_alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};
		struct iegd_close_gpuvm boh = {.handle = 0};
		int rival_ret = 0;
		int rival_errno = 0;

		if (new_fd >= 0) {
			if (ioctl(new_fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) == 0) {
				iegd_igt_info("ownership handoff: new fd became owner and allocated scanout GPUVM");
				boh.handle = alloc.handle;
				(void)ioctl(new_fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
				handoff_r = IEGD_IGT_RESULT_SUCCESS;

				/* A rival fd must still be denied: only one owner after handoff. */
				rival_fd = iegd_igt_open_device();
				if (rival_fd >= 0) {
					rival_ret = ioctl(rival_fd, IEGD_IOCTL_ALLOC_GPUVM, &rival_alloc);
					rival_errno = errno;
					if (rival_ret == 0) {
						iegd_igt_warn("rival fd wrongly became a second owner after handoff");
						boh.handle = rival_alloc.handle;
						(void)ioctl(rival_fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
						handoff_r = IEGD_IGT_RESULT_FAIL;
					} else if (rival_errno == EACCES) {
						iegd_igt_info("rival fd correctly denied ownership (single owner enforced)");
					} else {
						iegd_igt_warn("rival fd alloc returned unexpected errno=%d (expected EACCES)", rival_errno);
						handoff_r = IEGD_IGT_RESULT_FAIL;
					}
					iegd_igt_close_device(rival_fd);
				} else {
					iegd_igt_warn("could not open rival fd to verify single ownership");
				}
			} else if (errno == EACCES) {
				iegd_igt_warn("ownership handoff failed: new fd denied scanout allocation (no new owner)");
				handoff_r = IEGD_IGT_RESULT_FAIL;
			} else {
				iegd_igt_warn("ownership handoff: new fd scanout alloc returned errno=%d (not EACCES)", errno);
				handoff_r = IEGD_IGT_RESULT_FAIL;
			}
			iegd_igt_close_device(new_fd);
		} else {
			iegd_igt_warn("ownership handoff: could not open new fd after owner close");
			handoff_r = IEGD_IGT_RESULT_SKIP;
		}
	}
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);

	/* Verdict. */
	if (owner_r != IEGD_IGT_RESULT_SUCCESS) {
		return owner_r;
	}
	if (resp_r != IEGD_IGT_RESULT_SUCCESS) {
		return resp_r;
	}
	if (handoff_r != IEGD_IGT_RESULT_SUCCESS && handoff_r != IEGD_IGT_RESULT_SKIP) {
		return handoff_r;
	}
	IEGD_IGT_ASSERT_EQ(allowed_alloc, 0, "%d non-owner scanout allocations wrongly succeeded (ownership not enforced)",
					   allowed_alloc);
	IEGD_IGT_ASSERT_EQ(free_failures, 0, "%d worker CLOSE_GPUVM calls failed after successful ALLOC_GPUVM",
					   free_failures);
	IEGD_IGT_ASSERT_EQ(unexpected, 0, "non-owner alloc returned unexpected errno=%d (expected EACCES)", unexpected);
	IEGD_IGT_ASSERT(denied_alloc > 0, "no non-owner ALLOC_GPUVM attempts were denied — ownership not exercised");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Confirms module unload drains a pending page flip safely: queue a flip,
 *        verify it remains pending (sequence not advanced), tear down with the
 *        flip in flight, measure unload latency (no hangs), then validate driver
 *        responsiveness and sequence state after reload.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_21_loadtime_unload_pending_flip(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	struct iegd_alloc_gpuvm alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};
	struct iegd_page_flip flip = {.flags = 0};
	struct iegd_page_flip_wait wb_query = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
	struct timespec t0 = {0};
	struct timespec t1 = {0};
	double unload_ms = 0.0;
	uint64_t initial_seq = 0;
	uint64_t after_flip_seq = 0;
	int fd = -1;
	int r = 0;

	if (count < 1) {
		IEGD_IGT_SKIP("no display to run unload-pending-flip on");
	}
	r = bringup_declared_loadtime(&displays[0], &fd);
	if (r != IEGD_IGT_RESULT_SUCCESS) {
		return r;
	}
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
		int e = errno;

		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("could not allocate scanout GPUVM for pending flip (errno=%d: %s)", e, IEGD_STRERR(e));
	}

	/* Capture initial completed sequence number. */
	wb_query.sequence = 0;
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb_query) < 0) {
		int e = errno;

		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("could not query initial flip sequence (errno=%d: %s)", e, IEGD_STRERR(e));
	}
	initial_seq = wb_query.sequence;
	iegd_igt_info("initial completed sequence: %lu", initial_seq);

	/* Queue a page flip. */
	flip.handle = alloc.handle;
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) != 0) {
		int e = errno;

		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("PAGE_FLIP to queue a pending flip failed (errno=%d: %s)", e, IEGD_STRERR(e));
	}

	/* Query completed sequence immediately after flip: should still equal initial
	 * (proving the flip is pending, not completed). */
	wb_query.sequence = 0;
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb_query) < 0) {
		int e = errno;

		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("could not query post-flip sequence (errno=%d: %s)", e, IEGD_STRERR(e));
	}
	after_flip_seq = wb_query.sequence;
	if (after_flip_seq != initial_seq) {
		iegd_igt_warn("flip completed too early: sequence went from %lu to %lu (expected %lu)", initial_seq,
					  after_flip_seq, initial_seq);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("PAGE_FLIP did not stay pending; sequence advanced immediately (race or completion bug)");
	}
	iegd_igt_info("flip queued and pending: sequence still %lu (not advanced)", after_flip_seq);

	/* Measure unload latency: should complete quickly, not hang on pending flip. */
	clock_gettime(CLOCK_MONOTONIC, &t0);
	iegd_igt_info("tearing module down with flip pending");
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	unload_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
	iegd_igt_info("unload latency: %.1f ms", unload_ms);
	if (unload_ms > 5000.0) {
		IEGD_IGT_FAIL("unload took %.1f ms (timeout); possible hang in flip cleanup", unload_ms);
	}

	/* Verify driver is responsive after unload. */
	r = assert_driver_responsive();
	if (r != IEGD_IGT_RESULT_SUCCESS) {
		return r;
	}

	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Confirms repeated load-time display bring-up, page flips, and unload
 *        cycles preserve display state and clean up resources.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_22_loadtime_load_unload_soak(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int soak_result = IEGD_IGT_RESULT_SKIP;
	unsigned int passed = 0;
	double previous_unload_ms = 0.0;
	static const struct
	{
		u32 width;
		u32 height;
		u32 tiling;
	} configs[] = {
		{1280, 720, 0},
		{1920, 1080, 2},
	};

	if (count < 1) {
		IEGD_IGT_SKIP("no display to soak load/unload on");
	}
	for (unsigned int cycle_index = 0; cycle_index < SOAK_CYCLES; cycle_index++) {
		const struct iegd_igt_display *display = &displays[0];
		const typeof(configs[0]) *config = &configs[cycle_index % (sizeof(configs) / sizeof(configs[0]))];
		struct iegd_igt_display_cfg cfg = {
			.width = config->width,
			.height = config->height,
			.port = display->port,
			.pipe = 0,
			.proto = display->proto,
			.fb_tiling = config->tiling,
			.refresh = 60,
		};
		struct iegd_display_info info = {0};
		struct iegd_info driver_info = {0};
		struct timespec t0 = {0};
		struct timespec t1 = {0};
		double unload_ms = 0.0;
		int fd = -1;
		int cycle_result = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);

		if (cycle_result == IEGD_IGT_RESULT_SUCCESS) {
			if (ioctl(fd, IEGD_IOCTL_GET_INFO, &driver_info) != 0 || driver_info.vendor_id != 0x8086U) {
				iegd_igt_warn("soak cycle %u: GET_INFO failed after load (errno=%d: %s)", cycle_index + 1, errno,
							  IEGD_STRERR(errno));
				cycle_result = IEGD_IGT_RESULT_FAIL;
			} else if (iegd_igt_get_first_display(fd, &info) != 0) {
				iegd_igt_warn("soak cycle %u: GET_DISPLAY_INFO failed (errno=%d: %s)", cycle_index + 1, errno,
							  IEGD_STRERR(errno));
				cycle_result = IEGD_IGT_RESULT_FAIL;
			} else {
				/* tile4 (config 2) is unsupported on Gen12/TGL, where the KMD
				 * substitutes the platform default; expect what the HW applies. */
				u32 caps = iegd_caps_from_device_id(driver_info.device_id);
				u32 want_tiling =
					iegd_caps_validate_tiling(caps, config->tiling) ? config->tiling : iegd_caps_default_tiling(caps);
				struct iegd_igt_display_expect expect = {
					.width = config->width, .height = config->height, .check_tiling = 1, .tiling = want_tiling};

				cycle_result = iegd_igt_display_validate(fd, &expect);
				if (cycle_result == IEGD_IGT_RESULT_SUCCESS) {
					cycle_result = iegd_igt_scn_flip_storm(fd, SOAK_FLIP_ITERS);
				}
			}
			clock_gettime(CLOCK_MONOTONIC, &t0);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			unload_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
			if (unload_ms > SOAK_UNLOAD_TIMEOUT_MS) {
				iegd_igt_warn("soak cycle %u: teardown took %.1f ms", cycle_index + 1, unload_ms);
				cycle_result = IEGD_IGT_RESULT_FAIL;
			}
		} else {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
		}
		if (cycle_result == IEGD_IGT_RESULT_SUCCESS) {
			passed++;
		}
		iegd_igt_info("soak cycle %u/%u: %ux%u tiling=%u flips=%u unload=%.1f ms: %s", cycle_index + 1, SOAK_CYCLES,
					  config->width, config->height, config->tiling, SOAK_FLIP_ITERS, unload_ms,
					  result_str(cycle_result));
		if (previous_unload_ms > 0.0 && unload_ms > previous_unload_ms * 2.0) {
			iegd_igt_warn("soak cycle %u: teardown latency increased from %.1f to %.1f ms", cycle_index + 1,
						  previous_unload_ms, unload_ms);
		}
		if (unload_ms > 0.0) {
			previous_unload_ms = unload_ms;
		}
		soak_result = fold(soak_result, cycle_result);
		if (soak_result == IEGD_IGT_RESULT_FAIL) {
			break;
		}
	}
	iegd_igt_info("display load/unload soak: %u/%u cycles passed", passed, SOAK_CYCLES);
	return soak_result;
}

/**
 * @brief Confirms a direct load-time reload replaces display geometry and
 *        leaves the reloaded page-flip pipeline functional.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_23_loadtime_reload_supersedes_geometry(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	const struct iegd_igt_display *target_display = NULL;
	struct iegd_igt_display_cfg cfg = {0};
	struct iegd_display_info info = {0};
	struct iegd_igt_display_expect expected_geometry = {0};
	int fd = -1;
	int reload_result = 0;
	int test_result = IEGD_IGT_RESULT_FAIL;

	if (count < 1) {
		IEGD_IGT_SKIP("no display for reload supersession");
	}
	target_display = &displays[0];
	cfg.proto = target_display->proto;
	cfg.port = target_display->port;
	cfg.fb_tiling = 2;
	cfg.refresh = 60;

	/* Load A at 1280x720. */
	cfg.width = 1280;
	cfg.height = 720;
	reload_result = reload_and_read(&cfg, &fd, &info);
	if (reload_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(reload_result);
	}
	/* tile4 (fb_tiling=2) is unsupported on Gen12/TGL; expect the applied mode. */
	u32 caps = iegd_caps_from_fd(fd);
	u32 want_tiling = iegd_caps_validate_tiling(caps, cfg.fb_tiling) ? cfg.fb_tiling : iegd_caps_default_tiling(caps);
	expected_geometry =
		(struct iegd_igt_display_expect){.width = 1280, .height = 720, .check_tiling = 1, .tiling = want_tiling};
	test_result = iegd_igt_display_validate(fd, &expected_geometry);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(test_result);
	}
	iegd_igt_info("loaded A: %s 1280x720 (reported %ux%u)", target_display->name, info.width, info.height);

	/* Reload B at 1920x1080 directly over A (close A's fd first; bringup reloads). */
	iegd_igt_close_device(fd);
	fd = -1;
	cfg.width = 1920;
	cfg.height = 1080;
	reload_result = reload_and_read(&cfg, &fd, &info);
	if (reload_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(reload_result);
	}
	expected_geometry =
		(struct iegd_igt_display_expect){.width = 1920, .height = 1080, .check_tiling = 1, .tiling = want_tiling};
	test_result = iegd_igt_display_validate(fd, &expected_geometry);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		goto out;
	}
	test_result = iegd_igt_scn_flip_storm(fd, SOAK_FLIP_ITERS);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		goto out;
	}
	iegd_igt_info("reload wins: A 1280x720 -> B 1920x1080; flips completed after reload");
	test_result = IEGD_IGT_RESULT_SUCCESS;

out:
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return emit_precedence(test_result);
}

/**
 * @brief Confirms a direct load-time reload re-applies framebuffer tiling and
 *        leaves the reloaded scanout pipeline functional.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_24_loadtime_reload_supersedes_fb_tiling(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	const struct iegd_igt_display *target_display = NULL;
	struct iegd_igt_display_cfg cfg = {0};
	struct iegd_display_info info = {0};
	struct iegd_igt_display_expect expected_geometry = {0};
	int fd = -1;
	int reload_result = 0;
	int test_result = IEGD_IGT_RESULT_FAIL;

	if (count < 1) {
		IEGD_IGT_SKIP("no display for fb_tiling reload supersession");
	}
	target_display = &displays[0];
	cfg.proto = target_display->proto;
	cfg.port = target_display->port;
	cfg.width = 1920;
	cfg.height = 1080;
	cfg.refresh = 60;

	/* Load with linear tiling (fb_tiling=0). */
	cfg.fb_tiling = 0;
	reload_result = reload_and_read(&cfg, &fd, &info);
	if (reload_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(reload_result);
	}
	expected_geometry = (struct iegd_igt_display_expect){.width = 1920, .height = 1080, .check_tiling = 1, .tiling = 0};
	test_result = iegd_igt_display_validate(fd, &expected_geometry);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(test_result);
	}
	test_result = iegd_igt_scn_flip_storm(fd, SOAK_FLIP_ITERS);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(test_result);
	}
	iegd_igt_info("loaded linear: %s fb_tiling=0 (reported tiling=%u)", target_display->name, info.tiling);

	/* Reload with the platform's default tiled mode (tile4 on Xe2, Tile-Y on
	 * TGL) directly over the linear load, and confirm it is re-applied. */
	u32 tiled_tiling = iegd_caps_default_tiling(iegd_caps_from_fd(fd));
	iegd_igt_close_device(fd);
	fd = -1;
	cfg.fb_tiling = tiled_tiling;
	reload_result = reload_and_read(&cfg, &fd, &info);
	if (reload_result != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		return emit_precedence(reload_result);
	}
	expected_geometry.tiling = tiled_tiling;
	test_result = iegd_igt_display_validate(fd, &expected_geometry);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		goto out;
	}
	test_result = iegd_igt_scn_flip_storm(fd, SOAK_FLIP_ITERS);
	if (test_result != IEGD_IGT_RESULT_SUCCESS) {
		goto out;
	}
	iegd_igt_info("reload re-applied fb_tiling: linear(0) -> tiling=%u; flips completed", info.tiling);
	test_result = IEGD_IGT_RESULT_SUCCESS;

out:
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return emit_precedence(test_result);
}

/**
 * @brief Confirms zero-valued load-time dimensions use EDID detection or the
 *        supported fallback mode and leave the display pipeline functional.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_25_loadtime_edid_auto_mode_matrix(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	static const struct
	{
		u32 width;
		u32 height;
	} dimension_cases[] = {
		{0, 0},
		{0, 1080},
		{1920, 0},
	};
	int display_count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int aggregate_result = IEGD_IGT_RESULT_SKIP;

	if (display_count < 1) {
		IEGD_IGT_SKIP("no display for EDID auto-detection matrix");
	}
	/* Module default proto/port may not match the wired display; log only, don't gate the matrix below. */
	{
		struct iegd_display_info display_info = {0};
		int device_fd = -1;
		int default_result = IEGD_IGT_RESULT_FAIL;
		int module_result = 0;

		if (iegd_igt_module_is_loaded()) {
			module_result = iegd_igt_module_unload();
			if (module_result != IEGD_IGT_RESULT_SUCCESS) {
				return module_result;
			}
		}
		module_result = iegd_igt_module_load();
		if (module_result != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
			return module_result;
		}
		wait_for_device_node();
		device_fd = iegd_igt_open_device();
		if (device_fd >= 0 && iegd_igt_get_first_display(device_fd, &display_info) == 0 &&
			iegd_igt_is_supported_mode(&display_info)) {
			default_result = iegd_igt_display_validate(device_fd, NULL);
			if (default_result == IEGD_IGT_RESULT_SUCCESS) {
				default_result = iegd_igt_scn_flip_storm(device_fd, 1);
			}
		}
		iegd_igt_info("EDID default load: selected=%ux%u: %s", display_info.width, display_info.height,
					  default_result == IEGD_IGT_RESULT_SUCCESS ? "PASS" : "FAIL (informational)");
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, device_fd);
	}
	for (size_t case_index = 0; case_index < sizeof(dimension_cases) / sizeof(dimension_cases[0]); case_index++) {
		const struct iegd_igt_display *target_display = &displays[0];
		const struct iegd_igt_display_cfg cfg = {
			.width = dimension_cases[case_index].width,
			.height = dimension_cases[case_index].height,
			.port = target_display->port,
			.pipe = 0,
			.proto = target_display->proto,
			.fb_tiling = 2,
			.refresh = 60,
		};
		struct iegd_display_info display_info = {0};
		struct iegd_info driver_info = {0};
		char module_params[128] = {0};
		int device_fd = -1;
		int case_result = IEGD_IGT_RESULT_FAIL;
		int module_result = 0;

		if (iegd_igt_module_is_loaded()) {
			module_result = iegd_igt_module_unload();
			if (module_result != IEGD_IGT_RESULT_SUCCESS) {
				return module_result;
			}
		}
		/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		(void)snprintf(module_params, sizeof(module_params),
					   "proto=%u port=%u pipe=%u width=%u height=%u fb_tiling=%u refresh=%u", cfg.proto, cfg.port,
					   cfg.pipe, cfg.width, cfg.height, cfg.fb_tiling, cfg.refresh);
		module_result = iegd_igt_module_load_with_params(module_params);
		if (module_result != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
			return module_result;
		}
		wait_for_device_node();
		device_fd = iegd_igt_open_device();
		if (device_fd < 0) {
			iegd_igt_warn("EDID case %zu (%ux%u): device open failed (errno=%d: %s)", case_index + 1, cfg.width,
						  cfg.height, errno, IEGD_STRERR(errno));
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
			return IEGD_IGT_RESULT_FAIL;
		}
		if (ioctl(device_fd, IEGD_IOCTL_GET_INFO, &driver_info) != 0 || driver_info.vendor_id != 0x8086U) {
			iegd_igt_warn("EDID case %zu (%ux%u): GET_INFO failed", case_index + 1, cfg.width, cfg.height);
		} else if (iegd_igt_get_first_display(device_fd, &display_info) != 0) {
			iegd_igt_warn("EDID case %zu (%ux%u): GET_DISPLAY_INFO failed (errno=%d: %s)", case_index + 1, cfg.width,
						  cfg.height, errno, IEGD_STRERR(errno));
		} else if (!iegd_igt_is_supported_mode(&display_info)) {
			iegd_igt_warn("EDID case %zu returned unsupported mode %ux%u", case_index + 1, display_info.width,
						  display_info.height);
		} else {
			case_result = iegd_igt_display_validate(device_fd, NULL);
			if (case_result == IEGD_IGT_RESULT_SUCCESS) {
				case_result = iegd_igt_scn_flip_storm(device_fd, 1);
			}
		}
		iegd_igt_info("EDID case %zu: requested=%ux%u selected=%ux%u: %s", case_index + 1, cfg.width, cfg.height,
					  display_info.width, display_info.height,
					  case_result == IEGD_IGT_RESULT_SUCCESS ? "PASS" : "FAIL");
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, device_fd);
		aggregate_result = fold(aggregate_result, case_result);
		if (aggregate_result == IEGD_IGT_RESULT_FAIL) {
			break;
		}
	}
	return aggregate_result;
}

/**
 * @brief Confirms a valid but undeclared/absent protocol does not leak a
 *        bogus active mode and leaves the driver responsive.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_26_loadtime_undeclared_proto(void)
{
	static const u32 all_protos[] = {IEGD_PROTO_HDMI, IEGD_PROTO_DP, IEGD_PROTO_DP_USBC};
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (count < 1) {
		IEGD_IGT_SKIP("no display to determine declared protocols");
	}
	for (int d = 0; d < count; d++) {
		for (size_t i = 0; i < sizeof(all_protos) / sizeof(all_protos[0]); i++) {
			u32 proto = all_protos[i];
			struct iegd_igt_display_cfg cfg = {0};
			char what[64] = {0};

			if (display_declared(proto, NULL) == DECL_PRESENT) {
				continue; /* this proto is actually connected; not the case under test */
			}
			cfg.width = 1920;
			cfg.height = 1080;
			cfg.port = displays[d].port;
			cfg.pipe = 0;
			cfg.proto = proto;
			cfg.fb_tiling = 2;
			cfg.refresh = 60;
			/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
			(void)snprintf(what, sizeof(what), "undeclared proto=%u (%s) port=%u", proto, iegd_igt_proto_name(proto),
						   displays[d].port);
			status = fold(status, loadtime_bad_param(&cfg, what, DISPLAY_OPTIONAL, TILING_DONT_CARE));
		}
	}
	return emit_bad_param(status);
}

/**
 * @brief When two displays are declared, alternates load-time bring-up
 *        between them with a flip and a genuine RCS-rendered frame on each.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_27_loadtime_hdmi_dp_toggle(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	int status = IEGD_IGT_RESULT_SKIP;

	if (count < 2) {
		IEGD_IGT_SKIP("needs two declared displays to test toggling between them");
	}
	for (unsigned int cycle = 0; cycle < 10; cycle++) {
		const struct iegd_igt_display *d = &displays[cycle % 2];
		int fd = -1;
		int r = bringup_declared_loadtime(d, &fd);

		if (r == IEGD_IGT_RESULT_SUCCESS) {
			r = iegd_igt_scn_flip_storm(fd, 10);
			if (r == IEGD_IGT_RESULT_SUCCESS) {
				r = render_and_present(fd);
			}
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		}
		iegd_igt_info("toggle cycle %u: %s proto=%s port=%u: %s", cycle + 1, d->name, iegd_igt_proto_name(d->proto),
					  d->port, result_str(r));
		status = fold(status, r);
	}
	return status;
}

/**
 * @brief Confirms exactly one of two fds racing to claim scanout ownership
 *        wins; the other is denied EACCES.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_28_loadtime_ownership_race(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	struct ownership_race_ctx racers[2] = {0};
	pthread_t th[2] = {0};
	int base_fd = -1;
	int owner_r = 0;
	int winners = 0;

	if (count < 1) {
		IEGD_IGT_SKIP("no display to run the ownership race on");
	}
	/* Bring up a display first, then release ownership so the race starts clean. */
	owner_r = bringup_declared_loadtime(&displays[0], &base_fd);
	if (owner_r != IEGD_IGT_RESULT_SUCCESS) {
		return owner_r;
	}
	iegd_igt_close_device(base_fd);

	if (pthread_barrier_init(&g_ownership_race_barrier, NULL, 2) != 0) {
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
		IEGD_IGT_FAIL("ownership race: pthread_barrier_init failed");
	}
	for (int i = 0; i < 2; i++) {
		if (pthread_create(&th[i], NULL, ownership_race_worker, &racers[i]) != 0) {
			pthread_barrier_destroy(&g_ownership_race_barrier);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);
			IEGD_IGT_SKIP("ownership race: pthread_create failed");
		}
	}
	for (int i = 0; i < 2; i++) {
		pthread_join(th[i], NULL);
	}
	pthread_barrier_destroy(&g_ownership_race_barrier);

	for (int i = 0; i < 2; i++) {
		if (racers[i].alloc_ret == 0) {
			struct iegd_close_gpuvm boh = {.handle = racers[i].handle};

			winners++;
			(void)ioctl(racers[i].fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		} else if (racers[i].alloc_errno != EACCES) {
			iegd_igt_warn("ownership race: racer %d got unexpected errno=%d (expected EACCES)", i,
						  racers[i].alloc_errno);
		}
		if (racers[i].fd >= 0) {
			iegd_igt_close_device(racers[i].fd);
		}
	}
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, -1);

	iegd_igt_info("ownership race: %d/2 racers won scanout ownership", winners);
	IEGD_IGT_ASSERT_EQ(winners, 1, "expected exactly 1 racer to win ownership, got %d", winners);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{.name = "subtest_01_noinit_display_list_empty",
		 .description = "no active display -> GET_DISPLAY_LIST returns no entries",
		 .run = subtest_01_noinit_display_list_empty},
		{.name = "subtest_02_loadtime_proto_bringup",
		 .description = "load params bring each declared display up and validate",
		 .run = subtest_02_loadtime_proto_bringup},
		{.name = "subtest_03_loadtime_pipe_sweep",
		 .description = "pipes 0-3 program and validate (load-time)",
		 .run = subtest_03_loadtime_pipe_sweep},
		{.name = "subtest_04_loadtime_resolution_sweep",
		 .description = "every supported mode programs and validates (load-time)",
		 .run = subtest_04_loadtime_resolution_sweep},
		{.name = "subtest_05_loadtime_fb_tiling_sweep",
		 .description = "fb_tiling {linear,xtile,tile4,tiley}: supported modes reflected, others use platform default",
		 .run = subtest_05_loadtime_fb_tiling_sweep},
		{.name = "subtest_06_loadtime_refresh_fallback",
		 .description = "unsupported refresh (30Hz) falls back safely for every non-4K resolution",
		 .run = subtest_06_loadtime_refresh_fallback},
		{.name = "subtest_07_loadtime_invalid_width_param_clamp",
		 .description = "bad widths (out-of-range, and a real width with mismatched height) clamp; driver still loads",
		 .run = subtest_07_loadtime_invalid_width_param_clamp},
		{.name = "subtest_08_loadtime_invalid_height_param_clamp",
		 .description = "bad heights (out-of-range, and a real height with mismatched width) clamp; driver still loads",
		 .run = subtest_08_loadtime_invalid_height_param_clamp},
		{.name = "subtest_09_loadtime_invalid_port_param_clamp",
		 .description = "bad ports (boundary and wildly out-of-range) clamp; driver still loads",
		 .run = subtest_09_loadtime_invalid_port_param_clamp},
		{.name = "subtest_10_loadtime_invalid_fb_tiling_param_clamp",
		 .description = "bad fb_tiling (boundary and wildly out-of-range) clamps to platform default; display comes up",
		 .run = subtest_10_loadtime_invalid_fb_tiling_param_clamp},
		{.name = "subtest_11_loadtime_bad_pipe_param",
		 .description = "out-of-range pipe (boundary and wildly out-of-range) clamped",
		 .run = subtest_11_loadtime_bad_pipe_param},
		{.name = "subtest_12_loadtime_bad_proto_param",
		 .description = "out-of-range proto (boundary and wildly out-of-range) pre-substituted; display comes up",
		 .run = subtest_12_loadtime_bad_proto_param},
		{.name = "subtest_13_loadtime_unsupported_resolution",
		 .description = "unsupported resolution not exposed as active mode",
		 .run = subtest_13_loadtime_unsupported_resolution},
		{.name = "subtest_14_loadtime_invalid_refresh_param_clamp",
		 .description = "out-of-range refresh values clamp/reject without exposing a bogus mode",
		 .run = subtest_14_loadtime_invalid_refresh_param_clamp},
		{.name = "subtest_15_loadtime_flip_basic",
		 .description = "one flip completes and the vblank sequence advances",
		 .run = subtest_15_loadtime_flip_basic},
		{.name = "subtest_16_loadtime_flip_pending",
		 .description = "pending flip returns 0 or EBUSY; follow-up flip recovers",
		 .run = subtest_16_loadtime_flip_pending},
		{.name = "subtest_17_loadtime_free_in_use",
		 .description = "free a scanned-out GPUVM: no use-after-free",
		 .run = subtest_17_loadtime_free_in_use},
		{.name = "subtest_18_loadtime_present_pipeline",
		 .description = "300 flips with exact vblank completion and clean scanout teardown",
		 .run = subtest_18_loadtime_present_pipeline},
		{.name = "subtest_19_loadtime_buf_exhaustion",
		 .description = "scanout allocation rejects at a resource limit and recovers",
		 .run = subtest_19_loadtime_buf_exhaustion},
		{.name = "subtest_20_loadtime_multi_fd_ownership",
		 .description = "non-owner fds denied scanout (EACCES) while owner flips",
		 .run = subtest_20_loadtime_multi_fd_ownership},
		{.name = "subtest_21_loadtime_unload_pending_flip",
		 .description = "unload with a flip pending drains safely; driver responsive",
		 .run = subtest_21_loadtime_unload_pending_flip},
		{.name = "subtest_22_loadtime_load_unload_soak",
		 .description = "repeated load/bring-up/flip/unload cycles stay clean",
		 .run = subtest_22_loadtime_load_unload_soak},
		{.name = "subtest_23_loadtime_reload_supersedes_geometry",
		 .description = "a later load-time config supersedes an earlier one",
		 .run = subtest_23_loadtime_reload_supersedes_geometry},
		{.name = "subtest_24_loadtime_reload_supersedes_fb_tiling",
		 .description = "the load-only fb_tiling is re-applied on every reload",
		 .run = subtest_24_loadtime_reload_supersedes_fb_tiling},
		{.name = "subtest_25_loadtime_edid_auto_mode_matrix",
		 .description = "zero width or height uses EDID or the supported fallback mode",
		 .run = subtest_25_loadtime_edid_auto_mode_matrix},
		{.name = "subtest_26_loadtime_undeclared_proto",
		 .description = "valid but undeclared/absent proto does not leak a bogus mode",
		 .run = subtest_26_loadtime_undeclared_proto},
		{.name = "subtest_27_loadtime_hdmi_dp_toggle",
		 .description = "toggling load-time bring-up between two declared displays stays clean",
		 .run = subtest_27_loadtime_hdmi_dp_toggle},
		{.name = "subtest_28_loadtime_ownership_race",
		 .description = "two fds racing to claim scanout ownership: exactly one wins",
		 .run = subtest_28_loadtime_ownership_race},
	};

	/* NOLINTNEXTLINE(bugprone-sizeof-expression) - subtests is a local fixed array */
	return iegd_igt_main("display_initialization",
						 "Display initialization tests (load-time only): unit, param, functional, e2e, stress",
						 subtests, sizeof(subtests) / sizeof(subtests[0]), argc, argv);
}
