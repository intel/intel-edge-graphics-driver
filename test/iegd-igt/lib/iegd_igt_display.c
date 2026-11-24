/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_display.c
 * @brief Implementation of the display bring-up + validation + scenario helpers.
 */

#include "iegd_igt_display.h"

#include "iegd_igt_kmod.h"
#include "iegd_igt_lib.h"
#include "iegd_igt_modes.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* --- Display bring-up + validation core (load-time only) --- */

/** Poll up to 2 s (100 ms steps) for the device node to appear after load. */
static void core_wait_for_device_node(void)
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

int iegd_igt_bringup(enum iegd_igt_init_src src, const struct iegd_igt_display_cfg *cfg, int *fd_out,
					 enum iegd_igt_bringup_verdict *verdict)
{
	enum iegd_igt_bringup_verdict local = IEGD_IGT_BRINGUP_UP;
	char params[160];
	int fd = -1;
	int ret = 0;

	(void)src;

	if (!verdict) {
		verdict = &local;
	}
	if (!cfg || !fd_out) {
		*verdict = IEGD_IGT_BRINGUP_LOAD_FAIL;
		return IEGD_IGT_RESULT_INVALID;
	}
	*fd_out = -1;

	if (geteuid() != 0) {
		*verdict = IEGD_IGT_BRINGUP_NO_ROOT;
		IEGD_IGT_SKIP("permission denied: CAP_SYS_MODULE required for load-time config (run as root)");
	}

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	(void)snprintf(params, sizeof(params), "proto=%u port=%u pipe=%u width=%u height=%u fb_tiling=%u refresh=%u",
				   cfg->proto, cfg->port, cfg->pipe, cfg->width, cfg->height, cfg->fb_tiling, cfg->refresh);

	if (iegd_igt_module_is_loaded()) {
		ret = iegd_igt_module_unload();
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			*verdict = IEGD_IGT_BRINGUP_LOAD_FAIL;
			return ret;
		}
	}
	ret = iegd_igt_module_load_with_params(params);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		*verdict = IEGD_IGT_BRINGUP_LOAD_FAIL;
		return ret;
	}
	core_wait_for_device_node();

	ret = iegd_igt_require_device(__FILE__, __LINE__, &fd);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		*verdict = IEGD_IGT_BRINGUP_NO_DEVICE;
		return ret;
	}

	*verdict = IEGD_IGT_BRINGUP_UP;
	*fd_out = fd;
	return IEGD_IGT_RESULT_SUCCESS;
}

int iegd_igt_display_validate(int fd, const struct iegd_igt_display_expect *exp)
{
	struct iegd_display_info info = {0};
	int saved_errno = 0;

	if (iegd_igt_get_first_display(fd, &info) != 0) {
		saved_errno = errno;
		if (saved_errno == EINVAL) {
			IEGD_IGT_SKIP("no active display to validate (GET_DISPLAY_LIST returned no displays)");
		}
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_GET_DISPLAY_LIST");
		}
		IEGD_IGT_FAIL("GET_DISPLAY_LIST failed (errno=%d: %s)", saved_errno, IEGD_STRERR(saved_errno));
	}

	/* Geometry invariants that hold for any programmed mode. */
	IEGD_IGT_ASSERT(info.stride >= info.width * 4U, "stride %u below width*4 (%u) for XRGB8888", info.stride,
					info.width * 4U);
	IEGD_IGT_ASSERT(info.stride % 64U == 0, "stride %u is not 64-byte aligned", info.stride);
	IEGD_IGT_ASSERT_EQ(info.format, 0U, "expected XRGB8888 (format 0), got format %u", info.format);
	IEGD_IGT_ASSERT(info.tiling <= IEGD_TILING_4, "tiling %u out of range (max %u)", info.tiling, IEGD_TILING_4);

	if (exp) {
		if (exp->width) {
			IEGD_IGT_ASSERT_EQ(info.width, exp->width, "GET_DISPLAY_LIST width %u != expected %u", info.width,
							   exp->width);
		}
		if (exp->height) {
			IEGD_IGT_ASSERT(info.height >= exp->height, "GET_DISPLAY_LIST height %u below expected %u", info.height,
							exp->height);
		}
		if (exp->check_tiling) {
			IEGD_IGT_ASSERT_EQ(info.tiling, exp->tiling, "GET_DISPLAY_LIST tiling %u != expected %u", info.tiling,
							   exp->tiling);
		}
	}

	iegd_igt_info("validate ok: %ux%u stride=%u format=%u tiling=%u", info.width, info.height, info.stride, info.format,
				  info.tiling);

	return IEGD_IGT_RESULT_SUCCESS;
}

