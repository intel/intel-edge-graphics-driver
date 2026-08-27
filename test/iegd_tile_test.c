/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * iegd_tiling - Visual tiling test with color blocks.
 *
 * Step 1 (CPU access):
 *   Query display geometry, allocate a scanout BO, fill it with color
 *   blocks using CPU writes (tile-aware), page flip, wait for keypress.
 *
 * Step 2 (GPU render_copy loop):
 *   For each tiling mode (linear, xtile, tile4):
 *     - Allocate a same-size source buffer with that tiling
 *     - CPU-fill with a different color block pattern
 *     - GPU render_copy to backbuffer
 *     - Page flip, wait for keypress
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stdint.h>
#include <iegd_ioctl.h>

#include "build_render_bb.h"
#include "iegd_test_err.h"
#include "iegd_tiles_helper.h"

#define BB_SIZE (16 * 1024)

/* ── Color palettes ──────────────────────────────────────────────────── */

static const uint32_t palette_cpu[] = {
	0xFFFF0000, /* Red */
	0xFF00FF00, /* Green */
	0xFF0000FF, /* Blue */
	0xFFFFFF00, /* Yellow */
	0xFFFF00FF, /* Magenta */
	0xFF00FFFF, /* Cyan */
	0xFFFF8000, /* Orange */
	0xFF800080, /* Purple */
	0xFF008080, /* Teal */
	0xFFFFFFFF, /* White */
};

static const uint32_t palette_linear[] = {
	0xFF404040, /* Dark gray */
	0xFFC00000, /* Dark red */
	0xFF00C000, /* Dark green */
	0xFF0000C0, /* Dark blue */
	0xFFC0C000, /* Dark yellow */
	0xFFC000C0, /* Dark magenta */
};

static const uint32_t palette_xtile[] = {
	0xFF0080FF, /* Sky blue */
	0xFFFF8080, /* Salmon */
	0xFF80FF80, /* Light green */
	0xFFFFFF80, /* Light yellow */
	0xFF8080FF, /* Periwinkle */
	0xFFFF80FF, /* Pink */
};

static const uint32_t palette_tile4[] = {
	0xFFFF4040, /* Coral */
	0xFF40FF40, /* Lime */
	0xFF4040FF, /* Royal blue */
	0xFFFFA500, /* Orange */
	0xFF00CED1, /* Dark turquoise */
	0xFFDA70D6, /* Orchid */
};

#define NCOLORS(pal) (sizeof(pal) / sizeof((pal)[0]))

/**
 * @brief Generate a color for pixel (x, y) given a palette and block size.
 *
 * Produces a grid of block_size × block_size-pixel color blocks.
 * The pattern seed varies per palette so each step looks different.
 */
static inline uint32_t block_color(const uint32_t *pal, uint32_t ncolors, uint32_t x, uint32_t y, uint32_t block_size,
								   uint32_t seed)
{
	uint32_t col_band = x / block_size;
	uint32_t row_band = y / block_size;
	return pal[(row_band * seed + col_band) % ncolors];
}

/* ── Helpers ─────────────────────────────────────────────────────────── */

struct local_fb_info
{
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t size;
	uint32_t tiling;
	uint32_t handle;
	uint64_t gpu_addr;
};

static int page_flip(int fd, uint32_t handle)
{
	struct iegd_page_flip flip;
	struct iegd_page_flip_wait wb;
	int ret = 0;

	memset(&flip, 0, sizeof(flip));
	memset(&wb, 0, sizeof(wb));
	wb.flags = IEGD_PAGE_FLIP_QUERY;
	ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	if (ret < 0)
		return ret;

	flip.handle = handle;
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	if (ret < 0)
		return ret;

	wb.flags = 0;
	return ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
}

static int alloc_and_map(int fd, uint32_t size, struct iegd_alloc_bo *alloc, void **map_out)
{
	int ret = 0;

	memset(alloc, 0, sizeof(*alloc));
	alloc->size = size;
	alloc->vma_alignment = 4096;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, alloc);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "ALLOC_BO (%u bytes) failed: %s\n", size, IEGD_TEST_STRERR(errno));
		return -1;
	}

	*map_out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc->handle);
	if (*map_out == MAP_FAILED) {
		(void)dprintf(STDERR_FILENO, "mmap (handle=0x%x) failed: %s\n", alloc->handle, IEGD_TEST_STRERR(errno));
		struct iegd_bo_handle fh = {.handle = alloc->handle};
		ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
		return -1;
	}
	return 0;
}

