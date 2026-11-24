/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file get_info_api.c
 * @brief API contract tests for IEGD_IOCTL_GET_INFO.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_get_info_null_user_buf                            | NULL ioctl buf -> EFAULT               |
 * | 02 | P1  | subtest_02_get_info_vendor_device_version                    | vendor/device/version nonzero          |
 * | 03 | P2  | subtest_03_get_info_version_encoding                         | version fields well-formed             |
 * | 04 | P2  | subtest_04_get_info_device_id_known_pci                      | device_id in known PCI list            |
 */

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <sys/ioctl.h>

static const unsigned int known_device_ids[] = {
	/* TGL */ 0x9A40, 0x9A49, 0x9A59, 0x9A60, 0x9A68, 0x9A70, 0x9A78, 0x9AC0, 0x9AC9, 0x9AD9, 0x9AF8,
	/* PTL */ 0xB080, 0xB081, 0xB082, 0xB083, 0xB084, 0xB085, 0xB086, 0xB087, 0xB08F, 0xB090, 0xB0A0, 0xB0B0,
	/* WCL */ 0xFD80, 0xFD81,
};
/**
 * @brief Log vendor, device, and decoded version fields.
 * @param info Populated iegd_info struct
 */
static void print_info(const struct iegd_info *info)
{
	unsigned int major = (info->version >> 16) & 0xffU;
	unsigned int minor = (info->version >> 8) & 0xffU;
	unsigned int patch = info->version & 0xffU;

	iegd_igt_info("driver.vendor=0x%04x", (unsigned int)info->vendor_id);
	iegd_igt_info("driver.device=0x%04x", (unsigned int)info->device_id);
	iegd_igt_info("driver.version=0x%08x (v%u.%u.%u)", (unsigned int)info->version, major, minor, patch);
}

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_GET_INFO must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_get_info_null_user_buf(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = ioctl(fd, IEGD_IOCTL_GET_INFO, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_GET_INFO correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_IOCTL_GET_INFO returns iegd_info.vendor_id=0x8086, device_id!=0, version!=0.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_get_info_vendor_device_version(void)
{
	struct iegd_info info = {0};
	int ret = 0;

	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT_EQ(info.vendor_id, 0x8086U, "expected Intel vendor id 0x8086, got 0x%04x",
					   (unsigned int)info.vendor_id);
	IEGD_IGT_ASSERT(info.device_id != 0, "expected non-zero device id");
	IEGD_IGT_ASSERT(info.version != 0, "expected non-zero driver version");

	print_info(&info);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_info.version encoding: reserved[31:24]=0 and version fields match 0.9.1 alpha.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_get_info_version_encoding(void)
{
	struct iegd_info info = {0};
	unsigned int reserved = 0;
	unsigned int major = 0;
	unsigned int minor = 0;
	unsigned int patch = 0;
	int ret = 0;

	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	reserved = (info.version >> 24) & 0xffU;
	major = (info.version >> 16) & 0xffU;
	minor = (info.version >> 8) & 0xffU;
	patch = info.version & 0xffU;

	IEGD_IGT_ASSERT_EQ(reserved, 0U, "expected reserved top byte=0, got 0x%02x (raw 0x%08x)", reserved, info.version);
	IEGD_IGT_ASSERT_EQ(major, 0U, "expected pre-1.0 alpha major=0, got %u (raw 0x%08x)", major, info.version);
	IEGD_IGT_ASSERT_EQ(minor, 9U, "expected alpha minor=9, got %u (raw 0x%08x)", minor, info.version);
	IEGD_IGT_ASSERT_EQ(patch, 1U, "expected alpha patch=1, got %u (raw 0x%08x)", patch, info.version);

	iegd_igt_info("version fields: reserved=%u major=%u minor=%u patch=%u", reserved, major, minor, patch);

	print_info(&info);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief iegd_info.device_id must match a known TGL, PTL, or WCL PCI device ID listed in hal/pciids.h.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_get_info_device_id_known_pci(void)
{
	struct iegd_info info = {0};
	size_t i = 0;
	int ret = 0;

	ret = iegd_igt_get_info(&info);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	for (i = 0; i < sizeof(known_device_ids) / sizeof(known_device_ids[0]); i++) {
		if ((unsigned int)info.device_id == known_device_ids[i]) {

			print_info(&info);
			return IEGD_IGT_RESULT_SUCCESS;
		}
	}

	IEGD_IGT_FAIL("device_id 0x%04x is not a known TGL/PTL/WCL device ID", (unsigned int)info.device_id);
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_get_info_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_01_get_info_null_user_buf,
		},
		{
			.name = "subtest_02_get_info_vendor_device_version",
			.description = "Valid buffer returns vendor=0x8086, non-zero device/version",
			.run = subtest_02_get_info_vendor_device_version,
		},
		{
			.name = "subtest_03_get_info_version_encoding",
			.description = "Version encoding: reserved=0 and matches 0.9.1 alpha",
			.run = subtest_03_get_info_version_encoding,
		},
		{
			.name = "subtest_04_get_info_device_id_known_pci",
			.description = "device_id is a known TGL, PTL, or WCL PCI ID",
			.run = subtest_04_get_info_device_id_known_pci,
		},
	};

	return iegd_igt_main("get_info_api", "API contract tests for IEGD_IOCTL_GET_INFO", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
