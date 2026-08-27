/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 *
 * IEGD sysfs interface (IAL layer).
 *
 * Creates and removes all sysfs attribute groups exposed by the driver
 * under /sys/class/iegd/iegd/.
 */

#ifndef _IEGD_SYSFS_H_
#define _IEGD_SYSFS_H_

struct iegd_device;

/**
 * iegd_sysfs_init() - Create all sysfs attribute groups for the device.
 * @dev: the iegd device
 *
 * Must be called after device_create() and after SLPC has been started.
 * Returns 0 on success, negative errno on failure.
 */
int iegd_sysfs_init(struct iegd_device *dev);

/**
 * iegd_sysfs_fini() - Remove all sysfs attribute groups for the device.
 * @dev: the iegd device
 *
 * Must be called before device_destroy().
 */
void iegd_sysfs_fini(struct iegd_device *dev);

#endif /* _IEGD_SYSFS_H_ */
