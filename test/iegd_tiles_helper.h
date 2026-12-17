/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Tiling geometry helpers for userspace tests.
 * Provides offset calculations, stride/size computation, and pixel
 * accessors for linear, X-tile, and Tile-4 (Tile-64) buffer layouts.
 */

#ifndef IEGD_TILES_HELPER_H
#define IEGD_TILES_HELPER_H

#include <stdint.h>
#include <iegd_ioctl.h>

#define BYTES_PER_PIXEL 4

/* ── Tile-4 geometry ─────────────────────────────────────────────────── */

#define TILE4_WIDTH_B 128
#define TILE4_HEIGHT 32
#define TILE4_SIZE 4096
#define SUBTILE_WIDTH_B 16
#define SUBTILE_HEIGHT 4
#define SUBTILE_SIZE 64
#define STILE_HEIGHT 128

/* ── X-tile geometry ─────────────────────────────────────────────────── */

#define XTILE_WIDTH_B 512
#define XTILE_HEIGHT 8

/* ── Tile-Y geometry ─────────────────────────────────────────────────── */

#define TILEY_WIDTH_B 128
#define TILEY_HEIGHT 32

/* ── Size helpers ────────────────────────────────────────────────────── */

/**
 * @brief Compute the Tile-64 aligned buffer size.
 * Height is rounded up to STILE_HEIGHT (128-row super-tile boundary).
 */
static inline uint32_t tile64_size(uint32_t stride, uint32_t height)
{
	return ((height + STILE_HEIGHT - 1) / STILE_HEIGHT) * stride * STILE_HEIGHT;
}

/**
 * @brief Round up to the next power of two.
 */
static inline uint32_t next_pow2(uint32_t v)
{
	v--;
	v |= v >> 1;
	v |= v >> 2;
	v |= v >> 4;
	v |= v >> 8;
	v |= v >> 16;
	return v + 1;
}

/* ── Subtile swizzle table ───────────────────────────────────────────── */

/*
 * Tile-4 subtile remapping table (from bspec / IGT).
 * Within each 4KB tile, the 64 subtiles (8 cols × 8 rows) are stored
 * in a swizzled order rather than naive row-major.
 */
static const uint8_t tile4_subtile_map[64] = {
	0,	1,	2,	3,	8,	9,	10, 11, 4,	5,	6,	7,	12, 13, 14, 15, 16, 17, 18, 19, 24, 25,
	26, 27, 20, 21, 22, 23, 28, 29, 30, 31, 32, 33, 34, 35, 40, 41, 42, 43, 36, 37, 38, 39,
	44, 45, 46, 47, 48, 49, 50, 51, 56, 57, 58, 59, 52, 53, 54, 55, 60, 61, 62, 63,
};

/* ── Offset functions ────────────────────────────────────────────────── */

/**
 * @brief Byte offset for pixel (x, y) in a Tile-4 (Tile-64) buffer.
 *
 * Tile-64: 64KB super-tiles (512B × 128 rows), each a 4×4 grid of
 * 4KB sub-tiles (128B × 32 rows) with a subtile swizzle inside.
 */
static inline uint32_t tile4_offset(uint32_t x, uint32_t y, uint32_t stride)
{
	uint32_t byte_x = x * BYTES_PER_PIXEL;

	uint32_t stile_col = byte_x / 512;
	uint32_t stile_row = y / 128;
	uint32_t stile_base = stile_row * stride * 128 + stile_col * 65536;

	uint32_t local_x = byte_x % 512;
	uint32_t local_y = y % 128;
	uint32_t sub_col = local_x / TILE4_WIDTH_B;
	uint32_t sub_row = local_y / TILE4_HEIGHT;
	uint32_t sub_base = (sub_row * 4 + sub_col) * TILE4_SIZE;

	uint32_t tile_x = byte_x % TILE4_WIDTH_B;
	uint32_t tile_y = y % TILE4_HEIGHT;
	uint32_t subtile_num = (tile_y / SUBTILE_HEIGHT) * 8 + (tile_x / SUBTILE_WIDTH_B);
	uint32_t new_subtile = tile4_subtile_map[subtile_num];

	return stile_base + sub_base + new_subtile * SUBTILE_SIZE + (tile_y % SUBTILE_HEIGHT) * SUBTILE_WIDTH_B +
		   (tile_x % SUBTILE_WIDTH_B);
}

