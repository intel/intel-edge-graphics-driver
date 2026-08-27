/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * IEGD Display HAL - Unified Header
 * Consolidated API for display hardware abstraction layer
 */

#ifndef DISPLAY_INIT_H_
#define DISPLAY_INIT_H_

#include "iegd_ioctl.h" /* enum iegd_display_proto */

struct pci_dev;
struct iegd_device;
struct iegd_buffer;
struct display_proto_ops;

/**
 * display_gop_teardown_all - Tear down all GOP-initialized display outputs
 * @iegd_dev: IEGD device structure
 *
 * Blind sweep of all pipes and ports: disables planes, transcoders, DDI
 * buffers, PHYs, DDI power wells, and DBUF.  Must be called once, before any
 * display_hw_init() invocation, so that GOP state or a previous driver instance
 * does not interfere with the driver's display configuration.  Safe to call
 * even if GOP did not initialize a given pipe or port.
 */
void display_gop_teardown_all(struct iegd_device *iegd_dev);

/**
 * display_hw_init - Initialize display hardware
 * @iegd_dev: IEGD device structure
 * @width: Display width in pixels
 * @height: Display height in pixels
 * @port: DDI port (0=A, 1=B, etc.)
 * @pipe: Pipe number (0=A, 1=B, etc.)
 * @proto: display output protocol (IEGD_PROTO_HDMI, IEGD_PROTO_DP, etc.)
 *
 * 5-phase init: Power → PHY/PLL → Pipe/Transcoder → DDI → Pipe/runtime setup
 * For DP: Includes link training between PHY init and DDI enable.
 * Plane programming is prepared from active display properties and first
 * scanout is driven by userspace PAGE_FLIP(handle).
 *
 * Return: 0 on success, negative on failure
 */
int display_hw_init(struct iegd_device *iegd_dev, u32 width, u32 height, u8 port, u8 pipe,
					enum iegd_display_proto proto, u32 preferred_refresh);

/**
 * display_program_plane_surface - Program PLANE_SURF for a pipe
 * @pipe: Pipe number (0=A, 1=B, 2=C)
 * @gpu_addr: GGTT-mapped surface address
 *
 * Writes a surface base address into the plane surface register.
 *
 * Return: 0 on success, negative on failure
 */
int display_program_plane_surface(u8 pipe, u64 gpu_addr);

/**
 * display_hw_cleanup_port - Cleanup a specific display port
 * @iegd_dev: IEGD device
 * @port: Port number
 *
 * Used for individual port de-initialization via ioctl.
 */
void display_hw_cleanup_port(struct iegd_device *iegd_dev, u8 port);

/**
 * display_hw_cleanup - Cleanup all display hardware
 * @iegd_dev: IEGD device
 *
 * Reverses initialization for all ports. Called during driver removal.
 */
void display_hw_cleanup(struct iegd_device *dev);

struct iegd_display_config *display_hw_get_active_port(struct iegd_device *iegd_dev);

/*
 * =============================================================================
 * Power Well Management
 * =============================================================================
 */

/**
 * power_enable_dbuf - Enable Display Buffer (DBUF) power wells
 *
 * Enables the DBUF power wells required for display scanout.
 * For DISPLAY_VER 14 (Wildcat Lake), this enables DBUF_S0.
 *
 * Return: 0 on success, negative error code on failure
 */
int power_enable_dbuf(void);

/**
 * power_disable_dbuf - Disable Display Buffer (DBUF) power wells
 *
 * Disables the DBUF power wells during cleanup.
 */
void power_disable_dbuf(void);

/**
 * power_enable_ddi - Enable DDI power wells
 * @port: DDI port number (0=A, 1=B, etc.)
 *
 * Enables power well for the specified DDI port.
 *
 * Return: 0 on success, negative error code on failure
 */
int power_enable_ddi(u8 port);

/**
 * power_disable_ddi - Disable DDI power wells
 * @port: DDI port number (0=A, 1=B, etc.)
 */
void power_disable_ddi(u8 port);

/*
 * =============================================================================
 * PHY (Physical Layer) Management
 * =============================================================================
 */

#include "display/phy.h"

/*
 * =============================================================================
 * Pipe and Transcoder Management
 * =============================================================================
 */

/**
 * struct pipe_config - Pipe/Transcoder configuration parameters
 * @pipe: Pipe number (0=A, 1=B, etc.)
 * @port: DDI port number (0=A, 1=B, etc.)
 * @width: Horizontal active pixels
 * @height: Vertical active lines
 * @refresh_rate: Refresh rate in Hz (e.g., 60)
 * @is_dp: true for DisplayPort, false for HDMI
 * @mode_info: Pointer to mode timing info (EDID mode if available, otherwise mode table entry)
 */
struct pipe_config
{
	u8 pipe;
	u8 port;
	u32 width;
	u32 height;
	u32 refresh_rate;
	bool is_dp;
	const struct display_mode_info *mode_info;
};

/**
 * struct display_mode_info - Centralized mode timing attributes
 * @width: Horizontal active pixels
 * @height: Vertical active lines
 * @refresh_rate: Refresh rate in Hz
 * @pixel_clock_khz: Pixel clock in kHz
 * @h_front_porch: Horizontal front porch in pixels
 * @h_sync: Horizontal sync pulse width in pixels
 * @h_back_porch: Horizontal back porch in pixels
 * @v_front_porch: Vertical front porch in lines
 * @v_sync: Vertical sync pulse width in lines
 * @v_back_porch: Vertical back porch in lines
 * @hsync_positive: True if H-sync polarity is positive (+), false for negative (-)
 * @vsync_positive: True if V-sync polarity is positive (+), false for negative (-)
 * @is_dp_only: True if this timing is only valid for DP (not HDMI)
 */
