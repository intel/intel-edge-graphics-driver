/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "iegd_igt_lib.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* --- Helper macro to reduce boilerplate for simple write ioctls --- */
#define IEGD_IGT_SIMPLE_IOCTL(request_name, request_macro, arg_ptr)                                                    \
	do {                                                                                                               \
		int _fd = -1;                                                                                                  \
		int _ret = 0;                                                                                                  \
		int _saved = 0;                                                                                                \
		IEGD_IGT_REQUIRE_DEVICE(_fd);                                                                                  \
		_ret = ioctl(_fd, (request_macro), (arg_ptr));                                                                 \
		_saved = errno;                                                                                                \
		iegd_igt_close_device(_fd);                                                                                    \
		if (_ret < 0) {                                                                                                \
			if (_saved == ENOTTY) {                                                                                    \
				IEGD_IGT_SKIP("device %s does not expose %s", iegd_igt_device_path(), (request_name));                 \
			}                                                                                                          \
			IEGD_IGT_FAIL("%s failed on %s: %s", (request_name), iegd_igt_device_path(), iegd_igt_strerr(_saved));     \
		}                                                                                                              \
	} while (0)

/**
 * @brief Get IEGD driver info (vendor, device, version).
 * @param info Output: pointer to iegd_info struct
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_get_info(struct iegd_info *info)
{
	if (!info) {
		IEGD_IGT_FAIL("iegd_igt_get_info: info pointer is NULL");
	}
	IEGD_IGT_SIMPLE_IOCTL("IEGD_IOCTL_GET_INFO", IEGD_IOCTL_GET_INFO, info);
	iegd_igt_info("GET_INFO vendor_id=0x%04x device_id=0x%04x version=0x%08x", (unsigned int)info->vendor_id,
				  (unsigned int)info->device_id, (unsigned int)info->version);
	return IEGD_IGT_RESULT_SUCCESS;
}

int iegd_igt_get_display_list(int fd, struct iegd_display_list *list)
{
	if (fd < 0 || !list) {
		errno = EINVAL;
		return -1;
	}

	memset(list, 0, sizeof(*list));
	return ioctl(fd, IEGD_IOCTL_GET_DISPLAY_LIST, list);
}

int iegd_igt_get_first_display(int fd, struct iegd_display_info *info)
{
	struct iegd_display_list list = {0};

	if (!info) {
		errno = EINVAL;
		return -1;
	}

	if (iegd_igt_get_display_list(fd, &list) < 0) {
		return -1;
	}

	if (list.count == 0) {
		errno = EINVAL;
		return -1;
	}

	*info = list.displays[0];
	return 0;
}

/**
 * @brief Initialize scanout flip state on a caller-owned fd context.
 * @param fd Open IEGD device file descriptor
 * @param state Flip state storage
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_flip_state_init(int fd, struct iegd_igt_flip_state *state)
{
	struct iegd_display_info disp = {0};
	struct iegd_alloc_gpuvm alloc = {0};
	int ret = 0;
	int saved_errno = 0;

	if (fd < 0) {
		IEGD_IGT_FAIL("iegd_igt_flip_state_init: invalid fd=%d", fd);
	}
	if (!state) {
		IEGD_IGT_FAIL("iegd_igt_flip_state_init: state pointer is NULL");
	}

	if (state->initialized) {
		return IEGD_IGT_RESULT_SUCCESS;
	}

	ret = iegd_igt_get_first_display(fd, &disp);
	if (ret < 0 || disp.width == 0 || disp.height == 0) {
		saved_errno = errno;
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_GET_DISPLAY_LIST", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_GET_DISPLAY_LIST failed on %s: %s", iegd_igt_device_path(),
					  iegd_igt_strerr(saved_errno));
	}

	for (int i = 0; i < 2; i++) {
		alloc = (struct iegd_alloc_gpuvm){0};
		alloc.size = 0; /* ignored for IEGD_ALLOC_SCANOUT */
		alloc.vma_alignment = 1;
		alloc.flags = IEGD_ALLOC_SCANOUT;
		snprintf(alloc.display_name, sizeof(alloc.display_name), "%s", disp.display_name);
		alloc.pad = 0;
		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
		if (ret < 0) {
			saved_errno = errno;
			for (int j = 0; j < i; j++) {
				struct iegd_close_gpuvm fh = {.handle = state->scanout_handles[j]};
				ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
				state->scanout_handles[j] = 0;
			}
			if (saved_errno == ENOTTY) {
				IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_ALLOC_GPUVM", iegd_igt_device_path());
			}
			if (saved_errno == EACCES) {
				IEGD_IGT_SKIP("device %s: not the display owner "
							  "(another process holds scanout/page-flip permission)",
							  iegd_igt_device_path());
			}
			IEGD_IGT_FAIL("IEGD_IOCTL_ALLOC_GPUVM(SCANOUT) failed on %s: %s", iegd_igt_device_path(),
						  iegd_igt_strerr(saved_errno));
		}
		state->scanout_handles[i] = alloc.handle;
	}

	snprintf(state->display_name, sizeof(state->display_name), "%s", disp.display_name);
	state->front_idx = 0;
	state->initialized = 1;

	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Free GPUVMs held by a flip state and reset it.
 * @param fd Open IEGD device file descriptor
 * @param state Flip state to clean
 */
