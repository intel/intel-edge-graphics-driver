/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 *
 * iegd_tiling - Visual tiling test with color blocks.
 *
 * Step 1 (CPU access):
 *   Query display geometry, allocate a scanout GPUVM, fill it with color
 *   blocks using CPU writes (tile-aware), page flip, wait for keypress.
 *
 * Step 2 (GPU render_copy loop):
 *   For each platform-supported tiling mode (linear, xtile, tile4, tiley):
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
#include "iegd_platform_helper.h"

#define BB_SIZE ((size_t)16 * 1024)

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

static const uint32_t palette_tiley[] = {
	0xFF8B0000, /* Dark red */
	0xFF006400, /* Dark green */
	0xFF00008B, /* Dark blue */
	0xFFB8860B, /* Dark goldenrod */
	0xFF008B8B, /* Dark cyan */
	0xFF8B008B, /* Dark magenta */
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

static char g_target_display[IEGD_DISPLAY_NAME_LEN] = {0};

static int page_flip(int fd, uint32_t handle)
{
	struct iegd_page_flip flip;
	struct iegd_page_flip_wait wb;
	int ret = 0;

	memset(&flip, 0, sizeof(flip));
	memset(&wb, 0, sizeof(wb));
	if (g_target_display[0] != '\0') {
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", g_target_display);
		snprintf(wb.display_name, sizeof(wb.display_name), "%s", g_target_display);
	}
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

static int alloc_and_map(int fd, uint32_t size, struct iegd_alloc_gpuvm *alloc, void **map_out)
{
	int ret = 0;

	memset(alloc, 0, sizeof(*alloc));
	alloc->size = size;
	alloc->vma_alignment = 4096;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, alloc);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "ALLOC_GPUVM (%u bytes) failed: %s\n", size, IEGD_TEST_STRERR(errno));
		return -1;
	}

	*map_out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc->handle);
	if (*map_out == MAP_FAILED) {
		(void)dprintf(STDERR_FILENO, "mmap (handle=0x%x) failed: %s\n", alloc->handle, IEGD_TEST_STRERR(errno));
		struct iegd_close_gpuvm fh = {.handle = alloc->handle};
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		return -1;
	}
	return 0;
}