struct display_mode_info
{
	u32 width;
	u32 height;
	u32 refresh_rate;
	u32 pixel_clock_khz;
	u32 h_front_porch;
	u32 h_sync;
	u32 h_back_porch;
	u32 v_front_porch;
	u32 v_sync;
	u32 v_back_porch;
	bool hsync_positive;
	bool vsync_positive;
	bool is_dp_only;
};

/**
 * display_find_mode_info - Lookup a supported mode definition
 * @width: Horizontal active pixels
 * @height: Vertical active lines
 * @refresh_rate: Refresh rate in Hz
 * @is_dp: True when the caller is a DP path; false for HDMI. When false,
 *         entries marked is_dp_only are excluded from the search.
 *
 * Return: Pointer to supported mode entry, or NULL if not found
 */
const struct display_mode_info *display_find_mode_info(u32 width, u32 height, u32 refresh_rate, bool is_dp);

struct edid_dtd;
/**
 * edid_dtd_to_mode_info - Convert EDID DTD to display_mode_info
 * @dtd: EDID Detailed Timing Descriptor
 * @mode_out: Output mode_info structure
 * @is_dp: True when the caller is a DP path; false for HDMI.
 *
 * Converts EDID timing to our internal format for direct hardware programming.
 *
 * Return: 0 on success, negative on invalid DTD
 */
int edid_dtd_to_mode_info(const struct edid_dtd *dtd, struct display_mode_info *mode_out, bool is_dp);

/**
 * display_get_htotal - Compute the horizontal total for a given mode
 * @width: Active horizontal pixels
 * @height: Active vertical lines
 * @refresh_rate: Refresh rate in Hz
 *
 * Returns the unique htotal that will be (or was) programmed into
 * TRANS_HTOTAL for this mode.  Use this wherever a consistent htotal
 * is needed (e.g., WM_LINETIME) to avoid diverging from the
 * actual hardware state.
 *
 * Return: horizontal total in pixels
 */
u32 display_get_htotal(u32 width, u32 height, u32 refresh_rate, bool is_dp);

/**
 * setup_pipe_and_transcoder - Configure pipe and transcoder timing
 * @config: Pipe configuration parameters
 *
 * Configures the pipe timing registers (HTOTAL, VTOTAL, etc.) and
 * transcoder timing to match the specified resolution and refresh rate.
 * Enables the pipe and transcoder, and connects transcoder to DDI port.
 *
 * Return: 0 on success, negative error code on failure
 */
int setup_pipe_and_transcoder(const struct pipe_config *config);

/**
 * disable_pipe_and_transcoder - Disable pipe and transcoder
 * @pipe: Pipe number
 *
 * Disables the specified pipe and transcoder during cleanup.
 */
void disable_pipe_and_transcoder(u8 pipe);

/**
 * enable_ddi_buf - Enable the DDI buffer for a port
 * @port: DDI port number
 * @lane_count: Number of lanes (1, 2, or 4)
 * @proto_ops: Active protocol ops (for PORT_BUF_CTL1 width encoding)
 *
 * Protocol-agnostic DDI buffer bring-up.  Exposed so the DP protocol module
 * can bounce the DDI buffer in-place during its link-training retry/fallback
 * sequence (PHY reprogram between attempts requires the buffer to be cycled).
 *
 * Return: 0 on success, negative error code on failure
 */
int enable_ddi_buf(u8 port, u8 lane_count, const struct display_proto_ops *proto_ops);

/**
 * disable_ddi_buf - Disable the DDI buffer for a port
 * @port: DDI port number
 *
 * Clears the DDI buffer enable bit.  Exposed alongside enable_ddi_buf() for the
 * DP module's in-place PHY-bounce retrain sequence.
 */
void disable_ddi_buf(u8 port);

/**
 * display_plane_enable_for_frame - Enable prepared plane on a specific frame
 * @iegd_dev: IEGD device structure
 * @port: DDI port number
 * @gpu_addr: GGTT-mapped surface address to display
 * @is_compressed: true if the BO is flat-CCS compressed (enables display-side
 *                 Render Decompression)
 *
 * Enables the pre-configured plane for @port and programs PLANE_SURF to
 * @gpu_addr. Intended for first-scanout enable on first userspace page-flip.
 *
 * Caller must hold iegd_dev->display_lock.
 *
 * Return: 0 on success, negative error code on failure
 */
int display_plane_enable_for_frame(struct iegd_device *iegd_dev, u8 port, u64 gpu_addr, bool is_compressed);

/**
 * disable_plane - Disable the primary plane on a pipe
 * @pipe: Pipe number
 *
 * Clears PLANE_ENABLE and writes PLANE_SURF=0 to arm the double-buffered
 * commit.  The disable is latched at the next vblank; callers that need to
 * release the currently-scanned FB must wait one vblank after this call
 * before dropping their reference.  Idempotent.
 */
void disable_plane(u8 pipe);

#endif /* DISPLAY_INIT_H_ */