/**
 * @brief Byte offset for pixel (x, y) in an X-tile buffer.
 *
 * X-tile: 512B wide × 8 rows = 4KB tiles, laid out left→right, top→bottom.
 */
static inline uint32_t xtile_offset(uint32_t x, uint32_t y, uint32_t stride)
{
	uint32_t byte_x = x * BYTES_PER_PIXEL;
	uint32_t tile_row = y / XTILE_HEIGHT;
	uint32_t tile_col = byte_x / XTILE_WIDTH_B;
	uint32_t tile_base = tile_row * stride * XTILE_HEIGHT + tile_col * (XTILE_WIDTH_B * XTILE_HEIGHT);
	uint32_t local_y = y % XTILE_HEIGHT;
	uint32_t local_x = byte_x % XTILE_WIDTH_B;
	return tile_base + local_y * XTILE_WIDTH_B + local_x;
}

/**
 * @brief Byte offset for pixel (x, y) in a Tile-Y (Y-major) buffer.
 *
 * Tile-Y: 128B wide x 32 rows = 4KB tiles laid out left->right, top->bottom.
 * Within a tile the layout is column-major in 16-byte columns: each 16B-wide
 * column stores all 32 rows before the next column.
 */
static inline uint32_t tiley_offset(uint32_t x, uint32_t y, uint32_t stride)
{
	uint32_t byte_x = x * BYTES_PER_PIXEL;
	uint32_t tile_row = y / TILEY_HEIGHT;
	uint32_t tile_col = byte_x / TILEY_WIDTH_B;
	uint32_t tile_base = (tile_row * stride * TILEY_HEIGHT) + (tile_col * (TILEY_WIDTH_B * TILEY_HEIGHT));
	uint32_t tx = byte_x % TILEY_WIDTH_B;
	uint32_t ty = y % TILEY_HEIGHT;
	return tile_base + ((tx / 16) * (16 * TILEY_HEIGHT)) + (ty * 16) + (tx % 16);
}

/* ── Pixel accessors ─────────────────────────────────────────────────── */

/**
 * @brief Write a pixel using the appropriate tiling offset function.
 * @param tiling IEGD_TILING_LINEAR, IEGD_TILING_X, or IEGD_TILING_4
 */
static inline void put_pixel(void *map, uint32_t x, uint32_t y, uint32_t stride, uint32_t tiling, uint32_t color)
{
	uint32_t off;

	switch (tiling) {
	case IEGD_TILING_X:
		off = xtile_offset(x, y, stride);
		break;
	case IEGD_TILING_4:
		off = tile4_offset(x, y, stride);
		break;
	case IEGD_TILING_Y:
		off = tiley_offset(x, y, stride);
		break;
	default: /* linear */
		off = y * stride + x * BYTES_PER_PIXEL;
		break;
	}
	*(uint32_t *)((uint8_t *)map + off) = color;
}

/**
 * @brief Read a pixel using the appropriate tiling offset function.
 * @param tiling IEGD_TILING_LINEAR, IEGD_TILING_X, or IEGD_TILING_4
 */
static inline uint32_t get_pixel(const void *map, uint32_t x, uint32_t y, uint32_t stride, uint32_t tiling)
{
	uint32_t off;

	switch (tiling) {
	case IEGD_TILING_X:
		off = xtile_offset(x, y, stride);
		break;
	case IEGD_TILING_4:
		off = tile4_offset(x, y, stride);
		break;
	case IEGD_TILING_Y:
		off = tiley_offset(x, y, stride);
		break;
	default: /* linear */
		off = y * stride + x * BYTES_PER_PIXEL;
		break;
	}
	return *(const uint32_t *)((const uint8_t *)map + off);
}

