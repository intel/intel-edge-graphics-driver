/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_lib.h
 * @brief IEGD ioctl wrapper library for test binaries.
 *
 * The simpler wrappers (get_info, display_image) open the
 * device, issue exactly one ioctl,
 * and close the device.  The exec and GPUVM wrappers (alloc_gpuvm, free_gpuvm,
 * exec_queue_create, exec_queue_destroy, exec_batchbuffer) take an already-
 * open @p fd so that queue and GPUVM handles remain valid on the same context.
 *
 * On success all wrappers return IEGD_IGT_RESULT_SUCCESS.  On ioctl failure
 * they call IEGD_IGT_FAIL or IEGD_IGT_SKIP as appropriate and return the
 * corresponding result code — callers do not need to inspect errno directly.
 */
#ifndef IEGD_IGT_LIB_H
#define IEGD_IGT_LIB_H

#include "iegd_igt_core.h"
#include "iegd_ioctl.h"

/**
 * @brief Get IEGD driver identification and version (IEGD_IOCTL_GET_INFO).
 * @param info Output: populated with vendor_id, device_id, version on success
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_get_info(struct iegd_info *info);

/** @brief Retrieve all initialized displays on an open device fd. */
int iegd_igt_get_display_list(int fd, struct iegd_display_list *list);

/** @brief Retrieve the first initialized display on an open device fd. */
int iegd_igt_get_first_display(int fd, struct iegd_display_info *info);

/** Two-buffer scanout flip state tied to a caller-owned device fd. */
struct iegd_igt_flip_state
{
	u32 scanout_handles[2];
	char display_name[IEGD_DISPLAY_NAME_LEN];
	int initialized;
	int front_idx;
};

/**
 * @brief Initialize a scanout flip state on a caller-owned device context.
 *
 * Allocates two scanout GPUVMs on @p fd. The allocated handles are valid only
 * for this file descriptor context.
 *
 * @param fd    Open IEGD device file descriptor (kept open by caller)
 * @param state Flip state storage owned by caller
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_flip_state_init(int fd, struct iegd_igt_flip_state *state);

/**
 * @brief Trigger a page flip using a caller-owned context and flip state.
 *
 * Uses QUERY→PAGE_FLIP→WAIT_PAGE_FLIP on @p fd and toggles front/back in
 * @p state. If @p state is not initialized, this function initializes it.
 *
 * @param fd    Open IEGD device file descriptor (kept open by caller)
 * @param state Flip state tied to @p fd
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_page_flip_on_fd(int fd, struct iegd_igt_flip_state *state);

/**
 * @brief Free GPUVMs held by a flip state and reset it.
 *
 * Cleanup helper for state created by iegd_igt_flip_state_init(). Caller must
 * pass the same fd context used to allocate the handles.
 *
 * @param fd    Open IEGD device file descriptor used for this state
 * @param state Flip state to reset
 * @return IEGD_IGT_RESULT_SUCCESS, or IEGD_IGT_RESULT_FAIL if IEGD_IOCTL_CLOSE_GPUVM failed
 */
int iegd_igt_flip_state_cleanup(int fd, struct iegd_igt_flip_state *state);

/**
 * @brief Compatibility one-shot page flip helper.
 *
 * Opens a device fd, initializes temporary flip state, performs one flip,
 * frees state, and closes fd. Prefer iegd_igt_page_flip_on_fd() in tests
 * that perform multiple flips.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_page_flip(void);

/**
 * enum decl - Whether a protocol is declared connected in IEGD_DISPLAY.
 * @DECL_NONE:    IEGD_DISPLAY is unset/empty/NONE/NULL (nothing declared).
 * @DECL_ABSENT:  Something is declared, but not the queried protocol.
 * @DECL_PRESENT: The queried protocol is declared connected.
 */
enum decl
{
	DECL_NONE,
	DECL_ABSENT,
	DECL_PRESENT,
};

/**
 * @brief True when IEGD_DISPLAY declares no monitor at all.
 *
 * The testbed config (via the GIO server) lists connected monitors in
 * IEGD_DISPLAY. An unset value or the sentinel "NONE"/"NULL" means no monitor
 * is connected; a bring-up that appears to succeed then is a false pass, since
 * HDMI has no sink detection.
 *
 * @return non-zero when nothing is declared connected
 */
