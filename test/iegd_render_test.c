/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * iegd_render_test - Bouncing-rectangle GPU render test.
 *
 * Loads JPEG images from the executable's directory, renders scaled
 * texture-mapped rectangles that bounce around the screen, and
 * presents frames via double-buffered page flip.
 *
 * Modes:
 *   - Display (default): full-screen with vblank-synced page flips.
 *   - Offscreen: allocates a private framebuffer, no display output.
 *   - Window (Prism): if the Prism compositor is running, auto-registers
 *     as a composited window with triple-buffered shared BOs.
 *
 * Usage:
 *   ./iegd_render_test [num_rects] [mode [x y w h]]
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <dirent.h>
#include <sys/random.h>
#include <pthread.h>
#include <stdatomic.h>
#include <mqueue.h>
#include <signal.h>
#include <iegd_ioctl.h>
#include <debug.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "build_render_bb.h"
#include "iegd_ccs_helper.h"
#include "iegd_test_err.h"
#include "iegd_tiles_helper.h"

#include <libgen.h>
#include <limits.h>

static volatile sig_atomic_t g_quit;

/**
 * @brief SIGINT/SIGTERM handler — requests graceful shutdown.
 * @param sig Signal number (unused).
 */
static void quit_handler(int sig)
{
	(void)sig;
	g_quit = 1;
}

#define BB_SIZE (64 * 1024) /* 64 KB batch buffer */
#define MAX_IMAGES 10
#define RED_ARGB 0xFFFF0000
#define FALLBACK_W 256
#define FALLBACK_H 256
#define DEFAULT_NUM_RECTS 5
#define MAX_RECTS 128
#define ALLOC_RETRIES 50
#define ALLOC_RETRY_MS 10
#define OFFSCREEN_W 3840
#define OFFSCREEN_H 2160

#define DEFAULT_WIN_X 0
#define DEFAULT_WIN_Y 0
#define DEFAULT_WIN_W 500
#define DEFAULT_WIN_H 500

#define PRISM_CLIENT_IMPLEMENTATION
#include "iegd_prism_client.h"

/**
 * @brief Page-flip synchronization context.
 *
 * The render thread signals frame_ready after submitting all blits
 * for a frame.  The flip thread does a page flip and clears
 * frame_ready so the render thread can proceed with the next frame.
 *
 * Batch buffers are freed immediately after submission because the
 * kernel holds its own reference on every BO passed to
 * IEGD_IOCTL_EXEC_BATCHBUFFER.
 */
struct flip_ctx
{
	int fd;
	int eq_id;
	atomic_int stop;

	atomic_int frame_ready;
	atomic_uint pending_flip_handle;
	int offscreen;
};

/**
 * @brief A bouncing rectangle with position and velocity.
 */
struct bouncing_rect
{
	int x, y;
	int dx, dy;
	uint32_t size;
	int img_idx;
};

/**
 * @brief Allocate a buffer via IEGD and mmap it to user space.
 *
 * @param fd       Device file descriptor.
 * @param size     Requested buffer size in bytes.
 * @param alloc    Output: filled iegd_alloc_bo struct on success.
 * @param map_out  Output: user-space pointer on success.
 * @param flags    IEGD_ALLOC_* flags (e.g. IEGD_ALLOC_BIND for long-lived buffers).
 * @return 0 on success, -1 on failure.
 */
static int alloc_and_map(int fd, uint32_t size, struct iegd_alloc_bo *alloc, void **map_out, uint32_t flags)
{
	int ret = 0;

	for (int attempt = 0; attempt < ALLOC_RETRIES; attempt++) {
		memset(alloc, 0, sizeof(*alloc));
		alloc->size = size;
		alloc->vma_alignment = 4096;
		alloc->flags = flags;

		ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, alloc);
		if (ret < 0) {
			if (attempt < ALLOC_RETRIES - 1) {
				usleep(ALLOC_RETRY_MS * 1000);
				continue;
			}
			ERR("IEGD_IOCTL_ALLOC_BO (%u bytes) failed after %d retries: %s\n", size, ALLOC_RETRIES,
				IEGD_TEST_STRERR(errno));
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

	return -1; /* unreachable */
}

/**
 * @brief Unmap and free a buffer.
 *
 * @param fd     Device file descriptor.
 * @param addr   User-space mapping address.
 * @param size   Mapping size.
 * @param handle Buffer handle to free.
 */
static void unmap_and_free(int fd, void *addr, uint32_t size, uint32_t handle)
{
	if (addr && addr != MAP_FAILED) {
		munmap(addr, size);
	}

	struct iegd_bo_handle fh = {.handle = handle};
	ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
}

/**
 * @brief Create a render execution queue on the device.
 * @param fd Device file descriptor.
 * @return Execution queue ID on success, -1 on failure.
 */
static int iegd_exec_queue_create_fn(int fd)
{
	struct iegd_exec_queue_create create = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
	};
	int ret = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &create);
	if (ret < 0) {
		ERR("IEGD_IOCTL_EXEC_QUEUE_CREATE failed: %s\n", IEGD_TEST_STRERR(errno));
		return ret;
	}
	return create.exec_queue_id;
}

/**
 * @brief Destroy a render execution queue.
 * @param fd            Device file descriptor.
 * @param exec_queue_id Execution queue ID to destroy.
 */
static void iegd_exec_queue_destroy_fn(int fd, uint32_t exec_queue_id)
{
	struct iegd_exec_queue_destroy destroy = {
		.exec_queue_id = exec_queue_id,
	};

	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy) < 0) {
		ERR("IEGD_IOCTL_EXEC_QUEUE_DESTROY failed: %s\n", IEGD_TEST_STRERR(errno));
	}
}

/**
 * @brief Submit a batchbuffer for GPU execution.
 * @param fd           Device file descriptor.
 * @param eq_id        Execution queue ID.
 * @param bb_gpu_addr  GPU address of the batchbuffer.
 * @param bb_handle    BO handle of the batchbuffer.
 * @param src_handle   Source BO handle (0 if none).
 * @param dst_handle   Destination BO handle (0 if none).
 * @param seqno        Output sequence number (NULL to ignore).
 * @return 0 on success, -1 on ioctl failure.
 */
static int iegd_submit(int fd, int eq_id, uint64_t bb_gpu_addr, uint32_t bb_handle, uint32_t src_handle,
					   uint32_t dst_handle, uint32_t *seqno)
{
	uint32_t bo_handles[3];
	uint32_t bo_handle_count = 0;
	(void)bb_gpu_addr;

	bo_handles[bo_handle_count++] = bb_handle;
	if (src_handle && src_handle != bb_handle) {
		bo_handles[bo_handle_count++] = src_handle;
	}
	if (dst_handle && dst_handle != bb_handle && dst_handle != src_handle) {
		bo_handles[bo_handle_count++] = dst_handle;
	}

	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = (uint32_t)eq_id,
		.bo_handles = (uintptr_t)bo_handles,
		.bo_handle_count = bo_handle_count,
	};

	int ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	if (seqno) {
		*seqno = exec.seqno;
	}
	return ret;
}

