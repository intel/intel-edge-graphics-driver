/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * Prism — IEGD userspace compositor
 *
 * Uses POSIX message queues for IPC between app processes and the
 * compositor.  Each app gets triple-buffered shared GPU buffers.
 * Composition is selectable at startup:
 *   - BCS mode (default): XY_FAST_COPY_BLT via the blitter engine.
 *   - RCS mode (arg "1"): 3D texture-mapped blit via the render engine,
 *     which supports bilinear-filtered scaling.
 *
 * All blits for a frame are batched into a single 16 KB batch buffer
 * and submitted in one ioctl, then page-flipped after GPU completion.
 *
 * Protocol (app → compositor via /iegd_prism_mq):
 *   REGISTER   mq_name x y w h gh0 gh1 gh2 w h fmt → REGISTER_OK id | ERROR msg
 *   COMMIT     id idx                               → (no reply)
 *   UNREGISTER id                                   → (no reply)
 *
 * Compositor → app via app's own MQ:
 *   RELEASE    release_mask            → (app updates avail_mask)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <mqueue.h>
#include <pthread.h>
#include <time.h>
#include <termios.h>
#include <libgen.h>
#include <limits.h>
#include <iegd_ioctl.h>
#include <debug.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "build_render_bb.h"
#include "iegd_ccs_helper.h"
#include "iegd_test_err.h"
#include "iegd_tiles_helper.h"

#include "iegd_prism_client.h"

/* ── Limits ──────────────────────────────────────────────────────────── */
#define BB_SIZE (16 * 1024)

/* ── Per-app window state ────────────────────────────────────────────── */
struct prism_window
{
	int active;
	int initialized;
	uint32_t id;
	mqd_t app_mq; /* reply queue */

	/* Window geometry (screen coordinates) */
	uint32_t x, y, w, h;

	/* Triple buffer state */
	uint32_t global_handles[PRISM_BUFS_PER_APP];
	uint32_t local_handles[PRISM_BUFS_PER_APP];
	uint64_t gpu_addrs[PRISM_BUFS_PER_APP];

	/* Surface dimensions (from REGISTER) */
	uint32_t buf_w, buf_h, buf_format;
	uint32_t buf_tiling;			 /* IEGD_TILING_* from client */
	uint32_t buf_compression_format; /* 0 = plain, CMF_* = flat-CCS */

	/*
	 * commit_mask: bit i = 1 means buffer[i] was committed by app.
	 * last_commit_idx: last buffer committed by app (-1 = none).
	 * current_idx: buffer currently being displayed (-1 = none).
	 */
	uint8_t commit_mask;
	int last_commit_idx;
	int current_idx;
	int pending_cleanup; /* marked for deferred resource cleanup */
};

/* ── Compositor state ────────────────────────────────────────────────── */
struct prism_state
{
	int fd;			 /* /dev/iegd */
	int eq_id;		 /* RCS exec queue for render-engine composition */
	int bcs_eq_id;	 /* BCS exec queue for blitter composition */
	mqd_t server_mq; /* incoming request queue */

	/* Framebuffer (current back buffer via userspace-managed scanout BOs) */
	struct render_surface fb_surf;
	uint32_t fb_handle;
	uint32_t scanout_handles[2];
	uint64_t scanout_gpu_addrs[2];
	int front_scanout;

	uint32_t fb_w, fb_h, fb_stride;

	/* Windows */
	struct prism_window windows[PRISM_MAX_APPS];
	uint32_t next_id;

	/* Background image */
	uint32_t bg_handle;
	struct render_surface bg_surf;
	int bg_loaded;
	int bg_pending; /* repaint bg on next frame */

	/* FPS digit sprite sheet (160×16, digits 0–9) */
	uint32_t digits_handle;
	struct render_surface digits_surf;
	int digits_loaded;
	uint32_t cur_fps;
	int show_fps;

	/* Compose engine selection: 0 = BCS (XY_FAST_COPY), 1 = RCS (3D blit) */
	int use_rcs;
};

static volatile sig_atomic_t g_stop;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

/**
 * @brief SIGINT/SIGTERM handler — requests graceful shutdown.
 * @param sig Signal number (unused).
 */
static void sighandler(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* ── Helpers ─────────────────────────────────────────────────────────── */

/**
 * @brief Allocate a buffer object and mmap it into userspace.
 * @param fd      Device file descriptor.
 * @param size    Allocation size in bytes.
 * @param alloc   Output alloc_bo struct (handle, gpu_addr, etc.).
 * @param map_out Output pointer to the mapped virtual address.
 * @param flags   IEGD_ALLOC_* flags (e.g. IEGD_ALLOC_BIND for long-lived buffers).
 * @return 0 on success, -1 on failure.
 */
static int alloc_and_map(int fd, uint32_t size, struct iegd_alloc_bo *alloc, void **map_out, uint32_t flags)
{
	memset(alloc, 0, sizeof(*alloc));
	alloc->size = size;
	alloc->vma_alignment = 4096;
	alloc->flags = flags;

	if (ioctl(fd, IEGD_IOCTL_ALLOC_BO, alloc) < 0) {
		ERR("ALLOC_BO (%u bytes) failed: %s\n", size, IEGD_TEST_STRERR(errno));
		return -1;
	}

	*map_out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc->handle);
	if (*map_out == MAP_FAILED) {
		ERR("mmap (handle=0x%x) failed: %s\n", alloc->handle, IEGD_TEST_STRERR(errno));
		struct iegd_bo_handle fh = {.handle = alloc->handle};
		ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
		return -1;
	}
	return 0;
}

/**
 * @brief Add a BO handle to a de-duplicated handle list.
 * @param handles Array of handles (caller must size for worst-case).
 * @param count   Pointer to the current number of entries.
 * @param handle  Handle to add.
 */
static void bo_handles_add(uint32_t *handles, uint32_t *count, uint32_t handle)
{
	for (uint32_t i = 0; i < *count; i++) {
		if (handles[i] == handle) {
			return;
		}
	}
	handles[(*count)++] = handle;
}