int no_monitor_declared(void);

/**
 * @brief Look up a protocol in the IEGD_DISPLAY declaration.
 *
 * IEGD_DISPLAY is a comma-separated list of proto[:port] tokens (e.g.
 * "DP:0,HDMI:1"); protocol tokens are case-insensitive.
 *
 * @param proto    Protocol to look for
 * @param port_out [out] declared port for the match (default 0); may be NULL
 * @return DECL_NONE, DECL_ABSENT, or DECL_PRESENT
 */
enum decl display_declared(u32 proto, u32 *port_out);

/**
 * @brief Pick a declared, connected protocol to program against.
 *
 * Prefers a DP-family protocol (which link-trains, so a bring-up proves a real
 * sink) over HDMI. Use for tests that need an actually-connected display.
 *
 * @param proto [out] chosen protocol
 * @param name  [out] human-readable label for the chosen protocol
 * @param port  [out] declared port for the chosen protocol
 * @return 1 if a declared protocol was found, 0 otherwise
 */
int pick_declared_display(u32 *proto, const char **name, u32 *port);

/** Maximum distinct display protocols that can be enumerated (HDMI, DP, DP/USB-C). */
#define IEGD_IGT_MAX_DISPLAYS 3

/**
 * struct iegd_igt_display - One operator-declared connected display.
 * @proto: Display protocol (enum iegd_display_proto)
 * @port:  Declared DDI port for the protocol (default 0)
 * @name:  Human-readable protocol label (e.g. "DP", "HDMI")
 */
struct iegd_igt_display
{
	u32 proto;
	u32 port;
	const char *name;
};

/**
 * @brief Human-readable label for a display protocol enum.
 * @param proto enum iegd_display_proto value
 * @return static string label ("HDMI", "DP", "DP/USB-C", or "?")
 */
const char *iegd_igt_proto_name(u32 proto);

/**
 * @brief Reason-code-safe UPPER_SNAKE token for a display protocol.
 *
 * Unlike iegd_igt_proto_name() this contains no '/' or '-', so it can be
 * embedded in a machine-readable reason code, e.g. "HDMI_DISPLAY_DOWN" or
 * "USBC_MONITOR_NOT_CONNECTED".
 *
 * @param proto enum iegd_display_proto value
 * @return static token ("HDMI", "DP", "USBC", or "DISPLAY")
 */
const char *iegd_igt_proto_token(u32 proto);

/**
 * @brief Build a per-monitor reason code from a protocol and a suffix.
 *
 * Returns "<TOKEN>_<suffix>", e.g. iegd_igt_proto_reason(IEGD_PROTO_HDMI,
 * "DISPLAY_DOWN") -> "HDMI_DISPLAY_DOWN". The result is held in a static buffer
 * valid only until the next call — fine for the one-reason-per-return usage in
 * the testcases. Not thread-safe.
 *
 * @param proto  enum iegd_display_proto value
 * @param suffix UPPER_SNAKE suffix (e.g. "DISPLAY_DOWN", "MONITOR_NOT_CONNECTED")
 * @return pointer to the static reason-code buffer
 */
const char *iegd_igt_proto_reason(u32 proto, const char *suffix);

/**
 * @brief Enumerate every display declared connected in IEGD_DISPLAY.
 *
 * Parses the IEGD_DISPLAY testbed declaration into @p list. DP-family entries
 * are listed first (they link-train, so a bring-up proves a real sink). Does
 * not log or apply any fallback.
 *
 * @param list Output array of at least @p max entries
 * @param max  Capacity of @p list
 * @return number of declared displays written (0 when none/unset)
 */
int iegd_igt_enumerate_displays(struct iegd_igt_display *list, int max);

/**
 * @brief Enumerate every IEGD_DISPLAY declaration, preserving repeated protocols.
 *
 * Like iegd_igt_enumerate_displays() but parses each comma-separated proto[:port]
 * token individually, so a declaration such as "DP:0,DP:1" yields two entries
 * (same protocol, distinct ports) rather than one. Preserves declaration order
 * and does not log or apply any fallback.
 *
 * @param list Output array of at least @p max entries
 * @param max  Capacity of @p list
 * @return number of declared displays written (0 when none/unset)
 */
