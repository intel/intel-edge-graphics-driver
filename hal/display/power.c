// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display Power Well Management
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/init.h"
#include "display/power_platform.h"
#include "regs/cmn_display_regs.h"

/**
 * display_power_wait_for_state - Poll for all requested power well state bits
 * @reg: Register address to poll
 * @mask: Bit mask to check
 * @timeout_us: Timeout in microseconds
 *
 * Return: 0 if state bit set within timeout, -ETIMEDOUT otherwise
 */
int display_power_wait_for_state(u32 reg, u32 mask, u32 timeout_us)
{
	u32 val = 0;
	int i = 0;

	/* Poll every 10us, up to timeout */
	for (i = 0; i < timeout_us / 10; i++) {
		hal_read_reg(reg, &val);
		if ((val & mask) == mask) {
			return 0;
		}
		oal_udelay(10);
	}

	ERR("Timeout waiting for power state on reg 0x%x, mask 0x%x (val=0x%x)\n", reg, mask, val);
	return -ETIMEDOUT;
}

/**
 * display_power_wait_for_clear - Poll for power well state bit
 * @reg: Register address to poll
 * @mask: Bit mask to check
 * @timeout_us: Timeout in microseconds
 *
 * Return: 0 if state bit cleared within timeout, -ETIMEDOUT otherwise
 */
int display_power_wait_for_clear(u32 reg, u32 mask, u32 timeout_us)
{
	u32 val = 0;
	int i = 0;

	/* Poll every 10us, up to timeout */
	for (i = 0; i < timeout_us / 10; i++) {
		hal_read_reg(reg, &val);
		if ((val & mask) == 0) {
			return 0;
		}
		oal_udelay(10);
	}

	ERR("Timeout waiting for power state to clear on reg 0x%x, mask 0x%x (val=0x%x)\n", reg, mask, val);
	return -ETIMEDOUT;
}

/**
 * display_power_init - Initialize platform-specific display power
 * @iegd_dev: IEGD device structure
 *
 * Initializes global display power state when required by the platform.
 *
 * Return: 0 on success or when no callback is needed, negative error code on failure.
 */
int display_power_init(struct iegd_device *iegd_dev)
{
	return iegd_dev->platform_desc->display_power_ops->init ? iegd_dev->platform_desc->display_power_ops->init(iegd_dev)
															: 0;
}

/**
 * display_power_fini - Finalize platform-specific display power
 * @iegd_dev: IEGD device structure
 *
 * Releases driver-owned global display power requests after display cleanup.
 */
void display_power_fini(struct iegd_device *iegd_dev)
{
	if (iegd_dev->platform_desc->display_power_ops->fini) {
		iegd_dev->platform_desc->display_power_ops->fini();
	}
}

/**
 * power_enable_dbuf - Enable Display Buffer (DBUF) power wells
 * @iegd_dev: IEGD device structure
 *
 * Enables the DBUF power wells required for display scanout.
 *
 * Return: 0 on success, negative error code on failure
 */
int power_enable_dbuf(struct iegd_device *iegd_dev)
{
	return iegd_dev->platform_desc->display_power_ops->enable_dbuf();
}

/**
 * power_disable_dbuf - Disable Display Buffer (DBUF) power wells
 * @iegd_dev: IEGD device structure
 *
 * Disables the DBUF power wells during cleanup.
 */
void power_disable_dbuf(struct iegd_device *iegd_dev) { iegd_dev->platform_desc->display_power_ops->disable_dbuf(); }

/**
 * power_prepare_ddi - Enable power wells required before PHY initialization
 * @iegd_dev: IEGD device structure
 * @port: DDI port number (0=A, 1=B, etc.)
 * @pipe: Display pipe driving @port
 *
 * Return: 0 if this platform has a preparation step and it succeeded,
 *         -EOPNOTSUPP if the platform does not need a separate step
 */
int power_prepare_ddi(struct iegd_device *iegd_dev, u8 port, u8 pipe)
{
	const struct iegd_display_power_ops *ops = iegd_dev->platform_desc->display_power_ops;

	if (!ops->prepare_ddi) {
		return -EOPNOTSUPP;
	}
	return ops->prepare_ddi(port, pipe);
}

/**
 * power_ddi_io_after_phy - Report whether DDI IO power is enabled after PHY init
 * @iegd_dev: IEGD device structure
 *
 * Platforms with a power_prepare_ddi() step enable DDI IO only after the PHY is
 * initialized, so teardown must release it before the PHY is disabled.
 *
 * Return: true if DDI IO power follows PHY initialization
 */
bool power_ddi_io_after_phy(struct iegd_device *iegd_dev)
{
	return iegd_dev->platform_desc->display_power_ops->prepare_ddi != NULL;
}

/**
 * power_enable_ddi - Enable DDI and pipe power wells
 * @iegd_dev: IEGD device structure
 * @port: DDI port number (0=A, 1=B, etc.)
 * @pipe: Display pipe driving @port
 *
 * Enables the power wells required by the specified DDI port and pipe, or only
 * the DDI IO power after a successful power_prepare_ddi().
 *
 * Return: 0 on success, negative error code on failure
 */
int power_enable_ddi(struct iegd_device *iegd_dev, u8 port, u8 pipe)
{
	return iegd_dev->platform_desc->display_power_ops->enable_ddi(port, pipe);
}

/**
 * power_disable_ddi - Disable DDI and pipe power wells
 * @iegd_dev: IEGD device structure
 * @port: DDI port number (0=A, 1=B, etc.)
 * @pipe: Display pipe that was driving @port
 * @release_shared_wells: Also release wells shared by all display sessions;
 *                        set only when no other display remains active
 *
 * Disables the power wells owned by the specified DDI port and pipe.
 */
void power_disable_ddi(struct iegd_device *iegd_dev, u8 port, u8 pipe, bool release_shared_wells)
{
	iegd_dev->platform_desc->display_power_ops->disable_ddi(port, pipe, release_shared_wells);
}

/**
 * power_disable_all_ddi - Release every DDI and pipe power well
 * @iegd_dev: IEGD device structure
 *
 * Releases the power requests of all DDI ports and pipes, regardless of which
 * pipe drove which port.
 */
void power_disable_all_ddi(struct iegd_device *iegd_dev)
{
	iegd_dev->platform_desc->display_power_ops->disable_all_ddi();
}

/**
 * power_is_pipe_enabled - Check whether a display pipe's registers are powered
 * @iegd_dev: IEGD device structure
 * @pipe: Display pipe number
 *
 * Return: true if the pipe's power well is on or the platform does not
 * report pipe power state, false otherwise.
 */
bool power_is_pipe_enabled(struct iegd_device *iegd_dev, u8 pipe)
{
	const struct iegd_display_power_ops *ops = iegd_dev->platform_desc->display_power_ops;

	return ops->pipe_powered ? ops->pipe_powered(pipe) : true;
}