static int alloc_scanout(int fd, struct local_fb_info *fb)
{
	struct iegd_display_info disp;
	struct iegd_alloc_bo alloc;
	int ret = 0;

	memset(&disp, 0, sizeof(disp));
	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &disp);
	if (ret < 0) {
		int saved_errno = errno;
		(void)dprintf(STDERR_FILENO, "GET_DISPLAY_INFO failed: %s\n", IEGD_TEST_STRERR(saved_errno));
		errno = saved_errno;
		return -1;
	}

	memset(&alloc, 0, sizeof(alloc));
	alloc.vma_alignment = 1;
	alloc.flags = IEGD_ALLOC_SCANOUT;
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, &alloc);
	if (ret < 0) {
		int saved_errno = errno;
		if (saved_errno == EACCES) {
			(void)dprintf(STDERR_FILENO, "ALLOC_BO(SCANOUT) denied: not the display owner "
										 "(another process holds scanout/page-flip permission)\n");
		} else {
			(void)dprintf(STDERR_FILENO, "ALLOC_BO(SCANOUT) failed: %s\n", IEGD_TEST_STRERR(saved_errno));
		}
		errno = saved_errno;
		return -1;
	}

	fb->width = disp.width;
	fb->height = disp.height;
	fb->stride = disp.stride;
	fb->size = alloc.size;
	fb->tiling = disp.tiling;
	fb->handle = alloc.handle;
	fb->gpu_addr = alloc.gpu_addr;

	return 0;
}

static void free_bo(int fd, uint32_t handle)
{
	struct iegd_bo_handle fh = {.handle = handle};
	ioctl(fd, IEGD_IOCTL_FREE_BO, &fh);
}

/**
 * @brief Fill a buffer with color blocks using tile-aware pixel writes.
 */
static void fill_color_blocks(void *map, uint32_t width, uint32_t height, uint32_t stride, uint32_t tiling,
							  const uint32_t *pal, uint32_t ncolors, uint32_t block_size, uint32_t seed)
{
	for (uint32_t y = 0; y < height; y++) {
		for (uint32_t x = 0; x < width; x++) {
			uint32_t color = block_color(pal, ncolors, x, y, block_size, seed);
			put_pixel(map, x, y, stride, tiling, color);
		}
	}
}

/* ── Tiling mode table ───────────────────────────────────────────────── */

struct tiling_test
{
	uint32_t tiling;
	const char *name;
	const uint32_t *pal;
	uint32_t ncolors;
	uint32_t block_size;
	uint32_t seed;
};

static const struct tiling_test tiling_tests[] = {
	{IEGD_TILING_LINEAR, "linear", palette_linear, 6, 64, 7},
	{IEGD_TILING_X, "xtile", palette_xtile, 6, 96, 11},
	{IEGD_TILING_4, "tile4", palette_tile4, 6, 128, 13},
};
#define NUM_TILING_TESTS (sizeof(tiling_tests) / sizeof(tiling_tests[0]))

/* ── Main ────────────────────────────────────────────────────────────── */

