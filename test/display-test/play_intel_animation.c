/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
/*
 * Play Intel splash screen animation (generated on the fly)
 * Usage: ./play_intel_animation /dev/iegd [loop]
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <math.h>
#include <errno.h>
#include "iegd_ioctl.h"
#include "iegd_tiles_helper.h"

#define NUM_FRAMES 20
#define FRAME_DELAY_MS 100

/* Simple 5x7 font for INTEL text */
static const uint8_t font_5x7[][7] = {
	/* I */
	[0] =
		{
			0b01110,
			0b00100,
			0b00100,
			0b00100,
			0b00100,
			0b00100,
			0b01110,
		},
	/* N */
	[1] =
		{
			0b10001,
			0b11001,
			0b10101,
			0b10101,
			0b10011,
			0b10001,
			0b10001,
		},
	/* T */
	[2] =
		{
			0b11111,
			0b00100,
			0b00100,
			0b00100,
			0b00100,
			0b00100,
			0b00100,
		},
	/* E */
	[3] =
		{
			0b11111,
			0b10000,
			0b10000,
			0b11110,
			0b10000,
			0b10000,
			0b11111,
		},
	/* L */
	[4] =
		{
			0b10000,
			0b10000,
			0b10000,
			0b10000,
			0b10000,
			0b10000,
			0b11111,
		},
};

void draw_char(uint32_t *pixels, uint32_t width, uint32_t height, int char_idx, int x_pos, int y_pos, int scale,
			   uint32_t color)
{
	int row = 0, col = 0;

	for (row = 0; row < 7; row++) {
		for (col = 0; col < 5; col++) {
			if (font_5x7[char_idx][row] & (1 << (4 - col))) {
				/* Draw scaled pixel */
				for (int sy = 0; sy < scale; sy++) {
					for (int sx = 0; sx < scale; sx++) {
						int px = x_pos + col * scale + sx;
						int py = y_pos + row * scale + sy;
						if (px >= 0 && px < (int)width && py >= 0 && py < (int)height) {
							pixels[py * width + px] = color;
						}
					}
				}
			}
		}
	}
}

void generate_frame(uint32_t *pixels, uint32_t width, uint32_t height, int frame_num)
{
	float progress = (float)frame_num / (NUM_FRAMES - 1);
	float alpha = 0.0f;

	/* Fade in for first half, fade out for second half, hold in middle */
	if (progress < 0.3) {
		/* Fade in */
		alpha = progress / 0.3;
	} else if (progress > 0.7) {
		/* Fade out */
		alpha = (1.0 - progress) / 0.3;
	} else {
		/* Hold at full brightness */
		alpha = 1.0;
	}

	/* Smooth curve */
	alpha = alpha * alpha * (3.0 - 2.0 * alpha);

	/* Character rendering parameters */
	int scale = 20;			 /* Character scale */
	int spacing = 6 * scale; /* Space between characters */
	const char *text = "INTEL";
	int total_width = 5 * spacing - scale;
	int start_x = (width - total_width) / 2;
	int start_y = (height - 7 * scale) / 2;

	/* Intel blue color (0, 113, 197) */
	uint8_t r = (uint8_t)(0 * alpha);
	uint8_t g = (uint8_t)(113 * alpha);
	uint8_t b = (uint8_t)(197 * alpha);
	uint32_t color = (r << 16) | (g << 8) | b;

	/* Background - interpolate from black to dark blue */
	uint8_t bg_r = (uint8_t)(0 * alpha * 0.1);
	uint8_t bg_g = (uint8_t)(20 * alpha * 0.1);
	uint8_t bg_b = (uint8_t)(40 * alpha * 0.1);
	uint32_t bg_color = (bg_r << 16) | (bg_g << 8) | bg_b;

	/* Fill background */
	for (uint32_t y = 0; y < height; y++) {
		for (uint32_t x = 0; x < width; x++) {
			pixels[y * width + x] = bg_color;
		}
	}

	/* Draw INTEL text */
	for (int i = 0; text[i]; i++) {
		int char_idx = 0;
		switch (text[i]) {
		case 'I':
			char_idx = 0;
			break;
		case 'N':
			char_idx = 1;
			break;
		case 'T':
			char_idx = 2;
			break;
		case 'E':
			char_idx = 3;
			break;
		case 'L':
			char_idx = 4;
			break;
		default:
			continue;
		}
		draw_char(pixels, width, height, char_idx, start_x + i * spacing, start_y, scale, color);
	}

	/* Add a subtle glow effect around the logo */
	if (alpha > 0.3) {
		int glow_y = start_y + 7 * scale + 30;
		int glow_width = total_width;
		int glow_height = 3;

		uint8_t glow_r = (uint8_t)(0 * alpha * 0.3);
		uint8_t glow_g = (uint8_t)(113 * alpha * 0.3);
		uint8_t glow_b = (uint8_t)(197 * alpha * 0.3);
		uint32_t glow_color = (glow_r << 16) | (glow_g << 8) | glow_b;

		for (int y = 0; y < glow_height; y++) {
			for (int x = 0; x < glow_width; x++) {
				int px = start_x + x;
				int py = glow_y + y;
				if (px >= 0 && px < (int)width && py >= 0 && py < (int)height) {
					pixels[py * width + px] = glow_color;
				}
			}
		}
	}
}

