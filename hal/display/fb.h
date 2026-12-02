/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#ifndef _DISPLAY_FB_H_
#define _DISPLAY_FB_H_

#include "iegd_ioctl.h"

struct iegd_buffer_object;
struct iegd_gpuvm;
struct iegd_device;
struct iegd_file_private;
struct iegd_display_config;

/**
 * enum display_tiling - Framebuffer tiling mode
 * @DISPLAY_TILING_LINEAR: No tiling (stride aligned to 64 bytes)
 * @DISPLAY_TILING_X: Tile-X (512B wide x 8 rows = 4KB per tile)
 * @DISPLAY_TILING_4: Tile-4 (128B wide x 32 rows = 4KB per tile, XE_LPD+)
 * @DISPLAY_TILING_Y: Tile-Y (128B wide x 32 rows = 4KB per tile, Gen12/TGL)
 * @DISPLAY_TILING_MAX: Sentinel value for array bounds validation
 */
enum display_tiling
{
	DISPLAY_TILING_LINEAR = 0,
	DISPLAY_TILING_X,
	DISPLAY_TILING_4,
	DISPLAY_TILING_Y,
	DISPLAY_TILING_MAX
};

/* Ensure kernel enum values match userspace ABI defines (iegd_ioctl.h) */
_Static_assert(DISPLAY_TILING_LINEAR == IEGD_TILING_LINEAR, "DISPLAY_TILING_LINEAR != IEGD_TILING_LINEAR");
_Static_assert(DISPLAY_TILING_X == IEGD_TILING_X, "DISPLAY_TILING_X != IEGD_TILING_X");
_Static_assert(DISPLAY_TILING_4 == IEGD_TILING_4, "DISPLAY_TILING_4 != IEGD_TILING_4");
_Static_assert(DISPLAY_TILING_Y == IEGD_TILING_Y, "DISPLAY_TILING_Y != IEGD_TILING_Y");

/* Stride alignment for linear (no-tile) mode in bytes */
#define DISPLAY_STRIDE_ALIGN_LINEAR 64

/**
 * struct display_tile_info - Tile geometry descriptor for a tiling mode
 * @tile_width_bytes: Tile width in bytes (PLANE_STRIDE divisor for tiled modes)
 * @tile_height: Tile height in scanlines (height alignment unit)
 * @min_tiles: Minimum tile count per DPT row (POT rounding floor, matches Xe)
 */
struct display_tile_info
{
	u32 tile_width_bytes;
	u32 tile_height;
	u32 min_tiles;
};

/**
 * display_tile_infos - Per-tiling-mode geometry lookup table
 *
 * Indexed by enum display_tiling. For linear mode tile_width_bytes is 0
 * (stride uses DISPLAY_STRIDE_ALIGN_LINEAR instead).
 *
 * Note: Tile-4 tile_height is 128 (super-tile height, 512B x 128 rows = 64KB),
 * not the individual 4KB tile height of 32 rows.  The display engine requires
 * height alignment to super-tile boundaries for DPT addressing.
 */
static const struct display_tile_info __maybe_unused display_tile_infos[] = {
	[DISPLAY_TILING_LINEAR] = {0, 1, 0},
	[DISPLAY_TILING_X] = {512, 8, 8},
	[DISPLAY_TILING_4] = {128, 128, 8},
	/* Tile-Y direct scanout (TGL, no DPT): 128B x 32-row tiles, no POT remap. */
	[DISPLAY_TILING_Y] = {128, 32, 1},
};

/**
 * struct display_scanout_conf - Display scanout properties for active mode
 * @width: Active display width in pixels
 * @height: Active display height in pixels (aligned for allocation constraints)
 * @stride: Plane pitch/stride in bytes
 * @format: Pixel format identifier (e.g., XRGB8888)
 * @tiling: Tiling mode expected by current scanout policy
 */
struct display_scanout_conf
{
	u32 width;
	u32 height;
	u32 stride;
	u32 format;
	enum display_tiling tiling;
};