static int alloc_scanout(int fd, struct local_fb_info *fb)
{
	struct iegd_display_info disp;
	struct iegd_display_list display_list;
	struct iegd_alloc_gpuvm alloc;
	int ret = 0;

	memset(&display_list, 0, sizeof(display_list));
	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_LIST, &display_list);
	if (ret < 0 || display_list.count == 0) {
		int saved_errno = errno;
		(void)dprintf(STDERR_FILENO, "GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(saved_errno));
		errno = saved_errno;
		return -1;
	}
	disp = display_list.displays[0];
	if (g_target_display[0] != '\0') {
		for (u32 i = 0; i < display_list.count; i++) {
			if (strcmp(display_list.displays[i].display_name, g_target_display) == 0) {
				disp = display_list.displays[i];
				break;
			}
		}
		if (strcmp(disp.display_name, g_target_display) != 0) {
			errno = EINVAL;
			(void)dprintf(STDERR_FILENO, "Display %s not found\n", g_target_display);
			return -1;
		}
	}
	printf("Output display: %s (index %u)%s\n", disp.display_name, disp.display_index,
		   g_target_display[0] != '\0' ? "" : " [default]");

	memset(&alloc, 0, sizeof(alloc));
	alloc.vma_alignment = 1;
	alloc.flags = IEGD_ALLOC_SCANOUT;
	snprintf(alloc.display_name, sizeof(alloc.display_name), "%s", disp.display_name);
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
	if (ret < 0) {
		int saved_errno = errno;
		if (saved_errno == EACCES) {
			(void)dprintf(STDERR_FILENO, "ALLOC_GPUVM(SCANOUT) denied: not the display owner "
										 "(another process holds scanout/page-flip permission)\n");
		} else {
			(void)dprintf(STDERR_FILENO, "ALLOC_GPUVM(SCANOUT) failed: %s\n", IEGD_TEST_STRERR(saved_errno));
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

static void free_gpuvm(int fd, uint32_t handle)
{
	struct iegd_close_gpuvm fh = {.handle = handle};
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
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

static const struct tiling_test all_tiling_tests[] = {
	{IEGD_TILING_LINEAR, "linear", palette_linear, 6, 64, 7},
	{IEGD_TILING_X, "xtile", palette_xtile, 6, 96, 11},
	{IEGD_TILING_4, "tile4", palette_tile4, 6, 128, 13},
	{IEGD_TILING_Y, "tiley", palette_tiley, 6, 128, 17},
};
#define NUM_ALL_TILING_TESTS (sizeof(all_tiling_tests) / sizeof(all_tiling_tests[0]))

/* Platform-supported subset of all_tiling_tests[], built in main() from the
 * device's IEGD_CAP_TILE_* capabilities (see select_tiling_tests()). */
static const struct tiling_test *g_tests[NUM_ALL_TILING_TESTS];
static size_t g_num_tests;

static void select_tiling_tests(uint32_t caps)
{
	g_num_tests = 0;
	for (size_t i = 0; i < NUM_ALL_TILING_TESTS; i++) {
		/* caps==0 (unknown platform): fall back to exercising every mode. */
		if (caps == 0 || iegd_caps_validate_tiling(caps, all_tiling_tests[i].tiling)) {
			g_tests[g_num_tests++] = &all_tiling_tests[i];
		}
	}
}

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

static int run_tile_test_for_display(int fd, const char *disp_name, size_t stage)
{
	int ret = 0;
	int display_denied = 0;
	struct local_fb_info fb;

	if (!disp_name) {
		disp_name = "";
	}

	snprintf(g_target_display, sizeof(g_target_display), "%s", disp_name);

	/* ════════════════════════════════════════════════════════════════
	 * Step 1: CPU access — fill backbuffer with color blocks directly
	 * ════════════════════════════════════════════════════════════════ */
	if (stage == 0) {
		printf("=== Step 1: CPU access on %s (color blocks -> backbuffer) ===\n", disp_name[0] ? disp_name : "default");

		memset(&fb, 0, sizeof(fb));
		if (alloc_scanout(fd, &fb) < 0) {
			int rc = (errno == EACCES) ? 0 : 1;
			return rc;
		}
		printf("FB: %ux%u stride=%u tiling=%u handle=0x%x gpu=0x%llx\n", fb.width, fb.height, fb.stride, fb.tiling,
			   fb.handle, (unsigned long long)fb.gpu_addr);

		void *map = mmap(NULL, fb.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, fb.handle);
		if (map == MAP_FAILED) {
			(void)dprintf(STDERR_FILENO, "mmap backbuffer failed: %s\n", IEGD_TEST_STRERR(errno));
			free_gpuvm(fd, fb.handle);
			return 1;
		}

		memset(map, 0, fb.size);
		fill_color_blocks(map, fb.width, fb.height, fb.stride, fb.tiling, palette_cpu, NCOLORS(palette_cpu), 128, 15);
		if (munmap(map, fb.size) < 0) {
			perror("munmap backbuffer failed");
			free_gpuvm(fd, fb.handle);
			return 1;
		}

		ret = page_flip(fd, fb.handle);
		if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "Page flip (step 1) failed: %s\n", IEGD_TEST_STRERR(errno));
			free_gpuvm(fd, fb.handle);
			return 1;
		}

		free_gpuvm(fd, fb.handle);
		return 0;
	}

	/* ════════════════════════════════════════════════════════════════
	 * Step 2: GPU render_copy loop — platform-supported tiling modes
	 * ════════════════════════════════════════════════════════════════ */

	/* Create render exec queue */
	struct iegd_exec_queue_create eq = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
	};
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &eq);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "EXEC_QUEUE_CREATE failed: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}
	int eq_id = (int)eq.exec_queue_id;
	struct iegd_exec_queue_destroy destroy_eq = {.exec_queue_id = (uint32_t)eq_id};

	for (size_t t = stage - 1; t < stage; t++) {
		const struct tiling_test *tt = g_tests[t];
		/* Allocate a fresh scanout GPUVM for this presentation */
		struct local_fb_info dst_fb;
		memset(&dst_fb, 0, sizeof(dst_fb));
		if (alloc_scanout(fd, &dst_fb) < 0) {
			if (errno == EACCES) {
				display_denied = 1;
			}
			ret = -1;
			goto out_destroy_eq;
		}

		printf("\n=== Step 2.%zu on %s: GPU render_copy (%s src -> %s backbuffer) ===\n", t + 1,
			   disp_name[0] ? disp_name : "default", tt->name, tiling_name(dst_fb.tiling));

		/* Compute source buffer geometry */
		uint32_t src_stride = compute_stride(dst_fb.width, tt->tiling);
		uint32_t src_size = compute_buf_size(src_stride, dst_fb.height, tt->tiling);

		printf("  src: %ux%u %s stride=%u size=%u\n", dst_fb.width, dst_fb.height, tt->name, src_stride, src_size);
		printf("  dst: %ux%u tiling=%u stride=%u handle=0x%x\n", dst_fb.width, dst_fb.height, dst_fb.tiling,
			   dst_fb.stride, dst_fb.handle);

		/* Allocate and fill source buffer */
		struct iegd_alloc_gpuvm src_alloc;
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
			.mocs_index = 2, /* Xe2 MOCS value (matches Mesa); unused on Gen12 */
			.gpu_addr = src_alloc.gpu_addr,
			.cached = 1,
		};
		struct render_surface dst_surf = {
			.width = dst_fb.width,
			.height = dst_fb.height,
			.stride = dst_fb.stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = iegd_tiling_to_tilemode(dst_fb.tiling),
			.mocs_index = 2,
			.gpu_addr = dst_fb.gpu_addr,
		};
		struct render_rect full_rect = {.x = 0, .y = 0, .w = dst_fb.width, .h = dst_fb.height};

		/* Allocate batch buffer, build, submit */
		struct iegd_alloc_gpuvm bb_alloc;
		void *bb_map = NULL;
		if (alloc_and_map(fd, BB_SIZE, &bb_alloc, &bb_map) < 0) {
			ret = -1;
			free_gpuvm(fd, src_alloc.handle);
			goto out_free_dst;
		}

		/* RCS 1:1 copy via build_blit, which honors the Gen12/Xe2 ISA toggle
		 * (bb_set_gen12) for both the pipeline state and the dst tiling. */
		struct blit_ctx bctx;
		if (build_blit_start(&bctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, BB_SIZE, &dst_surf) < 0 ||
			build_blit(&bctx, &(struct blit_op){.src = &src_surf,
												.src_rect = &full_rect,
												.dst_rect = &full_rect,
												.mode = RENDER_MODE_COPY,
												.alpha = 1.0f}) < 0 ||
			build_blit_end(&bctx) < 0) {
			(void)dprintf(STDERR_FILENO, "build blit (%s) failed\n", tt->name);
			ret = -EINVAL;
			munmap(bb_map, BB_SIZE);
			free_gpuvm(fd, bb_alloc.handle);
			free_gpuvm(fd, src_alloc.handle);
			goto out_free_dst;
		}
		munmap(bb_map, BB_SIZE);

		/* Submit */
		uint32_t bb_handle = bb_alloc.handle;
		uint32_t gpuvm_handles[3] = {bb_alloc.handle, src_alloc.handle, dst_fb.handle};
		struct iegd_exec_batchbuffer exec = {
			.batch_handles = (uintptr_t)&bb_handle,
			.num_batchbuffers = 1,
			.exec_queue_id = (uint32_t)eq_id,
			.gpuvm_handles = (uintptr_t)gpuvm_handles,
			.gpuvm_handle_count = 3,
		};
		ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
		if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "EXEC_BATCHBUFFER (%s) failed: %s\n", tt->name, IEGD_TEST_STRERR(errno));
			free_gpuvm(fd, bb_alloc.handle);
			free_gpuvm(fd, src_alloc.handle);
			goto out_free_dst;
		}
		printf("  GPU blit submitted (seqno=%llu)\n", (unsigned long long)exec.seqno);

		/* Kernel holds kref on GPUVMs — free batch and src immediately */
		free_gpuvm(fd, bb_alloc.handle);
		free_gpuvm(fd, src_alloc.handle);

		/* Page flip and wait */
		ret = page_flip(fd, dst_fb.handle);
		if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "Page flip (%s) failed: %s\n", tt->name, IEGD_TEST_STRERR(errno));
			goto out_free_dst;
		}
		printf("  %s displayed.\n", tt->name);

	out_free_dst:
		free_gpuvm(fd, dst_fb.handle);
		if (ret < 0)
			break;
	}