int iegd_igt_flip_state_cleanup(int fd, struct iegd_igt_flip_state *state)
{
	int result = IEGD_IGT_RESULT_SUCCESS;

	if (fd < 0 || !state) {
		return result;
	}

	for (int i = 0; i < 2; i++) {
		if (state->scanout_handles[i]) {
			struct iegd_close_gpuvm fh = {.handle = state->scanout_handles[i]};

			if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh) < 0) {
				iegd_igt_warn("CLOSE_GPUVM handle=%u failed during cleanup (errno=%d: %s)", state->scanout_handles[i],
							  errno, iegd_igt_strerr(errno));
				result = IEGD_IGT_RESULT_FAIL;
			}
			state->scanout_handles[i] = 0;
		}
	}
	state->front_idx = 0;
	state->display_name[0] = '\0';
	state->initialized = 0;
	return result;
}

/**
 * @brief Trigger a page flip using the QUERY→PAGE_FLIP→WAIT_PAGE_FLIP scheme.
 *
 * The three-step sequence guarantees tear-free presentation:
 *   1. QUERY  — snapshot completed_seq before any writes this frame so the
 *               subsequent WAIT blocks on exactly this flip.
 *   2. PAGE_FLIP — writes PLANE_SURF; hardware latches it at the next vblank.
 *   3. WAIT_PAGE_FLIP — blocks until the ISR fires; back buffer is safe to reuse.
 *
 * @param fd Open IEGD device file descriptor
 * @param state Flip state tied to @p fd
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_page_flip_on_fd(int fd, struct iegd_igt_flip_state *state)
{
	struct iegd_page_flip_wait wb = {.flags = 0, .sequence = 0};
	struct iegd_page_flip flip = {.handle = 0, .flags = 0};
	int ret = 0;
	int saved_errno = 0;

	if (fd < 0) {
		IEGD_IGT_FAIL("iegd_igt_page_flip_on_fd: invalid fd=%d", fd);
	}
	if (!state) {
		IEGD_IGT_FAIL("iegd_igt_page_flip_on_fd: state pointer is NULL");
	}

	if (!state->initialized) {
		ret = iegd_igt_flip_state_init(fd, state);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
	}

	snprintf(wb.display_name, sizeof(wb.display_name), "%s", state->display_name);
	snprintf(flip.display_name, sizeof(flip.display_name), "%s", state->display_name);

	/* Step 1: QUERY — snapshot completed_seq */
	wb.flags = IEGD_PAGE_FLIP_QUERY;
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	if (ret < 0) {
		saved_errno = errno;
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_WAIT_PAGE_FLIP", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_WAIT_PAGE_FLIP (QUERY) failed on %s: %s", iegd_igt_device_path(),
					  iegd_igt_strerr(saved_errno));
	}
	wb.flags = 0;
	flip.handle = state->scanout_handles[1 - state->front_idx];

	/* Step 2: PAGE_FLIP — write PLANE_SURF; latched at next vblank */
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	if (ret < 0) {
		saved_errno = errno;
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_PAGE_FLIP", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_PAGE_FLIP failed on %s: %s", iegd_igt_device_path(), iegd_igt_strerr(saved_errno));
	}

	/* Step 3: WAIT_PAGE_FLIP — block until ISR fires; back buffer safe again */
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	saved_errno = errno;
	if (ret < 0) {
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_WAIT_PAGE_FLIP", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_WAIT_PAGE_FLIP failed on %s: %s", iegd_igt_device_path(),
					  iegd_igt_strerr(saved_errno));
	}

	state->front_idx = 1 - state->front_idx;

	iegd_igt_info("PAGE_FLIP done");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Compatibility one-shot page-flip helper.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_page_flip(void)
{
	struct iegd_igt_flip_state state = {0};
	int fd = -1;
	int ret = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_page_flip_on_fd(fd, &state);
	if (iegd_igt_flip_state_cleanup(fd, &state) != IEGD_IGT_RESULT_SUCCESS && ret == IEGD_IGT_RESULT_SUCCESS) {
		ret = IEGD_IGT_RESULT_FAIL;
	}
	iegd_igt_close_device(fd);

	return ret;
}