static int iegd_wait(int fd, int eq_id, uint32_t seqno, int timeout_ms, uint32_t *observed_seqno)
{
	struct iegd_wait_seqno wait = {
		.exec_queue_id = (uint32_t)eq_id,
		.seqno = seqno,
		.timeout_ns = (timeout_ms < 0) ? -1LL : (int64_t)timeout_ms * 1000000LL,
	};
	int ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
	if (ret == 0 && observed_seqno) {
		*observed_seqno = seqno;
	}
	return ret;
}

/**
 * @brief Add a BO handle to a de-duplicated handle list.
 *
 * Scans the existing list and only appends if the handle is not already
 * present.  Used to build the BO handle array for iegd_submit_multi().
 *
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

/**
 * @brief Submit a batch buffer with an explicit BO handles array.
 *
 * Unlike iegd_submit() which takes exactly two BO handles (src + dst),
 * this variant passes an arbitrary-length array of BO handles that the
 * batch buffer references.  Used by the multi-blit path where a single
 * batch may reference many source surfaces.
 *
 * @param fd              Device file descriptor.
 * @param eq_id           Exec queue ID.
 * @param bb_handle       Batch buffer BO handle.
 * @param bo_handles      Array of referenced BO handles.
 * @param bo_handle_count Number of entries in @p bo_handles.
 * @param seqno           [out] Submission sequence number (may be NULL).
 * @return 0 on success, -1 on failure (errno set).
 */
static int iegd_submit_multi(int fd, int eq_id, uint32_t bb_handle, const uint32_t *bo_handles,
							 uint32_t bo_handle_count, uint32_t *seqno)
{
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
 * @brief Allocate a fresh batch buffer, build a render batch, submit it,
 *        then free the batch buffer.
 *
 * The kernel holds its own kref on every BO passed to
 * IEGD_IOCTL_EXEC_BATCHBUFFER, so the BB can be freed immediately
 * after submission without waiting for GPU completion.
 *
 * @param fd         Device file descriptor.
 * @param eq_id      Exec queue ID for submission.
 * @param mode       Render mode (RENDER_MODE_COPY or RENDER_MODE_TEXTURE).
 * @param src        Source surface descriptor.
 * @param src_rect   Source rectangle.
 * @param dst        Destination surface descriptor.
 * @param dst_rect   Destination rectangle.
 * @param src_handle Source buffer handle (for BO residency tracking).
 * @param dst_handle Destination buffer handle (for BO residency tracking).
 * @return 0 on success, -1 on failure.
 */
static int build_submit_wait(int fd, int eq_id, enum render_mode mode, const struct render_surface *src,
							 const struct render_rect *src_rect, const struct render_surface *dst,
							 const struct render_rect *dst_rect, uint32_t src_handle, uint32_t dst_handle)
{
	struct iegd_alloc_bo bb_alloc;
	uint32_t seqno = 0;
	void *bb_map = NULL;
	int ret = 0;

	/* Allocate a fresh batch buffer */
	if (alloc_and_map(fd, BB_SIZE, &bb_alloc, &bb_map, 0) < 0) {
		return -1;
	}

	memset(bb_map, 0, BB_SIZE);
	render_build_batch((uint32_t *)bb_map, bb_alloc.gpu_addr, mode, src, src_rect, dst, dst_rect);

	ret = iegd_submit(fd, eq_id, bb_alloc.gpu_addr, bb_alloc.handle, src_handle, dst_handle, &seqno);
	if (ret < 0) {
		ERR("iegd_submit failed: %s\n", IEGD_TEST_STRERR(errno));
		unmap_and_free(fd, bb_map, BB_SIZE, bb_alloc.handle);
		return -1;
	}
	/* Kernel holds a kref on the BB through GPU execution — free now */
	unmap_and_free(fd, bb_map, BB_SIZE, bb_alloc.handle);
	return 0;
}

/**
 * @brief Initialize a flip_ctx.
 */
static void flip_ctx_init(struct flip_ctx *ctx, int fd, int eq_id, int offscreen)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = fd;
	ctx->eq_id = eq_id;
	ctx->offscreen = offscreen;
	atomic_init(&ctx->pending_flip_handle, 0);
}

/**
 * @brief Flip thread: waits for frame_ready, then does a vblank-synced
 *        page flip.
 */