int iegd_igt_enumerate_displays_all(struct iegd_igt_display *list, int max);

/**
 * @brief Get the connected displays to test, applying a logged default.
 *
 * Fills @p list with every display declared in IEGD_DISPLAY and logs each one.
 * When nothing is declared, writes a single default (HDMI:0), logs that no
 * display was declared and the default is being used, and returns 1 — so a
 * test that can still run without a declaration does, while making clear which
 * display it targeted.
 *
 * @param list Output array of at least @p max entries
 * @param max  Capacity of @p list
 * @return number of entries written (always >= 1)
 */
int iegd_igt_connected_displays(struct iegd_igt_display *list, int max);

/**
 * @brief Allocate a GPUVM (IEGD_IOCTL_ALLOC_GPUVM).
 *
 * The driver validates: size > 0, vma_alignment is 0 (use default) or a
 * power of two; non-zero non-power-of-two values are rejected with EINVAL.
 * On success, @p gpuvm->handle and @p gpuvm->gpu_addr are populated.
 *
 * @param fd     Open file descriptor for the IEGD device
 * @param gpuvm Input/output: size and vma_alignment in; handle and gpu_addr out
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_alloc_gpuvm(int fd, struct iegd_alloc_gpuvm *gpuvm);

/**
 * @brief Cleanup hook run by iegd_igt_alloc_scanout_gpuvm() before it returns
 *        SKIP or FAIL, so a caller's already-open fd or already-allocated GPUVMs
 *        are never leaked on an early return from inside the helper.
 * @param ctx Opaque context, forwarded unchanged from the call site
 */
typedef void (*iegd_igt_cleanup_fn)(void *ctx);

/**
 * @brief Allocate a scanout GPUVM (IEGD_IOCTL_ALLOC_GPUVM with
 *        IEGD_ALLOC_SCANOUT), classifying failure the way every scanout-owning
 *        subtest needs to: EACCES (not the scanout owner) and ENODEV/ENOTTY
 *        (scanout allocation unavailable) are SKIP; any other ioctl failure,
 *        or a zero handle on an otherwise-successful call, is FAIL.
 *
 * @param fd          Open IEGD device file descriptor; must be the scanout owner
 * @param gpuvm          In: .flags must include IEGD_ALLOC_SCANOUT. Out: filled on success.
 * @param label       Text appended to SKIP/FAIL messages for context (e.g. " B", " on
 *                    DP port 0"); pass "" for none. Must not be NULL.
 * @param cleanup     Called with @p cleanup_ctx before an early SKIP/FAIL return; may be NULL.
 * @param cleanup_ctx Opaque context passed to @p cleanup
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_alloc_scanout_gpuvm(int fd, struct iegd_alloc_gpuvm *gpuvm, const char *label, iegd_igt_cleanup_fn cleanup,
								 void *cleanup_ctx);

/**
 * @brief Close a GPUVM handle (IEGD_IOCTL_CLOSE_GPUVM).
 *
 * Closes this context's handle; the backing object persists while other
 * references (imports, mappings, scanout) remain.
 * @param fd     Open IEGD device file descriptor
 * @param handle Handle returned by iegd_igt_alloc_gpuvm()
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_free_gpuvm(int fd, u32 handle);

/**
 * @brief Create an exec queue (IEGD_IOCTL_EXEC_QUEUE_CREATE).
 * @param fd          Open IEGD device file descriptor
 * @param create_args engine_class and num_batchbuffers in; exec_queue_id out
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_exec_queue_create(int fd, struct iegd_exec_queue_create *create_args);

/**
 * @brief Destroy an exec queue (IEGD_IOCTL_EXEC_QUEUE_DESTROY).
 * @param fd            Open IEGD device file descriptor
 * @param exec_queue_id Queue ID to destroy
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_exec_queue_destroy(int fd, u32 exec_queue_id);

/**
 * @brief Submit a batch buffer (IEGD_IOCTL_EXEC_BATCHBUFFER).
 * @param fd   Open IEGD device file descriptor
 * @param exec Fully populated exec batchbuffer struct; seqno out on success
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
int iegd_igt_exec_batchbuffer(int fd, struct iegd_exec_batchbuffer *exec);

#endif /* IEGD_IGT_LIB_H */
