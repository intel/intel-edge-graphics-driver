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
 *     as a composited window with triple-buffered shared GPUVMs.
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
#include <stdatomic.h>
#include <mqueue.h>
#include <signal.h>
#include <pthread.h>
#include <iegd_ioctl.h>
#include <debug.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "build_render_bb.h"
#include "iegd_ccs_helper.h"
#include "iegd_test_err.h"
#include "iegd_tiles_helper.h"
#include "iegd_platform_helper.h"

#include <libgen.h>
#include <limits.h>

static atomic_int g_quit;

/* Platform-selected tiling, set in main() after the device opens.
 * g_render_tiling/tilemode: source textures (Tile-Y on TGL for filtered sampling).
 * g_prism_req_tiling: Prism shared render target (platform default scanout tiling:
 * Tile-Y on TGL, Tile-4 on Xe2). */
static uint32_t g_render_tiling = IEGD_TILING_4;
static uint32_t g_render_tilemode = TILEMODE_TILE64;
static uint32_t g_prism_req_tiling = IEGD_TILING_4;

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

static int discover_all_displays(int fd, struct iegd_display_info *displays, int max_displays)
{
	struct iegd_display_list list = {0};
	int count = 0;

	if (ioctl(fd, IEGD_IOCTL_GET_DISPLAY_LIST, &list) < 0) {
		return -1;
	}
	count = (int)list.count;
	if (count > max_displays) {
		count = max_displays;
	}
	memcpy(displays, list.displays, (size_t)count * sizeof(*displays));
	return count;
}