/* --- IEGD_DISPLAY operator-declared connection map ------------------------
 *
 * The driver auto-detects only DP-family sinks (via link training); HDMI has no
 * sink detection, and USB-C alt-mode vs plain DP cannot be told apart from
 * errno. The operator declares what is physically connected via the
 * IEGD_DISPLAY environment variable: a comma-separated list of proto[:port]
 * tokens, e.g. "DP:0" or "HDMI:1,DP:0". Proto tokens are case-insensitive:
 * HDMI; DP; USBC / USB-C / DP_USBC / TYPEC (all map to DP/USB-C).
 * -------------------------------------------------------------------------- */

/* Map an IEGD_DISPLAY protocol token to its enum; return 1 on match. */
static int proto_token_to_enum(const char *tok, u32 *proto_out)
{
	if (strcasecmp(tok, "HDMI") == 0) {
		*proto_out = IEGD_PROTO_HDMI;
		return 1;
	}
	if (strcasecmp(tok, "DP") == 0) {
		*proto_out = IEGD_PROTO_DP;
		return 1;
	}
	if (strcasecmp(tok, "USBC") == 0 || strcasecmp(tok, "USB-C") == 0 || strcasecmp(tok, "DP_USBC") == 0 ||
		strcasecmp(tok, "DP-USBC") == 0 || strcasecmp(tok, "TYPEC") == 0 || strcasecmp(tok, "TYPE-C") == 0) {
		*proto_out = IEGD_PROTO_DP_USBC;
		return 1;
	}
	return 0;
}

int no_monitor_declared(void)
{
	const char *env = getenv("IEGD_DISPLAY"); /* NOLINT(concurrency-mt-unsafe) */

	return !env || !*env || strcasecmp(env, "NONE") == 0 || strcasecmp(env, "NULL") == 0;
}

enum decl display_declared(u32 proto, u32 *port_out)
{
	const char *env = getenv("IEGD_DISPLAY"); /* NOLINT(concurrency-mt-unsafe) */
	char buf[128];
	char *save = NULL;
	char *tok = NULL;

	/* Unset/empty or the explicit "NONE"/"NULL" sentinels all mean "nothing
	 * declared" (matches no_monitor_declared() and the enum decl docs). */
	if (!env || !*env || strcasecmp(env, "NONE") == 0 || strcasecmp(env, "NULL") == 0) {
		return DECL_NONE;
	}
	if (strlen(env) >= sizeof(buf)) {
		iegd_igt_info("IEGD_DISPLAY exceeds %zu bytes; truncated for parsing", sizeof(buf) - 1);
	}
	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	strncpy(buf, env, sizeof(buf) - 1);
	buf[sizeof(buf) - 1] = '\0';

