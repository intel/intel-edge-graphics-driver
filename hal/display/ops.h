/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display protocol operation table.
 */

#ifndef _DISPLAY_OPS_H_
#define _DISPLAY_OPS_H_

#include "iegd_ioctl.h"

struct display_mode_info;
struct iegd_device;
struct phy_config;

enum display_panel_type
{
	DISPLAY_PANEL_HDMI = 0,
	DISPLAY_PANEL_DP,
};

/**
 * struct display_proto_ops - Per-protocol display bring-up operation table
 * @panel_type: Protocol family handled by this table
 * @validate_mode: Validate a requested mode and optionally return pixel clock
 * @teardown_session: Tear down protocol-specific per-port/per-pipe state
 * @prepare_phy: Populate PHY configuration before link training
 * @prepare_session: Prepare protocol-specific pipe state before enabling
 * @trans_ddi_proto_bits: Encode the DDI protocol bits for the selected link
 * @port_buf_ctl1_width: Encode the port buffer width for the active lane count
 * @prepare_link: Program protocol-specific link state before training
 * @finish_link: Finalize link programming after training; takes the programmed lane count and
 *	updates it to the lane count left programmed in hardware (also on failure)
 * @cleanup_port: Release any protocol-specific per-port resources
 * @wait_sink_sync: Optional sink-sync poll hook used by shared bring-up code
 * @link_teardown: Optional link shutdown hook used by shared teardown code
 * @aux_i2c_xfer: Optional AUX/I2C transfer hook used by EDID reads
 * @prepare_aux: Optional hook that powers the sideband channel before the EDID probe and DDI IO
 * @release_aux: Optional hook that releases what @prepare_aux acquired on bring-up failure
 */
struct display_proto_ops
{
	enum display_panel_type panel_type;
	int (*validate_mode)(const struct display_mode_info *mode, u32 width, u32 height, u32 refresh_rate,
						 u32 *pxl_clk_khz);
	void (*teardown_session)(struct iegd_device *iegd_dev, u8 port, u8 pipe);
	void (*prepare_phy)(struct iegd_device *iegd_dev, struct phy_config *phy_cfg, u32 pxl_clk_khz);
	void (*prepare_session)(u8 pipe);
	u32 (*trans_ddi_proto_bits)(bool hsync_positive, bool vsync_positive);
	int (*port_buf_ctl1_width)(u8 lane_count, u32 *width_bits);
	int (*prepare_link)(struct iegd_device *iegd_dev, u8 port, u8 pipe, u8 lane_count, u32 link_rate_khz);
	int (*finish_link)(struct iegd_device *iegd_dev, u8 port, u8 pipe, u32 pxl_clk_khz, u8 *lane_count);
	void (*cleanup_port)(struct iegd_device *iegd_dev, u8 port, u8 pipe);
	/*
	 * Optional protocol hooks used by shared bring-up/EDID code.  They let
	 * the shared modules drive protocol-specific behaviour without including
	 * the protocol headers, so a disabled protocol's source can be pruned
	 * entirely.  A NULL hook means "not applicable to this protocol".
	 */
	int (*wait_sink_sync)(struct iegd_device *iegd_dev, u8 port, unsigned int timeout_ms);
	void (*link_teardown)(struct iegd_device *iegd_dev, u8 port, u8 pipe);
	int (*aux_i2c_xfer)(struct iegd_device *iegd_dev, u8 port, const u8 *send, int send_bytes, u8 *recv, int recv_size);
	int (*prepare_aux)(struct iegd_device *iegd_dev, u8 port);
	void (*release_aux)(struct iegd_device *iegd_dev, u8 port);
};

/*
 * Per-protocol ops accessors.  Declared here (not in the protocol headers) so
 * shared code can resolve ops without including display_dp.h / display_hdmi.h.
 * Each protocol module provides the strong definition; display_init.c provides
 * a weak NULL-returning fallback for builds where the module is compiled out.
 */
const struct display_proto_ops *display_dp_get_ops(void);
const struct display_proto_ops *display_hdmi_get_ops(void);

#endif /* _DISPLAY_OPS_H_ */