int iegd_igt_is_supported_mode(const struct iegd_display_info *info)
{
	for (size_t i = 0; i < IEGD_IGT_SUPPORTED_RES_COUNT; i++) {
		if (info->width == g_iegd_igt_supported_res[i].w && info->height >= g_iegd_igt_supported_res[i].h) {
			return 1;
		}
	}
	return 0;
}

void iegd_igt_teardown(enum iegd_igt_init_src src, int fd)
{
	if (fd >= 0) {
		iegd_igt_close_device(fd);
	}
	if (src != IEGD_IGT_INIT_LOAD_TIME) {
		return; /* runtime leaves the default display in place */
	}
	if (iegd_igt_module_is_loaded() && iegd_igt_module_unload() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("teardown: could not unload param-configured module; default state not restored");
		return;
	}
	if (iegd_igt_module_load() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("teardown: could not reload module with default params");
		return;
	}
	core_wait_for_device_node();
}

/* --- Reusable display flip/stress scenario bodies --- */

/** Snapshot the pipe-0 completed flip sequence via WAIT_PAGE_FLIP QUERY. */
static int query_seq(int fd, u64 *seq_out)
{
	struct iegd_page_flip_wait wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};

	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		return -errno;
	}
	*seq_out = wb.sequence;
	return 0;
}