/* ── Stride / size computation ───────────────────────────────────────── */

/**
 * @brief Compute stride for a given tiling mode.
 *
 * Linear:  64-byte aligned
 * X-tile:  512-byte aligned, minimum 8 tiles (4096B)
 * Tile-4:  128-byte aligned, rounded to POT, minimum 8 tiles (1024B)
 */
static inline uint32_t compute_stride(uint32_t width, uint32_t tiling)
{
	uint32_t raw = width * BYTES_PER_PIXEL;

	switch (tiling) {
	case IEGD_TILING_X: {
		uint32_t s = (raw + XTILE_WIDTH_B - 1) & ~(XTILE_WIDTH_B - 1);
		if (s < XTILE_WIDTH_B * 8) {
			s = XTILE_WIDTH_B * 8;
		}
		return s;
	}
	case IEGD_TILING_4: {
		uint32_t s = (raw + TILE4_WIDTH_B - 1) & ~(TILE4_WIDTH_B - 1);
		s = next_pow2(s);
		if (s < TILE4_WIDTH_B * 8) {
			s = TILE4_WIDTH_B * 8;
		}
		return s;
	}
	case IEGD_TILING_Y:
		/* Y-tile pitch must be a multiple of the 128-byte tile width. */
		return (raw + TILEY_WIDTH_B - 1) & ~(TILEY_WIDTH_B - 1);
	default: /* linear */
		return (raw + 63) & ~63u;
	}
}

/**
 * @brief Compute buffer size for a given tiling mode and stride.
 */
static inline uint32_t compute_buf_size(uint32_t stride, uint32_t height, uint32_t tiling)
{
	switch (tiling) {
	case IEGD_TILING_X: {
		uint32_t aligned_h = (height + XTILE_HEIGHT - 1) & ~(XTILE_HEIGHT - 1);
		return stride * aligned_h;
	}
	case IEGD_TILING_4:
		return tile64_size(stride, height);
	case IEGD_TILING_Y: {
		uint32_t aligned_h = (height + TILEY_HEIGHT - 1) & ~(TILEY_HEIGHT - 1);
		return stride * aligned_h;
	}
	default:
		return stride * height;
	}
}

/* ── Name helper ─────────────────────────────────────────────────────── */

enum
{
	IEGD_TGL_HIZ_SURFACE_ALIGN_ROWS = 16,
};

static inline uint32_t compute_tgl_hiz_surface_qpitch(uint32_t depth_height)
{
	return (depth_height + IEGD_TGL_HIZ_SURFACE_ALIGN_ROWS - 1) & ~(IEGD_TGL_HIZ_SURFACE_ALIGN_ROWS - 1);
}

static inline uint32_t compute_tgl_hiz_allocation_height(uint32_t depth_height)
{
	return (depth_height + IEGD_TGL_HIZ_SURFACE_ALIGN_ROWS - 1) & ~(IEGD_TGL_HIZ_SURFACE_ALIGN_ROWS - 1);
}

static inline const char *tiling_name(uint32_t tiling)
{
	switch (tiling) {
	case IEGD_TILING_X:
		return "xtile";
	case IEGD_TILING_4:
		return "tile4";
	case IEGD_TILING_Y:
		return "tiley";
	default:
		return "linear";
	}
}

/* ── CPU FPS digit overlay ────────────────────────────────────────────── */

#define FPS_CPU_DIGIT_W 16	 /* glyph width in the sprite sheet  */
#define FPS_CPU_DIGIT_H 16	 /* glyph height in the sprite sheet */
#define FPS_CPU_SCALE 2		 /* display scale factor              */
#define FPS_CPU_MARGIN 8	 /* right/top margin (pixels)         */
#define FPS_CPU_MAX_DIGITS 5 /* max digits (99999 fps)            */

