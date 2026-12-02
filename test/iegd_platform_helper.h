/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Platform/capability lookup for userspace tests.
 *
 * Tests query the device id via IEGD_IOCTL_GET_INFO and map it (through the
 * shared pciids.h id lists) to the platform and the IEGD_CAP_* capability
 * bitmask.  Feature decisions (tiling, flat-CCS) use caps; the command-ISA
 * generation decision (bb_set_gen12) uses the platform identity.
 */

#ifndef IEGD_PLATFORM_HELPER_H
#define IEGD_PLATFORM_HELPER_H

#include <stdint.h>
#include <sys/ioctl.h>
#include <iegd_ioctl.h>
#include "pciids.h"
#include "iegd_caps.h"

enum iegd_test_platform
{
	IEGD_TEST_PLATFORM_UNKNOWN = 0,
	IEGD_TEST_PLATFORM_TGL,
	IEGD_TEST_PLATFORM_PTL,
	IEGD_TEST_PLATFORM_WCL,
};

struct iegd_dev_info
{
	uint16_t device_id;
	uint16_t platform; /* enum iegd_test_platform */
	uint32_t caps;
	const char *name;
};

/* Device-id → (platform, caps, name) table, built from the same pciids.h id
 * lists the KMD binds against — single source of truth, no duplicated ids. */
#define IEGD_DEV_ENTRY(_id, _plat, _caps, _name) {(uint16_t)(_id), (uint16_t)(_plat), (uint32_t)(_caps), (_name)}
static const struct iegd_dev_info iegd_dev_table[] = {
	INTEL_TGL_IDS(IEGD_DEV_ENTRY, IEGD_TEST_PLATFORM_TGL, IEGD_CAPS_TGL, "Tiger Lake"),
	INTEL_PTL_IDS(IEGD_DEV_ENTRY, IEGD_TEST_PLATFORM_PTL, IEGD_CAPS_PTL, "Panther Lake"),
	INTEL_WCL_IDS(IEGD_DEV_ENTRY, IEGD_TEST_PLATFORM_WCL, IEGD_CAPS_WCL, "Wildcat Lake"),
};
#undef IEGD_DEV_ENTRY

static inline const struct iegd_dev_info *iegd_dev_from_device_id(unsigned int device_id)
{
	for (unsigned int i = 0; i < sizeof(iegd_dev_table) / sizeof(iegd_dev_table[0]); i++) {
		if (iegd_dev_table[i].device_id == device_id) {
			return &iegd_dev_table[i];
		}
	}
	return 0;
}

static inline enum iegd_test_platform iegd_platform_from_device_id(unsigned int device_id)
{
	const struct iegd_dev_info *e = iegd_dev_from_device_id(device_id);

	return e ? (enum iegd_test_platform)e->platform : IEGD_TEST_PLATFORM_UNKNOWN;
}

static inline uint32_t iegd_caps_from_device_id(unsigned int device_id)
{
	const struct iegd_dev_info *e = iegd_dev_from_device_id(device_id);

	return e ? e->caps : 0;
}

static inline const char *iegd_name_from_device_id(unsigned int device_id)
{
	const struct iegd_dev_info *e = iegd_dev_from_device_id(device_id);

	return e ? e->name : "Unknown";
}

/**
 * @brief Query IEGD_IOCTL_GET_INFO on @p fd and return the device-table entry.
 */
static inline const struct iegd_dev_info *iegd_dev_from_fd(int fd)
{
	struct iegd_info info = {0};

	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) != 0) {
		return 0;
	}
	return iegd_dev_from_device_id(info.device_id);
}

/**
 * @brief Platform identity for the device on @p fd; UNKNOWN on failure.
 */
static inline enum iegd_test_platform iegd_platform_from_fd(int fd)
{
	const struct iegd_dev_info *e = iegd_dev_from_fd(fd);

	return e ? (enum iegd_test_platform)e->platform : IEGD_TEST_PLATFORM_UNKNOWN;
}

/**
 * @brief Capability bitmask (IEGD_CAP_*) for the device on @p fd; 0 on failure.
 */
static inline uint32_t iegd_caps_from_fd(int fd)
{
	const struct iegd_dev_info *e = iegd_dev_from_fd(fd);

	return e ? e->caps : 0;
}

/**
 * @brief Human-readable device name for the device on @p fd (for logging).
 */
static inline const char *iegd_name_from_fd(int fd)
{
	const struct iegd_dev_info *e = iegd_dev_from_fd(fd);

	return e ? e->name : "Unknown";
}

#endif /* IEGD_PLATFORM_HELPER_H */
