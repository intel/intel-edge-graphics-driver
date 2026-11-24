/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Minimal end-to-end demo for a display-only (IEGD_ENABLE_RENDER=0) build:
 * renders an animated pattern on the CPU into a scanout GPUVM and
 * flips it to a hardware plane every frame. Only uses
 * IEGD_IOCTL_ALLOC_GPUVM(SCANOUT) / PAGE_FLIP / WAIT_PAGE_FLIP / CLOSE_GPUVM --
 * no GPU rendering ioctls -- so it exercises the display path independent
 * of whether rendering support is compiled in.
 *
 * Usage: ./cpu_scanout_demo [display_name]
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include "iegd_ioctl.h"
#include "iegd_tiles_helper.h"

#define NUM_BUFFERS 2

static volatile sig_atomic_t g_stop;

static void handle_sigint(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* Resolve the display to render to: named selector, or the first active one. */
static int discover_display(int fd, const char *name, struct iegd_display_info *out)
{
	struct iegd_display_list list = {0};
	unsigned int i = 0;

	if (ioctl(fd, IEGD_IOCTL_GET_DISPLAY_LIST, &list) < 0) {
		perror("IEGD_IOCTL_GET_DISPLAY_LIST");
		return -1;
	}
	if (list.count == 0) {
		fprintf(stderr, "No active displays found\n");
		return -1;
	}
	if (!name || name[0] == '\0') {
		*out = list.displays[0];
		return 0;
	}
	for (i = 0; i < list.count; i++) {
		if (strcmp(list.displays[i].display_name, name) == 0) {
			*out = list.displays[i];
			return 0;
		}
	}
	fprintf(stderr, "Display '%s' not found\n", name);
	return -1;
}

/* Paint a scrolling diagonal color-bar pattern; content is arbitrary, it
 * only needs to prove the CPU can write pixels the driver will scan out. */
static void render_frame(void *map, const struct iegd_display_info *info, unsigned int frame)
{
	uint32_t x = 0, y = 0;

	for (y = 0; y < info->height; y++) {
		for (x = 0; x < info->width; x++) {
			uint32_t hue = (x + y + frame * 4) & 0xFF;
			uint32_t color = 0xFF000000u | (hue << 16) | ((255 - hue) << 8) | ((hue * 2) & 0xFF);

			put_pixel(map, x, y, info->stride, info->tiling, color);
		}
	}
}

int main(int argc, char **argv)
{
	int fd = -1;
	int ret = 0;
	struct iegd_display_info display = {0};
	struct iegd_alloc_gpuvm alloc_gpuvm[NUM_BUFFERS] = {{0}};
	void *fb_map[NUM_BUFFERS] = {NULL};
	struct iegd_page_flip_wait wait = {.flags = IEGD_PAGE_FLIP_QUERY};
	int back = 0;
	unsigned int frame = 0;
	int i = 0;
	const char *selector = (argc > 1) ? argv[1] : NULL;

	signal(SIGINT, handle_sigint);

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		perror("open /dev/iegd");
		return 1;
	}

	if (discover_display(fd, selector, &display) < 0) {
		close(fd);
		return 1;
	}
	printf("Rendering to %s (%ux%u, stride=%u, tiling=%u)\n", display.display_name, display.width, display.height,
		   display.stride, display.tiling);

	for (i = 0; i < NUM_BUFFERS; i++) {
		alloc_gpuvm[i].size = 0; /* ignored for IEGD_ALLOC_SCANOUT */
		alloc_gpuvm[i].vma_alignment = 1;
		alloc_gpuvm[i].flags = IEGD_ALLOC_SCANOUT;
		snprintf(alloc_gpuvm[i].display_name, sizeof(alloc_gpuvm[i].display_name), "%s", display.display_name);

		if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_gpuvm[i]) < 0) {
			perror("IEGD_IOCTL_ALLOC_GPUVM(SCANOUT)");
			ret = 1;
			goto cleanup;
		}

		fb_map[i] =
			mmap(NULL, alloc_gpuvm[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc_gpuvm[i].handle);
		if (fb_map[i] == MAP_FAILED) {
			fb_map[i] = NULL;
			perror("mmap");
			ret = 1;
			goto cleanup;
		}
		memset(fb_map[i], 0, alloc_gpuvm[i].size);
	}

	printf("Press Ctrl-C to stop.\n");

	/* Seed with the current completed seqno; the driver updates it after each wait. */
	snprintf(wait.display_name, sizeof(wait.display_name), "%s", display.display_name);
	do {
		ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		perror("IEGD_IOCTL_WAIT_PAGE_FLIP(query)");
		ret = 1;
		goto cleanup;
	}
	wait.flags = 0;

	while (!g_stop) {
		struct iegd_page_flip flip = {.handle = alloc_gpuvm[back].handle};

		render_frame(fb_map[back], &display, frame++);
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", display.display_name);

		if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
			perror("IEGD_IOCTL_PAGE_FLIP");
			ret = 1;
			break;
		}

		do {
			ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait);
		} while (ret < 0 && errno == EINTR);
		if (ret < 0) {
			perror("IEGD_IOCTL_WAIT_PAGE_FLIP");
			ret = 1;
			break;
		}

		back ^= 1;
	}

cleanup:
	for (i = 0; i < NUM_BUFFERS; i++) {
		if (fb_map[i]) {
			munmap(fb_map[i], alloc_gpuvm[i].size);
		}
		if (alloc_gpuvm[i].handle) {
			struct iegd_close_gpuvm close_args = {.handle = alloc_gpuvm[i].handle};

			ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &close_args);
		}
	}
	close(fd);
	return ret;
}