/**
 * display_bind_fb_to_dpt - Allocate a DPT and bind framebuffer pages through it
 * @iegd_dev: IEGD device structure
 * @bo: Framebuffer buffer to bind via DPT
 * @stride: Framebuffer stride in bytes
 * @tiling: Framebuffer tiling mode
 *
 * Allocates a DPT buffer (flat page table), binds it to GGTT, then fills
 * the DPT entries with the framebuffer's DMA page addresses. For Tile-4,
 * remaps DPT entries from GPU super-tile page order to display row-major
 * tile order so that GPU-rendered content displays correctly.
 * Sets buffer->is_tiled = true and buffer->dpt to the DPT buffer.
 * PLANE_SURF should point to the DPT's GGTT address (via BUFFER_GGTT_ADDR).
 *
 * Returns: 0 on success, negative errno on failure (-EINVAL for linear or
 * unsupported tiling, -ENOMEM for allocation, GGTT bind or mapping failure, or
 * the error from the GGTT TLB flush, e.g. -ETIMEDOUT).
 */
int display_bind_fb_to_dpt(struct iegd_device *iegd_dev, struct iegd_buffer_object *bo, u32 stride,
						   enum display_tiling tiling);

/**
 * display_page_flip_check - Validate a requested page flip without side effects
 * @iegd_dev: IEGD device structure
 * @target_port: Display port to flip; caller-resolved
 * @bo: scanout buffer to validate
 *
 * Checks the target, pipe, and compression state without programming display hardware.
 * Caller must hold iegd_dev->display_lock.
 *
 * Returns: 0 when the flip can be submitted, negative error code otherwise
 */
int display_page_flip_check(struct iegd_device *iegd_dev, struct iegd_display_config *target_port,
							struct iegd_buffer_object *bo);
struct iegd_buffer_object *display_page_flip_locked(struct iegd_device *iegd_dev, struct iegd_buffer_object *bo,
													u8 pipe, u64 ggtt_addr);

/**
 * display_page_flip - Program and queue a validated page flip
 * @iegd_dev: IEGD device structure
 * @target_port: Display port to flip; caller-resolved, must be initialized
 * @bo: Scanout buffer with an owned reference
 */
void display_page_flip(struct iegd_device *iegd_dev, struct iegd_display_config *target_port,
					   struct iegd_buffer_object *bo);

/**
 * display_vblank_flip_complete - Complete a queued page flip at vblank time
 * @iegd_dev: IEGD device structure
 * @pipe: pipe index (0=A, 1=B, 2=C)
 *
 * Called from the vblank interrupt handler (interrupt context). If a flip is
 * pending for @pipe, clears the pending flag, increments completed_seq,
 * disables the per-pipe vblank, wakes any userspace threads blocked in
 * IEGD_IOCTL_WAIT_PAGE_FLIP, and queues flip_put_work_fn() to release the
 * displaced prev_fb in process context.
 */
void display_vblank_flip_complete(struct iegd_device *iegd_dev, u8 pipe);

/**
 * display_get_display_info - Query active display geometry without side effects
 * @iegd_dev: IEGD device structure
 * @info: Output structure to populate with width/height/stride/format
 *
 * Pure geometry query - does not allocate framebuffers or create handles.
 * Use this to size a scanout gpuvm before IEGD_IOCTL_ALLOC_GPUVM + IEGD_ALLOC_SCANOUT.
 *
 * Caller must hold iegd_dev->display_lock.
 *
 * Returns: 0 on success, -EINVAL if no active display is initialized.
 */
int display_get_display_info(struct iegd_device *iegd_dev, struct iegd_display_info *info);

/**
 * display_shutdown_scanout - Disable the plane and release parked scanout FBs
 * @iegd_dev: IEGD device structure
 *
 * Called when the scanout owner exits.  Drains any pending flip, arms a
 * PLANE_ENABLE=0 update, waits one vblank for the hardware to stop fetching,
 * then releases the pipe's scanout_fb and prev_fb references.  Pipe,
 * transcoder and PHY remain enabled; a subsequent page-flip re-enables the
 * plane via display_plane_enable_for_frame().  Safe (no-op) when no port is
 * initialized.
 *
 * Bounded runtime: two 50 ms vblank waits worst case.
 *
 * Caller must hold iegd_dev->display_lock.
 */
void display_shutdown_scanout(struct iegd_device *iegd_dev);

#endif /* _DISPLAY_FB_H_ */