/**
 * @brief Loaded digit sprite sheet for CPU FPS overlay.
 *
 * Holds a flat array of BGRA pixels decoded from the digits16x16 file.
 * Width is expected to be 160 (10 × 16), height 16.
 */
struct fps_digits
{
	uint32_t *pixels; /* BGRA pixel data (malloc'd) */
	int width;		  /* total width (160) */
	int height;		  /* total height (16) */
};

/**
 * @brief Draw FPS digits into a tiled/linear buffer using put_pixel.
 *
 * Renders the integer FPS value at the top-right of the target buffer,
 * scaled by FPS_CPU_SCALE.  Dark pixels (R, G, B all below 32) in the sprite
 * sheet are skipped (luminance-based transparency for JPEG assets).
 *
 * @param map       Target buffer (mmap'd framebuffer or shared GPUVM).
 * @param stride    Target buffer stride in bytes.
 * @param buf_w     Target buffer width in pixels.
 * @param buf_h     Target buffer height in pixels.
 * @param tiling    Target buffer tiling (IEGD_TILING_*).
 * @param digits    Loaded digit sprite sheet.
 * @param fps       FPS value to display (0–99999).
 */
static inline void fps_overlay_cpu(void *map, uint32_t stride, uint32_t buf_w, uint32_t buf_h, uint32_t tiling,
								   const struct fps_digits *digits, uint32_t fps)
{
	if (!digits || !digits->pixels) {
		return;
	}

	/* Validate sprite sheet dimensions before indexing */
	if (digits->width < (int)(10 * FPS_CPU_DIGIT_W) || digits->height < (int)FPS_CPU_DIGIT_H) {
		return;
	}

	uint32_t display_w = FPS_CPU_DIGIT_W * FPS_CPU_SCALE;
	uint32_t display_h = FPS_CPU_DIGIT_H * FPS_CPU_SCALE;

	/* Guard against buffer too small for overlay */
	if (buf_w < FPS_CPU_MARGIN + display_w) {
		return;
	}
	if (buf_h < FPS_CPU_MARGIN + display_h) {
		return;
	}

	/* Decompose FPS into digits (reversed: units first) */
	uint32_t digs[FPS_CPU_MAX_DIGITS];
	int ndigits = 0;
	if (fps == 0) {
		digs[ndigits++] = 0;
	} else {
		uint32_t v = fps;
		while (v && ndigits < FPS_CPU_MAX_DIGITS) {
			digs[ndigits++] = v % 10;
			v /= 10;
		}
	}

	/* Place from right to left at top-right corner */
	uint32_t x0 = buf_w - FPS_CPU_MARGIN - display_w;
	uint32_t y0 = FPS_CPU_MARGIN;

	for (int i = 0; i < ndigits; i++) {
		uint32_t d = digs[i];
		uint32_t src_x0 = d * FPS_CPU_DIGIT_W;

		for (uint32_t dy = 0; dy < display_h; dy++) {
			uint32_t sy = dy / FPS_CPU_SCALE;
			for (uint32_t dx = 0; dx < display_w; dx++) {
				uint32_t sx = src_x0 + dx / FPS_CPU_SCALE;
				uint32_t pixel = digits->pixels[sy * (uint32_t)digits->width + sx];
				/* Skip dark/background pixels (luminance-based transparency
				 * for JPEG sprites that lack an alpha channel) */
				uint32_t r = (pixel >> 16) & 0xFF;
				uint32_t g = (pixel >> 8) & 0xFF;
				uint32_t b = pixel & 0xFF;
				if (r < 32 && g < 32 && b < 32) {
					continue;
				}
				put_pixel(map, x0 + dx, y0 + dy, stride, tiling, pixel);
			}
		}

		if (x0 < display_w + FPS_CPU_MARGIN) {
			break;
		}
		x0 -= display_w;
	}
}

#endif /* IEGD_TILES_HELPER_H */