int main(void)
{
	int fd = -1, ret = 0;
	int display_denied = 0; /* set to 1 when EACCES prevents display output */
	struct local_fb_info fb;

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}

	/* ════════════════════════════════════════════════════════════════
	 * Step 1: CPU access — fill backbuffer with color blocks directly
	 * ════════════════════════════════════════════════════════════════ */
	printf("=== Step 1: CPU access (color blocks -> backbuffer) ===\n");

	memset(&fb, 0, sizeof(fb));
	if (alloc_scanout(fd, &fb) < 0) {
		int rc = (errno == EACCES) ? 0 : 1;
		close(fd);
		return rc;
	}
	printf("FB: %ux%u stride=%u tiling=%u handle=0x%x gpu=0x%llx\n", fb.width, fb.height, fb.stride, fb.tiling,
		   fb.handle, (unsigned long long)fb.gpu_addr);

	void *map = mmap(NULL, fb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, fb.handle);
	if (map == MAP_FAILED) {
		(void)dprintf(STDERR_FILENO, "mmap backbuffer failed: %s\n", IEGD_TEST_STRERR(errno));
		free_bo(fd, fb.handle);
		close(fd);
		return 1;
	}

	memset(map, 0, fb.size);
	fill_color_blocks(map, fb.width, fb.height, fb.stride, fb.tiling, palette_cpu, NCOLORS(palette_cpu), 128, 15);
	if (munmap(map, fb.size) < 0) {
		perror("munmap backbuffer failed");
		ret = -1;
		free_bo(fd, fb.handle);
		goto out;
	}

	ret = page_flip(fd, fb.handle);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "Page flip (step 1) failed: %s\n", IEGD_TEST_STRERR(errno));
		goto out;
	}
	printf("Step 1 displayed. Check for corruption. Press Enter to continue...\n");
	getchar();

	free_bo(fd, fb.handle);

	/* ════════════════════════════════════════════════════════════════
	 * Step 2: GPU render_copy loop — linear, xtile, tile4
	 * ════════════════════════════════════════════════════════════════ */

	/* Create render exec queue */
	struct iegd_exec_queue_create eq = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
	};
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &eq);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "EXEC_QUEUE_CREATE failed: %s\n", IEGD_TEST_STRERR(errno));
		goto out;
	}
	int eq_id = (int)eq.exec_queue_id;

	for (size_t t = 0; t < NUM_TILING_TESTS; t++) {
		const struct tiling_test *tt = &tiling_tests[t];
		/* Allocate a fresh scanout BO for this presentation */
		struct local_fb_info dst_fb;
		memset(&dst_fb, 0, sizeof(dst_fb));
		if (alloc_scanout(fd, &dst_fb) < 0) {
			if (errno == EACCES) {
				display_denied = 1;
			}
			ret = -1;
			goto out_destroy_eq;
		}

		printf("\n=== Step 2.%zu: GPU render_copy (%s src -> %s backbuffer) ===\n", t + 1, tt->name,
			   tiling_name(dst_fb.tiling));

		/* Compute source buffer geometry */
		uint32_t src_stride = compute_stride(dst_fb.width, tt->tiling);
		uint32_t src_size = compute_buf_size(src_stride, dst_fb.height, tt->tiling);

		printf("  src: %ux%u %s stride=%u size=%u\n", dst_fb.width, dst_fb.height, tt->name, src_stride, src_size);
		printf("  dst: %ux%u tiling=%u stride=%u handle=0x%x\n", dst_fb.width, dst_fb.height, dst_fb.tiling,
			   dst_fb.stride, dst_fb.handle);

		/* Allocate and fill source buffer */
		struct iegd_alloc_bo src_alloc;
		void *src_map = NULL;
		if (alloc_and_map(fd, src_size, &src_alloc, &src_map) < 0) {
			goto out_free_dst;
		}

		memset(src_map, 0, src_size);
		fill_color_blocks(src_map, dst_fb.width, dst_fb.height, src_stride, tt->tiling, tt->pal, tt->ncolors,
						  tt->block_size, tt->seed);
		munmap(src_map, src_size);

		/* Set up render surfaces */
		struct render_surface src_surf = {
			.width = dst_fb.width,
			.height = dst_fb.height,
			.stride = src_stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = iegd_tiling_to_tilemode(tt->tiling),
			.gpu_addr = src_alloc.gpu_addr,
		};
		struct render_surface dst_surf = {
			.width = dst_fb.width,
			.height = dst_fb.height,
			.stride = dst_fb.stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = iegd_tiling_to_tilemode(dst_fb.tiling),
			.gpu_addr = dst_fb.gpu_addr,
		};
		struct render_rect full_rect = {.x = 0, .y = 0, .w = dst_fb.width, .h = dst_fb.height};

		/* Allocate batch buffer, build, submit */
		struct iegd_alloc_bo bb_alloc;
		void *bb_map = NULL;
		if (alloc_and_map(fd, BB_SIZE, &bb_alloc, &bb_map) < 0) {
			free_bo(fd, src_alloc.handle);
			goto out_free_dst;
		}

		memset(bb_map, 0, BB_SIZE);
		render_build_batch((uint32_t *)bb_map, bb_alloc.gpu_addr, RENDER_MODE_COPY, &src_surf, &full_rect, &dst_surf,
						   &full_rect);
		munmap(bb_map, BB_SIZE);

		/* Submit */
		uint32_t bb_handle = bb_alloc.handle;
		uint32_t bo_handles[3] = {bb_alloc.handle, src_alloc.handle, dst_fb.handle};
		struct iegd_exec_batchbuffer exec = {
			.batch_handles = (uintptr_t)&bb_handle,
			.num_batchbuffers = 1,
			.exec_queue_id = (uint32_t)eq_id,
			.bo_handles = (uintptr_t)bo_handles,
			.bo_handle_count = 3,
		};
		ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
		if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "EXEC_BATCHBUFFER (%s) failed: %s\n", tt->name, IEGD_TEST_STRERR(errno));
			free_bo(fd, bb_alloc.handle);
			free_bo(fd, src_alloc.handle);
			goto out_free_dst;
		}
		printf("  GPU blit submitted (seqno=%llu)\n", (unsigned long long)exec.seqno);

		/* Kernel holds kref on BOs — free batch and src immediately */
		free_bo(fd, bb_alloc.handle);
		free_bo(fd, src_alloc.handle);

		/* Page flip and wait */
		ret = page_flip(fd, dst_fb.handle);
		if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "Page flip (%s) failed: %s\n", tt->name, IEGD_TEST_STRERR(errno));
			goto out_free_dst;
		}
		printf("  %s displayed. Check for corruption. Press Enter to continue...\n", tt->name);
		getchar();

	out_free_dst:
		free_bo(fd, dst_fb.handle);
		if (ret < 0)
			break;
	}

	printf("\nDone.\n");

out_destroy_eq: {
	struct iegd_exec_queue_destroy d = {.exec_queue_id = (uint32_t)eq_id};
	ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &d);
}
out:
	close(fd);
	return (ret < 0 && !display_denied) ? 1 : 0;
}