out_destroy_eq:
	ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy_eq);

	return (ret < 0 && !display_denied) ? 1 : 0;
}

/* ── Main ────────────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
	int fd = -1, ret = 0;
	char target_display[IEGD_DISPLAY_NAME_LEN] = {0};
	struct iegd_display_info displays[4] = {{0}};
	int display_count = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			snprintf(target_display, sizeof(target_display), "%s", argv[++i]);
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			printf("Usage: %s [-h|--help] [-d display]\n", argv[0]);
			return 0;
		}
	}

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}

	/* Select the tiling modes this platform actually supports (Tile-4 on Xe2,
	 * Tile-Y on Gen12/TGL); linear and X-tile are universal. */
	uint32_t caps = iegd_caps_from_fd(fd);
	select_tiling_tests(caps);

	/* Gen12/TGL uses a different BCS blit encoding than Xe2; select it so the
	 * render_copy batches this process builds target the right ISA. */
	if (iegd_platform_from_fd(fd) == IEGD_TEST_PLATFORM_TGL) {
		bb_set_gen12(1);
	}
	printf("Platform: %s — testing %zu tiling mode(s)\n", iegd_name_from_fd(fd), g_num_tests);

	if (target_display[0] != '\0') {
		snprintf(displays[0].display_name, sizeof(displays[0].display_name), "%s", target_display);
		display_count = 1;
	} else {
		display_count = discover_all_displays(fd, displays, 4);
		if (display_count < 0) {
			(void)dprintf(STDERR_FILENO, "GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
			close(fd);
			return 1;
		}
		if (display_count == 0) {
			(void)dprintf(STDERR_FILENO, "No active displays found\n");
			close(fd);
			return 1;
		}
	}

	for (size_t stage = 0; stage <= g_num_tests && ret == 0; stage++) {
		printf("\n============================================================\n");
		printf("Running %s on all initialized displays\n", stage == 0 ? "CPU access test" : g_tests[stage - 1]->name);
		printf("============================================================\n");

		for (int d = 0; d < display_count; d++) {
			ret = run_tile_test_for_display(fd, displays[d].display_name, stage);
			if (ret != 0) {
				break;
			}
		}
		if (ret == 0) {
			printf("Stage complete on all displays. Check for corruption. Press Enter to continue...\n");
			if (getchar() == EOF && ferror(stdin)) {
				perror("getchar");
				ret = -1;
			}
		}
	}

	close(fd);
	return ret;
}