	for (tok = strtok_r(buf, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
		char *colon = strchr(tok, ':');
		char *end = NULL;
		u32 tp = 0;

		if (colon) {
			*colon = '\0';
		}
		/* Trim leading and trailing whitespace so " HDMI " matches. */
		while (*tok == ' ' || *tok == '\t') {
			tok++;
		}
		end = tok + strlen(tok);
		while (end > tok && (end[-1] == ' ' || end[-1] == '\t')) {
			*--end = '\0';
		}
		if (!proto_token_to_enum(tok, &tp)) {
			continue;
		}
		if (tp == proto) {
			if (port_out) {
				*port_out = colon ? (u32)strtoul(colon + 1, NULL, 10) : 0;
			}
			return DECL_PRESENT;
		}
	}
	return DECL_ABSENT;
}

int pick_declared_display(u32 *proto, const char **name, u32 *port)
{
	if (display_declared(IEGD_PROTO_DP, port) == DECL_PRESENT) {
		*proto = IEGD_PROTO_DP;
		*name = "DP";
		return 1;
	}
	if (display_declared(IEGD_PROTO_DP_USBC, port) == DECL_PRESENT) {
		*proto = IEGD_PROTO_DP_USBC;
		*name = "DP/USB-C";
		return 1;
	}
	if (display_declared(IEGD_PROTO_HDMI, port) == DECL_PRESENT) {
		*proto = IEGD_PROTO_HDMI;
		*name = "HDMI";
		return 1;
	}
	return 0;
}

const char *iegd_igt_proto_name(u32 proto)
{
	switch (proto) {
	case IEGD_PROTO_HDMI:
		return "HDMI";
	case IEGD_PROTO_DP:
		return "DP";
	case IEGD_PROTO_DP_USBC:
		return "DP/USB-C";
	default:
		return "?";
	}
}

const char *iegd_igt_proto_token(u32 proto)
{
	/* UPPER_SNAKE, reason-code-safe (no '/' or '-'): used to build per-monitor
	 * reason codes like HDMI_DISPLAY_DOWN / USBC_MONITOR_NOT_CONNECTED. */
	switch (proto) {
	case IEGD_PROTO_HDMI:
		return "HDMI";
	case IEGD_PROTO_DP:
		return "DP";
	case IEGD_PROTO_DP_USBC:
		return "USBC";
	default:
		return "DISPLAY";
	}
}

const char *iegd_igt_proto_reason(u32 proto, const char *suffix)
{
	/* Build a per-monitor reason code like "HDMI_DISPLAY_DOWN" or
	 * "USBC_MONITOR_NOT_CONNECTED" from the protocol token and a suffix. The
	 * result lives in a static buffer, valid until the next call — fine for the
	 * single-threaded, one-reason-per-return use in the testcases. */
	static char buf[48];

	(void)snprintf(buf, sizeof(buf), "%s_%s", iegd_igt_proto_token(proto), suffix);
	return buf;
}

int iegd_igt_enumerate_displays(struct iegd_igt_display *list, int max)
{
	/* DP-family first: those link-train, so a bring-up proves a real sink. */
	static const u32 protos[] = {IEGD_PROTO_DP, IEGD_PROTO_DP_USBC, IEGD_PROTO_HDMI};
	int n = 0;
	size_t i = 0;

	if (!list || max <= 0) {
		return 0;
	}
	for (i = 0; i < sizeof(protos) / sizeof(protos[0]) && n < max; i++) {
		u32 port = 0;

		if (display_declared(protos[i], &port) == DECL_PRESENT) {
			list[n].proto = protos[i];
			list[n].port = port;
			list[n].name = iegd_igt_proto_name(protos[i]);
			n++;
		}
	}
	return n;
}

int iegd_igt_enumerate_displays_all(struct iegd_igt_display *list, int max)
{
	const char *env = getenv("IEGD_DISPLAY"); /* NOLINT(concurrency-mt-unsafe) */
	char buf[128];
	char *save = NULL;
	char *tok = NULL;
	int n = 0;

	if (!list || max <= 0) {
		return 0;
	}
	if (!env || !*env || strcasecmp(env, "NONE") == 0 || strcasecmp(env, "NULL") == 0) {
		return 0;
	}
	/* NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	strncpy(buf, env, sizeof(buf) - 1);
	buf[sizeof(buf) - 1] = '\0';

	for (tok = strtok_r(buf, ",", &save); tok != NULL && n < max; tok = strtok_r(NULL, ",", &save)) {
		char *colon = strchr(tok, ':');
		char *end = NULL;
		u32 proto = 0;

		if (colon) {
			*colon = '\0';
		}
		/* Trim leading and trailing whitespace so " HDMI " matches. */
		while (*tok == ' ' || *tok == '\t') {
			tok++;
		}
		end = tok + strlen(tok);
		while (end > tok && (end[-1] == ' ' || end[-1] == '\t')) {
			*--end = '\0';
		}
		if (!proto_token_to_enum(tok, &proto)) {
			continue;
		}
		list[n].proto = proto;
		list[n].port = colon ? (u32)strtoul(colon + 1, NULL, 10) : 0;
		list[n].name = iegd_igt_proto_name(proto);
		n++;
	}
	return n;
}

