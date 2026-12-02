/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "iegd_ioctl.h"
#include "debug.h"

static const char *tiling_name(u32 tiling)
{
	switch (tiling) {
	case IEGD_TILING_LINEAR:
		return "Linear";
	case IEGD_TILING_X:
		return "X-tiled";
	case IEGD_TILING_4:
		return "Tile-4";
	case IEGD_TILING_Y:
		return "Tile-Y";
	default:
		return "Unknown";
	}
}

static const char *format_name(u32 format) { return format == 0 ? "XRGB8888" : "Unknown"; }

static const char *connector_name(const char *display_name)
{
	if (display_name && strncmp(display_name, "DP-", 3) == 0) {
		return "DisplayPort";
	}
	if (display_name && strncmp(display_name, "HDMI-", 5) == 0) {
		return "HDMI";
	}
	return "Unknown";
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

int main(int argc, char **argv)
{
	struct iegd_display_info displays[4] = {{0}};
	int display_count = 0;
	int fd = 0;
	char *target_display = NULL;

	if (argc == 3 && strcmp(argv[1], "-d") == 0) {
		target_display = argv[2];
	} else if (argc != 1) {
		fprintf(stderr, "Usage: %s [-d display]\n", argv[0]);
		return 1;
	}

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", strerror(errno)); // NOLINT(concurrency-mt-unsafe)
		return 1;
	}

	if (target_display) {
		struct iegd_display_info found[4] = {{0}};

		display_count = discover_all_displays(fd, found, 4);
		if (display_count < 0) {
			ERR("IEGD_IOCTL_GET_DISPLAY_LIST failed: %s\n", strerror(errno)); // NOLINT(concurrency-mt-unsafe)
			close(fd);
			return 1;
		}
		for (int i = 0; i < display_count; i++) {
			if (strcmp(found[i].display_name, target_display) == 0) {
				displays[0] = found[i];
				display_count = 1;
				break;
			}
		}
		if (display_count != 1 || strcmp(displays[0].display_name, target_display) != 0) {
			ERR("Display %s not found\n", target_display);
			close(fd);
			return 1;
		}
	} else {
		display_count = discover_all_displays(fd, displays, 4);
		if (display_count < 0) {
			ERR("IEGD_IOCTL_GET_DISPLAY_LIST failed: %s\n", strerror(errno)); // NOLINT(concurrency-mt-unsafe)
			close(fd);
			return 1;
		}
		if (display_count == 0) {
			ERR("No active displays found\n");
			close(fd);
			return 1;
		}
	}

	for (int d = 0; d < display_count; d++) {
		struct iegd_display_info *info = &displays[d];

		INFO("Output display: %s (index %u)%s\n", info->display_name, info->display_index,
			 target_display ? "" : " [default/all enabled]");
		INFO("Display Information:\n");
		INFO("  Name:    %s\n", info->display_name);
		INFO("  Index:   %u\n", info->display_index);
		INFO("  Connector: %s\n", connector_name(info->display_name));
		INFO("  Width:   %u pixels\n", info->width);
		INFO("  Height:  %u pixels\n", info->height);
		INFO("  Aspect:  %.2f\n", info->height ? (double)info->width / info->height : 0.0);
		INFO("  Stride:  %u bytes\n", info->stride);
		INFO("  Format:  %u (%s)\n", info->format, format_name(info->format));
		INFO("  Bytes/pixel: %u\n", info->format == 0 ? 4 : 0);
		INFO("  Framebuffer size: %llu bytes\n", (unsigned long long)info->stride * info->height);
		INFO("  Tiling:  %u (%s)\n\n", info->tiling, tiling_name(info->tiling));
	}

	close(fd);
	return 0;
}