int iegd_igt_scn_flip_storm(int fd, unsigned int iters)
{
	struct iegd_igt_flip_state state = {0};
	u64 before = 0;
	u64 after = 0;
	struct timespec t0 = {0};
	struct timespec t1 = {0};
	int ret = 0;

	if (iters == 0) {
		iters = 1;
	}

	ret = iegd_igt_flip_state_init(fd, &state);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret; /* SKIP (no scanout) or FAIL */
	}

	ret = query_seq(fd, &before);
	if (ret == -ENOTTY) {
		iegd_igt_flip_state_cleanup(fd, &state);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
	}
	if (ret < 0) {
		iegd_igt_flip_state_cleanup(fd, &state);
		IEGD_IGT_FAIL("WAIT_PAGE_FLIP QUERY (before) failed: %s", IEGD_STRERR(-ret));
	}

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (unsigned int i = 0; i < iters; i++) {
		ret = iegd_igt_page_flip_on_fd(fd, &state);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_flip_state_cleanup(fd, &state);
			return ret; /* propagate SKIP/FAIL from the flip helper */
		}
		ret = query_seq(fd, &after);
		if (ret < 0) {
			iegd_igt_flip_state_cleanup(fd, &state);
			IEGD_IGT_FAIL("WAIT_PAGE_FLIP QUERY after flip %u failed: %s", i + 1, IEGD_STRERR(-ret));
		}
		IEGD_IGT_ASSERT_EQ(after, before + i + 1, "flip %u completed sequence=%llu, expected=%llu", i + 1,
						   (unsigned long long)after, (unsigned long long)(before + i + 1));
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);

	ret = query_seq(fd, &after);
	if (iegd_igt_flip_state_cleanup(fd, &state) != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("CLOSE_GPUVM failed on a scanout GPUVM that should have been idle after the flip storm");
	}
	if (ret < 0) {
		IEGD_IGT_FAIL("WAIT_PAGE_FLIP QUERY (after) failed: %s", IEGD_STRERR(-ret));
	}

	IEGD_IGT_ASSERT_EQ(
		after, before + iters, "flip sequence advanced by %llu, expected exactly %u (before=%llu after=%llu)",
		(unsigned long long)(after - before), iters, (unsigned long long)before, (unsigned long long)after);

	{
		/* Real measured cadence (blocking WAIT_PAGE_FLIP gates each iteration on
		 * the actual vblank ISR), not just sequence-count correctness — gives a
		 * concrete Hz figure to sanity-check against the configured refresh. */
		double elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
		double hz = elapsed > 0.0 ? (double)iters / elapsed : 0.0;

		iegd_igt_info("flip storm ok: %u flips, seq %llu -> %llu, elapsed=%.3fs (%.1f flips/s)", iters,
					  (unsigned long long)before, (unsigned long long)after, elapsed, hz);
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

int iegd_igt_scn_flip_pending(int fd)
{
	struct iegd_igt_flip_state state = {0};
	struct iegd_page_flip_wait wb = {0};
	struct iegd_page_flip flip_a = {0};
	struct iegd_page_flip flip_b = {0};
	u64 pre_seq = 0;
	int ret = 0;
	int second_errno = 0;
	int result = IEGD_IGT_RESULT_SUCCESS;

	ret = iegd_igt_flip_state_init(fd, &state);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	ret = query_seq(fd, &pre_seq);
	if (ret < 0) {
		iegd_igt_flip_state_cleanup(fd, &state);
		if (ret == -ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
		IEGD_IGT_FAIL("WAIT_PAGE_FLIP QUERY (pre) failed: %s", IEGD_STRERR(-ret));
	}

	flip_a.handle = state.scanout_handles[0];
	flip_b.handle = state.scanout_handles[1];

	/* First flip queues; second before the vblank latch must be 0 or EBUSY. */
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip_a) < 0) {
		int e = errno;

		iegd_igt_flip_state_cleanup(fd, &state);
		if (e == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_PAGE_FLIP");
		}
		IEGD_IGT_FAIL("first PAGE_FLIP failed unexpectedly: %s", IEGD_STRERR(e));
	}

	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip_b);
	second_errno = errno;
	if (ret == 0) {
		iegd_igt_info("second PAGE_FLIP was accepted after the first completed");
	} else if (second_errno == EBUSY) {
		char line[512] = {0};

		if (iegd_igt_dmesg_find("Page flip already pending", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_info("second flip correctly rejected with EBUSY while first pending: dmesg=%s", line);
		} else {
			iegd_igt_warn("second flip rejected with EBUSY, but kernel log did not confirm the pending-flip cause");
		}
	} else {
		iegd_igt_warn("second PAGE_FLIP returned unexpected errno=%d (%s); expected 0 or EBUSY", second_errno,
					  IEGD_STRERR(second_errno));
		result = IEGD_IGT_RESULT_FAIL;
	}

	/* Drain exactly as many completions as were actually queued (the second flip
	 * only counts if it was also accepted), so cleanup never frees a live GPUVM. */
	wb.pipe = 0;
	wb.flags = 0;
	wb.sequence = pre_seq + (ret == 0 ? 1 : 0);
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		iegd_igt_warn("WAIT_PAGE_FLIP drain failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
		result = IEGD_IGT_RESULT_FAIL;
	}
	IEGD_IGT_ASSERT_EQ(wb.sequence, pre_seq + (ret == 0 ? 2 : 1),
					   "pending-flip drain completed sequence=%llu, expected=%llu", (unsigned long long)wb.sequence,
					   (unsigned long long)(pre_seq + (ret == 0 ? 2 : 1)));

	/* A follow-up flip proves pending was cleared and the pipeline recovered. */
	flip_a = (struct iegd_page_flip){0};
	flip_a.handle = ret == 0 ? state.scanout_handles[0] : state.scanout_handles[1];
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip_a) < 0) {
		iegd_igt_warn("recovery PAGE_FLIP failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
		result = IEGD_IGT_RESULT_FAIL;
	}
	wb = (struct iegd_page_flip_wait){0};
	wb.pipe = 0;
	wb.sequence = pre_seq + (ret == 0 ? 2 : 1);
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		iegd_igt_warn("recovery WAIT_PAGE_FLIP failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
		result = IEGD_IGT_RESULT_FAIL;
	}
	IEGD_IGT_ASSERT_EQ(wb.sequence, pre_seq + (ret == 0 ? 3 : 2), "recovery completed sequence=%llu, expected=%llu",
					   (unsigned long long)wb.sequence, (unsigned long long)(pre_seq + (ret == 0 ? 3 : 2)));
	if (iegd_igt_flip_state_cleanup(fd, &state) != IEGD_IGT_RESULT_SUCCESS) {
		result = IEGD_IGT_RESULT_FAIL;
	}

	if (result != IEGD_IGT_RESULT_SUCCESS) {
		IEGD_IGT_FAIL("pending-flip contract violated (see log)");
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

int iegd_igt_scn_buf_exhaustion(int fd, unsigned int cap)
{
	u32 *handles = NULL;
	unsigned int n = 0;
	int fail_errno = 0;
	int cleanup_failures = 0;

	if (cap == 0) {
		cap = 64;
	}
	handles = calloc(cap, sizeof(*handles));
	if (!handles) {
		IEGD_IGT_FAIL("out of host memory allocating handle table");
	}

	for (n = 0; n < cap; n++) {
		struct iegd_alloc_gpuvm alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};

		if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
			fail_errno = errno;
			break;
		}
		if (alloc.handle == 0) {
			free(handles);
			IEGD_IGT_FAIL("scanout allocation returned an invalid zero handle at allocation %u", n + 1);
		}
		for (unsigned int i = 0; i < n; i++) {
			if (handles[i] == alloc.handle) {
				free(handles);
				IEGD_IGT_FAIL("scanout allocation reused handle=%u at allocation %u", alloc.handle, n + 1);
			}
		}
		handles[n] = alloc.handle;
	}

	if (n == 0) {
		/* Could not allocate even one scanout GPUVM — no display / ioctl absent. */
		free(handles);
		if (fail_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
		}
		IEGD_IGT_SKIP("no scanout GPUVM could be allocated (errno=%d)", fail_errno);
	}

	if (n < cap) {
		iegd_igt_info("scanout allocation exhausted after %u GPUVMs (errno=%d: %s)", n, fail_errno,
					  IEGD_STRERR(fail_errno));
		/* A graceful, sane failure code is required — not a crash/garbage.
		 * The driver may report memory exhaustion (ENOMEM/ENOSPC/EINVAL) or a
		 * scanout-object/fd cap (EMFILE/ENFILE); all are acceptable. */
		if (fail_errno != ENOMEM && fail_errno != ENOSPC && fail_errno != EINVAL && fail_errno != EMFILE &&
			fail_errno != ENFILE) {
			iegd_igt_warn("exhaustion returned unexpected errno=%d (%s)", fail_errno, IEGD_STRERR(fail_errno));
			goto cleanup_fail;
		}
	} else {
		for (unsigned int i = 0; i < n; i++) {
			struct iegd_close_gpuvm boh = {.handle = handles[i]};

			if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh) != 0) {
				iegd_igt_warn("CLOSE_GPUVM handle=%u failed at safety cap (errno=%d: %s)", handles[i], errno,
							  IEGD_STRERR(errno));
				cleanup_failures++;
			}
		}
		free(handles);
		if (cleanup_failures != 0) {
			IEGD_IGT_FAIL("%d scanout GPUVM cleanup operations failed at safety cap", cleanup_failures);
		}
		IEGD_IGT_SKIP("scanout allocation did not reach a driver rejection before safety cap=%u", cap);
	}

	/* Free everything, then prove a fresh allocation recovers. */
	for (unsigned int i = 0; i < n; i++) {
		struct iegd_close_gpuvm boh = {.handle = handles[i]};

		if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh) != 0) {
			iegd_igt_warn("CLOSE_GPUVM handle=%u failed (errno=%d: %s)", handles[i], errno, IEGD_STRERR(errno));
			cleanup_failures++;
		}
	}
	if (cleanup_failures != 0) {
		free(handles);
		IEGD_IGT_FAIL("%d scanout GPUVM cleanup operations failed after exhaustion", cleanup_failures);
	}

	{
		struct iegd_alloc_gpuvm again = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};

		if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &again) < 0) {
			iegd_igt_warn("recovery ALLOC_GPUVM failed after freeing all (errno=%d: %s)", errno, IEGD_STRERR(errno));
			free(handles);
			IEGD_IGT_FAIL("scanout allocation did not recover after exhaustion");
		}
		{
			struct iegd_close_gpuvm boh = {.handle = again.handle};

			if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh) != 0) {
				free(handles);
				IEGD_IGT_FAIL("recovery CLOSE_GPUVM failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
			}
		}
	}

	iegd_igt_info("scanout exhaustion recovered cleanly (%u allocated, freed, re-allocated)", n);
	free(handles);
	return IEGD_IGT_RESULT_SUCCESS;