static void *flip_thread(void *arg)
{
	struct flip_ctx *ctx = (struct flip_ctx *)arg;
	int ret = 0;

	struct iegd_page_flip_wait wb = {.pipe = 0, .flags = 0, .sequence = 0};
	struct iegd_page_flip flip = {.handle = 0, .pad = 0};

	while (!atomic_load(&ctx->stop)) {
		if (!atomic_load(&ctx->frame_ready)) {
			usleep(500);
			continue;
		}

		if (!ctx->offscreen) {
			wb.flags = IEGD_PAGE_FLIP_QUERY;
			ret = ioctl(ctx->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
			if (ret < 0) {
				ERR("WAIT_PAGE_FLIP query failed: %s\n", IEGD_TEST_STRERR(errno));
				atomic_store(&ctx->stop, 1);
				break;
			}
			wb.flags = 0;
			flip.handle = atomic_load(&ctx->pending_flip_handle);
			if (!flip.handle) {
				ERR("PAGE_FLIP requested with invalid handle 0\n");
				atomic_store(&ctx->stop, 1);
				break;
			}
			if (ioctl(ctx->fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
				ERR("PAGE_FLIP failed: %s\n", IEGD_TEST_STRERR(errno));
				atomic_store(&ctx->stop, 1);
				break;
			}
			ret = ioctl(ctx->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
			if (ret < 0) {
				ERR("WAIT_PAGE_FLIP failed: %s\n", IEGD_TEST_STRERR(errno));
				atomic_store(&ctx->stop, 1);
				break;
			}
		}
		atomic_store(&ctx->frame_ready, 0);
	}

	return NULL;
}

/**
 * @brief Non-blocking check for a keypress.
 * @return The character pressed, or 0 if no key was pressed.
 */
static int kbhit(void)
{
	struct termios oldt, newt;
	int ch = 0;
	int oldf = 0;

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
	if (fcntl(STDIN_FILENO, F_SETFL, oldf | O_NONBLOCK) < 0) {
		tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
		return 0;
	}

	ch = getchar();

	if (tcsetattr(STDIN_FILENO, TCSANOW, &oldt) < 0) {
		/* best-effort restore */
	}
	if (fcntl(STDIN_FILENO, F_SETFL, oldf) < 0) {
		/* best-effort restore of original flags */
	}

	if (ch != EOF) {
		return ch;
	}
	return 0;
}

/**
 * @brief Per-image tracking structure.
 */
struct image_buf
{
	struct iegd_alloc_bo alloc;
	void *map;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t size;
	int compressed; /* 1 if alloc is flat-CCS compressed (PAT COMP_EN) */
};

/**
 * @brief Load a JPEG, decode to BGRA, and upload into a GPU buffer.
 *
 * The image BO is a plain WC allocation (IEGD_ALLOC_BIND, no comp_en) and
 * the pixels are laid out into Tile-4 by the CPU.  We intentionally do not
 * try to compress source textures: CPU mmap writes never mark blocks as
 * compressed, and a GPU render-copy upload path (staging → comp_en dst) is
 * fragile at surface edges — the sampler reads exhibit "little white
 * rectangles" whenever a CCS block isn't fully covered by the copy.  The
 * flat-CCS win comes from the RT, not the sources.
 *
 * @param fd            Device file descriptor.
 * @param path          Path to the JPEG file.
 * @param buf           Output: filled image_buf on success.
 * @return 0 on success, -1 on failure.
 */
static int load_image(int fd, const char *path, struct image_buf *buf)
{
	int w = 0, h = 0, channels = 0;
	unsigned char *data = stbi_load(path, &w, &h, &channels, 4);

	if (!data) {
		return -1;
	}

	buf->width = (uint32_t)w;
	buf->height = (uint32_t)h;
	buf->stride = compute_stride(buf->width, IEGD_TILING_4);
	buf->size = compute_buf_size(buf->stride, buf->height, IEGD_TILING_4);

	/* WB (PAT 2, no COMP_EN) so the CPU tile-4 fill and the subsequent
	 * BCS/RCS block-copy read of this staging BO are L3-cached. */
	if (alloc_and_map(fd, buf->size, &buf->alloc, &buf->map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
		stbi_image_free(data);
		return -1;
	}

	/* Convert RGBA → BGRA into Tile-4 layout */
	{
		const uint8_t *src = data;
		uint8_t *dst = (uint8_t *)buf->map;

		memset(dst, 0, buf->size);
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				int si = (y * w + x) * 4;
				uint32_t off = tile4_offset((uint32_t)x, (uint32_t)y, buf->stride);
				dst[off + 0] = src[si + 2]; /* B */
				dst[off + 1] = src[si + 1]; /* G */
				dst[off + 2] = src[si + 0]; /* R */
				dst[off + 3] = src[si + 3]; /* A */
			}
		}
	}

	stbi_image_free(data);
	INFO("  Loaded %s: %ux%u, handle=0x%x, gpu_addr=0x%016lx\n", path, buf->width, buf->height, buf->alloc.handle,
		 (unsigned long)buf->alloc.gpu_addr);
	return 0;
}

/**
 * @brief Create a 256×256 solid-red fallback buffer (uncompressed, Tile-4).
 */
static int create_red_fallback(int fd, struct image_buf *buf)
{
	buf->width = FALLBACK_W;
	buf->height = FALLBACK_H;
	buf->stride = compute_stride(FALLBACK_W, IEGD_TILING_4);
	buf->size = compute_buf_size(buf->stride, buf->height, IEGD_TILING_4);

	/* WB — same rationale as load_image(). */
	if (alloc_and_map(fd, buf->size, &buf->alloc, &buf->map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
		return -1;
	}

	uint8_t *dst = (uint8_t *)buf->map;
	memset(dst, 0, buf->size);
	for (uint32_t y = 0; y < FALLBACK_H; y++) {
		for (uint32_t x = 0; x < FALLBACK_W; x++) {
			*(uint32_t *)(dst + tile4_offset(x, y, buf->stride)) = RED_ARGB;
		}
	}

	INFO("  Created %ux%u red fallback buffer\n", FALLBACK_W, FALLBACK_H);
	return 0;
}

/**
 * @brief Promote an uncompressed staging image_buf to a flat-CCS BO via RCS.
 *
 * Uses the render engine's texture-copy pipeline (build_blit) with a
 * COMP_EN destination surface — same builder the framebuffer uses to
 * render into a compressed FB.
 *
 * Alloc uses WC + COMP_EN PAT 12 and MOCS 2 (IG_PAT → defer to PAT).
 *
 * On success the input buf is repointed at the new compressed alloc and
 * the original staging BO/mapping is released; on any failure the
 * staging buf is left untouched.
 *
 * @param fd  Device file descriptor.
 * @param buf Image buffer to promote in place.
 * @return 0 on success, -1 if promotion failed (buf still valid, uncompressed).
 */
static int promote_to_compressed_rcs(int fd, struct image_buf *buf)
{
	if (buf->compressed) {
		return 0;
	}
	if (buf->width < 64 || buf->height < 32) {
		return -1;
	}

	struct iegd_alloc_bo staging = buf->alloc;
	int had_map = (buf->map != NULL);

	/* Drop the staging mapping before promotion: on success the helper frees
	 * the source BO handle, so keeping an active mmap would leave a stale VMA. */
	if (had_map) {
		munmap(buf->map, buf->size);
		buf->map = NULL;
	}

	if (iegd_ccs_promote_bo_to_compressed_rcs(fd, buf->width, buf->height, buf->stride, buf->size, &staging) < 0) {
		/* Promotion failed, source BO is still valid. Restore the staging mapping
		 * so callers retain the current uncompressed-buffer contract. */
		if (had_map) {
			buf->map = mmap(NULL, buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)buf->alloc.handle);
			if (buf->map == MAP_FAILED) {
				int saved_errno = errno;
				buf->map = NULL;
				INFO("  promote-rcs: failed to remap uncompressed staging BO after promote failure: %s\n",
					 IEGD_TEST_STRERR(saved_errno));
			}
		}
		INFO("  promote-rcs: fell back to uncompressed\n");
		return -1;
	}

	/* Helper freed the old buf->alloc.handle and returned the new one. */
	buf->alloc = staging;
	buf->map = NULL;
	buf->compressed = 1;
	INFO("  ✓ Promoted %ux%u image to flat-CCS via RCS (handle=0x%x)\n", buf->width, buf->height, buf->alloc.handle);
	return 0;
}

/**
 * @brief Check if a filename ends with ".jpg" (case-insensitive).
 */
static int is_jpg(const char *name)
{
	size_t len = strlen(name);

	if (len < 4) {
		return 0;
	}
	return (strcasecmp(name + len - 4, ".jpg") == 0);
}

/**
 * @brief Main entry point for the IEGD render test.
 *
 * Modes:
 *   - Display mode (default): double-buffered page-flip to real FB.
 *   - Offscreen mode: allocate a private offscreen FB, no page flips.
 *   - Window mode: render in a sub-region of the FB (or via Prism
 *     compositor if iegd_prism is running).
 *
 * @param argc  Argument count.
 * @param argv  See --help for details.
 * @return 0 on success, nonzero on error.
 */
int main(int argc, char *argv[])
{
	int fd = 0;
	int ret = 0;
	int exit_code = 1;
	int num_rects = DEFAULT_NUM_RECTS;
	int offscreen = 0; /* 1 if using offscreen FB */
	int window = 0;	   /* 1 if window mode */
	int win_x = DEFAULT_WIN_X, win_y = DEFAULT_WIN_Y;
	int win_w = DEFAULT_WIN_W, win_h = DEFAULT_WIN_H;
	int use_prism = 0; /* 1 if Prism compositor detected */

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			printf("Usage: %s [-h|--help] [num_rects] [mode [x y w h]]\n\n", argv[0]);
			printf("Options:\n");
			printf("  -h, --help  Show this help message and exit\n\n");
			printf("Arguments:\n");
			printf("  num_rects   Number of bouncing rectangles (1-%d, default %d)\n", MAX_RECTS, DEFAULT_NUM_RECTS);
			printf("  mode        0=display (default), 1=offscreen\n");
			printf("  x y w h     Window position/size (display mode, default %d %d %d %d);\n", DEFAULT_WIN_X,
				   DEFAULT_WIN_Y, DEFAULT_WIN_W, DEFAULT_WIN_H);
			printf("              used when Prism compositor is running.\n");
			printf("\nIn display mode, if the Prism compositor is running, renders\n");
			printf("in a composited window; otherwise runs full-screen.\n");
			printf("\nExamples:\n");
			printf("  %s              # %d rects, display mode\n", argv[0], DEFAULT_NUM_RECTS);
			printf("  %s 10           # 10 rects, display mode\n", argv[0]);
			printf("  %s 10 1         # 10 rects, offscreen mode\n", argv[0]);
			printf("  %s 10 0 100 100 640 480  # display, Prism window at (100,100)\n", argv[0]);
			return 0;
		}
	}

	if (argc > 1) {
		num_rects = atoi(argv[1]);
		if (num_rects < 1) {
			num_rects = 1;
		}
		if (num_rects > MAX_RECTS) {
			num_rects = MAX_RECTS;
		}
	}
	if (argc > 2) {
		int mode = atoi(argv[2]);
		if (mode == 1) {
			offscreen = 1;
		}
		if (!offscreen && argc > 6) {
			win_x = atoi(argv[3]);
			win_y = atoi(argv[4]);
			win_w = atoi(argv[5]);
			win_h = atoi(argv[6]);
			if (win_x < 0) {
				win_x = 0;
			}
			if (win_y < 0) {
				win_y = 0;
			}
			if (win_w < 128 || win_w > 3840) {
				win_w = DEFAULT_WIN_W;
			}
			if (win_h < 128 || win_h > 2160) {
				win_h = DEFAULT_WIN_H;
			}
		}
	}

	struct iegd_display_info disp;
	struct iegd_alloc_bo scan_alloc[2];
	struct render_surface scanout_surf[2];
	int front_scanout = 0;

	struct
	{
		uint32_t width;
		uint32_t height;
		uint32_t stride;
		uint32_t size;
		uint32_t format;
		uint32_t handle;
		uint32_t tiling;
		uint64_t gpu_addr;
	} fb;
	struct render_surface fb_surf;
	uint32_t fb_handle = 0;

	struct iegd_alloc_bo offscreen_alloc;
	void *offscreen_map = NULL;
	int fb_compressed = 0; /* 1 if offscreen_alloc used IEGD_ALLOC_COMPRESSED */

	/* Prism window mode state */
	struct prism_client pc;
	prism_client_init(&pc);

	struct image_buf images[MAX_IMAGES];
	int num_images = 0;

	struct image_buf digits_img; /* FPS digit sprite sheet (160×16) */
	int digits_loaded = 0;

	char exe_dir[PATH_MAX];
	char img_path[PATH_MAX];

	unsigned int rand_state = 0;
	/* Loop to handle EINTR and partial reads; fall back to time(NULL) on failure */
	{
		size_t filled = 0;

		while (filled < sizeof(rand_state)) {
			ssize_t ret = getrandom((char *)&rand_state + filled, sizeof(rand_state) - filled, 0);
			if (ret > 0) {
				filled += (size_t)ret;
				continue;
			}
			if (ret < 0 && errno == EINTR) {
				continue;
			}
			{
				uint64_t ts = (uint64_t)time(NULL);

				rand_state = (unsigned int)(ts ^ (ts >> 32));
			}
			break;
		}
	}

	INFO("IEGD Render Test\n");
	INFO("================\n");
	INFO("  num_rects=%d, offscreen=%d\n", num_rects, offscreen);

	/* ── Step 1: Open the device ─────────────────────────────── */
	INFO("\n[1/6] Opening /dev/iegd...\n");
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}
	INFO("✓ Device opened (fd=%d)\n", fd);

	/* Create exec queue for render engine (GUC submission) */
	int eq_id = iegd_exec_queue_create_fn(fd);
	if (eq_id < 0) {
		ERR("Failed to create exec queue\n");
		close(fd);
		return 1;
	}
	INFO("✓ Exec queue created (id=%d)\n", eq_id);

	/* ── Display mode: try Prism compositor for window mode ──── */
	if (!offscreen) {
		/* Request CCS-backed shared buffers by default so the compositor
		 * samples them via the flat-CCS pipe on both engines.  Set
		 * IEGD_PRISM_CCS=0 to fall back to plain shared buffers. */
		uint32_t prism_cf = CMF_R8_G8_B8_A8;
		const char *ccs_env = getenv("IEGD_PRISM_CCS"); // NOLINT(concurrency-mt-unsafe)
		if (ccs_env && ccs_env[0] && strcmp(ccs_env, "0") == 0) {
			prism_cf = 0;
		}
		if (prism_connect(fd, &pc, "rt", win_x, win_y, win_w, win_h, IEGD_TILING_4, prism_cf) == 0) {
			use_prism = 1;
			window = 1;
			INFO("✓ Connected to Prism (id=%u, shared buf cf=0x%x)\n", pc.id, pc.buf_compression_format);
		} else {
			INFO("  Prism not running, using display mode\n");
		}
	}

	/* Flat-CCS source-texture compression is safe in every mode: the RCS
	 * sampler decompresses on read, and only *source* textures (loaded JPGs)
	 * are promoted here — never the shared Prism/scanout FB, which we do not
	 * own the allocation for. */
	const int try_compress = 1;
	INFO("  flat-CCS: enabled (source textures)\n");

	/* ── Step 2: Get framebuffer info (double-buffer aware) ──── */
	INFO("\n[2/6] Getting framebuffer info...\n");
	memset(&disp, 0, sizeof(disp));
	memset(scan_alloc, 0, sizeof(scan_alloc));
	memset(&fb, 0, sizeof(fb));
	if (use_prism) {
		/*
		 * Prism mode: we render to our own shared buffers, not the
		 * real FB.  Set fb dimensions to the window size so that
		 * the animation code works in local coordinates.
		 */
		fb.width = (uint32_t)win_w;
		fb.height = (uint32_t)win_h;
		fb.stride = pc.buf_stride;
		fb.size = pc.buf_size;

		/* Pre-populate fb_surf for the pre-animation blits
		 * (red/bg initial fills) which target Prism shared buffers.
		 * The animation loop uses a local surface per-frame via
		 * prism_next_buffer(). */
		fb_surf = (struct render_surface){
			.width = fb.width,
			.height = fb.height,
			.stride = pc.buf_stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = iegd_tiling_to_tilemode(pc.buf_tiling),
			.mocs_index = 2, /* IG_PAT: defer to PAT (WB or WB+COMP_EN) */
			.gpu_addr = pc.bufs_alloc[0].gpu_addr,
			.compression_format = pc.buf_compression_format,
		};
		fb_handle = pc.bufs_alloc[0].handle;
		INFO("✓ Prism window: %ux%u (rendering to shared buffers)\n", fb.width, fb.height);
	} else if (!offscreen) {
		ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &disp);
		if (ret < 0 || disp.width == 0 || disp.height == 0) {
			INFO("  IEGD_IOCTL_GET_DISPLAY_INFO unavailable (%s), creating offscreen FB\n",
				 ret < 0 ? IEGD_TEST_STRERR(errno) : "zero dimensions");
			offscreen = 1;
		} else {
			int scanout_compressed = 1;

		retry_display_scanout:
			for (int i = 0; i < 2; i++) {
				scan_alloc[i].size = 0; /* ignored for IEGD_ALLOC_SCANOUT */
				scan_alloc[i].vma_alignment = 1;
				scan_alloc[i].flags =
					scanout_compressed ? (IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED) : IEGD_ALLOC_SCANOUT;
				scan_alloc[i].pad = 0;

				ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, &scan_alloc[i]);
				if (ret < 0) {
					int saved_errno = errno;

					if (scanout_compressed && saved_errno == EOPNOTSUPP) {
						for (int j = 0; j < i; j++) {
							struct iegd_bo_handle fh = {.handle = scan_alloc[j].handle};
							ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
							scan_alloc[j].handle = 0;
						}
						scanout_compressed = 0;
						goto retry_display_scanout;
					}

					if (saved_errno == EACCES) {
						ERR("IEGD_IOCTL_ALLOC_BO(SCANOUT)[%d] denied: not the display owner "
							"(another process holds scanout/page-flip permission); "
							"falling back to offscreen mode\n",
							i);
					} else {
						ERR("IEGD_IOCTL_ALLOC_BO(SCANOUT)[%d] failed: %s\n", i, IEGD_TEST_STRERR(saved_errno));
					}
					for (int j = 0; j < i; j++) {
						struct iegd_bo_handle fh = {.handle = scan_alloc[j].handle};
						ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
					}
					offscreen = 1;
					break;
				}

				scanout_surf[i] = (struct render_surface){
					.width = disp.width,
					.height = disp.height,
					.stride = disp.stride,
					.format = SURFACEFORMAT_B8G8R8A8_UNORM,
					.tiling = iegd_tiling_to_tilemode(disp.tiling),
					.gpu_addr = scan_alloc[i].gpu_addr,
					.compression_format = scanout_compressed ? CMF_R8_G8_B8_A8 : 0,
				};
			}
		}
	}

	/*
	 * If offscreen mode, set up the rendering surfaces now.
	 */
	if (offscreen) {
		INFO("  Offscreen mode requested via command line\n");

		fb.width = OFFSCREEN_W;
		fb.height = OFFSCREEN_H;
		fb.stride = compute_stride(OFFSCREEN_W, IEGD_TILING_4);
		fb.size = compute_buf_size(fb.stride, OFFSCREEN_H, IEGD_TILING_4);
		fb.format = 0;

		memset(&offscreen_alloc, 0, sizeof(offscreen_alloc));
		/* Try flat-CCS compressed alloc first when compression is allowed;
		 * on failure fall back to a plain WC BO.  Same policy as load_image(). */
		if (try_compress) {
			offscreen_alloc.size = fb.size;
			offscreen_alloc.vma_alignment = 4096;
			offscreen_alloc.flags = IEGD_ALLOC_BIND | IEGD_ALLOC_COMPRESSED;
			if (ioctl(fd, IEGD_IOCTL_ALLOC_BO, &offscreen_alloc) == 0) {
				offscreen_map = mmap(NULL, fb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offscreen_alloc.handle);
				if (offscreen_map == MAP_FAILED) {
					struct iegd_bo_handle fh = {.handle = offscreen_alloc.handle};
					ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
					offscreen_map = NULL;
					memset(&offscreen_alloc, 0, sizeof(offscreen_alloc));
				} else {
					fb_compressed = 1;
				}
			} else {
				memset(&offscreen_alloc, 0, sizeof(offscreen_alloc));
			}
			if (!fb_compressed) {
				INFO("  Compressed FB alloc failed — falling back to uncompressed\n");
			}
		}
		if (!fb_compressed && alloc_and_map(fd, fb.size, &offscreen_alloc, &offscreen_map, IEGD_ALLOC_BIND) < 0) {
			ERR("Failed to allocate offscreen framebuffer\n");
			goto out_close;
		}
		fb.gpu_addr = offscreen_alloc.gpu_addr;
		fb.handle = offscreen_alloc.handle;
		fb_handle = offscreen_alloc.handle;
		fb_surf = (struct render_surface){
			.width = fb.width,
			.height = fb.height,
			.stride = fb.stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = TILEMODE_TILE64,
			.mocs_index = 2, /* IG_PAT: defer to PAT (matches xe/Mesa) */
			.gpu_addr = fb.gpu_addr,
			.compression_format = fb_compressed ? CMF_R8_G8_B8_A8 : 0,
		};
		INFO("✓ Offscreen FB: %ux%u, stride=%u, gpu_addr=0x%016lx%s\n", fb.width, fb.height, fb.stride,
			 (unsigned long)fb.gpu_addr, fb_compressed ? " (flat-CCS)" : "");
	} else if (!use_prism) {
		fb.width = disp.width;
		fb.height = disp.height;
		fb.stride = disp.stride;
		fb.size = scan_alloc[0].size;
		fb.tiling = disp.tiling;
		fb_surf = scanout_surf[0];
		fb_handle = scan_alloc[0].handle;
		INFO("✓ Framebuffer: %ux%u, stride=%u, size=%u\n", fb.width, fb.height, fb.stride, fb.size);
	}

	struct render_rect fb_rect = {
		.x = 0,
		.y = 0,
		.w = fb.width,
		.h = fb.height,
	};

	/* ── Step 3: Resolve executable directory ────────────────── */
	{
		ssize_t len = readlink("/proc/self/exe", exe_dir, sizeof(exe_dir) - 1);

		if (len < 0) {
			ERR("readlink /proc/self/exe failed: %s\n", IEGD_TEST_STRERR(errno));
			goto out_free_fb;
		}
		exe_dir[len] = '\0';
		/* dirname() modifies in place – exe_dir now holds the directory */
		dirname(exe_dir); // NOLINT(concurrency-mt-unsafe)
	}

	/* ── Step 5: Load up to 10 .jpg files from exe directory ─── */
	INFO("\n[3/6] Scanning %s for .jpg files...\n", exe_dir);
	{
		DIR *dir = opendir(exe_dir);

		if (!dir) {
			ERR("opendir(%s) failed: %s\n", exe_dir, IEGD_TEST_STRERR(errno));
			goto out_free_fb;
		}

		struct dirent *ent = NULL;

		while ((ent = readdir(dir)) != NULL && num_images < MAX_IMAGES) { // NOLINT(concurrency-mt-unsafe)
			if (!is_jpg(ent->d_name)) {
				continue;
			}

			if (iegd_test_join_path_bounded(img_path, sizeof(img_path), exe_dir, ent->d_name) < 0) {
				continue;
			}
			if (load_image(fd, img_path, &images[num_images]) == 0) {
				if (try_compress) {
					promote_to_compressed_rcs(fd, &images[num_images]);
				}
				num_images++;
			}
		}
		closedir(dir);
	}

	/* Load digit sprite sheet for FPS overlay */
	{
		if (iegd_test_join_path_bounded(img_path, sizeof(img_path), exe_dir, "digits16x16") == 0 &&
			load_image(fd, img_path, &digits_img) == 0) {
			digits_loaded = 1;
			INFO("  Loaded FPS digits: %s (%ux%u)\n", img_path, digits_img.width, digits_img.height);
		} else {
			INFO("  FPS digits not found at %s (overlay disabled)\n", img_path);
		}
	}

	if (num_images == 0) {
		/* No JPGs: create red fallback, blit to full FB, skip rectangles */
		INFO("  No .jpg files found, creating red fallback\n");
		if (create_red_fallback(fd, &images[0]) < 0) {
			goto out_free_fb;
		}
		if (try_compress) {
			promote_to_compressed_rcs(fd, &images[0]);
		}
		num_images = 1;

		INFO("\n[4/6] Blitting red buffer to framebuffer...\n");
		{
			struct render_surface red_surf = {
				.width = images[0].width,
				.height = images[0].height,
				.stride = images[0].stride,
				.format = SURFACEFORMAT_B8G8R8A8_UNORM,
				.tiling = TILEMODE_TILE64,
				.mocs_index = 2,
				.gpu_addr = images[0].alloc.gpu_addr,
				.compression_format = images[0].compressed ? CMF_R8_G8_B8_A8 : 0,
			};

			struct render_rect red_rect = {
				.x = 0,
				.y = 0,
				.w = images[0].width,
				.h = images[0].height,
			};

			if (build_submit_wait(fd, eq_id, RENDER_MODE_TEXTURE, &red_surf, &red_rect, &fb_surf, &fb_rect,
								  images[0].alloc.handle, fb_handle) < 0) {
				ERR("Failed to blit red buffer to framebuffer\n");
				goto out_free_images;
			}
		}
		INFO("✓ Red full-screen blit done\n");

		/* Commit the fallback frame so something is actually presented. */
		if (use_prism) {
			if (prism_commit_buffer(&pc, 0) < 0) {
				ERR("prism_commit_buffer failed for fallback frame\n");
				goto out_free_images;
			}
		} else if (!offscreen) {
			struct iegd_page_flip_wait wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
			struct iegd_page_flip flip = {.handle = scan_alloc[0].handle, .pad = 0};
			if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
				ERR("WAIT_PAGE_FLIP query failed: %s\n", IEGD_TEST_STRERR(errno));
				goto out_free_images;
			} else if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
				ERR("PAGE_FLIP failed after fallback blit: %s\n", IEGD_TEST_STRERR(errno));
				goto out_free_images;
			} else {
				wb.flags = 0;
				if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
					ERR("WAIT_PAGE_FLIP failed: %s\n", IEGD_TEST_STRERR(errno));
					goto out_free_images;
				}
			}
		}
	} else {
		INFO("✓ %d image(s) ready\n", num_images);

		/* Pick background image (used in animation loop) */
		int bg_pick = rand_r(&rand_state) % num_images;
		struct image_buf *bg_img = &images[bg_pick];

		INFO("\n[4/6] Using image #%d (%ux%u) as background\n", bg_pick + 1, bg_img->width, bg_img->height);

		struct render_surface bg_surf = {
			.width = bg_img->width,
			.height = bg_img->height,
			.stride = bg_img->stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = TILEMODE_TILE64,
			.mocs_index = 2,
			.gpu_addr = bg_img->alloc.gpu_addr,
			.compression_format = bg_img->compressed ? CMF_R8_G8_B8_A8 : 0,
		};

		struct render_rect bg_rect = {
			.x = 0,
			.y = 0,
			.w = bg_img->width,
			.h = bg_img->height,
		};

		/* ── Step 6: Initialize bouncing rectangles ────────── */
		uint32_t min_dim = fb.width < fb.height ? fb.width : fb.height;
		uint32_t rect_size = min_dim / 2;
		struct bouncing_rect rects[MAX_RECTS];

		INFO("\n[5/6] Initializing %d bouncing rectangles...\n", num_rects);

		for (int r = 0; r < num_rects; r++) {
			rects[r].size = rect_size;
			uint32_t max_x = (fb.width > rects[r].size) ? fb.width - rects[r].size : 0;
			uint32_t max_y = (fb.height > rects[r].size) ? fb.height - rects[r].size : 0;
			rects[r].x = max_x ? (int)(rand_r(&rand_state) % max_x) : 0;
			rects[r].y = max_y ? (int)(rand_r(&rand_state) % max_y) : 0;
			rects[r].dx = (rand_r(&rand_state) % 10) + 1;
			rects[r].dy = (rand_r(&rand_state) % 10) + 1;
			if (rand_r(&rand_state) & 1) {
				rects[r].dx = -rects[r].dx;
			}
			if (rand_r(&rand_state) & 1) {
				rects[r].dy = -rects[r].dy;
			}
			/* Round-robin images first, then random for overflow */
			rects[r].img_idx = (r < num_images) ? r : rand_r(&rand_state) % num_images;

			INFO("  Rect %d: %ux%u at (%d,%d) speed=(%d,%d) image=#%d\n", r + 1, rects[r].size, rects[r].size,
				 rects[r].x, rects[r].y, rects[r].dx, rects[r].dy, rects[r].img_idx + 1);
		}

		/* ── Step 7: Animation loop with flip thread ──────── */
		INFO("\n[6/6] Starting animation (press 'f' to toggle FPS, any other key to stop)...\n");

		struct flip_ctx fctx;
		pthread_t flipper = 0;

		flip_ctx_init(&fctx, fd, eq_id, offscreen || window);

		int flipper_running = 0;

		if (!window) {
			ret = pthread_create(&flipper, NULL, flip_thread, &fctx);
			if (ret) {
				ERR("pthread_create failed: %s\n", IEGD_TEST_STRERR(ret));
				atomic_store(&fctx.stop, 1);
				goto cleanup_animation;
			}
			flipper_running = 1;
		}

		uint32_t frame_cnt = 0;
		uint32_t cur_fps = 0;
		int show_fps = 1;
		struct timespec last_fps_update, last_log;
		clock_gettime(CLOCK_MONOTONIC, &last_fps_update);
		last_log = last_fps_update;
		uint32_t frames_since_fps = 0;

		/* Catch SIGINT/SIGTERM so cleanup (incl. Prism UNREGISTER) runs */
		signal(SIGINT, quit_handler);
		signal(SIGTERM, quit_handler);

		while (!g_quit) {
			{
				int key = kbhit();
				if (key) {
					if (key == 'f' || key == 'F') {
						show_fps = !show_fps;
					} else {
						break;
					}
				}
			}
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);

			/* Update overlay FPS every ~1 second */
			double fps_elapsed = (now.tv_sec - last_fps_update.tv_sec) + (now.tv_nsec - last_fps_update.tv_nsec) / 1e9;
			if (fps_elapsed >= 1.0) {
				cur_fps = (uint32_t)(frames_since_fps / fps_elapsed + 0.5);
				last_fps_update = now;
				frames_since_fps = 0;
			}

			/* Periodic log every ~5 seconds (offscreen only) */
			if (offscreen && (now.tv_sec - last_log.tv_sec) >= 5) {
				INFO("FPS: %u\n", cur_fps);
				last_log = now;
			}
			/* Update positions and bounce off borders before rendering */
			for (int r = 0; r < num_rects; r++) {
				rects[r].x += rects[r].dx;
				rects[r].y += rects[r].dy;

				int max_x = (int)(fb.width - rects[r].size);
				int max_y = (int)(fb.height - rects[r].size);

				if (rects[r].x < 0) {
					rects[r].x = 0;
					rects[r].dx = -rects[r].dx;
				} else if (rects[r].x > max_x) {
					rects[r].x = max_x;
					rects[r].dx = -rects[r].dx;
				}
				if (rects[r].y < 0) {
					rects[r].y = 0;
					rects[r].dy = -rects[r].dy;
				} else if (rects[r].y > max_y) {
					rects[r].y = max_y;
					rects[r].dy = -rects[r].dy;
				}
			}

			/*
			 * Determine the render target for this frame.
			 *
			 * Prism mode:  get buffer index → render → COMMIT
			 * Display:     alternate between two userspace-managed scanout BOs
			 * Offscreen:   render to fb_surf (fixed allocation)
			 */
			struct render_surface prism_surf;
			struct render_surface frame_surf;
			struct render_surface *dst_surf = NULL;
			uint32_t dst_handle = 0;
			int dst_handle_is_transient = 0;
			int prism_buf_idx = -1;

			if (use_prism) {
				/* Request next available buffer from Prism */
				int rc = prism_next_buffer(&pc, &prism_buf_idx);
				if (rc == 1) {
					usleep(1000);
					continue;
				}

				/* Set up render target to point at this buffer */
				prism_surf = (struct render_surface){
					.width = (uint32_t)win_w,
					.height = (uint32_t)win_h,
					.stride = pc.buf_stride,
					.format = SURFACEFORMAT_B8G8R8A8_UNORM,
					.tiling = iegd_tiling_to_tilemode(pc.buf_tiling),
					.mocs_index = 2, /* IG_PAT: defer to PAT (WB or WB+COMP_EN) */
					.gpu_addr = pc.bufs_alloc[prism_buf_idx].gpu_addr,
					.compression_format = pc.buf_compression_format,
				};
				dst_surf = &prism_surf;
				dst_handle = pc.bufs_alloc[prism_buf_idx].handle;
			} else if (!offscreen) {
				int back_scanout = 1 - front_scanout;
				frame_surf = scanout_surf[back_scanout];
				dst_surf = &frame_surf;
				dst_handle = scan_alloc[back_scanout].handle;
			} else {
				dst_surf = &fb_surf;
				dst_handle = fb_handle;
			}

			/* Allocate a single batch buffer for the entire frame */
			struct iegd_alloc_bo frame_bb;
			void *frame_bb_map = NULL;
			if (alloc_and_map(fctx.fd, BB_SIZE, &frame_bb, &frame_bb_map, 0) < 0) {
				if (errno == ENOMEM) {
					if (dst_handle_is_transient) {
						struct iegd_bo_handle fh = {.handle = dst_handle};
						ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
					}
					goto skip_frame;
				}
				if (dst_handle_is_transient) {
					struct iegd_bo_handle fh = {.handle = dst_handle};
					ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
				}
				goto skip_frame_done;
			}

			/* Build all blits into one batch */
			struct blit_ctx bctx;
			if (build_blit_start(&bctx, (uint32_t *)frame_bb_map, frame_bb.gpu_addr, BB_SIZE, dst_surf) < 0) {
				unmap_and_free(fctx.fd, frame_bb_map, BB_SIZE, frame_bb.handle);
				if (dst_handle_is_transient) {
					struct iegd_bo_handle fh = {.handle = dst_handle};
					ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
				}
				goto skip_frame_done;
			}

			/* Background blit */
			if (build_blit(&bctx, &(struct blit_op){.src = &bg_surf,
													.src_rect = &bg_rect,
													.dst_rect = &fb_rect,
													.mode = RENDER_MODE_TEXTURE,
													.alpha = 1.0f}) < 0) {
				unmap_and_free(fctx.fd, frame_bb_map, BB_SIZE, frame_bb.handle);
				if (dst_handle_is_transient) {
					struct iegd_bo_handle fh = {.handle = dst_handle};
					ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
				}
				goto skip_frame_done;
			}

			/* Blit each bouncing rect */
			int blit_failed = 0;
			for (int r = 0; r < num_rects; r++) {
				struct image_buf *rimg = &images[rects[r].img_idx];

				struct render_surface rsrc = {
					.width = rimg->width,
					.height = rimg->height,
					.stride = rimg->stride,
					.format = SURFACEFORMAT_B8G8R8A8_UNORM,
					.tiling = TILEMODE_TILE64,
					.mocs_index = 2,
					.gpu_addr = rimg->alloc.gpu_addr,
					.compression_format = rimg->compressed ? CMF_R8_G8_B8_A8 : 0,
				};

				struct render_rect rsrc_rect = {
					.x = 0,
					.y = 0,
					.w = rimg->width,
					.h = rimg->height,
				};

				struct render_rect rdst = {
					.x = (uint32_t)rects[r].x,
					.y = (uint32_t)rects[r].y,
					.w = rects[r].size,
					.h = rects[r].size,
				};

				if (build_blit(&bctx, &(struct blit_op){.src = &rsrc,
														.src_rect = &rsrc_rect,
														.dst_rect = &rdst,
														.mode = RENDER_MODE_TEXTURE,
														.alpha = 0.9f}) < 0) {
					blit_failed = 1;
					break;
				}
			}

			/* FPS overlay (semi-transparent) */
			if (!blit_failed && digits_loaded && show_fps && cur_fps > 0) {
				struct render_surface dig_surf = {
					.width = digits_img.width,
					.height = digits_img.height,
					.stride = digits_img.stride,
					.format = SURFACEFORMAT_B8G8R8A8_UNORM,
					.tiling = TILEMODE_TILE64,
					.gpu_addr = digits_img.alloc.gpu_addr,
					.compression_format = 0,
				};
				if (fps_overlay_blit(&bctx, &dig_surf, cur_fps, dst_surf->width, dst_surf->height, 0.5f) < 0) {
					blit_failed = 1;
				}
			}

			if (blit_failed || build_blit_end(&bctx) < 0) {
				unmap_and_free(fctx.fd, frame_bb_map, BB_SIZE, frame_bb.handle);
				if (dst_handle_is_transient) {
					struct iegd_bo_handle fh = {.handle = dst_handle};
					ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
				}
				if (prism_buf_idx >= 0) {
					pc.avail_mask |= (1u << prism_buf_idx);
				}
				goto animation_done;
			}

			/* Unmap before submit (GPU reads from physical backing) */
			munmap(frame_bb_map, BB_SIZE);

			/* Build BO handles array: bb + dst + all unique image handles */
			uint32_t bo_handles[4 + MAX_IMAGES];
			uint32_t bo_count = 0;
			bo_handles_add(bo_handles, &bo_count, frame_bb.handle);
			if (dst_handle) {
				bo_handles_add(bo_handles, &bo_count, dst_handle);
			}
			bo_handles_add(bo_handles, &bo_count, bg_img->alloc.handle);
			for (int i = 0; i < num_images; i++) {
				bo_handles_add(bo_handles, &bo_count, images[i].alloc.handle);
			}
			if (digits_loaded) {
				bo_handles_add(bo_handles, &bo_count, digits_img.alloc.handle);
			}

			/* Single submit for the entire frame */
			uint32_t seqno = 0;
			if (iegd_submit_multi(fctx.fd, fctx.eq_id, frame_bb.handle, bo_handles, bo_count, &seqno) < 0) {
				int submit_errno = errno;
				ERR("iegd_submit_multi failed: %s\n", IEGD_TEST_STRERR(submit_errno));
				struct iegd_bo_handle fh = {.handle = frame_bb.handle};
				ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
				if (dst_handle_is_transient) {
					struct iegd_bo_handle dh = {.handle = dst_handle};
					ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &dh);
				}
				if (submit_errno == ENOMEM) {
					goto skip_frame;
				}
				goto animation_done;
			}

			/* Free BB immediately — kernel holds kref */
			{
				struct iegd_bo_handle fh = {.handle = frame_bb.handle};
				ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
			}

			/* Free per-frame display handle — kernel holds its own ref */
			if (dst_handle_is_transient) {
				struct iegd_bo_handle fh = {.handle = dst_handle};
				ioctl(fctx.fd, IEGD_IOCTL_FREE_BO, &fh);
			}

			/* Wait for the last submission to complete before presenting */
			if (seqno) {
				ret = iegd_wait(fctx.fd, fctx.eq_id, seqno, -1, NULL);
				if (ret < 0) {
					ERR("WAIT_SEQNO failed: %s\n", IEGD_TEST_STRERR(errno));
					goto animation_done;
				}
			}

			if (use_prism) {
				if (prism_commit_buffer(&pc, prism_buf_idx) < 0) {
					break;
				}
			} else {
				if (!offscreen) {
					atomic_store(&fctx.pending_flip_handle, dst_handle);
				}
				/*
				 * Signal the flip thread that this frame is complete.
				 * GPU work is already done (WAIT_SEQNO above).
				 */
				atomic_store(&fctx.frame_ready, 1);

				/* Wait for flip thread to flip before starting next frame */
				while (atomic_load(&fctx.frame_ready) && !atomic_load(&fctx.stop)) {
					usleep(1000);
					if (g_quit) {
						goto animation_done;
					}
					{
						int key = kbhit();
						if (key) {
							if (key == 'f' || key == 'F') {
								show_fps = !show_fps;
							} else {
								goto animation_done;
							}
						}
					}
				}
				if (!offscreen && !atomic_load(&fctx.stop)) {
					front_scanout = 1 - front_scanout;
				}
			}

			frame_cnt++;
			frames_since_fps++;
			goto next_frame;
		skip_frame:
			/* Return unreleased prism buffer to the available pool */
			if (prism_buf_idx >= 0) {
				pc.avail_mask |= (1u << prism_buf_idx);
			}
			continue;
		skip_frame_done:
			/* Fatal: return buffer and exit the animation loop */
			if (prism_buf_idx >= 0) {
				pc.avail_mask |= (1u << prism_buf_idx);
			}
			goto animation_done;
		next_frame:
			(void)0; /* label needs a statement */
		}
	animation_done:
		INFO("Key pressed — stopping animation...\n");

		/* Stop flip thread */
		atomic_store(&fctx.stop, 1);
		if (flipper_running) {
			pthread_join(flipper, NULL);
		}
	cleanup_animation:
		(void)0;
	}

	exit_code = 0;

out_free_images:
	INFO("\nCleaning up...\n");
	if (digits_loaded) {
		unmap_and_free(fd, digits_img.map, digits_img.size, digits_img.alloc.handle);
	}
	for (int i = 0; i < num_images; i++) {
		unmap_and_free(fd, images[i].map, images[i].size, images[i].alloc.handle);
	}
out_free_fb:
	if (use_prism) {
		prism_disconnect(fd, &pc);
		INFO("✓ Prism disconnected\n");
	}

	if (!offscreen && !use_prism) {
		for (int i = 0; i < 2; i++) {
			if (scan_alloc[i].handle) {
				struct iegd_bo_handle fh = {.handle = scan_alloc[i].handle};
				ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
			}
		}
	}
	if (offscreen_map) {
		unmap_and_free(fd, offscreen_map, fb.size, offscreen_alloc.handle);
	}
out_close:
	iegd_exec_queue_destroy_fn(fd, (uint32_t)eq_id);
	INFO("✓ Exec queue destroyed\n");
	close(fd);

	if (exit_code == 0) {
		INFO("\n========================================\n");
		INFO("✓ Render test passed!\n");
		INFO("========================================\n");
	}

	return exit_code;
}