struct render_display
{
	struct iegd_display_info disp;
	struct iegd_alloc_gpuvm scan_alloc[2];
	struct render_surface scanout_surf[2];
	int front_scanout;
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
 * @param alloc    Output: filled iegd_alloc_gpuvm struct on success.
 * @param map_out  Output: user-space pointer on success.
 * @param flags    IEGD_ALLOC_* flags (e.g. IEGD_ALLOC_BIND for long-lived buffers).
 * @return 0 on success, -1 on failure.
 */
static int alloc_and_map(int fd, uint32_t size, struct iegd_alloc_gpuvm *alloc, void **map_out, uint32_t flags)
{
	int ret = 0;

	for (int attempt = 0; attempt < ALLOC_RETRIES; attempt++) {
		memset(alloc, 0, sizeof(*alloc));
		alloc->size = size;
		alloc->vma_alignment = 4096;
		alloc->flags = flags;

		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, alloc);
		if (ret < 0) {
			if (attempt < ALLOC_RETRIES - 1) {
				usleep(ALLOC_RETRY_MS * 1000);
				continue;
			}
			ERR("IEGD_IOCTL_ALLOC_GPUVM (%u bytes) failed after %d retries: %s\n", size, ALLOC_RETRIES,
				IEGD_TEST_STRERR(errno));
			return -1;
		}

		*map_out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc->handle);
		if (*map_out == MAP_FAILED) {
			ERR("mmap (handle=0x%x) failed: %s\n", alloc->handle, IEGD_TEST_STRERR(errno));
			struct iegd_close_gpuvm fh = {.handle = alloc->handle};
			ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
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

	struct iegd_close_gpuvm fh = {.handle = handle};
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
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
 * @param bb_handle    GPUVM handle of the batchbuffer.
 * @param src_handle   Source GPUVM handle (0 if none).
 * @param dst_handle   Destination GPUVM handle (0 if none).
 * @param seqno        Output sequence number (NULL to ignore).
 * @return 0 on success, -1 on ioctl failure.
 */
static int iegd_submit(int fd, int eq_id, uint64_t bb_gpu_addr, uint32_t bb_handle, uint32_t src_handle,
					   uint32_t dst_handle, uint32_t *seqno)
{
	uint32_t gpuvm_handles[3];
	uint32_t gpuvm_handle_count = 0;
	(void)bb_gpu_addr;

	gpuvm_handles[gpuvm_handle_count++] = bb_handle;
	if (src_handle && src_handle != bb_handle) {
		gpuvm_handles[gpuvm_handle_count++] = src_handle;
	}
	if (dst_handle && dst_handle != bb_handle && dst_handle != src_handle) {
		gpuvm_handles[gpuvm_handle_count++] = dst_handle;
	}

	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = (uint32_t)eq_id,
		.gpuvm_handles = (uintptr_t)gpuvm_handles,
		.gpuvm_handle_count = gpuvm_handle_count,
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
 * @brief Add a GPUVM handle to a de-duplicated handle list.
 *
 * Scans the existing list and only appends if the handle is not already
 * present.  Used to build the GPUVM handle array for iegd_submit_multi().
 *
 * @param handles Array of handles (caller must size for worst-case).
 * @param count   Pointer to the current number of entries.
 * @param handle  Handle to add.
 */
static void gpuvm_handles_add(uint32_t *handles, uint32_t *count, uint32_t handle)
{
	for (uint32_t i = 0; i < *count; i++) {
		if (handles[i] == handle) {
			return;
		}
	}
	handles[(*count)++] = handle;
}

/**
 * @brief Submit a batch buffer with an explicit GPUVM handles array.
 *
 * Unlike iegd_submit() which takes exactly two GPUVM handles (src + dst),
 * this variant passes an arbitrary-length array of GPUVM handles that the
 * batch buffer references.  Used by the multi-blit path where a single
 * batch may reference many source surfaces.
 *
 * @param fd              Device file descriptor.
 * @param eq_id           Exec queue ID.
 * @param bb_handle       Batch buffer GPUVM handle.
 * @param gpuvm_handles      Array of referenced GPUVM handles.
 * @param gpuvm_handle_count Number of entries in @p gpuvm_handles.
 * @param seqno           [out] Submission sequence number (may be NULL).
 * @return 0 on success, -1 on failure (errno set).
 */
static int iegd_submit_multi(int fd, int eq_id, uint32_t bb_handle, const uint32_t *gpuvm_handles,
							 uint32_t gpuvm_handle_count, uint32_t *seqno)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = (uint32_t)eq_id,
		.gpuvm_handles = (uintptr_t)gpuvm_handles,
		.gpuvm_handle_count = gpuvm_handle_count,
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
 * The kernel holds its own kref on every GPUVM passed to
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
 * @param src_handle Source buffer handle (for GPUVM residency tracking).
 * @param dst_handle Destination buffer handle (for GPUVM residency tracking).
 * @return 0 on success, -1 on failure.
 */
static int build_submit_wait(int fd, int eq_id, enum render_mode mode, const struct render_surface *src,
							 const struct render_rect *src_rect, const struct render_surface *dst,
							 const struct render_rect *dst_rect, uint32_t src_handle, uint32_t dst_handle)
{
	struct iegd_alloc_gpuvm bb_alloc;
	uint32_t seqno = 0;
	void *bb_map = NULL;
	int ret = 0;

	/* Allocate a fresh batch buffer */
	if (alloc_and_map(fd, BB_SIZE, &bb_alloc, &bb_map, 0) < 0) {
		return -1;
	}

	/* RCS blit via build_blit, which honors the Gen12/Xe2 ISA toggle
	 * (bb_set_gen12) for both the pipeline state and the dst tiling. */
	struct blit_ctx bctx;
	if (build_blit_start(&bctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, BB_SIZE, dst) < 0 ||
		build_blit(&bctx,
				   &(struct blit_op){
					   .src = src, .src_rect = src_rect, .dst_rect = dst_rect, .mode = mode, .alpha = 1.0f}) < 0 ||
		build_blit_end(&bctx) < 0) {
		ERR("build_blit failed\n");
		unmap_and_free(fd, bb_map, BB_SIZE, bb_alloc.handle);
		return -1;
	}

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
	struct iegd_alloc_gpuvm alloc;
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
 * The image GPUVM is a plain WC allocation (IEGD_ALLOC_BIND, no comp_en) and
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
	buf->stride = compute_stride(buf->width, g_render_tiling);
	buf->size = compute_buf_size(buf->stride, buf->height, g_render_tiling);

	/* WB (PAT 2, no COMP_EN) so the CPU tile-4 fill and the subsequent
	 * BCS/RCS block-copy read of this staging GPUVM are L3-cached. */
	if (alloc_and_map(fd, buf->size, &buf->alloc, &buf->map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
		stbi_image_free(data);
		return -1;
	}

	/* Convert RGBA → BGRA into the platform render tiling */
	{
		const uint8_t *src = data;

		memset(buf->map, 0, buf->size);
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				int si = (y * w + x) * 4;
				uint32_t px = (uint32_t)src[si + 2] |		  /* B */
							  ((uint32_t)src[si + 1] << 8) |  /* G */
							  ((uint32_t)src[si + 0] << 16) | /* R */
							  ((uint32_t)src[si + 3] << 24);  /* A */
				put_pixel(buf->map, (uint32_t)x, (uint32_t)y, buf->stride, g_render_tiling, px);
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
	buf->stride = compute_stride(FALLBACK_W, g_render_tiling);
	buf->size = compute_buf_size(buf->stride, buf->height, g_render_tiling);

	/* WB — same rationale as load_image(). */
	if (alloc_and_map(fd, buf->size, &buf->alloc, &buf->map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
		return -1;
	}

	uint8_t *dst = (uint8_t *)buf->map;
	memset(dst, 0, buf->size);
	for (uint32_t y = 0; y < FALLBACK_H; y++) {
		for (uint32_t x = 0; x < FALLBACK_W; x++) {
			put_pixel(dst, x, y, buf->stride, g_render_tiling, RED_ARGB);
		}
	}

	INFO("  Created %ux%u red fallback buffer\n", FALLBACK_W, FALLBACK_H);
	return 0;
}

/**
 * @brief Promote an uncompressed staging image_buf to a flat-CCS GPUVM via RCS.
 *
 * Uses the render engine's texture-copy pipeline (build_blit) with a
 * COMP_EN destination surface — same builder the framebuffer uses to
 * render into a compressed FB.
 *
 * Alloc uses WC + COMP_EN PAT 12; the surfaces use MOCS value 2 (Xe2 entry 1).
 *
 * On success the input buf is repointed at the new compressed alloc and
 * the original staging GPUVM/mapping is released; on any failure the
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

	struct iegd_alloc_gpuvm staging = buf->alloc;
	int had_map = (buf->map != NULL);

	/* Drop the staging mapping before promotion: on success the helper frees
	 * the source GPUVM handle, so keeping an active mmap would leave a stale VMA. */
	if (had_map) {
		munmap(buf->map, buf->size);
		buf->map = NULL;
	}

	if (iegd_ccs_promote_gpuvm_to_compressed_rcs(fd, buf->width, buf->height, buf->stride, buf->size, &staging) < 0) {
		/* Promotion failed, source GPUVM is still valid. Restore the staging mapping
		 * so callers retain the current uncompressed-buffer contract. */
		if (had_map) {
			buf->map = mmap(NULL, buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)buf->alloc.handle);
			if (buf->map == MAP_FAILED) {
				int saved_errno = errno;
				buf->map = NULL;
				INFO("  promote-rcs: failed to remap uncompressed staging GPUVM after promote failure: %s\n",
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

/* ── Shared render inputs + per-frame render helper ──────────────────── */
/**
 * @brief Read-only render inputs shared across every render target/thread.
 */
struct rt_render_shared
{
	int fd;
	struct image_buf *images;
	int num_images;
	struct image_buf *bg_img;
	struct render_surface bg_surf;
	struct render_rect bg_rect;
	struct image_buf *digits_img;
	int digits_loaded;
	int num_rects;
};

/**
 * @brief Advance the rectangles, build one composed frame, submit it, and wait.
 *
 * Renders background + bouncing rectangles + optional FPS overlay into
 * @p dst_surf using @p eq_id and @p frame_bb. Does not present (the caller
 * page-flips or commits). Mutates @p rects (position/velocity).
 *
 * @return 0 on success, -1 on failure.
 */
static int rt_render_frame(const struct rt_render_shared *sh, int eq_id, struct iegd_alloc_gpuvm *frame_bb,
						   void *frame_bb_map, struct render_surface *dst_surf, uint32_t dst_handle,
						   struct bouncing_rect *rects, int show_fps, uint32_t cur_fps)
{
	for (int r = 0; r < sh->num_rects; r++) {
		struct bouncing_rect *rect = &rects[r];
		int max_x = (int)(dst_surf->width - rect->size);
		int max_y = (int)(dst_surf->height - rect->size);

		rect->x += rect->dx;
		rect->y += rect->dy;
		if (rect->x < 0) {
			rect->x = 0;
			rect->dx = -rect->dx;
		} else if (rect->x > max_x) {
			rect->x = max_x;
			rect->dx = -rect->dx;
		}
		if (rect->y < 0) {
			rect->y = 0;
			rect->dy = -rect->dy;
		} else if (rect->y > max_y) {
			rect->y = max_y;
			rect->dy = -rect->dy;
		}
	}

	struct render_rect target_rect = {.x = 0, .y = 0, .w = dst_surf->width, .h = dst_surf->height};
	struct render_surface bg = sh->bg_surf;
	struct render_rect bgr = sh->bg_rect;
	struct blit_ctx bctx;

	if (build_blit_start(&bctx, (uint32_t *)frame_bb_map, frame_bb->gpu_addr, BB_SIZE, dst_surf) < 0 ||
		build_blit(&bctx, &(struct blit_op){.src = &bg,
											.src_rect = &bgr,
											.dst_rect = &target_rect,
											.mode = RENDER_MODE_TEXTURE,
											.alpha = 1.0f}) < 0) {
		return -1;
	}

	for (int r = 0; r < sh->num_rects; r++) {
		struct bouncing_rect *rect = &rects[r];
		struct image_buf *rimg = &sh->images[rect->img_idx];
		struct render_surface rsrc = {.width = rimg->width,
									  .height = rimg->height,
									  .stride = rimg->stride,
									  .format = SURFACEFORMAT_B8G8R8A8_UNORM,
									  .tiling = g_render_tilemode,
									  .mocs_index = 2,
									  .gpu_addr = rimg->alloc.gpu_addr,
									  .compression_format = rimg->compressed ? CMF_R8_G8_B8_A8 : 0,
									  .cached = 1};
		struct render_rect rsrc_rect = {.x = 0, .y = 0, .w = rimg->width, .h = rimg->height};
		uint32_t width = rect->size < dst_surf->width ? rect->size : dst_surf->width;
		uint32_t height = rect->size < dst_surf->height ? rect->size : dst_surf->height;
		struct render_rect rdst = {
			.x = (uint32_t)rect->x > dst_surf->width - width ? dst_surf->width - width : (uint32_t)rect->x,
			.y = (uint32_t)rect->y > dst_surf->height - height ? dst_surf->height - height : (uint32_t)rect->y,
			.w = width,
			.h = height};
		if (build_blit(&bctx, &(struct blit_op){.src = &rsrc,
												.src_rect = &rsrc_rect,
												.dst_rect = &rdst,
												.mode = RENDER_MODE_TEXTURE,
												.alpha = 0.9f}) < 0) {
			return -1;
		}
	}

	if (sh->digits_loaded && show_fps && cur_fps > 0) {
		struct render_surface dig_surf = {.width = sh->digits_img->width,
										  .height = sh->digits_img->height,
										  .stride = sh->digits_img->stride,
										  .format = SURFACEFORMAT_B8G8R8A8_UNORM,
										  .tiling = g_render_tilemode,
										  .gpu_addr = sh->digits_img->alloc.gpu_addr,
										  .cached = 1};
		if (fps_overlay_blit(&bctx, &dig_surf, cur_fps, dst_surf->width, dst_surf->height, 0.5f) < 0) {
			return -1;
		}
	}

	if (build_blit_end(&bctx) < 0) {
		return -1;
	}

	uint32_t gpuvm_handles[4 + MAX_IMAGES], gpuvm_count = 0, seqno = 0;
	gpuvm_handles_add(gpuvm_handles, &gpuvm_count, frame_bb->handle);
	gpuvm_handles_add(gpuvm_handles, &gpuvm_count, dst_handle);
	gpuvm_handles_add(gpuvm_handles, &gpuvm_count, sh->bg_img->alloc.handle);
	for (int i = 0; i < sh->num_images; i++) {
		gpuvm_handles_add(gpuvm_handles, &gpuvm_count, sh->images[i].alloc.handle);
	}
	if (sh->digits_loaded) {
		gpuvm_handles_add(gpuvm_handles, &gpuvm_count, sh->digits_img->alloc.handle);
	}
	atomic_thread_fence(memory_order_seq_cst);
	if (iegd_submit_multi(sh->fd, eq_id, frame_bb->handle, gpuvm_handles, gpuvm_count, &seqno) < 0) {
		ERR("iegd_submit_multi failed: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	if (seqno == 0) {
		ERR("iegd_submit_multi returned seqno==0 (driver contract violation)\n");
		return -1;
	}
	if (iegd_wait(sh->fd, eq_id, seqno, -1, NULL) < 0) {
		ERR("WAIT_SEQNO failed: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	return 0;
}

/* ── Per-monitor render thread (full-screen mode) ────────────────────── */
/**
 * @brief Per-display thread context for full-screen multi-monitor rendering.
 */
struct rt_thread_ctx
{
	const struct rt_render_shared *sh;
	struct render_display *disp; /* owns scanout surfaces + front_scanout */
	struct bouncing_rect *rects; /* this display's rectangles */
	atomic_int *p_show_fps;		 /* shared FPS toggle */
	int eq_id;					 /* own exec queue */
	struct iegd_alloc_gpuvm frame_bb;
	void *frame_bb_map; /* own batch buffer */
	int index;
	int failed;
};

/**
 * @brief Render loop for one monitor: compose, page-flip, repeat until g_quit.
 */
static void *rt_display_thread(void *arg)
{
	struct rt_thread_ctx *c = arg;
	uint32_t cur_fps = 0, frames_since_fps = 0;
	struct timespec last_fps_update;

	INFO("Monitor %d: render thread started on %s\n", c->index, c->disp->disp.display_name);
	clock_gettime(CLOCK_MONOTONIC, &last_fps_update);

	while (!g_quit) {
		int back = 1 - c->disp->front_scanout;
		struct render_surface dst = c->disp->scanout_surf[back];
		uint32_t dst_handle = c->disp->scan_alloc[back].handle;

		if (rt_render_frame(c->sh, c->eq_id, &c->frame_bb, c->frame_bb_map, &dst, dst_handle, c->rects,
							atomic_load(c->p_show_fps), cur_fps) < 0) {
			c->failed = 1;
			g_quit = 1;
			break;
		}

		struct iegd_page_flip_wait wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
		struct iegd_page_flip flip = {.handle = dst_handle, .flags = 0};
		snprintf(wb.display_name, sizeof(wb.display_name), "%s", c->disp->disp.display_name);
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", c->disp->disp.display_name);
		if (ioctl(c->sh->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0 || ioctl(c->sh->fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
			c->failed = 1;
			g_quit = 1;
			break;
		}
		wb.flags = 0;
		if (ioctl(c->sh->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
			c->failed = 1;
			g_quit = 1;
			break;
		}
		c->disp->front_scanout = 1 - c->disp->front_scanout;

		frames_since_fps++;
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double elapsed = (now.tv_sec - last_fps_update.tv_sec) + (now.tv_nsec - last_fps_update.tv_nsec) / 1e9;
		if (elapsed >= 1.0) {
			cur_fps = (uint32_t)(frames_since_fps / elapsed + 0.5);
			last_fps_update = now;
			frames_since_fps = 0;
		}
	}
	return NULL;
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
	int win_x = DEFAULT_WIN_X, win_y = DEFAULT_WIN_Y;
	int win_w = DEFAULT_WIN_W, win_h = DEFAULT_WIN_H;
	int use_prism = 0; /* 1 if Prism compositor detected */
	char target_display[IEGD_DISPLAY_NAME_LEN] = {0};

	int pos_args[6];
	int npos = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			snprintf(target_display, sizeof(target_display), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			printf("Usage: %s [-h|--help] [-d display] [num_rects] [mode [x y w h]]\n\n", argv[0]);
			printf("Options:\n");
			printf("  -h, --help  Show this help message and exit\n");
			printf("  -d display  Target display name (e.g. HDMI-0, DP-1)\n\n");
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
			printf("  %s -d HDMI-0    # %d rects, display mode on HDMI-0\n", argv[0], DEFAULT_NUM_RECTS);
			printf("  %s 10           # 10 rects, display mode\n", argv[0]);
			printf("  %s 10 1         # 10 rects, offscreen mode\n", argv[0]);
			printf("  %s 10 0 100 100 640 480  # display, Prism window at (100,100)\n", argv[0]);
			return 0;
		} else if (npos < 6) {
			pos_args[npos++] = (int)strtol(argv[i], NULL, 10);
		}
	}

	if (npos > 0) {
		num_rects = pos_args[0];
		if (num_rects < 1) {
			num_rects = 1;
		}
		if (num_rects > MAX_RECTS) {
			num_rects = MAX_RECTS;
		}
	}
	if (npos > 1) {
		int mode = pos_args[1];
		if (mode == 1) {
			offscreen = 1;
		}
		if (!offscreen && npos > 5) {
			win_x = pos_args[2];
			win_y = pos_args[3];
			win_w = pos_args[4];
			win_h = pos_args[5];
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

	struct render_display displays[IEGD_MAX_DISPLAYS] = {{{0}}};
	int display_count = 0;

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

	struct iegd_alloc_gpuvm offscreen_alloc;
	void *offscreen_map = NULL;
	int fb_compressed = 0; /* 1 if offscreen_alloc used IEGD_ALLOC_COMPRESSED */

	/* Prism window mode state */
	struct prism_client pc;
	prism_client_init(&pc);

	struct image_buf images[MAX_IMAGES] = {0};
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

	/* Select render-surface tiling for this platform (device id via GET_INFO):
	 * Tile-Y on Gen12/TGL, Tile-4 (Tile-64) on Xe2 (PTL/WCL). */
	{
		enum iegd_test_platform plat = iegd_platform_from_fd(fd);
		uint32_t caps = iegd_caps_from_fd(fd);
		g_render_tiling = iegd_caps_default_tiling(caps);
		g_render_tilemode = iegd_tiling_to_tilemode(g_render_tiling);
		g_prism_req_tiling = iegd_caps_default_tiling(caps);
		/* Gen12/TGL uses different blit/3D command encodings than Xe2.  This
		 * process runs its own build_blit, so it must select the Gen12 path
		 * itself (bb_set_gen12 is per-process state), exactly like the Prism
		 * compositor does in prism_init(). */
		if (plat == IEGD_TEST_PLATFORM_TGL) {
			bb_set_gen12(1);
		}
		INFO("  Platform: %s — texture tiling: %s, RT tiling: %s\n", iegd_name_from_fd(fd),
			 tiling_name(g_render_tiling), tiling_name(g_prism_req_tiling));
	}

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
		/* Request CCS-backed shared buffers so the compositor samples them via
		 * the flat-CCS pipe on both engines, but only where the HW supports
		 * flat-CCS (Gen12/TGL has none, so requesting COMPRESSED there just
		 * draws an EOPNOTSUPP downgrade).  Set IEGD_PRISM_CCS=0 to force plain
		 * shared buffers. */
		uint32_t prism_cf = (g_prism_req_tiling == IEGD_TILING_4) ? CMF_R8_G8_B8_A8 : 0;
		const char *ccs_env = getenv("IEGD_PRISM_CCS"); // NOLINT(concurrency-mt-unsafe)
		if (ccs_env && ccs_env[0] && strcmp(ccs_env, "0") == 0) {
			prism_cf = 0;
		}
		if (prism_connect(fd, &pc, "rt", win_x, win_y, win_w, win_h, g_prism_req_tiling, prism_cf, target_display) ==
			0) {
			use_prism = 1;
			INFO("✓ Connected to Prism (id=%u, shared buf cf=0x%x)\n", pc.id, pc.buf_compression_format);
		} else {
			INFO("  Prism not running, using display mode\n");
		}
	}

	/* Flat-CCS source-texture compression is safe in every mode: the RCS
	 * sampler decompresses on read, and only *source* textures (loaded JPGs)
	 * are promoted here — never the shared Prism/scanout FB, which we do not
	 * own the allocation for.  Only attempt it where the HW supports flat-CCS. */
	const int try_compress = !!(iegd_caps_from_fd(fd) & IEGD_CAP_FLAT_CCS);
	INFO("  flat-CCS: %s (source textures)\n", try_compress ? "enabled" : "unsupported");

	/* ── Step 2: Get framebuffer info (double-buffer aware) ──── */
	INFO("\n[2/6] Getting framebuffer info...\n");
	memset(&fb, 0, sizeof(fb));
	if (use_prism) {
		/*
		 * Prism mode: we render to our own shared buffers, not the
		 * real FB.  Set fb dimensions to the window size so that
		 * the animation code works in local coordinates.
		 */
		fb.width = (uint32_t)win_w;
		fb.height = (uint32_t)win_h;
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
			.mocs_index = 2, /* Xe2 MOCS value; unused on Gen12 */
			.gpu_addr = pc.bufs_alloc[0].gpu_addr,
			.compression_format = pc.buf_compression_format,
		};
		fb_handle = pc.bufs_alloc[0].handle;
		INFO("✓ Prism window: %ux%u (rendering to shared buffers)\n", fb.width, fb.height);
	} else if (!offscreen) {
		if (target_display[0] != '\0') {
			struct iegd_display_info found[IEGD_MAX_DISPLAYS] = {{0}};

			display_count = discover_all_displays(fd, found, IEGD_MAX_DISPLAYS);
			if (display_count < 0) {
				ERR("GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
				exit_code = 1;
				goto out_free_fb;
			}
			for (int d = 0; d < display_count; d++) {
				if (strcmp(found[d].display_name, target_display) == 0) {
					displays[0].disp = found[d];
					display_count = 1;
					break;
				}
			}
			if (display_count != 1 || strcmp(displays[0].disp.display_name, target_display) != 0 ||
				displays[0].disp.width == 0 || displays[0].disp.height == 0) {
				ERR("Display %s not found\n", target_display);
				exit_code = 1;
				goto out_free_fb;
			}
		} else {
			struct iegd_display_info found[IEGD_MAX_DISPLAYS] = {{0}};

			display_count = discover_all_displays(fd, found, IEGD_MAX_DISPLAYS);
			if (display_count < 0) {
				ERR("GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
				exit_code = 1;
				goto out_free_fb;
			}
			for (int d = 0; d < display_count; d++) {
				displays[d].disp = found[d];
			}
		}
		if (display_count == 0) {
			INFO("  No active display available, creating offscreen FB\n");
			offscreen = 1;
		}
		for (int d = 0; d < display_count && !offscreen; d++) {
			struct render_display *rdisp = &displays[d];
			char display_name[IEGD_DISPLAY_NAME_LEN];
			int scanout_compressed = try_compress;

			snprintf(display_name, sizeof(display_name), "%s", rdisp->disp.display_name);
			INFO("Output display: %s (index %u)%s\n", rdisp->disp.display_name, rdisp->disp.display_index,
				 target_display[0] != '\0' ? "" : " [all enabled]");
		retry_display_scanout:
			for (int i = 0; i < 2; i++) {
				rdisp->scan_alloc[i].size = 0;
				rdisp->scan_alloc[i].vma_alignment = 1;
				rdisp->scan_alloc[i].flags =
					scanout_compressed ? (IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED) : IEGD_ALLOC_SCANOUT;
				snprintf(rdisp->scan_alloc[i].display_name, sizeof(rdisp->scan_alloc[i].display_name), "%s",
						 display_name);
				rdisp->scan_alloc[i].pad = 0;
				ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &rdisp->scan_alloc[i]);
				if (ret < 0) {
					int saved_errno = errno;
					if (scanout_compressed && saved_errno == EOPNOTSUPP) {
						for (int j = 0; j < i; j++) {
							struct iegd_close_gpuvm fh = {.handle = rdisp->scan_alloc[j].handle};
							ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
							rdisp->scan_alloc[j].handle = 0;
						}
						scanout_compressed = 0;
						goto retry_display_scanout;
					}
					if (target_display[0] != '\0') {
						ERR("IEGD_IOCTL_ALLOC_GPUVM(SCANOUT)[%d] failed for %s: %s\n", i, display_name,
							IEGD_TEST_STRERR(saved_errno));
						exit_code = 1;
						goto out_free_fb;
					}
					ERR("IEGD_IOCTL_ALLOC_GPUVM(SCANOUT)[%d] failed: %s; falling back to offscreen mode\n", i,
						IEGD_TEST_STRERR(saved_errno));
					offscreen = 1;
					break;
				}
				rdisp->scanout_surf[i] = (struct render_surface){
					.width = rdisp->disp.width,
					.height = rdisp->disp.height,
					.stride = rdisp->disp.stride,
					.format = SURFACEFORMAT_B8G8R8A8_UNORM,
					.tiling = iegd_tiling_to_tilemode(rdisp->disp.tiling),
					.gpu_addr = rdisp->scan_alloc[i].gpu_addr,
					.compression_format = scanout_compressed ? CMF_R8_G8_B8_A8 : 0,
				};
			}
			rdisp->front_scanout = 0;
		}
	}

	/*
	 * If offscreen mode, set up the rendering surfaces now.
	 */
	if (offscreen) {
		INFO("  Offscreen mode requested via command line\n");

		fb.width = OFFSCREEN_W;
		fb.height = OFFSCREEN_H;
		fb.stride = compute_stride(OFFSCREEN_W, g_render_tiling);
		fb.size = compute_buf_size(fb.stride, OFFSCREEN_H, g_render_tiling);
		fb.format = 0;

		memset(&offscreen_alloc, 0, sizeof(offscreen_alloc));
		/* Try flat-CCS compressed alloc first when compression is allowed;
		 * on failure fall back to a plain GPUVM.  The offscreen FB is private
		 * (never scanned out or shared), so both are WB. */
		if (try_compress) {
			offscreen_alloc.size = fb.size;
			offscreen_alloc.vma_alignment = 4096;
			offscreen_alloc.flags = IEGD_ALLOC_BIND | IEGD_ALLOC_COMPRESSED | IEGD_ALLOC_WB;
			if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &offscreen_alloc) == 0) {
				offscreen_map = mmap(NULL, fb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offscreen_alloc.handle);
				if (offscreen_map == MAP_FAILED) {
					struct iegd_close_gpuvm fh = {.handle = offscreen_alloc.handle};
					ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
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
		if (!fb_compressed &&
			alloc_and_map(fd, fb.size, &offscreen_alloc, &offscreen_map, IEGD_ALLOC_BIND | IEGD_ALLOC_WB) < 0) {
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
			.tiling = g_render_tilemode,
			.mocs_index = 2, /* Xe2 MOCS value (matches Mesa); unused on Gen12 */
			.gpu_addr = fb.gpu_addr,
			.compression_format = fb_compressed ? CMF_R8_G8_B8_A8 : 0,
			.cached = 1,
		};
		INFO("✓ Offscreen FB: %ux%u, stride=%u, gpu_addr=0x%016lx%s\n", fb.width, fb.height, fb.stride,
			 (unsigned long)fb.gpu_addr, fb_compressed ? " (flat-CCS)" : "");
	} else if (!use_prism) {
		fb.width = displays[0].disp.width;
		fb.height = displays[0].disp.height;
		fb.stride = displays[0].disp.stride;
		fb.size = displays[0].scan_alloc[0].size;
		fb.tiling = displays[0].disp.tiling;
		fb_surf = displays[0].scanout_surf[0];
		fb_handle = displays[0].scan_alloc[0].handle;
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
				.tiling = g_render_tilemode,
				.mocs_index = 2,
				.gpu_addr = images[0].alloc.gpu_addr,
				.compression_format = images[0].compressed ? CMF_R8_G8_B8_A8 : 0,
				.cached = 1,
			};

			struct render_rect red_rect = {
				.x = 0,
				.y = 0,
				.w = images[0].width,
				.h = images[0].height,
			};

			if (!use_prism && !offscreen) {
				for (int d = 0; d < display_count; d++) {
					struct render_surface *target_surf = &displays[d].scanout_surf[0];
					struct render_rect target_rect = {
						.x = 0,
						.y = 0,
						.w = target_surf->width,
						.h = target_surf->height,
					};

					if (build_submit_wait(fd, eq_id, RENDER_MODE_TEXTURE, &red_surf, &red_rect, target_surf,
										  &target_rect, images[0].alloc.handle, displays[d].scan_alloc[0].handle) < 0) {
						ERR("Failed to blit red buffer to framebuffer\n");
						goto out_free_images;
					}
				}
			} else if (build_submit_wait(fd, eq_id, RENDER_MODE_TEXTURE, &red_surf, &red_rect, &fb_surf, &fb_rect,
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
			for (int d = 0; d < display_count; d++) {
				struct iegd_page_flip_wait wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
				struct iegd_page_flip flip = {.handle = displays[d].scan_alloc[0].handle, .flags = 0};
				snprintf(wb.display_name, sizeof(wb.display_name), "%s", displays[d].disp.display_name);
				snprintf(flip.display_name, sizeof(flip.display_name), "%s", displays[d].disp.display_name);
				if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
					ERR("WAIT_PAGE_FLIP query failed for %s: %s\n", displays[d].disp.display_name,
						IEGD_TEST_STRERR(errno));
					goto out_free_images;
				} else if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
					ERR("PAGE_FLIP failed after fallback blit for %s: %s\n", displays[d].disp.display_name,
						IEGD_TEST_STRERR(errno));
					goto out_free_images;
				}
				wb.flags = 0;
				if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb) < 0) {
					ERR("WAIT_PAGE_FLIP failed for %s: %s\n", displays[d].disp.display_name, IEGD_TEST_STRERR(errno));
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
			.tiling = g_render_tilemode,
			.mocs_index = 2,
			.gpu_addr = bg_img->alloc.gpu_addr,
			.compression_format = bg_img->compressed ? CMF_R8_G8_B8_A8 : 0,
			.cached = 1,
		};

		struct render_rect bg_rect = {
			.x = 0,
			.y = 0,
			.w = bg_img->width,
			.h = bg_img->height,
		};

		/* ── Step 6: Initialize bouncing rectangles ────────── */
		int render_targets = use_prism || offscreen ? 1 : display_count;
		struct bouncing_rect rects[IEGD_MAX_DISPLAYS][MAX_RECTS];

		INFO("\n[5/6] Initializing %d bouncing rectangles...\n", num_rects);

		for (int d = 0; d < render_targets; d++) {
			uint32_t target_width = use_prism || offscreen ? fb.width : displays[d].disp.width;
			uint32_t target_height = use_prism || offscreen ? fb.height : displays[d].disp.height;
			uint32_t min_dim = target_width < target_height ? target_width : target_height;
			uint32_t rect_size = min_dim / 2;

			for (int r = 0; r < num_rects; r++) {
				rects[d][r].size = rect_size;
				uint32_t max_x = (target_width > rects[d][r].size) ? target_width - rects[d][r].size : 0;
				uint32_t max_y = (target_height > rects[d][r].size) ? target_height - rects[d][r].size : 0;
				rects[d][r].x = max_x ? (int)(rand_r(&rand_state) % max_x) : 0;
				rects[d][r].y = max_y ? (int)(rand_r(&rand_state) % max_y) : 0;
				rects[d][r].dx = (rand_r(&rand_state) % 10) + 1;
				rects[d][r].dy = (rand_r(&rand_state) % 10) + 1;
				if (rand_r(&rand_state) & 1) {
					rects[d][r].dx = -rects[d][r].dx;
				}
				if (rand_r(&rand_state) & 1) {
					rects[d][r].dy = -rects[d][r].dy;
				}
				/* Round-robin images first, then random for overflow */
				rects[d][r].img_idx = (r < num_images) ? r : rand_r(&rand_state) % num_images;

				INFO("  Target %d rect %d: %ux%u at (%d,%d) speed=(%d,%d) image=#%d\n", d + 1, r + 1, rects[d][r].size,
					 rects[d][r].size, rects[d][r].x, rects[d][r].y, rects[d][r].dx, rects[d][r].dy,
					 rects[d][r].img_idx + 1);
			}
		}

		/* ── Step 7: Animation ────────────────────────────── */
		struct rt_render_shared sh = {
			.fd = fd,
			.images = images,
			.num_images = num_images,
			.bg_img = bg_img,
			.bg_surf = bg_surf,
			.bg_rect = bg_rect,
			.digits_img = &digits_img,
			.digits_loaded = digits_loaded,
			.num_rects = num_rects,
		};

		INFO("\n[6/6] Starting animation (press 'f' to toggle FPS, any other key to stop)...\n");
		/* Catch SIGINT/SIGTERM so cleanup (incl. Prism UNREGISTER) runs */
		signal(SIGINT, quit_handler);
		signal(SIGTERM, quit_handler);
		atomic_int show_fps = 1;
		exit_code = 0;

		if (!use_prism && !offscreen) {
			/* ── Full-screen: one render thread per monitor ── */
			struct rt_thread_ctx ctx[IEGD_MAX_DISPLAYS];
			pthread_t tids[IEGD_MAX_DISPLAYS];
			int spawned = 0;

			memset(ctx, 0, sizeof(ctx));
			for (int d = 0; d < display_count; d++) {
				ctx[d].sh = &sh;
				ctx[d].disp = &displays[d];
				ctx[d].rects = rects[d];
				ctx[d].p_show_fps = &show_fps;
				ctx[d].index = d;
				ctx[d].eq_id = iegd_exec_queue_create_fn(fd);
				if (ctx[d].eq_id < 0) {
					ERR("Failed to create exec queue for display %d\n", d);
					exit_code = 1;
					g_quit = 1;
					break;
				}
				if (alloc_and_map(fd, BB_SIZE, &ctx[d].frame_bb, &ctx[d].frame_bb_map, IEGD_ALLOC_BIND) < 0) {
					ERR("alloc_and_map(BB) failed for display %d\n", d);
					iegd_exec_queue_destroy_fn(fd, (uint32_t)ctx[d].eq_id);
					ctx[d].eq_id = -1;
					exit_code = 1;
					g_quit = 1;
					break;
				}
				if (pthread_create(&tids[d], NULL, rt_display_thread, &ctx[d]) != 0) {
					ERR("pthread_create failed for display %d: %s\n", d, IEGD_TEST_STRERR(errno));
					unmap_and_free(fd, ctx[d].frame_bb_map, BB_SIZE, ctx[d].frame_bb.handle);
					iegd_exec_queue_destroy_fn(fd, (uint32_t)ctx[d].eq_id);
					ctx[d].eq_id = -1;
					exit_code = 1;
					g_quit = 1;
					break;
				}
				spawned++;
			}

			/* Main thread: keyboard only; compositing runs on monitor threads. */
			while (!g_quit) {
				int key = kbhit();
				if (key) {
					if (key == 'f' || key == 'F') {
						show_fps = !show_fps;
					} else {
						break;
					}
				}
				struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L}; /* 50ms */
				nanosleep(&ts, NULL);
			}
			g_quit = 1;

			for (int d = 0; d < spawned; d++) {
				pthread_join(tids[d], NULL);
				if (ctx[d].failed) {
					exit_code = 1;
				}
			}
			for (int d = 0; d < spawned; d++) {
				unmap_and_free(fd, ctx[d].frame_bb_map, BB_SIZE, ctx[d].frame_bb.handle);
				iegd_exec_queue_destroy_fn(fd, (uint32_t)ctx[d].eq_id);
			}
			INFO("Stopping animation...\n");
		} else {
			/* ── Single target: Prism window or offscreen ── */
			struct iegd_alloc_gpuvm frame_bb;
			void *frame_bb_map = NULL;

			/* Single batch GPUVM reused every frame — WAIT_SEQNO in the loop
			 * guarantees the GPU is done before build_blit_start() rewrites it.
			 * BIND keeps it PPGTT-mapped across submits. */
			if (alloc_and_map(fd, BB_SIZE, &frame_bb, &frame_bb_map, IEGD_ALLOC_BIND) < 0) {
				ERR("alloc_and_map(BB) failed: %s\n", IEGD_TEST_STRERR(errno));
				goto out_free_images;
			}

			uint32_t cur_fps = 0;
			struct timespec last_fps_update, last_log;
			clock_gettime(CLOCK_MONOTONIC, &last_fps_update);
			last_log = last_fps_update;
			uint32_t frames_since_fps = 0;

			while (!g_quit) {
				int key = kbhit();
				if (key) {
					if (key == 'f' || key == 'F') {
						show_fps = !show_fps;
					} else {
						break;
					}
				}
				struct timespec now;
				clock_gettime(CLOCK_MONOTONIC, &now);

				double fps_elapsed =
					(now.tv_sec - last_fps_update.tv_sec) + (now.tv_nsec - last_fps_update.tv_nsec) / 1e9;
				if (fps_elapsed >= 1.0) {
					cur_fps = (uint32_t)(frames_since_fps / fps_elapsed + 0.5);
					last_fps_update = now;
					frames_since_fps = 0;
				}
				if (offscreen && (now.tv_sec - last_log.tv_sec) >= 5) {
					INFO("FPS: %u\n", cur_fps);
					last_log = now;
				}

				struct render_surface prism_surf;
				struct render_surface *dst_surf = NULL;
				uint32_t dst_handle = 0;
				int prism_buf_idx = -1;
				if (use_prism) {
					/* Return 1 means the next buffer isn't released yet —
					 * retry on the next frame rather than treating it as fatal. */
					if (prism_next_buffer(&pc, &prism_buf_idx) != 0) {
						usleep(1000);
						continue;
					}
					prism_surf = (struct render_surface){.width = (uint32_t)win_w,
														 .height = (uint32_t)win_h,
														 .stride = pc.buf_stride,
														 .format = SURFACEFORMAT_B8G8R8A8_UNORM,
														 .tiling = iegd_tiling_to_tilemode(pc.buf_tiling),
														 .mocs_index = 2,
														 .gpu_addr = pc.bufs_alloc[prism_buf_idx].gpu_addr,
														 .compression_format = pc.buf_compression_format};
					dst_surf = &prism_surf;
					dst_handle = pc.bufs_alloc[prism_buf_idx].handle;
				} else {
					dst_surf = &fb_surf;
					dst_handle = fb_handle;
				}

				if (rt_render_frame(&sh, eq_id, &frame_bb, frame_bb_map, dst_surf, dst_handle, rects[0], show_fps,
									cur_fps) < 0) {
					if (prism_buf_idx >= 0) {
						pc.avail_mask |= 1u << prism_buf_idx;
					}
					exit_code = 1;
					break;
				}

				if (use_prism && prism_commit_buffer(&pc, prism_buf_idx) < 0) {
					exit_code = 1;
					break;
				}
				frames_since_fps++;
			}
			INFO("Stopping animation...\n");
			unmap_and_free(fd, frame_bb_map, BB_SIZE, frame_bb.handle);
		}
	}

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

	if (!use_prism) {
		for (int d = 0; d < display_count; d++) {
			for (int i = 0; i < 2; i++) {
				if (displays[d].scan_alloc[i].handle) {
					struct iegd_close_gpuvm fh = {.handle = displays[d].scan_alloc[i].handle};
					ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
				}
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
