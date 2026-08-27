/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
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
	default:
		return "Unknown";
	}
}

int main(void)
{
	struct iegd_display_info info = {0};
	int fd = 0;
	int ret = 0;

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", strerror(errno)); // NOLINT(concurrency-mt-unsafe)
		return 1;
	}

	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &info);
	if (ret < 0) {
		ERR("IEGD_IOCTL_GET_DISPLAY_INFO failed: %s\n", strerror(errno)); // NOLINT(concurrency-mt-unsafe)
		close(fd);
		return 1;
	}

	INFO("Display Information:\n");
	INFO("  Width:   %u pixels\n", info.width);
	INFO("  Height:  %u pixels\n", info.height);
	INFO("  Stride:  %u bytes\n", info.stride);
	INFO("  Format:  %u (0=XRGB8888)\n", info.format);
	INFO("  Tiling:  %u (%s)\n", info.tiling, tiling_name(info.tiling));

	close(fd);
	return 0;
}
