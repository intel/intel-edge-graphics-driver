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

/* Common display modes for testing */
struct test_mode
{
	const char *name;
	u32 width;
	u32 height;
	u32 bpp;
	u32 refresh_rate;
};

static const struct test_mode testModes[] = {
	{"1080p@60Hz", 1920, 1080, 32, 60}, {"1080p@120Hz", 1920, 1080, 32, 120}, {"4K@30Hz", 3840, 2160, 32, 30},
	{"4K@60Hz", 3840, 2160, 32, 60},	{"1440p@60Hz", 2560, 1440, 32, 60},	  {"1440p@144Hz", 2560, 1440, 32, 144},
	{"720p@60Hz", 1280, 720, 32, 60},	{"WQHD@75Hz", 2560, 1440, 32, 75},
};

/**
 * @brief Test setting a display mode using the IEGD driver.
 *
 * @param fd File descriptor for the /dev/iegd device.
 * @param testMode Pointer to the test mode structure to set.
 * @return 0 on success, negative value on failure.
 */
static int test_mode_setting(int fd, const struct test_mode *testMode)
{
	struct iegd_mode mode;
	int ret = 0;

	INFO("Testing %s (%dx%d@%dHz, %d bpp)...\n", testMode->name, testMode->width, testMode->height,
		 testMode->refresh_rate, testMode->bpp);

	mode.width = testMode->width;
	mode.height = testMode->height;
	mode.bpp = testMode->bpp;
	mode.refresh_rate = testMode->refresh_rate;

	ret = ioctl(fd, IEGD_IOCTL_SET_MODE, &mode);
	if (ret < 0) {
		ERR("  ✗ Failed: %s\n", strerror(errno));
		return ret;
	}

	INFO("  ✓ Mode set successfully: %dx%d@%d Hz, %d bpp\n", mode.width, mode.height, mode.refresh_rate, mode.bpp);
	return 0;
}

/**
 * @brief Main entry point for the IEGD mode setting test program.
 *
 * Tests various display modes and edge cases using the IEGD driver.
 *
 * @return 0 on success, nonzero if any tests failed.
 */
int main()
{
	int fd = 0;
	int ret = 0;
	int failed_tests = 0;
	int total_tests = sizeof(testModes) / sizeof(testModes[0]);

	INFO("IEGD Mode Setting Test\n");
	INFO("======================\n");

	/* Open the device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd\n");
		ERR("Make sure the iegd driver is loaded and /dev/iegd exists\n");
		ERR("You can load the driver with: sudo insmod ../iegd.ko\n");
		return 1;
	}

	/* Test various display modes */
	INFO("\nTesting IEGD_IOCTL_SET_MODE with various display modes...\n");
	INFO("=========================================================\n");

	for (int i = 0; i < total_tests; i++) {
		ret = test_mode_setting(fd, &testModes[i]);
		if (ret < 0) {
			failed_tests++;
		}
		INFO("\n");
	}

	/* Test edge cases */
	INFO("Testing edge cases...\n");
	INFO("====================\n");

	/* Test very low resolution */
	struct iegd_mode edge_mode;
	INFO("Testing very low resolution (320x240@60Hz)...\n");
	edge_mode.width = 320;
	edge_mode.height = 240;
	edge_mode.bpp = 32;
	edge_mode.refresh_rate = 60;

	ret = ioctl(fd, IEGD_IOCTL_SET_MODE, &edge_mode);
	if (ret < 0) {
		ERR("  ✗ Failed: %s\n", strerror(errno));
		failed_tests++;
	} else {
		INFO("  ✓ Low resolution mode set successfully\n");
	}

	/* Test very high refresh rate */
	INFO("\nTesting very high refresh rate (1920x1080@240Hz)...\n");
	edge_mode.width = 1920;
	edge_mode.height = 1080;
	edge_mode.bpp = 32;
	edge_mode.refresh_rate = 240;

	ret = ioctl(fd, IEGD_IOCTL_SET_MODE, &edge_mode);
	if (ret < 0) {
		ERR("  ✗ Failed: %s\n", strerror(errno));
		failed_tests++;
	} else {
		INFO("  ✓ High refresh rate mode set successfully\n");
	}

	/* Test different bit depths */
	INFO("\nTesting different bit depths...\n");
	const u32 bit_depths[] = {16, 24, 32};
	for (int i = 0; i < 3; i++) {
		INFO("Testing 1920x1080@60Hz with %d bpp...\n", bit_depths[i]);
		edge_mode.width = 1920;
		edge_mode.height = 1080;
		edge_mode.bpp = bit_depths[i];
		edge_mode.refresh_rate = 60;

		ret = ioctl(fd, IEGD_IOCTL_SET_MODE, &edge_mode);
		if (ret < 0) {
			ERR("  ✗ Failed: %s\n", strerror(errno));
			failed_tests++;
		} else {
			INFO("  ✓ %d bpp mode set successfully\n", bit_depths[i]);
		}
	}

	/* Summary */
	INFO("\n===================\n");
	INFO("Test Summary\n");
	INFO("===================\n");
	INFO("Total tests: %d\n", total_tests + 5); /* 5 additional edge case tests */
	INFO("Failed tests: %d\n", failed_tests);
	INFO("Success rate: %.1f%%\n", ((total_tests + 5 - failed_tests) * 100.0) / (total_tests + 5));

	if (failed_tests == 0) {
		INFO("✓ All mode setting tests passed!\n");
	} else {
		ERR("⚠ Some tests failed. This may be expected for unsupported modes.\n");
	}

	close(fd);
	return failed_tests > 0 ? 1 : 0;
}