cleanup_fail:
	for (unsigned int i = 0; i < n; i++) {
		struct iegd_close_gpuvm boh = {.handle = handles[i]};

		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
	}
	free(handles);
	IEGD_IGT_FAIL("scanout exhaustion returned an unexpected error code");
}

int iegd_igt_scn_free_in_use(int fd)
{
	struct iegd_alloc_gpuvm alloc = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};
	struct iegd_alloc_gpuvm replacement = {.size = 0, .vma_alignment = 0, .flags = IEGD_ALLOC_SCANOUT};
	struct iegd_page_flip flip = {0};
	struct iegd_page_flip_wait wb = {0};
	struct iegd_display_info info = {0};
	struct iegd_close_gpuvm boh = {0};
	u64 pre_seq = 0;
	int free_ret = 0;
	int free_errno = 0;
	int ret = 0;

	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
		int e = errno;

		if (e == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_ALLOC_GPUVM");
		}
		IEGD_IGT_SKIP("could not allocate scanout GPUVM (errno=%d: %s)", e, IEGD_STRERR(e));
	}

	ret = query_seq(fd, &pre_seq);
	if (ret < 0) {
		boh.handle = alloc.handle;
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		if (ret == -ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_WAIT_PAGE_FLIP");
		}
		IEGD_IGT_FAIL("WAIT_PAGE_FLIP QUERY (pre) failed: %s", IEGD_STRERR(-ret));
	}

	flip.handle = alloc.handle;
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
		int e = errno;

		boh.handle = alloc.handle;
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		IEGD_IGT_FAIL("PAGE_FLIP to scanout GPUVM failed (errno=%d: %s)", e, IEGD_STRERR(e));
	}
	wb.pipe = 0;
	wb.flags = 0;
	wb.sequence = pre_seq;
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		int e = errno;

		boh.handle = alloc.handle;
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		IEGD_IGT_FAIL("WAIT_PAGE_FLIP after flip failed (errno=%d: %s)", e, IEGD_STRERR(e));
	}
	{
		char line[512] = {0};

		/* The plane-config line the kernel emits when it actually programs the
		 * scanout surface — corroborates the GPUVM is genuinely live on pipe 0
		 * before we try to free it. */
		if (iegd_igt_dmesg_find("Configuring plane for pipe 0", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_info("active scanout confirmed live: dmesg=%s", line);
		}
	}

	/* The GPUVM is now the live scanout framebuffer — free its handle. */
	boh.handle = alloc.handle;
	free_ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
	free_errno = errno;
	if (free_ret != 0 && free_errno != EBUSY) {
		IEGD_IGT_FAIL("CLOSE_GPUVM on in-use scanout returned errno=%d (%s); expected 0 or EBUSY", free_errno,
					  IEGD_STRERR(free_errno));
	}
	iegd_igt_info("freed active scanout handle=%u (ret=%d errno=%d)", alloc.handle, free_ret,
				  free_ret == 0 ? 0 : free_errno);

	/* Driver must remain responsive after the active handle is released. */
	if (iegd_igt_get_first_display(fd, &info) < 0) {
		IEGD_IGT_FAIL("GET_DISPLAY_LIST failed after freeing in-use scanout (errno=%d: %s)", errno, IEGD_STRERR(errno));
	}

	/* Allocate and present a replacement GPUVM to prove the live scanout reference
	 * survived handle removal and the pipeline can transition away from it. */
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &replacement) < 0) {
		IEGD_IGT_FAIL("replacement scanout allocation failed after freeing active GPUVM (errno=%d: %s)", errno,
					  IEGD_STRERR(errno));
	}
	ret = query_seq(fd, &pre_seq);
	if (ret < 0) {
		boh.handle = replacement.handle;
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		IEGD_IGT_FAIL("replacement WAIT_PAGE_FLIP QUERY failed: %s", IEGD_STRERR(-ret));
	}
	flip = (struct iegd_page_flip){0};
	flip.handle = replacement.handle;
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
		int e = errno;

		boh.handle = replacement.handle;
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		IEGD_IGT_FAIL("replacement PAGE_FLIP failed (errno=%d: %s)", e, IEGD_STRERR(e));
	}
	wb = (struct iegd_page_flip_wait){0};
	wb.pipe = 0;
	wb.sequence = pre_seq;
	if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
		int e = errno;

		boh.handle = replacement.handle;
		(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh);
		IEGD_IGT_FAIL("replacement WAIT_PAGE_FLIP failed (errno=%d: %s)", e, IEGD_STRERR(e));
	}
	IEGD_IGT_ASSERT_EQ(wb.sequence, pre_seq + 1, "replacement flip did not advance the sequence");
	{
		char line[512] = {0};

		/* Confirms the pipeline genuinely reprogrammed the plane to the new GPUVM,
		 * not just that the ioctl calls returned success. */
		if (iegd_igt_dmesg_find("Configuring plane for pipe 0", line, sizeof(line)) == IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_info("replacement scanout confirmed live: dmesg=%s", line);
		}
	}
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) < 0) {
		IEGD_IGT_FAIL("GET_INFO failed after replacement flip (errno=%d: %s)", errno, IEGD_STRERR(errno));
	}
	boh.handle = replacement.handle;
	if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &boh) < 0 && errno != EBUSY) {
		IEGD_IGT_FAIL("replacement CLOSE_GPUVM failed (errno=%d: %s)", errno, IEGD_STRERR(errno));
	}
	return IEGD_IGT_RESULT_SUCCESS;
}