int iegd_igt_connected_displays(struct iegd_igt_display *list, int max)
{
	int n = 0;
	int i = 0;

	if (!list || max <= 0) {
		return 0;
	}

	n = iegd_igt_enumerate_displays(list, max);
	if (n == 0) {
		list[0].proto = IEGD_PROTO_HDMI;
		list[0].port = 0;
		list[0].name = iegd_igt_proto_name(IEGD_PROTO_HDMI);
		iegd_igt_info("IEGD_DISPLAY declares no connected display; running with default %s:0 "
					  "(set IEGD_DISPLAY, e.g. \"DP:0\", to target the real bench display)",
					  list[0].name);
		return 1;
	}

	iegd_igt_info("IEGD_DISPLAY declares %d connected display(s); running each in turn", n);
	for (i = 0; i < n; i++) {
		iegd_igt_info("  connected display %d/%d: %s on port %u", i + 1, n, list[i].name, list[i].port);
	}
	return n;
}

/**
 * @brief Allocate a GPUVM (GPUVM) via IEGD_IOCTL_ALLOC_GPUVM.
 * @param fd Open IEGD device file descriptor; must remain open for the lifetime of the GPUVM.
 * @param gpuvm Input/output: alloc_gpuvm struct (size/alignment in, handle/gpu_addr out)
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_alloc_gpuvm(int fd, struct iegd_alloc_gpuvm *gpuvm)
{
	int ret = 0;
	int saved_errno = 0;

	if (!gpuvm) {
		IEGD_IGT_FAIL("iegd_igt_alloc_gpuvm: gpuvm pointer is NULL");
	}

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, gpuvm);
	saved_errno = errno;

	if (ret < 0) {
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_ALLOC_GPUVM", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_ALLOC_GPUVM size=%u failed on %s: %s", gpuvm->size, iegd_igt_device_path(),
					  iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("ALLOC_GPUVM size=%u handle=%u gpu_addr=0x%llx", gpuvm->size, gpuvm->handle,
				  (unsigned long long)gpuvm->gpu_addr);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Allocate a scanout GPUVM, classifying failure as SKIP or FAIL.
 * @param fd          Open IEGD device file descriptor; must be the scanout owner
 * @param gpuvm          In: .flags must include IEGD_ALLOC_SCANOUT. Out: filled on success.
 * @param label       Text appended to SKIP/FAIL messages for context; "" for none
 * @param cleanup     Called with @p cleanup_ctx before an early SKIP/FAIL return; may be NULL
 * @param cleanup_ctx Opaque context passed to @p cleanup
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_alloc_scanout_gpuvm(int fd, struct iegd_alloc_gpuvm *gpuvm, const char *label, iegd_igt_cleanup_fn cleanup,
								 void *cleanup_ctx)
{
	int ret = 0;
	int saved_errno = 0;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, gpuvm);
	if (ret < 0) {
		saved_errno = errno;
		if (cleanup) {
			cleanup(cleanup_ctx);
		}
		if (saved_errno == EACCES) {
			IEGD_IGT_SKIP("fd is not the scanout owner; cannot allocate scanout GPUVM%s", label);
		}
		if (saved_errno == ENODEV || saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("scanout allocation unavailable (errno=%d)", saved_errno);
		}
		IEGD_IGT_FAIL("ALLOC_GPUVM(SCANOUT)%s failed: errno=%d", label, saved_errno);
	}
	if (gpuvm->handle == 0) {
		if (cleanup) {
			cleanup(cleanup_ctx);
		}
		IEGD_IGT_FAIL("scanout GPUVM%s handle is zero", label);
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Close this context's GPUVM handle via IEGD_IOCTL_CLOSE_GPUVM.
 *
 * Closes the handle; the backing object is freed only once its last reference
 * (imports, mappings, scanout, ...) is dropped.
 * @param fd Open IEGD device file descriptor on which the GPUVM was allocated.
 * @param handle Handle returned by iegd_igt_alloc_gpuvm()
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_free_gpuvm(int fd, u32 handle)
{
	struct iegd_close_gpuvm args;
	int ret = 0;
	int saved_errno = 0;

	args.handle = handle;
	args.reserved = 0;

	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &args);
	saved_errno = errno;

	if (ret < 0) {
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_CLOSE_GPUVM", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_CLOSE_GPUVM handle=%u failed on %s: %s", handle, iegd_igt_device_path(),
					  iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("CLOSE_GPUVM handle=%u", handle);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Create an exec queue via IEGD_IOCTL_EXEC_QUEUE_CREATE.
 * @param fd          Open IEGD device file descriptor
 * @param create_args engine_class and num_batchbuffers in; exec_queue_id out
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_exec_queue_create(int fd, struct iegd_exec_queue_create *create_args)
{
	int ret = 0;
	int saved_errno = 0;

	if (!create_args) {
		IEGD_IGT_FAIL("iegd_igt_exec_queue_create: create_args pointer is NULL");
	}

	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, create_args);
	saved_errno = errno;

	if (ret < 0) {
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
		}
		if (saved_errno == ENXIO) {
			/* GuC firmware rejected the queue configuration (e.g. MLRC not supported
			 * on this platform/firmware).  Treat as a capability skip. */
			IEGD_IGT_SKIP("IEGD_IOCTL_EXEC_QUEUE_CREATE engine_class=%u num_batchbuffers=%u "
						  "not supported by GuC firmware (ENXIO) — skipping",
						  (unsigned int)create_args->engine_class, (unsigned int)create_args->num_batchbuffers);
		}
		if (saved_errno == EPERM) {
			/* Insufficient privilege for HIGH-priority queue (requires CAP_SYS_NICE).
			 * Only skip for HIGH priority; any other priority getting EPERM is a
			 * real failure and should not be silently skipped. */
			if (create_args->priority == IEGD_EXEC_QUEUE_PRIORITY_HIGH) {
				IEGD_IGT_SKIP("IEGD_IOCTL_EXEC_QUEUE_CREATE priority=%d requires elevated "
							  "privilege (EPERM) — skipping",
							  (int)create_args->priority);
			}
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_EXEC_QUEUE_CREATE engine_class=%u failed: %s",
					  (unsigned int)create_args->engine_class, iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("EXEC_QUEUE_CREATE engine_class=%u exec_queue_id=%u", (unsigned int)create_args->engine_class,
				  (unsigned int)create_args->exec_queue_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Destroy a GPU execution queue via IEGD_IOCTL_EXEC_QUEUE_DESTROY.
 * @param fd            Open IEGD device file descriptor
 * @param exec_queue_id Queue ID to destroy
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_exec_queue_destroy(int fd, u32 exec_queue_id)
{
	struct iegd_exec_queue_destroy args;
	int ret = 0;
	int saved_errno = 0;

	args.exec_queue_id = exec_queue_id;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &args);
	saved_errno = errno;

	if (ret < 0) {
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_DESTROY", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_EXEC_QUEUE_DESTROY exec_queue_id=%u failed: %s", (unsigned int)exec_queue_id,
					  iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("EXEC_QUEUE_DESTROY exec_queue_id=%u", (unsigned int)exec_queue_id);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Submit a batch buffer for GPU execution via IEGD_IOCTL_EXEC_BATCHBUFFER.
 * @param fd   Open IEGD device file descriptor
 * @param exec Fully populated exec batchbuffer struct; seqno is populated on success
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_exec_batchbuffer(int fd, struct iegd_exec_batchbuffer *exec)
{
	int ret = 0;
	int saved_errno = 0;

	if (!exec) {
		IEGD_IGT_FAIL("iegd_igt_exec_batchbuffer: exec pointer is NULL");
	}

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, exec);
	saved_errno = errno;

	if (ret < 0) {
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
		}
		IEGD_IGT_FAIL("IEGD_IOCTL_EXEC_BATCHBUFFER batch_handles=0x%llx exec_queue_id=%u failed: %s",
					  (unsigned long long)exec->batch_handles, (unsigned int)exec->exec_queue_id,
					  iegd_igt_strerr(saved_errno));
	}

	iegd_igt_info("EXEC_BATCHBUFFER batch_handles=0x%llx exec_queue_id=%u seqno=%llu",
				  (unsigned long long)exec->batch_handles, (unsigned int)exec->exec_queue_id,
				  (unsigned long long)exec->seqno);
	return IEGD_IGT_RESULT_SUCCESS;
}
