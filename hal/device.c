/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_display_caps.h"
#include "iegd_render.h"
#include "hal.h"
#include "display/init.h"
#include "regs/cmn_gt_regs.h"
#include "platform/platform.h"
#include "device_platform.h"

/**
 * force_wake_get - Acquire a platform-specific GT forcewake reference
 * @iegd_dev: Device providing the forcewake backend
 * @gt_type: GT domain to wake
 *
 * Return: 0 on success, negative error code if the domain cannot be acquired.
 */
int force_wake_get(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	return iegd_dev->platform_desc->device_ops->force_wake_get(iegd_dev, gt_type);
}

/**
 * force_wake_put - Release a platform-specific GT forcewake reference
 * @iegd_dev: Device providing the forcewake backend
 * @gt_type: Previously acquired GT domain
 */
void force_wake_put(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	iegd_dev->platform_desc->device_ops->force_wake_put(iegd_dev, gt_type);
}

/**
 * pat_init - Program the platform's page attribute table for a GT
 * @iegd_dev: Device providing the PAT backend
 * @gt_type: GT domain held awake by the caller
 */
void pat_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	iegd_dev->platform_desc->device_ops->pat_init(iegd_dev, gt_type);
}

/**
 * @brief Initialize the HAL device management subsystem.
 *
 * @return 0 on success, negative value on failure.
 */