static void copy_cstr_bounded(char *dst, size_t cap, const char *src)
{
	size_t i = 0;

	if (cap == 0) {
		return;
	}
	if (!src) {
		dst[0] = '\0';
		return;
	}
	while (i + 1 < cap && src[i] != '\0') {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static int join_path_bounded(char *dst, size_t cap, const char *dir, const char *leaf)
{
	size_t i = 0;
	size_t j = 0;

	if (cap == 0 || !leaf) {
		return -1;
	}
	if (!dir) {
		dir = "";
	}

	while (i + 1 < cap && dir[i] != '\0') {
		dst[i] = dir[i];
		i++;
	}
	if (dir[i] != '\0') {
		dst[cap - 1] = '\0';
		return -1;
	}

	if (i > 0 && dst[i - 1] != '/') {
		if (i + 1 >= cap) {
			dst[cap - 1] = '\0';
			return -1;
		}
		dst[i++] = '/';
	}

	while (i + 1 < cap && leaf[j] != '\0') {
		dst[i++] = leaf[j++];
	}
	dst[i] = '\0';

	return leaf[j] == '\0' ? 0 : -1;
}

/**
 * @brief Submit a batch buffer with an arbitrary BO handles array.
 * @param fd              Device file descriptor.
 * @param eq_id           Exec queue ID.
 * @param bb_handle       Batch buffer BO handle.
 * @param bo_handles      Array of referenced BO handles.
 * @param bo_handle_count Number of entries in @p bo_handles.
 * @param seqno           Output sequence number (NULL to ignore).
 * @return 0 on success, -1 on ioctl failure.
 */
static int iegd_submit_multi(int fd, int eq_id, uint32_t bb_handle, const uint32_t *bo_handles,
							 uint32_t bo_handle_count, uint32_t *seqno)
{
	/* Callers already deduplicate via bo_handles_add(), pass through directly */
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = (uint32_t)eq_id,
		.bo_handles = (uintptr_t)bo_handles,
		.bo_handle_count = bo_handle_count,
	};

	int ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	if (seqno) {
		*seqno = (uint32_t)exec.seqno;
	}
	return ret;
}

/**
 * @brief Send a reply message to a client's MQ, retrying on EAGAIN.
 * @param mq  Message queue descriptor.
 * @param msg Message to send.
 */
static void send_reply(mqd_t mq, const struct prism_msg *msg)
{
	for (int i = 0; i < 50; i++) {
		if (mq_send(mq, (const char *)msg, sizeof(*msg), 0) == 0) {
			return;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno != EAGAIN) {
			break;
		}
		usleep(1000);
	}
	ERR("mq_send reply failed: %s\n", IEGD_TEST_STRERR(errno));
}

/**
 * @brief Send a PRISM_MSG_ERROR reply to a client.
 * @param mq     Client message queue descriptor.
 * @param reason Human-readable error string.
 */
static void send_error(mqd_t mq, const char *reason)
{
	struct prism_msg reply;

	memset(&reply, 0, sizeof(reply));
	reply.type = PRISM_MSG_ERROR;
	copy_cstr_bounded(reply.error.reason, sizeof(reply.error.reason), reason);
	send_reply(mq, &reply);
}

/* ── Load background image ───────────────────────────────────────────── */
/**
 * @brief Load the background image from disk and allocate a GPU buffer.
 * @param ps       Compositor state.
 * @param exe_path Path to the executable (used to locate image file).
 * @return 0 on success, -1 on failure.
 */
static int load_bg_image(struct prism_state *ps, const char *exe_path)
{
	char dir[PATH_MAX];
	char path[PATH_MAX];

	copy_cstr_bounded(dir, sizeof(dir), exe_path);
	if (join_path_bounded(path, sizeof(path), dirname(dir), "iegd_prism_bg") < 0) { // NOLINT(concurrency-mt-unsafe)
		INFO("Background path too long for %s\n", exe_path);
		return 0;
	}

	int w = 0, h = 0, channels = 0;
	unsigned char *data = stbi_load(path, &w, &h, &channels, 4);
	if (!data) {
		INFO("No background image at %s\n", path);
		return 0; /* not an error — just no bg */
	}

	/* Allocate GPU buffer at framebuffer dimensions and
	   nearest-neighbour scale the image during the CPU copy. */
	uint32_t dst_w = ps->fb_w;
	uint32_t dst_h = ps->fb_h;
	uint32_t stride = compute_stride(dst_w, IEGD_TILING_4);
	uint32_t size = compute_buf_size(stride, dst_h, IEGD_TILING_4);

	struct iegd_alloc_bo alloc;
	void *map = NULL;
	if (alloc_and_map(ps->fd, size, &alloc, &map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
		stbi_image_free(data);
		return -1;
	}

	/* RGBA -> BGRA, nearest-neighbour scale into Tile-4 layout */
	const uint8_t *src = data;
	uint8_t *dst = (uint8_t *)map;
	memset(dst, 0, size);
	for (uint32_t dy = 0; dy < dst_h; dy++) {
		uint32_t sy = (uint32_t)((uint64_t)dy * (uint32_t)h / dst_h);
		for (uint32_t dx = 0; dx < dst_w; dx++) {
			uint32_t sx = (uint32_t)((uint64_t)dx * (uint32_t)w / dst_w);
			int si = (int)(sy * (uint32_t)w + sx) * 4;
			uint32_t off = tile4_offset(dx, dy, stride);
			dst[off + 0] = src[si + 2];
			dst[off + 1] = src[si + 1];
			dst[off + 2] = src[si + 0];
			dst[off + 3] = src[si + 3];
		}
	}
	munmap(map, size);
	stbi_image_free(data);

	/* Promote CPU-filled staging BO to flat-CCS via the selected compose
	 * engine. On failure, fall back to the uncompressed staging BO. */
	uint32_t bg_compression = 0;
	int promote_ok = ps->use_rcs ? iegd_ccs_promote_bo_to_compressed_rcs(ps->fd, dst_w, dst_h, stride, size, &alloc)
								 : iegd_ccs_promote_bo_to_compressed_bcs(ps->fd, dst_w, dst_h, stride, size, &alloc);
	if (promote_ok == 0) {
		bg_compression = CMF_R8_G8_B8_A8;
		INFO("Background promoted to flat-CCS via %s (handle=0x%x)\n", ps->use_rcs ? "RCS" : "BCS", alloc.handle);
	} else {
		INFO("Background stays uncompressed (promote failed)\n");
	}

	ps->bg_handle = alloc.handle;
	ps->bg_surf = (struct render_surface){
		.width = dst_w,
		.height = dst_h,
		.stride = stride,
		.format = SURFACEFORMAT_B8G8R8A8_UNORM,
		.tiling = TILEMODE_TILE64,
		.mocs_index = 2, /* IG_PAT: defer to PAT (WB, or WB+COMP_EN when promoted) */
		.gpu_addr = alloc.gpu_addr,
		.compression_format = bg_compression,
	};
	ps->bg_loaded = 1;

	INFO("Background: %s %ux%u -> scaled to %ux%u\n", path, w, h, dst_w, dst_h);
	return 0;
}

/* ── Load FPS digit sprite sheet ─────────────────────────────────────── */
/**
 * @brief Load the digits16x16 sprite sheet for FPS overlay.
 * @param ps       Compositor state.
 * @param exe_path Path to the executable (dirname used to find the file).
 * @return 0 on success or if file doesn't exist, -1 on alloc failure.
 */
static int load_digits_image(struct prism_state *ps, const char *exe_path)
{
	char dir[PATH_MAX];
	char path[PATH_MAX];

	copy_cstr_bounded(dir, sizeof(dir), exe_path);
	if (join_path_bounded(path, sizeof(path), dirname(dir), "digits16x16") < 0) { // NOLINT(concurrency-mt-unsafe)
		INFO("Digits path too long for %s (FPS overlay disabled)\n", exe_path);
		return 0;
	}

	int w = 0, h = 0, channels = 0;
	unsigned char *data = stbi_load(path, &w, &h, &channels, 4);
	if (!data) {
		INFO("No digits sprite at %s (FPS overlay disabled)\n", path);
		return 0;
	}

	uint32_t stride = compute_stride((uint32_t)w, IEGD_TILING_4);
	uint32_t size = compute_buf_size(stride, (uint32_t)h, IEGD_TILING_4);

	struct iegd_alloc_bo alloc;
	void *map = NULL;
	if (alloc_and_map(ps->fd, size, &alloc, &map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
		stbi_image_free(data);
		return -1;
	}

	/* RGBA → BGRA into Tile-4 layout */
	const uint8_t *src = data;
	uint8_t *dst = (uint8_t *)map;
	memset(dst, 0, size);
	for (int y2 = 0; y2 < h; y2++) {
		for (int x2 = 0; x2 < w; x2++) {
			int si = (y2 * w + x2) * 4;
			uint32_t off = tile4_offset((uint32_t)x2, (uint32_t)y2, stride);
			dst[off + 0] = src[si + 2];
			dst[off + 1] = src[si + 1];
			dst[off + 2] = src[si + 0];
			dst[off + 3] = src[si + 3];
		}
	}
	munmap(map, size);
	stbi_image_free(data);

	ps->digits_handle = alloc.handle;
	ps->digits_surf = (struct render_surface){
		.width = (uint32_t)w,
		.height = (uint32_t)h,
		.stride = stride,
		.format = SURFACEFORMAT_B8G8R8A8_UNORM,
		.tiling = TILEMODE_TILE64,
		.gpu_addr = alloc.gpu_addr,
	};
	ps->digits_loaded = 1;

	INFO("FPS digits: %s %ux%u\n", path, w, h);
	return 0;
}

/* ── Refresh back buffer from kernel ─────────────────────────────────── */
/**
 * @brief Refresh the back buffer handle and GPU address from the kernel.
 * @param ps Compositor state.
 * @return 0 on success, -1 on failure.
 */
static int refresh_back_buffer(struct prism_state *ps)
{
	int back = 1 - ps->front_scanout;

	ps->fb_handle = ps->scanout_handles[back];
	ps->fb_surf.gpu_addr = ps->scanout_gpu_addrs[back];
	return 0;
}

/**
 * @brief Release the current back buffer BO handle.
 * @param ps Compositor state.
 */
static void release_back_buffer(struct prism_state *ps) { ps->fb_handle = 0; }

/* ── Forward declarations ────────────────────────────────────────────── */
static int do_page_flip(struct prism_state *ps);

/* ── Message handlers ────────────────────────────────────────────────── */

/**
 * @brief Handle PRISM_MSG_REGISTER: assign a window slot to a new client.
 * @param ps  Compositor state.
 * @param msg Incoming register message with MQ name and geometry.
 */
static void handle_register(struct prism_state *ps, const struct prism_msg *msg)
{
	/* Find a free window slot */
	struct prism_window *win = NULL;
	for (int i = 0; i < PRISM_MAX_APPS; i++) {
		if (!ps->windows[i].active) {
			win = &ps->windows[i];
			break;
		}
	}

	/* Open the app's reply queue (non-blocking to avoid stalling compositor) */
	char mq_name[sizeof(msg->reg.mq_name) + 1];
	memcpy(mq_name, msg->reg.mq_name, sizeof(msg->reg.mq_name));
	mq_name[sizeof(msg->reg.mq_name)] = '\0';
	mqd_t app_mq = mq_open(mq_name, O_WRONLY | O_NONBLOCK);
	if (app_mq == (mqd_t)-1) {
		ERR("REGISTER: cannot open app MQ '%s': %s\n", mq_name, IEGD_TEST_STRERR(errno));
		return;
	}

	if (!win) {
		send_error(app_mq, "max apps reached");
		mq_close(app_mq);
		return;
	}

	memset(win, 0, sizeof(*win));
	win->active = 1;
	win->id = ++ps->next_id;
	win->current_idx = -1;
	win->last_commit_idx = -1;
	win->app_mq = app_mq;
	win->x = msg->reg.x;
	win->y = msg->reg.y;
	win->w = msg->reg.w;
	win->h = msg->reg.h;

	/* Clamp window rectangle to framebuffer bounds (use uint64_t to avoid overflow) */
	if (win->x >= ps->fb_w) {
		win->x = ps->fb_w > 0 ? ps->fb_w - 1 : 0;
	}
	if (win->y >= ps->fb_h) {
		win->y = ps->fb_h > 0 ? ps->fb_h - 1 : 0;
	}
	if ((uint64_t)win->x + win->w > ps->fb_w) {
		win->w = ps->fb_w - win->x;
	}
	if ((uint64_t)win->y + win->h > ps->fb_h) {
		win->h = ps->fb_h - win->y;
	}

	/* Validate client-supplied buffer dimensions and format */
	if (!msg->reg.width || !msg->reg.height || msg->reg.width > 8192 || msg->reg.height > 8192 ||
		msg->reg.format != SURFACEFORMAT_B8G8R8A8_UNORM) {
		send_error(app_mq, "invalid buffer dimensions or format");
		win->active = 0;
		mq_close(app_mq);
		return;
	}

	/* Import each shared buffer */
	for (int i = 0; i < PRISM_BUFS_PER_APP; i++) {
		struct iegd_import_bo imp = {
			.global_handle = msg->reg.global_handles[i],
		};
		if (ioctl(ps->fd, IEGD_IOCTL_IMPORT_BO, &imp) < 0) {
			ERR("REGISTER: import_bo[%d] gh=0x%x failed: %s\n", i, msg->reg.global_handles[i], IEGD_TEST_STRERR(errno));
			send_error(app_mq, "import failed");
			for (int j = 0; j < i; j++) {
				struct iegd_bo_handle fh = {.handle = win->local_handles[j]};
				ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
			}
			win->active = 0;
			mq_close(app_mq);
			return;
		}
		win->global_handles[i] = msg->reg.global_handles[i];
		win->local_handles[i] = imp.handle;
		win->gpu_addrs[i] = imp.gpu_addr;
	}

	win->buf_w = msg->reg.width;
	win->buf_h = msg->reg.height;
	win->buf_format = msg->reg.format;
	win->buf_tiling = msg->reg.tiling;
	win->buf_compression_format = msg->reg.compression_format;
	win->commit_mask = 0;
	win->initialized = 1;

	INFO("REGISTER: id=%u mq='%s' rect=(%u,%u %ux%u) %ux%u fmt=0x%x tiling=%u cf=0x%x handles=[0x%x,0x%x,0x%x]\n",
		 win->id, mq_name, win->x, win->y, win->w, win->h, win->buf_w, win->buf_h, win->buf_format, win->buf_tiling,
		 win->buf_compression_format, win->local_handles[0], win->local_handles[1], win->local_handles[2]);

	struct prism_msg reply;
	memset(&reply, 0, sizeof(reply));
	reply.type = PRISM_MSG_REGISTER_OK;
	reply.reg_ok.id = win->id;
	send_reply(app_mq, &reply);
}

/**
 * @brief Look up an active window by its compositor-assigned ID.
 * @param ps Compositor state.
 * @param id Window ID to search for.
 * @return Pointer to the window, or NULL if not found.
 */
static struct prism_window *find_window(struct prism_state *ps, uint32_t id)
{
	for (int i = 0; i < PRISM_MAX_APPS; i++) {
		if (ps->windows[i].active && ps->windows[i].id == id) {
			return &ps->windows[i];
		}
	}
	return NULL;
}

/**
 * @brief Handle PRISM_MSG_COMMIT: mark a client buffer as ready for presentation.
 * @param ps  Compositor state (must be called under g_mutex).
 * @param msg Incoming commit message with window ID and buffer index.
 */
static void handle_commit(struct prism_state *ps, const struct prism_msg *msg)
{
	struct prism_window *win = find_window(ps, msg->commit.id);
	if (!win || !win->initialized) {
		ERR("COMMIT: unknown/uninit id %u\n", msg->commit.id);
		return;
	}

	uint32_t idx = msg->commit.idx;
	if (idx >= PRISM_BUFS_PER_APP) {
		ERR("COMMIT: invalid idx %u\n", idx);
		return;
	}

	/* Validate: idx must be the next expected in circular order */
	int expected = (win->last_commit_idx + 1) % PRISM_BUFS_PER_APP;
	if ((int)idx != expected) {
		ERR("COMMIT: id=%u idx=%u expected=%d\n", win->id, idx, expected);
		return;
	}

	win->commit_mask |= (1u << idx);
	win->last_commit_idx = (int)idx;
}

/**
 * @brief Mark a window for deferred cleanup (called under g_mutex).
 *
 * Clears 'active' so the compositor loop skips this window, but does
 * NOT free handles — that happens in cleanup_window() after the
 * current frame's blits are done.
 */
static void handle_unregister(struct prism_state *ps, const struct prism_msg *msg)
{
	struct prism_window *win = find_window(ps, msg->unreg.id);
	if (!win) {
		return;
	}

	INFO("UNREGISTER: id=%u\n", win->id);
	win->active = 0;
	win->pending_cleanup = 1;

	/* Repaint background on next frame */
	if (ps->bg_loaded) {
		ps->bg_pending = 1;
	}
}

/**
 * @brief Free resources for a window marked pending_cleanup.
 *
 * Called from the compositor thread after all blits for the current
 * frame are complete, so no in-flight GPU submit can reference the
 * handles being freed.
 */
static void cleanup_window(struct prism_state *ps, struct prism_window *win)
{
	if (win->initialized) {
		for (int i = 0; i < PRISM_BUFS_PER_APP; i++) {
			if (win->local_handles[i]) {
				struct iegd_bo_handle fh = {.handle = win->local_handles[i]};
				ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
			}
		}
	}

	if (win->app_mq != (mqd_t)-1) {
		mq_close(win->app_mq);
	}

	memset(win, 0, sizeof(*win));
}

/**
 * @brief Dispatch non-locked message types (REGISTER, unknown).
 * @param ps  Compositor state.
 * @param msg Incoming message to dispatch.
 */
static void dispatch_message(struct prism_state *ps, const struct prism_msg *msg)
{
	switch (msg->type) {
	case PRISM_MSG_REGISTER:
		handle_register(ps, msg);
		break;
	case PRISM_MSG_UNREGISTER:
		handle_unregister(ps, msg);
		break;
	default:
		ERR("Unknown message type %u\n", msg->type);
		break;
	}
}

/* ── Message receiver thread ──────────────────────────────────────────── */
/**
 * @brief Message receiver thread entry point.
 *
 * Reads messages from the server MQ and dispatches them.
 * All message types are handled under g_mutex.
 *
 * @param arg Pointer to the compositor's prism_state.
 * @return NULL on thread exit.
 */
static void *msg_thread_func(void *arg)
{
	struct prism_state *ps = arg;

	while (!g_stop) {
		struct prism_msg msg;
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 1;

		ssize_t n = mq_timedreceive(ps->server_mq, (char *)&msg, sizeof(msg), NULL, &ts);
		if (n < 0) {
			if (errno == ETIMEDOUT || errno == EINTR) {
				continue;
			}
			ERR("mq_receive: %s\n", IEGD_TEST_STRERR(errno));
			continue;
		}

		switch (msg.type) {
		case PRISM_MSG_COMMIT:
			pthread_mutex_lock(&g_mutex);
			handle_commit(ps, &msg);
			pthread_cond_signal(&g_cond);
			pthread_mutex_unlock(&g_mutex);
			break;
		case PRISM_MSG_UNREGISTER:
			pthread_mutex_lock(&g_mutex);
			handle_unregister(ps, &msg);
			pthread_cond_signal(&g_cond);
			pthread_mutex_unlock(&g_mutex);
			break;
		default:
			pthread_mutex_lock(&g_mutex);
			dispatch_message(ps, &msg);
			pthread_mutex_unlock(&g_mutex);
			break;
		}
	}

	return NULL;
}

/* ── Page flip helper ────────────────────────────────────────────────── */
/**
 * @brief Issue a page flip and wait for vblank completion.
 * @param ps Compositor state.
 * @return 0 on success, -1 on failure.
 */
static int do_page_flip(struct prism_state *ps)
{
	struct iegd_page_flip_wait wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY};
	struct iegd_page_flip flip = {.handle = ps->fb_handle, .pad = 0};
	int ret = 0;

	if (!flip.handle) {
		ERR("PAGE_FLIP: invalid handle 0\n");
		return -1;
	}

	do {
		ret = ioctl(ps->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		ERR("WAIT_PAGE_FLIP query: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	wb.flags = 0;
	if (ioctl(ps->fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
		ERR("PAGE_FLIP: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	do {
		ret = ioctl(ps->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		ERR("WAIT_PAGE_FLIP: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	ps->front_scanout = 1 - ps->front_scanout;

	return 0;
}

/* ── Composition loop helpers ─────────────────────────────────────────── */
/**
 * @brief Send PRISM_MSG_RELEASE to a client for the given buffer mask.
 * @param win          Window whose client should receive the release.
 * @param release_mask Bitmask of buffer indices being released.
 */
static void send_release(struct prism_window *win, uint8_t release_mask)
{
	struct prism_msg msg;

	memset(&msg, 0, sizeof(msg));
	msg.type = PRISM_MSG_RELEASE;
	msg.release.release_mask = release_mask;
	send_reply(win->app_mq, &msg);
}

/**
 * @brief Check if any window has content ready to display.
 * @param ps Compositor state.
 * @return 1 if at least one window has a displayable buffer, 0 otherwise.
 */
static int has_any_displayable(struct prism_state *ps)
{
	for (int i = 0; i < PRISM_MAX_APPS; i++) {
		struct prism_window *win = &ps->windows[i];
		if (win->active && win->initialized && (win->current_idx >= 0 || win->commit_mask)) {
			return 1;
		}
	}
	return 0;
}

/* ── Init framebuffers ───────────────────────────────────────────────── */
/**
 * @brief Initialize framebuffer state from the kernel.
 * @param ps Compositor state.
 * @return 0 on success, -1 if display is not available.
 */
static int init_framebuffers(struct prism_state *ps)
{
	struct iegd_display_info disp;

	memset(&disp, 0, sizeof(disp));
	if (ioctl(ps->fd, IEGD_IOCTL_GET_DISPLAY_INFO, &disp) < 0 || disp.width == 0 || disp.height == 0) {
		ERR("GET_DISPLAY_INFO failed — display not available\n");
		return -1;
	}

	memset(ps->scanout_handles, 0, sizeof(ps->scanout_handles));
	memset(ps->scanout_gpu_addrs, 0, sizeof(ps->scanout_gpu_addrs));

	/* Compressed scanout: allocate SCANOUT BOs with COMPRESSED so the
	 * display engine performs Render Decompression directly and BCS blits
	 * from the client stay in compression pass-through mode. Set
	 * IEGD_PRISM_SCANOUT_COMP=0 to disable and use plain scanout.
	 *
	 * If BIOS did not enable the flat-CCS carveout the kernel returns
	 * -EOPNOTSUPP for IEGD_ALLOC_COMPRESSED; we transparently retry with
	 * plain IEGD_ALLOC_SCANOUT so the compositor remains usable on
	 * non-flat-CCS systems without requiring the user to set
	 * IEGD_PRISM_SCANOUT_COMP=0 by hand.
	 *
	 * Scanout is always WC: the kernel rejects IEGD_ALLOC_SCANOUT |
	 * IEGD_ALLOC_WB. */
	/* Read once during startup before worker threads are created. */
	const char *scanout_comp_env = getenv("IEGD_PRISM_SCANOUT_COMP"); // NOLINT(concurrency-mt-unsafe)
	int scanout_compressed = !(scanout_comp_env && scanout_comp_env[0] == '0');
	uint32_t scanout_flags = IEGD_ALLOC_SCANOUT | (scanout_compressed ? IEGD_ALLOC_COMPRESSED : 0u);

	for (int i = 0; i < 2; i++) {
		struct iegd_alloc_bo scan_alloc = {
			.size = 0, /* ignored for IEGD_ALLOC_SCANOUT */
			.vma_alignment = 1,
			.flags = scanout_flags,
			.pad = 0,
		};

		if (ioctl(ps->fd, IEGD_IOCTL_ALLOC_BO, &scan_alloc) < 0) {
			/* Auto-downgrade to plain SCANOUT if flat-CCS is unavailable
			 * (BIOS did not enable the metadata carveout).  Only retry on
			 * the very first allocation — once we've committed to a mode
			 * for BO 0, BO 1 must match. */
			if (errno == EOPNOTSUPP && scanout_compressed && i == 0) {
				INFO("flat-CCS unavailable (EOPNOTSUPP); falling back to plain scanout\n");
				scanout_compressed = 0;
				scanout_flags = IEGD_ALLOC_SCANOUT;
				scan_alloc.flags = scanout_flags;
				if (ioctl(ps->fd, IEGD_IOCTL_ALLOC_BO, &scan_alloc) == 0) {
					ps->scanout_handles[i] = scan_alloc.handle;
					ps->scanout_gpu_addrs[i] = scan_alloc.gpu_addr;
					continue;
				}
			}
			if (errno == EACCES) {
				ERR("ALLOC_BO(SCANOUT)[%d] denied: not the display owner "
					"(another process holds scanout/page-flip permission)\n",
					i);
			} else {
				ERR("ALLOC_BO(SCANOUT)[%d] failed: %s\n", i, IEGD_TEST_STRERR(errno));
			}
			for (int j = 0; j < i; j++) {
				struct iegd_bo_handle fh = {.handle = ps->scanout_handles[j]};
				ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
				ps->scanout_handles[j] = 0;
				ps->scanout_gpu_addrs[j] = 0;
			}
			return -1;
		}

		ps->scanout_handles[i] = scan_alloc.handle;
		ps->scanout_gpu_addrs[i] = scan_alloc.gpu_addr;
	}

	INFO("Scanout mode: %s\n", scanout_compressed ? "flat-CCS compressed (WC+COMP_EN)" : "plain");

	ps->fb_surf = (struct render_surface){
		.width = disp.width,
		.height = disp.height,
		.stride = disp.stride,
		.format = SURFACEFORMAT_B8G8R8A8_UNORM,
		.tiling = iegd_tiling_to_tilemode(disp.tiling),
		.mocs_index = 2, /* IG_PAT: defer to PAT (WC, or WC+COMP_EN when scanout is compressed) */
		.compression_format = scanout_compressed ? CMF_R8_G8_B8_A8 : 0u,
		.gpu_addr = ps->scanout_gpu_addrs[1],
	};
	ps->fb_handle = ps->scanout_handles[1];
	ps->fb_w = disp.width;
	ps->fb_h = disp.height;
	ps->fb_stride = disp.stride;
	ps->front_scanout = 0;

	INFO("Framebuffer: %ux%u stride=%u tiling=%u (hw_tilemode=%u) gpu=0x%llx\n", ps->fb_w, ps->fb_h, ps->fb_stride,
		 disp.tiling, ps->fb_surf.tiling, (unsigned long long)ps->fb_surf.gpu_addr);

	if (refresh_back_buffer(ps) < 0) {
		return -1;
	}

	return 0;
}

/* ── Non-blocking stdin check ────────────────────────────────────────── */
/**
 * @brief Non-blocking check for keyboard input on stdin.
 * @return The character pressed, or 0 if no key is available.
 */
static int kbhit(void)
{
	struct termios oldt, newt;
	int ch = EOF, oldf = -1, ret = -1;

	if (!isatty(STDIN_FILENO)) {
		return 0;
	}

	if (tcgetattr(STDIN_FILENO, &oldt) < 0) {
		return 0;
	}
	newt = oldt;
	newt.c_lflag &= ~(ICANON | ECHO);
	if (tcsetattr(STDIN_FILENO, TCSANOW, &newt) < 0) {
		return 0;
	}
	oldf = fcntl(STDIN_FILENO, F_GETFL, 0);
	if (oldf < 0) {
		tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
		return 0;
	}
	ret = fcntl(STDIN_FILENO, F_SETFL, oldf | O_NONBLOCK);
	if (ret < 0) {
		tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
		return 0;
	}

	ch = getchar();

	tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
	fcntl(STDIN_FILENO, F_SETFL, oldf);

	return (ch != EOF) ? ch : 0;
}

/**
 * @brief Initialize compositor state: open device, create exec queues, and
 *        paint the initial background on the selected engine.
 * @param ps      Compositor state to initialize.
 * @param argv0   Program path (for background image discovery).
 * @param use_rcs Engine selector: 0 = BCS (XY_FAST_COPY_BLT), 1 = RCS (3D blit).
 *                Stored in ps->use_rcs so the initial background paint and
 *                later compose_frame() calls use the same engine.
 * @return 0 on success, -1 on failure.
 */
static int prism_init(struct prism_state *ps, const char *argv0, int use_rcs)
{
	memset(ps, 0, sizeof(*ps));
	ps->server_mq = (mqd_t)-1;
	ps->fd = -1;
	ps->eq_id = -1;
	ps->bcs_eq_id = -1;
	ps->next_id = 0;
	ps->show_fps = 1;
	ps->use_rcs = use_rcs;

	ps->fd = open("/dev/iegd", O_RDWR);
	if (ps->fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	struct iegd_exec_queue_create eq = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
	};
	if (ioctl(ps->fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &eq) < 0) {
		ERR("EXEC_QUEUE_CREATE (render) failed: %s\n", IEGD_TEST_STRERR(errno));
		close(ps->fd);
		return -1;
	}
	ps->eq_id = (int)eq.exec_queue_id;
	INFO("Render exec queue: id=%d\n", ps->eq_id);

	struct iegd_exec_queue_create bcs_eq = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER,
		.num_batchbuffers = 1,
	};
	if (ioctl(ps->fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &bcs_eq) < 0) {
		ERR("EXEC_QUEUE_CREATE (blitter) failed: %s\n", IEGD_TEST_STRERR(errno));
		{
			struct iegd_exec_queue_destroy deq = {.exec_queue_id = (uint32_t)ps->eq_id};
			ioctl(ps->fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &deq);
		}
		ps->eq_id = -1;
		close(ps->fd);
		ps->fd = -1;
		return -1;
	}
	ps->bcs_eq_id = (int)bcs_eq.exec_queue_id;
	INFO("BCS exec queue: id=%d\n", ps->bcs_eq_id);

	if (init_framebuffers(ps) < 0) {
		return -1;
	}

	if (load_bg_image(ps, argv0) < 0) {
		return -1;
	}

	if (load_digits_image(ps, argv0) < 0) {
		return -1;
	}

	/* Paint background to both FB buffers on the selected engine */
	if (ps->bg_loaded) {
		int paint_eq = ps->use_rcs ? ps->eq_id : ps->bcs_eq_id;

		for (int i = 0; i < 2; i++) {
			if (refresh_back_buffer(ps) < 0) {
				return -1;
			}

			struct iegd_alloc_bo bb_alloc;
			void *bb_map = NULL;
			if (alloc_and_map(ps->fd, BB_SIZE, &bb_alloc, &bb_map, 0) < 0) {
				release_back_buffer(ps);
				return -1;
			}

			struct render_rect src_rect = {.x = 0, .y = 0, .w = ps->bg_surf.width, .h = ps->bg_surf.height};
			struct render_rect dst_rect = {.x = 0, .y = 0, .w = ps->fb_w, .h = ps->fb_h};
			int build_ok = 0;

			if (ps->use_rcs) {
				struct blit_ctx bctx;
				build_ok = build_blit_start(&bctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, BB_SIZE, &ps->fb_surf) == 0 &&
						   build_blit(&bctx, &(struct blit_op){.src = &ps->bg_surf,
															   .src_rect = &src_rect,
															   .dst_rect = &dst_rect,
															   .mode = RENDER_MODE_TEXTURE,
															   .alpha = 1.0f}) == 0 &&
						   build_blit_end(&bctx) == 0;
			} else {
				struct copy_ctx cctx;
				build_copy_start(&cctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, BB_SIZE);
				struct block_copy_op bop = {
					.src = &ps->bg_surf,
					.src_rect = &src_rect,
					.dst = &ps->fb_surf,
					.dst_rect = &dst_rect,
					.src_compression_format = (uint8_t)ps->bg_surf.compression_format,
					.dst_compression_format = (uint8_t)ps->fb_surf.compression_format,
				};
				build_ok = build_block_copy(&cctx, &bop) == 0;
				if (build_ok) {
					/* Manual CCS-aware epilogue (MI_FLUSH_DW | MI_FLUSH_DW_CCS
					 * + MI_BATCH_BUFFER_END) — same as compose_frame(). */
					if (cctx.ci + 5 > cctx.batch_dwords) {
						build_ok = 0;
					} else {
						cctx.batch[cctx.ci++] = MI_FLUSH_DW | MI_FLUSH_DW_CCS;
						cctx.batch[cctx.ci++] = 0;
						cctx.batch[cctx.ci++] = 0;
						cctx.batch[cctx.ci++] = 0;
						cctx.batch[cctx.ci++] = MI_BATCH_BUFFER_END;
					}
				}
			}

			if (!build_ok) {
				munmap(bb_map, BB_SIZE);
				struct iegd_bo_handle fh = {.handle = bb_alloc.handle};
				ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
				release_back_buffer(ps);
				return -1;
			}
			munmap(bb_map, BB_SIZE);

			uint32_t bo_handles[3];
			uint32_t bo_count = 0;
			bo_handles_add(bo_handles, &bo_count, bb_alloc.handle);
			bo_handles_add(bo_handles, &bo_count, ps->fb_handle);
			bo_handles_add(bo_handles, &bo_count, ps->bg_handle);

			uint32_t seqno = 0;
			if (iegd_submit_multi(ps->fd, paint_eq, bb_alloc.handle, bo_handles, bo_count, &seqno) < 0) {
				ERR("Initial background paint failed on iteration %d\n", i);
				struct iegd_bo_handle fh = {.handle = bb_alloc.handle};
				ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
				release_back_buffer(ps);
				return -1;
			}

			struct iegd_bo_handle fh = {.handle = bb_alloc.handle};
			ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);

			if (seqno) {
				struct iegd_wait_seqno wait = {
					.exec_queue_id = (uint32_t)paint_eq,
					.seqno = seqno,
					.timeout_ns = -1LL,
				};
				if (ioctl(ps->fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
					ERR("Initial background WAIT_SEQNO failed: %s\n", IEGD_TEST_STRERR(errno));
					release_back_buffer(ps);
					return -1;
				}
			}

			if (do_page_flip(ps) < 0) {
				release_back_buffer(ps);
				return -1;
			}
			release_back_buffer(ps);
		}
		INFO("Background painted to both FB buffers on %s\n", ps->use_rcs ? "RCS" : "BCS");
	}

	return 0;
}

/**
 * @brief Create the server MQ and start the message receiver thread.
 * @param ps      Compositor state.
 * @param tid_out Receives the message thread handle.
 * @return 0 on success, -1 on failure.
 */
static int start_message_server(struct prism_state *ps, pthread_t *tid_out)
{
	mq_unlink(PRISM_MQ_NAME);

	struct mq_attr attr = {
		.mq_flags = 0,
		.mq_maxmsg = 32,
		.mq_msgsize = sizeof(struct prism_msg),
		.mq_curmsgs = 0,
	};
	ps->server_mq = mq_open(PRISM_MQ_NAME, O_CREAT | O_RDONLY, 0600, &attr);
	if (ps->server_mq == (mqd_t)-1) {
		ERR("mq_open '%s' failed: %s\n", PRISM_MQ_NAME, IEGD_TEST_STRERR(errno));
		return -1;
	}
	INFO("Server MQ '%s' created\n", PRISM_MQ_NAME);

	if (pthread_create(tid_out, NULL, msg_thread_func, ps) != 0) {
		ERR("pthread_create failed: %s\n", IEGD_TEST_STRERR(errno));
		mq_close(ps->server_mq);
		mq_unlink(PRISM_MQ_NAME);
		return -1;
	}

	return 0;
}

/**
 * @brief Compose one frame into the back-buffer and page-flip.
 *
 * Allocates one 16 KB batch buffer and builds composition commands for the
 * background (if dirty) and each visible window surface.  The batch is
 * submitted to either the BCS (XY_FAST_COPY_BLT) or RCS (3D scaled blit)
 * depending on ps->use_rcs, waited on, then page-flipped.
 *
 * @param ps              Compositor state (includes engine selection).
 * @param frame_cnt       Running frame counter (incremented on flip).
 * @param frames_since    Frames-since-last-status counter.
 * @return 0 to continue, -1 on fatal error.
 */
static int compose_frame(struct prism_state *ps, uint32_t *frame_cnt, uint32_t *frames_since)
{
	int need_bg = 0;

	if (refresh_back_buffer(ps) < 0) {
		return -1;
	}

	/*
	 * Collect per-window blit decisions (under the mutex) into a
	 * lightweight snapshot array so we can build the batch outside
	 * the lock.
	 */
	struct
	{
		struct prism_window snap;
		int blit_idx;
	} blits[PRISM_MAX_APPS];
	int nblit = 0;

	pthread_mutex_lock(&g_mutex);
	if (ps->bg_pending && ps->bg_loaded) {
		need_bg = 1;
	}
	ps->bg_pending = 0;
	pthread_mutex_unlock(&g_mutex);

	for (int i = 0; i < PRISM_MAX_APPS; i++) {
		struct prism_window *win = &ps->windows[i];
		int blit_idx = -1;

		pthread_mutex_lock(&g_mutex);

		if (!win->active || !win->initialized) {
			pthread_mutex_unlock(&g_mutex);
			continue;
		}

		int next = (win->current_idx < 0) ? 0 : (win->current_idx + 1) % PRISM_BUFS_PER_APP;

		if (win->commit_mask & (1u << next)) {
			int latest = next;
			for (int j = 1; j < PRISM_BUFS_PER_APP; j++) {
				int candidate = (next + j) % PRISM_BUFS_PER_APP;
				if (win->commit_mask & (1u << candidate)) {
					latest = candidate;
				} else {
					break;
				}
			}

			uint8_t release_mask = 0;
			{
				int start = (win->current_idx >= 0) ? win->current_idx : next;
				int r = start;
				while (r != latest) {
					release_mask |= (1u << r);
					r = (r + 1) % PRISM_BUFS_PER_APP;
				}
			}

			win->commit_mask &= ~(release_mask | (1u << latest));
			win->current_idx = latest;
			blit_idx = latest;
			blits[nblit].snap = *win;
			pthread_mutex_unlock(&g_mutex);

			if (release_mask) {
				send_release(win, release_mask);
			}
		} else if (win->current_idx >= 0) {
			blit_idx = win->current_idx;
			blits[nblit].snap = *win;
			pthread_mutex_unlock(&g_mutex);
		} else {
			pthread_mutex_unlock(&g_mutex);
		}

		if (blit_idx >= 0) {
			blits[nblit].blit_idx = blit_idx;
			nblit++;
			if (!need_bg && ps->bg_loaded) {
				need_bg = 1;
			}
		}
	}

	/* Nothing to compose this frame */
	if (!need_bg && nblit == 0) {
		/* Deferred cleanup for unregistered windows */
		pthread_mutex_lock(&g_mutex);
		for (int i = 0; i < PRISM_MAX_APPS; i++) {
			if (ps->windows[i].pending_cleanup) {
				cleanup_window(ps, &ps->windows[i]);
			}
		}
		pthread_mutex_unlock(&g_mutex);
		release_back_buffer(ps);
		return 0;
	}

	/* Allocate a single 16 KB batch buffer for the whole frame */
	struct iegd_alloc_bo bb_alloc;
	void *bb_map = NULL;

	if (alloc_and_map(ps->fd, BB_SIZE, &bb_alloc, &bb_map, 0) < 0) {
		release_back_buffer(ps);
		return -1;
	}

	/* Worst-case BO handles: bb + fb + bg + digits + PRISM_MAX_APPS windows */
	uint32_t bo_handles[2 + PRISM_MAX_APPS + 2];
	uint32_t bo_count = 0;

	bo_handles_add(bo_handles, &bo_count, bb_alloc.handle);
	bo_handles_add(bo_handles, &bo_count, ps->fb_handle);

	if (ps->use_rcs) {
		/* ── RCS path: 3D scaled blit via render engine ── */
		struct blit_ctx bctx;
		if (build_blit_start(&bctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, BB_SIZE, &ps->fb_surf) < 0) {
			ERR("build_blit_start failed\n");
			goto fail;
		}

		/* Background blit */
		if (need_bg) {
			struct render_rect src_rect = {.x = 0, .y = 0, .w = ps->bg_surf.width, .h = ps->bg_surf.height};
			struct render_rect dst_rect = {.x = 0, .y = 0, .w = ps->fb_w, .h = ps->fb_h};
			if (build_blit(&bctx, &(struct blit_op){.src = &ps->bg_surf,
													.src_rect = &src_rect,
													.dst_rect = &dst_rect,
													.mode = RENDER_MODE_TEXTURE,
													.alpha = 1.0f}) < 0) {
				ERR("build_blit failed for bg\n");
				goto fail;
			}
			bo_handles_add(bo_handles, &bo_count, ps->bg_handle);
		}

		/* Window blits */
		for (int i = 0; i < nblit; i++) {
			struct prism_window *snap = &blits[i].snap;
			uint8_t idx = (uint8_t)blits[i].blit_idx;

			uint32_t src_stride = compute_stride(snap->buf_w, snap->buf_tiling);
			struct render_surface src = {
				.width = snap->buf_w,
				.height = snap->buf_h,
				.stride = src_stride,
				.format = snap->buf_format,
				.tiling = iegd_tiling_to_tilemode(snap->buf_tiling),
				.mocs_index = 2, /* IG_PAT: defer to PAT */
				.gpu_addr = snap->gpu_addrs[idx],
				.compression_format = snap->buf_compression_format,
			};

			struct render_rect src_rect = {.x = 0, .y = 0, .w = snap->buf_w, .h = snap->buf_h};
			struct render_rect dst_rect = {.x = snap->x, .y = snap->y, .w = snap->w, .h = snap->h};
			if (build_blit(&bctx, &(struct blit_op){.src = &src,
													.src_rect = &src_rect,
													.dst_rect = &dst_rect,
													.mode = RENDER_MODE_TEXTURE,
													.alpha = 1.0f}) < 0) {
				ERR("build_blit failed for window %u\n", snap->id);
				goto fail;
			}
			bo_handles_add(bo_handles, &bo_count, snap->local_handles[idx]);
		}

		/* FPS overlay */
		if (ps->digits_loaded && ps->show_fps && ps->cur_fps > 0) {
			if (fps_overlay_blit(&bctx, &ps->digits_surf, ps->cur_fps, ps->fb_w, ps->fb_h, 0.5f) < 0) {
				ERR("fps_overlay_blit failed\n");
				goto fail;
			}
			bo_handles_add(bo_handles, &bo_count, ps->digits_handle);
		}

		if (build_blit_end(&bctx) < 0) {
			ERR("build_blit_end failed\n");
			goto fail;
		}
	} else {
		/* ── BCS path: XY_BLOCK_COPY_BLT via blitter engine ────
		 * Uses the 22-DW extended block-copy so any source with
		 * compression_format != 0 is decompressed on read via the
		 * flat-CCS pipe.  XY_FAST_COPY_BLT (the previous path) does
		 * not support CCS-read on Xe2+. */
		struct copy_ctx cctx;
		build_copy_start(&cctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, BB_SIZE);

		/* Background copy (full-screen, 1:1 — image pre-scaled at load) */
		if (need_bg) {
			struct render_rect src_rect = {.x = 0, .y = 0, .w = ps->bg_surf.width, .h = ps->bg_surf.height};
			struct render_rect dst_rect = {.x = 0, .y = 0, .w = ps->fb_w, .h = ps->fb_h};
			struct block_copy_op bop = {
				.src = &ps->bg_surf,
				.src_rect = &src_rect,
				.dst = &ps->fb_surf,
				.dst_rect = &dst_rect,
				.src_compression_format = (uint8_t)ps->bg_surf.compression_format,
				.dst_compression_format = (uint8_t)ps->fb_surf.compression_format,
			};
			if (build_block_copy(&cctx, &bop) < 0) {
				ERR("build_block_copy failed for bg\n");
				goto fail;
			}
			bo_handles_add(bo_handles, &bo_count, ps->bg_handle);
		}

		/* Window copies */
		for (int i = 0; i < nblit; i++) {
			struct prism_window *snap = &blits[i].snap;
			uint8_t idx = (uint8_t)blits[i].blit_idx;

			uint32_t src_stride = compute_stride(snap->buf_w, snap->buf_tiling);
			struct render_surface src = {
				.width = snap->buf_w,
				.height = snap->buf_h,
				.stride = src_stride,
				.format = snap->buf_format,
				.tiling = iegd_tiling_to_tilemode(snap->buf_tiling),
				.mocs_index = 2, /* IG_PAT: defer to PAT */
				.gpu_addr = snap->gpu_addrs[idx],
				.compression_format = snap->buf_compression_format,
			};

			/* Clamp copy dimensions: no scaling allowed, must fit within
			 * both the source buffer and the framebuffer at (x, y). */
			uint32_t copy_w = snap->buf_w;
			uint32_t copy_h = snap->buf_h;
			if (copy_w > snap->w) {
				copy_w = snap->w;
			}
			if (copy_h > snap->h) {
				copy_h = snap->h;
			}
			if (snap->x + copy_w > ps->fb_w) {
				copy_w = ps->fb_w > snap->x ? ps->fb_w - snap->x : 0;
			}
			if (snap->y + copy_h > ps->fb_h) {
				copy_h = ps->fb_h > snap->y ? ps->fb_h - snap->y : 0;
			}
			if (copy_w == 0 || copy_h == 0) {
				continue;
			}

			struct render_rect src_rect = {.x = 0, .y = 0, .w = copy_w, .h = copy_h};
			struct render_rect dst_rect = {
				.x = snap->x,
				.y = snap->y,
				.w = copy_w,
				.h = copy_h,
			};
			struct block_copy_op bop = {
				.src = &src,
				.src_rect = &src_rect,
				.dst = &ps->fb_surf,
				.dst_rect = &dst_rect,
				.src_compression_format = (uint8_t)snap->buf_compression_format,
				.dst_compression_format = (uint8_t)ps->fb_surf.compression_format,
			};
			if (build_block_copy(&cctx, &bop) < 0) {
				ERR("build_block_copy failed for window %u (skipping)\n", snap->id);
				continue;
			}
			bo_handles_add(bo_handles, &bo_count, snap->local_handles[idx]);
		}

		/* FPS overlay — uses XY_FAST_COPY_BLT (digits are never CCS,
		 * fb_surf may be but MI_FLUSH_DW_CCS in epilogue below covers
		 * any per-op CCS effect); safe to mix opcodes in one batch. */
		if (ps->digits_loaded && ps->show_fps && ps->cur_fps > 0) {
			if (fps_overlay_copy(&cctx, &ps->digits_surf, ps->cur_fps, &ps->fb_surf, ps->fb_w) < 0) {
				ERR("fps_overlay_copy failed\n");
				goto fail;
			}
			bo_handles_add(bo_handles, &bo_count, ps->digits_handle);
		}

		/* Manual epilogue: MI_FLUSH_DW | MI_FLUSH_DW_CCS to flush the
		 * CCS L1 alongside the DW flush, then MI_BATCH_BUFFER_END.
		 * Replaces build_copy_end() which uses plain MI_FLUSH_DW. */
		{
			uint32_t *batch = cctx.batch;
			uint32_t ci = cctx.ci;
			if (ci + 5 > cctx.batch_dwords) {
				ERR("BCS composite: batch out of room for CCS epilogue\n");
				goto fail;
			}
			batch[ci++] = MI_FLUSH_DW | MI_FLUSH_DW_CCS;
			batch[ci++] = 0;
			batch[ci++] = 0;
			batch[ci++] = 0;
			batch[ci++] = MI_BATCH_BUFFER_END;
			cctx.ci = ci;
		}
	}

	munmap(bb_map, BB_SIZE);
	bb_map = NULL;

	uint32_t seqno = 0;
	int compose_eq = ps->use_rcs ? ps->eq_id : ps->bcs_eq_id;
	if (iegd_submit_multi(ps->fd, compose_eq, bb_alloc.handle, bo_handles, bo_count, &seqno) < 0) {
		ERR("compose_frame: submit failed: %s\n", IEGD_TEST_STRERR(errno));
		struct iegd_bo_handle fh = {.handle = bb_alloc.handle};
		ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
		release_back_buffer(ps);
		return -1;
	}

	{
		struct iegd_bo_handle fh = {.handle = bb_alloc.handle};
		ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
	}

	/* Deferred cleanup for unregistered windows */
	pthread_mutex_lock(&g_mutex);
	for (int i = 0; i < PRISM_MAX_APPS; i++) {
		if (ps->windows[i].pending_cleanup) {
			cleanup_window(ps, &ps->windows[i]);
		}
	}
	pthread_mutex_unlock(&g_mutex);

	/* Wait for GPU to finish before presenting.  Use a bounded timeout
	 * so the compositor remains responsive if the GPU hangs.
	 */
	if (seqno) {
		struct iegd_wait_seqno wait = {
			.exec_queue_id = (uint32_t)compose_eq, .seqno = seqno, .timeout_ns = 3000000000LL, /* 3 seconds */
		};
		if (ioctl(ps->fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
			ERR("compose_frame: WAIT_SEQNO failed (timeout or error): %s\n", IEGD_TEST_STRERR(errno));
			release_back_buffer(ps);
			return -1;
		}
	}

	if (do_page_flip(ps) < 0) {
		release_back_buffer(ps);
		return -1;
	}

	(*frame_cnt)++;
	(*frames_since)++;
	release_back_buffer(ps);
	return 0;

fail:
	if (bb_map) {
		munmap(bb_map, BB_SIZE);
	}
	{
		struct iegd_bo_handle fh = {.handle = bb_alloc.handle};
		ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
	}
	release_back_buffer(ps);
	return -1;
}

/**
 * @brief Run the compositor main loop until shutdown is requested.
 * @param ps Compositor state.
 * @return Total frames composed.
 */
static uint32_t compositor_loop(struct prism_state *ps)
{
	struct timespec last_fps_update;
	clock_gettime(CLOCK_MONOTONIC, &last_fps_update);
	uint32_t frame_cnt = 0;
	uint32_t frames_since_fps = 0;

	INFO("Running (press 'f' to toggle FPS, any other key or Ctrl+C to stop)...\n");

	while (!g_stop) {
		{
			int key = kbhit();
			if (key) {
				if (key == 'f' || key == 'F') {
					ps->show_fps = !ps->show_fps;
				} else {
					break;
				}
			}
		}

		pthread_mutex_lock(&g_mutex);

		if (!has_any_displayable(ps) && !ps->bg_pending) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 100000000L; /* 100ms */
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&g_cond, &g_mutex, &ts);
		}

		int skip_compose = g_stop || (!has_any_displayable(ps) && !ps->bg_pending);
		pthread_mutex_unlock(&g_mutex);

		if (!skip_compose) {
			if (compose_frame(ps, &frame_cnt, &frames_since_fps) < 0) {
				break;
			}
		}

		/* Update overlay FPS every ~1 second */
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double fps_elapsed = (now.tv_sec - last_fps_update.tv_sec) + (now.tv_nsec - last_fps_update.tv_nsec) / 1e9;
		if (fps_elapsed >= 1.0) {
			double fps = frames_since_fps / fps_elapsed;
			ps->cur_fps = (uint32_t)(fps + 0.5);
			last_fps_update = now;
			frames_since_fps = 0;
		}
	}

	return frame_cnt;
}

/**
 * @brief Clean up all compositor resources.
 * @param ps        Compositor state.
 * @param frame_cnt Total frames composed (for log).
 */
static void prism_cleanup(struct prism_state *ps, uint32_t frame_cnt)
{
	INFO("Shutting down...\n");

	for (int i = 0; i < PRISM_MAX_APPS; i++) {
		if (ps->windows[i].active || ps->windows[i].pending_cleanup) {
			ps->windows[i].pending_cleanup = 1;
			cleanup_window(ps, &ps->windows[i]);
		}
	}

	if (ps->server_mq != (mqd_t)-1) {
		mq_close(ps->server_mq);
		mq_unlink(PRISM_MQ_NAME);
	}

	if (ps->eq_id >= 0) {
		struct iegd_exec_queue_destroy d = {.exec_queue_id = (uint32_t)ps->eq_id};
		ioctl(ps->fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &d);
	}

	if (ps->bcs_eq_id >= 0) {
		struct iegd_exec_queue_destroy d2 = {.exec_queue_id = (uint32_t)ps->bcs_eq_id};
		ioctl(ps->fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &d2);
	}

	if (ps->bg_handle) {
		struct iegd_bo_handle fh = {.handle = ps->bg_handle};
		ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
	}

	if (ps->digits_handle) {
		struct iegd_bo_handle fh = {.handle = ps->digits_handle};
		ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
	}

	for (int i = 0; i < 2; i++) {
		if (ps->scanout_handles[i]) {
			struct iegd_bo_handle fh = {.handle = ps->scanout_handles[i]};
			ioctl(ps->fd, IEGD_IOCTL_FREE_BO, &fh);
			ps->scanout_handles[i] = 0;
			ps->scanout_gpu_addrs[i] = 0;
		}
	}

	if (ps->fd >= 0) {
		close(ps->fd);
	}
	INFO("Prism exited (frames=%u)\n", frame_cnt);
}

/**
 * @brief Entry point for the Prism userspace compositor.
 * @param argc Argument count.
 * @param argv Argument vector (see --help for details).
 * @return 0 on success, 1 on error.
 */
int main(int argc, char *argv[])
{
	struct prism_state ps;
	pthread_t msg_tid = 0;
	uint32_t frame_cnt = 0;

	int use_rcs = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			printf("Usage: %s [-h] [0|1]\n\n", argv[0]);
			printf("Prism compositor — IEGD userspace window compositor\n\n");
			printf("Arguments:\n");
			printf("  0  Use BCS/blitter for composition (default)\n");
			printf("  1  Use RCS/render engine for composition\n");
			return 0;
		}
		if (argv[i][0] >= '0' && argv[i][0] <= '9') {
			use_rcs = atoi(argv[i]) != 0;
		}
	}

	signal(SIGINT, sighandler);
	signal(SIGTERM, sighandler);

	INFO("Prism Compositor\n");
	INFO("================\n");

	INFO("Compose engine: %s\n", use_rcs ? "RCS (render)" : "BCS (blitter)");

	if (prism_init(&ps, argv[0], use_rcs) < 0) {
		prism_cleanup(&ps, 0);
		return 1;
	}

	if (start_message_server(&ps, &msg_tid) < 0) {
		prism_cleanup(&ps, 0);
		return 1;
	}

	frame_cnt = compositor_loop(&ps);

	g_stop = 1;
	pthread_join(msg_tid, NULL);

	prism_cleanup(&ps, frame_cnt);
	return 0;
}
