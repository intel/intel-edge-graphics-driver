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

static void free_gpuvm_handle(int fd, u32 handle)
{
	struct iegd_close_gpuvm free_req = {.handle = handle, .reserved = 0};

	if (handle == 0) {
		return;
	}

	if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_req) < 0) {
		perror("IEGD_IOCTL_CLOSE_GPUVM");
	}
}

static int display_frame(int fd, const uint32_t *frame_data, uint32_t *fb_buffer,
						 const struct iegd_display_info *display_info, const struct iegd_alloc_gpuvm *scanout_gpuvm,
						 u32 pipe, const char *display_name)
{
	uint32_t x = 0, y = 0;
	size_t required_fb_size = 0;
	struct iegd_page_flip_wait wb = {.pipe = pipe, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
	struct iegd_page_flip flip = {.handle = 0, .flags = 0};
	int ret = 0;

	if (display_name && display_name[0] != '\0') {
		snprintf(wb.display_name, sizeof(wb.display_name), "%s", display_name);
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", display_name);
	}

	if (!frame_data || !fb_buffer || !display_info || !scanout_gpuvm) {
		return -1;
	}
	flip.handle = scanout_gpuvm->handle;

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
	if (required_fb_size > scanout_gpuvm->size) {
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

#define MAX_OUTPUT_DISPLAYS 4

struct animation_display
{
	struct iegd_display_info info;
	struct iegd_alloc_gpuvm scanout_gpuvms[2];
	uint32_t *buffers[2];
	uint32_t *frame_buffer;
	int back_idx;
	int allocated_gpuvms;
};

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

int main(int argc, char **argv)
{
	int fd = 0, ret = 0;
	char display_name[IEGD_DISPLAY_NAME_LEN] = {0};
	int frame = 0;
	bool loop_mode = false;
	int loop_count = 0;
	bool explicit_selector = false;
	struct animation_display displays[MAX_OUTPUT_DISPLAYS] = {0};
	int display_count = 0;

	/* Parse arguments: optional "loop" flag and optional display selector. */
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "loop") == 0) {
			loop_mode = true;
			printf("Loop mode enabled - press Ctrl+C to stop\n");
		} else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			snprintf(display_name, sizeof(display_name), "%s", argv[++i]);
			explicit_selector = true;
		} else {
			fprintf(stderr, "Usage: %s [-d display] [loop]\n", argv[0]);
			return 1;
		}
	}

	/* Open device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	if (explicit_selector) {
		struct iegd_display_info found[MAX_OUTPUT_DISPLAYS] = {{0}};

		display_count = discover_all_displays(fd, found, MAX_OUTPUT_DISPLAYS);
		if (display_count < 0) {
			perror("IEGD_IOCTL_GET_DISPLAY_LIST");
			close(fd);
			return 1;
		}
		for (int i = 0; i < display_count; i++) {
			if (strcmp(found[i].display_name, display_name) == 0) {
				displays[0].info = found[i];
				display_count = 1;
				break;
			}
		}
		if (display_count != 1 || strcmp(displays[0].info.display_name, display_name) != 0) {
			fprintf(stderr, "Display %s not found\n", display_name);
			close(fd);
			return 1;
		}
	} else {
		struct iegd_display_info found[MAX_OUTPUT_DISPLAYS] = {{0}};
		display_count = discover_all_displays(fd, found, MAX_OUTPUT_DISPLAYS);
		if (display_count < 0) {
			perror("IEGD_IOCTL_GET_DISPLAY_LIST");
			close(fd);
			return 1;
		}
		for (int i = 0; i < display_count; i++) {
			displays[i].info = found[i];
		}
	}

	if (display_count == 0) {
		fprintf(stderr, "No enabled displays found\n");
		close(fd);
		return 1;
	}

	for (int d = 0; d < display_count; d++) {
		struct animation_display *display = &displays[d];
		char resolved_name[IEGD_DISPLAY_NAME_LEN] = {0};
		size_t fb_size = (size_t)display->info.stride * display->info.height;

		memcpy(resolved_name, display->info.display_name, sizeof(resolved_name));
		printf("Output display: %s (index %u)%s\n", display->info.display_name, display->info.display_index,
			   explicit_selector ? "" : " [default/all enabled]");
		if (display->info.width == 0 || display->info.height == 0 ||
			display->info.stride > SIZE_MAX / display->info.height ||
			(display->info.width != 0 && display->info.height > SIZE_MAX / display->info.width / sizeof(uint32_t))) {
			fprintf(stderr, "Frame buffer dimensions overflow for %s\n", display->info.display_name);
			ret = -1;
			goto cleanup;
		}
		display->frame_buffer = malloc((size_t)display->info.width * display->info.height * sizeof(uint32_t));
		if (!display->frame_buffer) {
			perror("malloc frame_buffer");
			ret = -1;
			goto cleanup;
		}
		for (int i = 0; i < 2; i++) {
			display->scanout_gpuvms[i].vma_alignment = 1;
			display->scanout_gpuvms[i].flags = IEGD_ALLOC_SCANOUT;
			memcpy(display->scanout_gpuvms[i].display_name, resolved_name, sizeof(resolved_name));
			if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &display->scanout_gpuvms[i]) < 0) {
				if (errno == EACCES) {
					fprintf(stderr, "IEGD_IOCTL_ALLOC_GPUVM(SCANOUT): not the display owner "
									"(another process holds scanout/page-flip permission)\n");
					ret = 0;
				} else {
					perror("IEGD_IOCTL_ALLOC_GPUVM(SCANOUT)");
					ret = -1;
				}
				goto cleanup;
			}
			display->allocated_gpuvms++;
			if (display->scanout_gpuvms[i].size < fb_size) {
				fprintf(stderr, "Allocated scanout GPUVM too small for %s\n", display->info.display_name);
				ret = -1;
				goto cleanup;
			}
			display->buffers[i] = mmap(NULL, display->scanout_gpuvms[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
									   (off_t)display->scanout_gpuvms[i].handle);
			if (display->buffers[i] == MAP_FAILED) {
				display->buffers[i] = NULL;
				perror("mmap scanout GPUVM");
				ret = -1;
				goto cleanup;
			}
		}
	}

	printf("Playing Intel splash animation (generated on the fly)...\n");
	printf("Frames: %d, Delay: %d ms\n", NUM_FRAMES, FRAME_DELAY_MS);

	do {
		if (loop_mode && loop_count > 0) {
			printf("Loop %d\n", loop_count);
			usleep(1000000); /* 1 second pause between loops */
		}

		for (frame = 0; frame < NUM_FRAMES; frame++) {
			for (int d = 0; d < display_count; d++) {
				struct animation_display *display = &displays[d];
				generate_frame(display->frame_buffer, display->info.width, display->info.height, frame);
				ret = display_frame(fd, display->frame_buffer, display->buffers[display->back_idx], &display->info,
									&display->scanout_gpuvms[display->back_idx], 0, display->info.display_name);
				if (ret < 0) {
					fprintf(stderr, "Failed to display frame %d on %s\n", frame, display->info.display_name);
					goto cleanup;
				}
				display->back_idx ^= 1;
			}
			usleep(FRAME_DELAY_MS * 1000);
		}

		loop_count++;
	} while (loop_mode);

cleanup:
	printf("Animation complete.\n");

	/* Cleanup */
	for (int d = 0; d < display_count; d++) {
		for (int i = 0; i < 2; i++) {
			if (displays[d].buffers[i]) {
				munmap(displays[d].buffers[i], displays[d].scanout_gpuvms[i].size);
			}
		}
		for (int i = 0; i < displays[d].allocated_gpuvms; i++) {
			free_gpuvm_handle(fd, displays[d].scanout_gpuvms[i].handle);
		}
		free(displays[d].frame_buffer);
	}
	if (fd >= 0) {
		close(fd);
	}

	return ret < 0 ? 1 : 0;
}