s32 device_init(struct iegd_device *iegd_dev)
{
	int ret = 0;

	DBG("HAL: Device management initialized\n");

	/* Set global MMIO base for display register access */
	hal_set_mmio_base(iegd_dev->mmio_base);

	/*
	 * Tear down all GOP-initialized display outputs before we program our own
	 * configuration.  This ensures planes, transcoders, DDI buffers, PHYs,
	 * and power wells left active by GOP are cleanly quiesced regardless of
	 * which pipe/port the user requests.  Doing this as a single up-front
	 * sweep (rather than per-display inside display_hw_init) is also correct
	 * for future multi-display support: display N's init will never
	 * accidentally quiesce display N-1 that was just started.
	 */
	display_gop_teardown_all(iegd_dev);

	ret = display_power_init(iegd_dev);
	if (ret) {
		ERR("iegd: Display power initialization failed: %d\n", ret);
		return ret;
	}

	/* On PTL/WCL, GGTT and DPT scanout PTEs encode PAT indices, so PAT must
	 * be valid before any display mapping, in both render and display-only
	 * builds.  PAT is programmed on every platform; Tiger Lake GGTT PTEs
	 * carry no PAT index. */
	for (u32 i = 0; i < iegd_dev->platform_desc->device_ops->cache_gt_count; i++) {
		enum xe_gt_type gt_type = iegd_dev->platform_desc->device_ops->cache_gt_types[i];

		ret = force_wake_get(iegd_dev, gt_type);
		if (ret) {
			ERR("iegd: failed to acquire forcewake for GT %d: %d\n", gt_type, ret);
			return ret;
		}
		pat_init(iegd_dev, gt_type);
		force_wake_put(iegd_dev, gt_type);
	}

	/* NOTE: WOPCM init (iegd_wopcm_init) is called from the GuC bootstrap
	 * sequence after the firmware has been fetched, because WOPCM
	 * partitioning requires knowing the GuC firmware size.
	 */

	/* Step 6.5: Initialize display hardware (using module parameters) */
	INFO("iegd: Initializing display hardware: %ux%u@%u on DDI-%c/Pipe-%u...\n", iegd_width, iegd_height, iegd_refresh,
		 'A' + iegd_port, iegd_pipe);

	/* Default to HDMI; override with proto=1 (DP) or proto=2 (DP/USBC) at insmod */
	if (iegd_proto > IEGD_PROTO_MAX) {
		ERR("iegd: Invalid proto=%u (max %u), defaulting to %s\n", iegd_proto, IEGD_PROTO_MAX,
			iegd_proto_name(iegd_default_display_proto()));
		iegd_proto = iegd_default_display_proto();
	} else if (!iegd_proto_supported((enum iegd_display_proto)iegd_proto)) {
		ERR("iegd: proto=%u (%s) is disabled in this build, defaulting to %s\n", iegd_proto,
			iegd_proto_name((enum iegd_display_proto)iegd_proto), iegd_proto_name(iegd_default_display_proto()));
		iegd_proto = iegd_default_display_proto();
	}
	/* Validate refresh rate: must be one of the values the mode table
	 * actually contains.  Warn and reset to the default on any violation
	 * so init can still proceed. */
	if (iegd_refresh != 30 && iegd_refresh != 60) {
		ERR("iegd: refresh=%u is not a supported rate (supported: 30, 60); resetting to 60\n", iegd_refresh);
		iegd_refresh = 60;
	}
	{
		char *display_specs[IEGD_MAX_DISPLAY_PARAMS] = {iegd_display0, iegd_display1, iegd_display2, iegd_display3};
		struct iegd_display_param display_param = {0};
		bool multi_display = false;
		bool used_ports[IEGD_MAX_PORT + 1] = {false};
		bool used_pipes[IEGD_MAX_PIPE + 1] = {false};
		unsigned int display_index = 0;
		unsigned int initialized_displays = 0;

		for (display_index = 0; display_index < IEGD_MAX_DISPLAY_PARAMS; display_index++) {
			if (display_specs[display_index] && display_specs[display_index][0] != '\0') {
				multi_display = true;
				break;
			}
		}

		if (multi_display) {
			for (display_index = 0; display_index < IEGD_MAX_DISPLAY_PARAMS; display_index++) {
				if (!display_specs[display_index] || display_specs[display_index][0] == '\0') {
					continue;
				}
				display_param = (struct iegd_display_param){0};
				ret = iegd_parse_display_param(display_specs[display_index], &display_param);
				if (ret) {
					ERR("iegd: invalid display%u configuration: %s\n", display_index, display_specs[display_index]);
					return ret;
				}
				if (used_ports[display_param.port] || used_pipes[display_param.pipe]) {
					ERR("iegd: duplicate display%u configuration: %s\n", display_index, display_specs[display_index]);
					return -EINVAL;
				}
				used_ports[display_param.port] = true;
				used_pipes[display_param.pipe] = true;
				INFO("iegd: Initializing display%u: %s\n", display_index, display_specs[display_index]);
				ret = display_hw_init(iegd_dev, display_param.width, display_param.height, display_param.port,
									  display_param.pipe, (enum iegd_display_proto)display_param.proto,
									  display_param.refresh);
				if (ret) {
					ERR("iegd: Display%u initialization failed: %d\n", display_index, ret);
				} else {
					initialized_displays++;
				}
			}
			if (!initialized_displays) {
				ERR("iegd: no displayN entries initialized successfully\n");
				return ret ? ret : -EINVAL;
			}
		} else {
			ret = display_hw_init(iegd_dev, iegd_width, iegd_height, iegd_port, iegd_pipe,
								  (enum iegd_display_proto)iegd_proto, iegd_refresh);
			if (ret) {
				ERR("iegd: Display initialization failed: %d\n", ret);
				ERR("iegd: Continuing without display - driver will still load\n");
			}
		}
	}

	ret = IEGD_RENDER_DEVICE_INIT(iegd_dev);
	if (ret) {
		return ret;
	}

	atomic64_set(&iegd_dev->mem_committed_bytes, 0);

	return 0;
}

/**
 * @brief De-Initialize the HAL device management subsystem.
 *
 * The teardown steps do not report failures, so this cannot fail.
 *
 * @return 0 always.
 */
s32 device_deinit(struct iegd_device *iegd_dev)
{
	DBG("HAL: Device management deinit\n");
	IEGD_RENDER_DEVICE_FINI(iegd_dev);

	/* Cleanup display hardware */
	display_hw_cleanup(iegd_dev);
	display_power_fini(iegd_dev);

	return 0;
}
