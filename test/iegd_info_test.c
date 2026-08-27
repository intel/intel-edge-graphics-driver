/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <string.h>
#include "iegd_ioctl.h"
#include "debug.h"

/**
 * @brief Main entry point for the IEGD device information test program.
 *
 * Retrieves and displays device information using the IEGD driver.
 *
 * @return 0 on success, nonzero on error.
 */
int main()
{
	int fd = 0;
	struct iegd_info info;
	int ret = 0;

	INFO("IEGD Device Information Test\n");
	INFO("============================\n");

	/* Open the device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd\n");
		ERR("Make sure the iegd driver is loaded and /dev/iegd exists\n");
		ERR("You can load the driver with: sudo insmod ../iegd.ko\n");
		return 1;
	}

	/* Get device information */
	INFO("\nRetrieving device information...\n");
	ret = ioctl(fd, IEGD_IOCTL_GET_INFO, &info);
	if (ret < 0) {
		ERR("IEGD_IOCTL_GET_INFO failed\n");
		close(fd);
		return 1;
	}

	INFO("✓ Device Info retrieved successfully:\n");
	INFO("  Vendor ID: 0x%04x", info.vendor_id);
	if (info.vendor_id == 0x8086) {
		INFO(" (Intel Corporation)");
	}
	INFO("\n");

	INFO("  Device ID: 0x%04x", info.device_id);
	switch (info.device_id) {
	case 0xb08f:
		INFO(" (Intel Edge Graphics Device - PTL)\n");
		break;
	default:
		INFO(" (Unknown Intel Graphics Device)\n");
		break;
	}

	INFO("  Driver Version: 0x%08x", info.version);
	/* Decode version (assuming format: major.minor.patch) */
	u32 major = (info.version >> 16) & 0xFFFF;
	u32 minor = (info.version >> 8) & 0xFF;
	u32 patch = info.version & 0xFF;
	INFO(" (v%u.%u.%u)\n", major, minor, patch);

	INFO("\nDevice information test completed successfully.\n");
	close(fd);
	return 0;
}