static int wait_page_flip_complete(int fd, struct iegd_page_flip_wait *wb)
{
	int ret = 0;

	do {
		ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, wb);
	} while (ret < 0 && errno == EINTR);

	return ret;
}

static void free_bo_handle(int fd, u32 handle)
{
	struct iegd_bo_handle free_req = {.handle = handle, .reserved = 0};

	if (handle == 0) {
		return;
	}

	if (ioctl(fd, IEGD_IOCTL_FREE_BO, &free_req) < 0) {
		perror("IEGD_IOCTL_FREE_BO");
	}
}

static int display_frame(int fd, const uint32_t *frame_data, uint32_t *fb_buffer,
						 const struct iegd_display_info *display_info, const struct iegd_alloc_bo *scanout_bo, u32 pipe)
{
	uint32_t x = 0, y = 0;
	size_t required_fb_size = 0;
	struct iegd_page_flip_wait wb = {.pipe = pipe, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
	struct iegd_page_flip flip = {.handle = scanout_bo->handle, .pad = 0};
	int ret = 0;

	if (!frame_data || !fb_buffer || !display_info || !scanout_bo) {
		return -1;
	}

	if (display_info->stride % sizeof(uint32_t) != 0) {
		return -1;
	}
	if (display_info->stride < display_info->width * sizeof(uint32_t)) {
		return -1;
	}
	if (display_info->height != 0 && (size_t)display_info->stride > SIZE_MAX / display_info->height) {
		return -1;
	}
	required_fb_size = (size_t)display_info->stride * display_info->height;
	if (required_fb_size > scanout_bo->size) {
		return -1;
	}

	/* Clear the validated framebuffer region to black. */
	memset(fb_buffer, 0, required_fb_size);

	/* Copy generated frame to mapped back-buffer, honoring tiling. */
	for (y = 0; y < display_info->height; y++) {
		for (x = 0; x < display_info->width; x++) {
			uint32_t img_idx = y * display_info->width + x;
			put_pixel(fb_buffer, x, y, display_info->stride, display_info->tiling, frame_data[img_idx]);
		}
	}

	ret = wait_page_flip_complete(fd, &wb);
	if (ret < 0) {
		return -1;
	}
	wb.flags = 0;

	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	if (ret < 0) {
		return -1;
	}

	ret = wait_page_flip_complete(fd, &wb);
	if (ret < 0) {
		return -1;
	}

	return 0;
}

int main(int argc, char **argv)
{
	int fd = 0, ret = 0;
	struct iegd_display_info display_info;
	struct iegd_alloc_bo scanout_bos[2] = {{0}, {0}};
	uint32_t *frame_buffer = NULL;
	uint32_t *buffers[2] = {NULL, NULL};
	size_t fb_size = 0;
	u32 pipe = 0;
	int back_idx = 0;
	int frame = 0;
	bool loop_mode = false;
	int loop_count = 0;
	int allocated_bos = 0;

	/* Parse arguments: optional "loop" flag and optional "-p pipe" */
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "loop") == 0) {
			loop_mode = true;
			printf("Loop mode enabled - press Ctrl+C to stop\n");
		} else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
			char *end = NULL;
			unsigned long val = strtoul(argv[++i], &end, 10);

			if (*end != '\0' || val > IEGD_MAX_PIPE) {
				fprintf(stderr, "Invalid pipe '%s' (must be 0-%u)\n", argv[i], IEGD_MAX_PIPE);
				return 1;
			}
			pipe = (u32)val;
		} else {
			fprintf(stderr, "Usage: %s [-p pipe] [loop]\n", argv[0]);
			return 1;
		}
	}

	/* Open device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &display_info);
	if (ret < 0) {
		perror("IEGD_IOCTL_GET_DISPLAY_INFO");
		close(fd);
		return 1;
	}

	if (display_info.height != 0 && (size_t)display_info.stride > SIZE_MAX / display_info.height) {
		fprintf(stderr, "Frame buffer dimensions overflow: stride=%u height=%u\n", display_info.stride,
				display_info.height);
		close(fd);
		return 1;
	}
	fb_size = (size_t)display_info.stride * display_info.height;

	for (int i = 0; i < 2; i++) {
		scanout_bos[i].size = 0;
		scanout_bos[i].vma_alignment = 1;
		scanout_bos[i].flags = IEGD_ALLOC_SCANOUT;
		scanout_bos[i].pad = 0;
		ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, &scanout_bos[i]);
		if (ret < 0) {
			if (errno == EACCES) {
				fprintf(stderr, "IEGD_IOCTL_ALLOC_BO(SCANOUT): not the display owner "
								"(another process holds scanout/page-flip permission)\n");
				ret = 0;
			} else {
				perror("IEGD_IOCTL_ALLOC_BO(SCANOUT)");
			}
			goto cleanup;
		}
		allocated_bos++;

		if (scanout_bos[i].size < fb_size) {
			fprintf(stderr, "Allocated scanout BO too small: alloc=%u required=%zu\n", scanout_bos[i].size, fb_size);
			ret = -1;
			goto cleanup;
		}

		buffers[i] =
			mmap(NULL, scanout_bos[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)scanout_bos[i].handle);
		if (buffers[i] == MAP_FAILED) {
			perror("mmap scanout BO");
			buffers[i] = NULL;
			ret = -1;
			goto cleanup;
		}
	}

	/* Allocate scratch buffer for frame generation */
	if (display_info.width != 0 && (size_t)display_info.height > SIZE_MAX / display_info.width / sizeof(uint32_t)) {
		fprintf(stderr, "Frame buffer dimensions overflow: %ux%u\n", display_info.width, display_info.height);
		ret = -1;
		goto cleanup;
	}
	frame_buffer = malloc((size_t)display_info.width * display_info.height * sizeof(uint32_t));
	if (!frame_buffer) {
		perror("malloc frame_buffer");
		ret = -1;
		goto cleanup;
	}

	printf("Playing Intel splash animation (generated on the fly)...\n");
	printf("Frames: %d, Delay: %d ms\n", NUM_FRAMES, FRAME_DELAY_MS);

	do {
		/*
		 * Reset back_idx to 0 each pass. With the current even
		 * NUM_FRAMES value, the loop ends with buffer 0 as the back
		 * buffer again, so starting the next pass from 0 is correct.
		 */
		back_idx = 0;

		if (loop_mode && loop_count > 0) {
			printf("Loop %d\n", loop_count);
			usleep(1000000); /* 1 second pause between loops */
		}

		for (frame = 0; frame < NUM_FRAMES; frame++) {
			generate_frame(frame_buffer, display_info.width, display_info.height, frame);

			ret = display_frame(fd, frame_buffer, buffers[back_idx], &display_info, &scanout_bos[back_idx], pipe);
			if (ret < 0) {
				fprintf(stderr, "Failed to display frame %d\n", frame);
				goto cleanup;
			}
			back_idx ^= 1;
			usleep(FRAME_DELAY_MS * 1000);
		}

		loop_count++;
	} while (loop_mode);

cleanup:
	printf("Animation complete.\n");

	/* Cleanup */
	if (buffers[0] && buffers[0] != MAP_FAILED) {
		munmap(buffers[0], scanout_bos[0].size);
	}
	if (buffers[1] && buffers[1] != MAP_FAILED) {
		munmap(buffers[1], scanout_bos[1].size);
	}
	for (int i = 0; i < allocated_bos; i++) {
		free_bo_handle(fd, scanout_bos[i].handle);
	}
	free(frame_buffer);
	if (fd >= 0) {
		close(fd);
	}

	return ret < 0 ? 1 : 0;
}
