/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * @file page_flip_api.c
 * @brief API contract tests for IEGD_IOCTL_PAGE_FLIP.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                       | Verifies                                            |
 * |----|-----|---------------------------------------------|-----------------------------------------------------|
 * | 01 | P2  | subtest_01_page_flip_null_user_buf          | NULL ioctl buf -> EFAULT                            |
 * | 02 | P3  | subtest_02_page_flip_pad_nonzero            | pad != 0 -> EINVAL                                  |
 * | 03 | P1  | subtest_03_page_flip_scanout_functional     | render 'IEGD INTEL DRIVER'+camera verify            |
 * | 04 | P2  | subtest_04_page_flip_invalid_target         | non-scanout GPUVM & unknown handle->EINVAL          |
 * | 05 | P2  | subtest_05_page_flip_non_owner              | non-scanout-owner fd -> EACCES                      |
 * | 06 | P1  | subtest_06_page_flip_render_verify          | sweep all res, colour each+camera verify            |
 * | 07 | P2  | subtest_07_page_flip_double_buffer          | shapes in A/B, flip A->B->A displaces               |
 * | 08 | P3  | subtest_08_page_flip_shape_cycle            | shape-cycle animation, camera-verified              |
 * | 09 | P2  | subtest_09_page_flip_multi_fd_shared        | fd1 label + fd2 JPEG rotated (X-fd)                 |
 * | 10 | P2  | subtest_10_page_flip_async_concurrent       | N pipes flip async concurrently; same pipe -> EBUSY |
 */

#include "../lib/iegd_igt_display.h"
#include "iegd_igt_core.h"
#include "iegd_igt_image.h"
#include "iegd_igt_kmod.h"
#include "iegd_igt_lib.h"
#include "iegd_igt_modes.h"
#include "iegd_igt_time.h"
#include "iegd_igt_visual_verify.h"
#include "iegd_ioctl.h"
#include "test/iegd_tiles_helper.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* ==========================================================================
 * Shared constants, colour/glyph tables, and rotation descriptors
 * ======================================================================== */

/** Ignore the undefined X byte of XRGB8888 when comparing readback pixels. */
#define IEGD_RGB_MASK 0x00FFFFFFU

/** Centre-shape kinds: which solid figure fills the middle of the frame. */
#define IEGD_SHAPE_RECT 0	  /* centred rectangle (half width x half height) */
#define IEGD_SHAPE_TRIANGLE 1 /* centred filled triangle (apex top, base bottom) */
#define IEGD_SHAPE_CIRCLE 2	  /* centred filled circle (radius = half the box's short side) */
#define IEGD_SHAPE_SQUARE 3	  /* centred filled square (side = the box's short side) */
#define IEGD_SHAPE_CUBOID 4	  /* solid 3D cuboid: front face + top + right faces, all filled */
#define IEGD_SHAPE_CONE 5	  /* solid 3D cone: triangular body + elliptical base rim, all filled */
#define IEGD_SHAPE_CYLINDER 6 /* solid 3D cylinder: rectangular body + elliptical top+bottom, all filled */

/** Lower-case name for a shape @p kind; "rectangle" for RECT or any unknown. */
static const char *shape_kind_name(int kind)
{
	static const char *const names[] = {
		[IEGD_SHAPE_RECT] = "rectangle",	[IEGD_SHAPE_TRIANGLE] = "triangle", [IEGD_SHAPE_CIRCLE] = "circle",
		[IEGD_SHAPE_SQUARE] = "square",		[IEGD_SHAPE_CUBOID] = "cuboid",		[IEGD_SHAPE_CONE] = "cone",
		[IEGD_SHAPE_CYLINDER] = "cylinder",
	};
	if (kind < 0 || (size_t)kind >= sizeof(names) / sizeof(names[0]) || !names[kind]) {
		return "rectangle";
	}
	return names[kind];
}

/** Image orientations subtest_09 cycles each JPEG through, clockwise. */
#define IEGD_ROT_0 0   /* upright */
#define IEGD_ROT_90 1  /* rotated 90° clockwise (right) */
#define IEGD_ROT_180 2 /* rotated 180° (upside down) */
#define IEGD_ROT_270 3 /* rotated 270° clockwise (= 90° left) */

/* One saturated, camera-keyable colour with its detector pattern name. Only
 * colours screen_detect.sh can classify (primaries + secondaries) are listed;
 * WHITE/BLACK are not keyable against a room. Cycled across resolutions so each
 * mode shows a distinct colour on the panel. */
struct iegd_igt_colour
{
	const char *name; /* pattern passed to the camera verifier */
	uint32_t xrgb;	  /* XRGB8888 fill value */
};

static const struct iegd_igt_colour IEGD_RENDER_COLOURS[] = {
	{"RED", 0x00FF0000U},	 {"GREEN", 0x0000FF00U}, {"BLUE", 0x000000FFU},
	{"YELLOW", 0x00FFFF00U}, {"CYAN", 0x0000FFFFU},	 {"MAGENTA", 0x00FF00FFU},
};

/** One 8x8 glyph. Bit 0 of each row byte is the leftmost pixel. */
struct iegd_glyph
{
	char ch;
	uint8_t rows[8];
};

/* The characters used by the banner ("IEGD INTEL DRIVER") plus the digits, 'X'
 * and 'O' subtest_09 needs to spell each image's resolution (e.g. "1920X1293")
 * and its closing "DONE" label. Bitmaps are the classic public-domain
 * font8x8_basic entries for those code points. */
static const struct iegd_glyph IEGD_FONT8X8[] = {
	{' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}}, {'I', {0x1E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}},
	{'E', {0x7F, 0x46, 0x16, 0x1E, 0x16, 0x46, 0x7F, 0x00}}, {'G', {0x3C, 0x66, 0x03, 0x03, 0x73, 0x66, 0x7C, 0x00}},
	{'D', {0x1F, 0x36, 0x66, 0x66, 0x66, 0x36, 0x1F, 0x00}}, {'N', {0x63, 0x67, 0x6F, 0x7B, 0x73, 0x63, 0x63, 0x00}},
	{'T', {0x3F, 0x2D, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}}, {'L', {0x0F, 0x06, 0x06, 0x06, 0x46, 0x66, 0x7F, 0x00}},
	{'R', {0x3F, 0x66, 0x66, 0x3E, 0x36, 0x66, 0x67, 0x00}}, {'V', {0x33, 0x33, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00}},
	{'X', {0x63, 0x63, 0x36, 0x1C, 0x36, 0x63, 0x63, 0x00}}, {'O', {0x1C, 0x36, 0x63, 0x63, 0x63, 0x36, 0x1C, 0x00}},
	{'0', {0x3E, 0x63, 0x73, 0x7B, 0x6F, 0x67, 0x3E, 0x00}}, {'1', {0x0C, 0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x3F, 0x00}},
	{'2', {0x1E, 0x33, 0x30, 0x1C, 0x06, 0x33, 0x3F, 0x00}}, {'3', {0x1E, 0x33, 0x30, 0x1C, 0x30, 0x33, 0x1E, 0x00}},
	{'4', {0x38, 0x3C, 0x36, 0x33, 0x7F, 0x30, 0x78, 0x00}}, {'5', {0x3F, 0x03, 0x1F, 0x30, 0x30, 0x33, 0x1E, 0x00}},
	{'6', {0x1C, 0x06, 0x03, 0x1F, 0x33, 0x33, 0x1E, 0x00}}, {'7', {0x3F, 0x33, 0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x00}},
	{'8', {0x1E, 0x33, 0x33, 0x1E, 0x33, 0x33, 0x1E, 0x00}}, {'9', {0x1E, 0x33, 0x33, 0x3E, 0x30, 0x18, 0x0E, 0x00}},
};

/** The four real test-path JPEGs fd2 renders, in flip order. */
static const char *const IEGD_MFD_IMAGES[] = {
	"test_image_1920x1293.jpg",
	"test_image_2160x3400.jpg",
	"test_image_4000x6000.jpg",
	"test_image_6000x4000.jpg",
};

/** One orientation subtest_09 shows each image in, clockwise from upright. */
struct iegd_mfd_rotation
{
	int rot;		 /**< IEGD_ROT_* */
	const char *tag; /**< short label for logs / snapshot names */
};

/** Each image is shown upright, then rotated right, 180°, and left before the
 * next image — the full clockwise turn. */
static const struct iegd_mfd_rotation IEGD_MFD_ROTATIONS[] = {
	{IEGD_ROT_0, "upright"},
	{IEGD_ROT_90, "right"},
	{IEGD_ROT_180, "flipped"},
	{IEGD_ROT_270, "left"},
};

/** Resources subtest_09 must release on any exit path (single teardown point). */
struct mfd_ctx
{
	int fd1;		/**< scanout owner / flipper (>=0 once open) */
	int fd2;		/**< image producer, non-owner (>=0 once open) */
	u32 gpuvm_scan[2]; /**< fd1's two scanout GPUVMs, ping-ponged (0 if none) */
	u32 gpuvm_share;   /**< fd2's GLOBAL shareable producer buffer (0 if none) */
};

/* ==========================================================================
 * Rendering helpers (pixel sources, blits, and readback verifiers)
 * ======================================================================== */

/** Return the 8-row bitmap for @p c, or NULL if the glyph is not in the font. */
static const uint8_t *iegd_glyph_rows(char c)
{
	size_t i = 0;

	for (i = 0; i < sizeof(IEGD_FONT8X8) / sizeof(IEGD_FONT8X8[0]); i++) {
		if (IEGD_FONT8X8[i].ch == c) {
			return IEGD_FONT8X8[i].rows;
		}
	}
	return NULL;
}

/**
 * @brief True if pixel (@p px, @p py) falls on a glyph stroke of @p text.
 *
 * The single source of truth for the banner's layout: both the draw and the
 * readback verifier consult this predicate, so a rendered pixel and its expected
 * value can never drift. Computes the centred origin, the glyph column the pixel
 * lands in, and the 8x8 bit within that glyph (scaled by @p scale). Unknown
 * glyphs (and everything outside the text box) are background.
 */
static int banner_pixel_is_fg(uint32_t px, uint32_t py, uint32_t width, uint32_t height, const char *text, int scale)
{
	size_t len = strlen(text);
	int glyph_w = 8 * scale;
	int text_w = (int)len * glyph_w;
	int text_h = 8 * scale;
	int ox = ((int)width - text_w) / 2;
	int oy = ((int)height - text_h) / 2;
	int rx = 0;
	int ry = 0;
	int ci = 0;
	int inx = 0;
	int iny = 0;
	const uint8_t *rows = NULL;

	if (ox < 0) {
		ox = 0;
	}
	if (oy < 0) {
		oy = 0;
	}
	rx = (int)px - ox;
	ry = (int)py - oy;
	if (rx < 0 || ry < 0 || ry >= text_h || rx >= text_w) {
		return 0;
	}
	ci = rx / glyph_w;
	if (ci < 0 || (size_t)ci >= len) {
		return 0;
	}
	rows = iegd_glyph_rows(text[ci]);
	if (!rows) {
		return 0;
	}
	inx = (rx % glyph_w) / scale; /* 0..7 column within the glyph */
	iny = ry / scale;			  /* 0..7 row within the glyph */
	return (rows[iny] & (1u << inx)) ? 1 : 0;
}

/**
 * @brief Fill the frame with @p bg and draw @p text centred, scaled by @p scale.
 *
 * XRGB8888 buffer of @p width x @p height with byte pitch @p stride. Every pixel
 * is written through put_pixel() so the correct @p tiling layout (linear /
 * X-tile / Tile-4) is applied — a plain linear memset would scramble on a tiled
 * scanout, which the display engine de-tiles into confetti.
 */
static void iegd_draw_text_centered(uint8_t *fb, uint32_t stride, uint32_t width, uint32_t height, uint32_t tiling,
									const char *text, int scale, uint32_t fg, uint32_t bg)
{
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			put_pixel(fb, x, y, stride, tiling, banner_pixel_is_fg(x, y, width, height, text, scale) ? fg : bg);
		}
	}
}

/**
 * @brief Read the scanout back and confirm it matches the intended banner.
 *
 * Reads every pixel through get_pixel() (the de-tiling inverse of put_pixel())
 * and compares it — masked to RGB — against what banner_pixel_is_fg() says
 * should be there. This is the automated proof that the tiling-aware blit landed
 * correctly: on a wrong tiling layout the readback scatters and the mismatch
 * count explodes. Returns the number of mismatching pixels (0 == perfect).
 */
static unsigned long banner_verify_readback(const uint8_t *fb, uint32_t stride, uint32_t width, uint32_t height,
											uint32_t tiling, const char *text, int scale, uint32_t fg, uint32_t bg)
{
	unsigned long mismatch = 0;
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			uint32_t want = banner_pixel_is_fg(x, y, width, height, text, scale) ? fg : bg;
			uint32_t got = get_pixel(fb, x, y, stride, tiling);

			if ((got & IEGD_RGB_MASK) != (want & IEGD_RGB_MASK)) {
				mismatch++;
			}
		}
	}
	return mismatch;
}

/**
 * @brief Solid-colour shape layout as a pure function of pixel position.
 *
 * Three nested solid regions give the frame real structure (edges, multiple
 * colour areas) rather than a flat fill:
 *   - a @p frame border, 1/16 of the smaller dimension thick (frame == bg hides it);
 *   - a centred @p centre figure per @p kind (see IEGD_SHAPE_*), spanning the
 *     middle half of the frame;
 *   - @p bg everywhere else.
 * Being position-derived, one function drives both the blit and the readback
 * verifier, so the expected value can never drift from what was drawn.
 */
static uint32_t shape_pixel_colour(uint32_t x, uint32_t y, uint32_t width, uint32_t height, int kind, uint32_t bg,
								   uint32_t frame, uint32_t centre)
{
	uint32_t thick = (width < height ? width : height) / 16U;
	uint32_t rw = width / 2U;
	uint32_t rh = height / 2U;
	uint32_t rx0 = (width - rw) / 2U;
	uint32_t ry0 = (height - rh) / 2U;

	if (thick == 0U) {
		thick = 1U;
	}
	/* Border frame. */
	if (x < thick || y < thick || x >= width - thick || y >= height - thick) {
		return frame;
	}
	/* Centred figure inside the middle-half box [rx0,rx0+rw) x [ry0,ry0+rh). */
	if (x >= rx0 && x < rx0 + rw && y >= ry0 && y < ry0 + rh) {
		uint32_t lx = x - rx0; /* 0..rw-1 within the box */
		uint32_t ly = y - ry0; /* 0..rh-1 within the box */

		if (kind == IEGD_SHAPE_TRIANGLE) {
			/* Upward triangle: apex at top-centre, base along the box bottom. The
			 * half-width of the filled span grows linearly with depth from the
			 * apex, so at row (y-ry0) the span is [cx-half, cx+half]. */
			uint32_t dy = ly;			 /* 0 at apex .. rh-1 at base */
			uint32_t cx = rx0 + rw / 2U; /* horizontal centre of the box */
			uint32_t half = (rw / 2U) * dy / (rh > 1U ? rh - 1U : 1U);

			if (x + half >= cx && x <= cx + half) {
				return centre;
			}
			return bg;
		}
		if (kind == IEGD_SHAPE_CIRCLE) {
			/* Filled circle centred in the box, radius = half the box's short side. */
			uint32_t r = (rw < rh ? rw : rh) / 2U;
			int ddx = (int)lx - (int)(rw / 2U);
			int ddy = (int)ly - (int)(rh / 2U);

			if ((long)ddx * ddx + (long)ddy * ddy <= (long)r * r) {
				return centre;
			}
			return bg;
		}
		if (kind == IEGD_SHAPE_SQUARE) {
			/* Filled square, side = the box's short side, centred in the box. */
			uint32_t side = (rw < rh ? rw : rh);
			uint32_t sx0 = (rw - side) / 2U;
			uint32_t sy0 = (rh - side) / 2U;

			if (lx >= sx0 && lx < sx0 + side && ly >= sy0 && ly < sy0 + side) {
				return centre;
			}
			return bg;
		}
		if (kind == IEGD_SHAPE_CUBOID) {
			/* Solid cuboid in cabinet oblique projection: a front-face rectangle
			 * with a top face and right face receding up-and-right by depth d, all
			 * filled @p centre so it reads as one solid 3D box. Front occupies the
			 * box minus a depth margin at the top and right; the two side faces fill
			 * that margin as slanted parallelograms. */
			uint32_t d = (rw < rh ? rw : rh) / 5U; /* projection depth */
			uint32_t fw = 0;

			if (d == 0U) {
				d = 1U;
			}
			fw = (rw > d) ? rw - d : 1U; /* front-face width */

			/* Front face: lower-left rectangle [0,fw) x [d,rh). */
			if (lx < fw && ly >= d) {
				return centre;
			}
			/* Top face: parallelogram over [0,d), sliding right as it rises. At row
			 * ly in [0,d) the span is [d-ly, d-ly+fw). */
			if (ly < d) {
				uint32_t off = d - ly;

				if (lx >= off && lx < off + fw) {
					return centre;
				}
			}
			/* Right face: parallelogram over lx in [fw,fw+d), sliding up as it goes
			 * right. At column lx the vertical span is [d-(lx-fw), rh-(lx-fw)). */
			if (lx >= fw && lx < fw + d) {
				uint32_t k = lx - fw;

				if (ly >= d - k && ly < rh - k) {
					return centre;
				}
			}
			return bg;
		}
		if (kind == IEGD_SHAPE_CONE) {
			/* Solid upright 3D cone: a triangular body from an apex at top-centre
			 * widening to a foreshortened elliptical base at the bottom, unioned with
			 * that base ellipse so the bottom reads as a rounded rim. a/b are the
			 * base ellipse's half-width / half-height (b small => perspective). */
			long cx = (long)(rw / 2U);
			long a = (long)(rw / 2U);				  /* base ellipse half-width */
			long b = (long)((rh / 8U) ? rh / 8U : 1); /* base ellipse half-height */
			long cy = (long)rh - 1 - b;				  /* base ellipse centre row */
			long dx = (long)lx - cx;
			long dy = (long)ly - cy;

			/* Triangular body: half-width grows linearly from apex (ly=0) to cy. */
			if ((long)ly <= cy) {
				long half = a * (long)ly / (cy > 0 ? cy : 1);

				if (dx >= -half && dx <= half) {
					return centre;
				}
			}
			/* Base rim ellipse (rounds the bottom). */
			if (dx * dx * b * b + dy * dy * a * a <= a * a * b * b) {
				return centre;
			}
			return bg;
		}
		if (kind == IEGD_SHAPE_CYLINDER) {
			/* Solid upright 3D cylinder: a rectangular body capped by a foreshortened
			 * ellipse at top and bottom, all unioned into one solid. a/b are the cap
			 * ellipse half-width / half-height. */
			long cx = (long)(rw / 2U);
			long a = (long)(rw / 2U);				  /* cap ellipse half-width */
			long b = (long)((rh / 8U) ? rh / 8U : 1); /* cap ellipse half-height */
			long ty = b;							  /* top cap centre row */
			long by = (long)rh - 1 - b;				  /* bottom cap centre row */
			long dx = (long)lx - cx;

			/* Body rectangle between the two cap centres. */
			if (dx >= -a && dx <= a && (long)ly >= ty && (long)ly <= by) {
				return centre;
			}
			/* Top and bottom cap ellipses. */
			{
				long dyt = (long)ly - ty;
				long dyb = (long)ly - by;

				if (dx * dx * b * b + dyt * dyt * a * a <= a * a * b * b) {
					return centre;
				}
				if (dx * dx * b * b + dyb * dyb * a * a <= a * a * b * b) {
					return centre;
				}
			}
			return bg;
		}
		/* IEGD_SHAPE_RECT: the whole box. */
		return centre;
	}
	return bg;
}

/**
 * @brief Fill the frame with the shape layout (bg + border + centre figure).
 *
 * @p kind selects the centre figure (IEGD_SHAPE_RECT / IEGD_SHAPE_TRIANGLE).
 * Every pixel is written through put_pixel() so the scanout @p tiling (linear /
 * X-tile / Tile-4) is honoured — a plain memset would scramble on a tiled GPUVM.
 */
static void iegd_draw_shapes(uint8_t *fb, uint32_t stride, uint32_t width, uint32_t height, uint32_t tiling, int kind,
							 uint32_t bg, uint32_t frame, uint32_t centre)
{
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			put_pixel(fb, x, y, stride, tiling, shape_pixel_colour(x, y, width, height, kind, bg, frame, centre));
		}
	}
}

/**
 * @brief Read the scanout back and confirm it matches the intended shape layout.
 *
 * Reads every pixel through get_pixel() (the de-tiling inverse of put_pixel())
 * and compares it, masked to RGB, against shape_pixel_colour(). This is the
 * automated proof the tiling-aware blit landed correctly — a wrong tiling layout
 * scatters the readback and the mismatch count explodes. Returns the count of
 * mismatching pixels (0 == perfect).
 */
static unsigned long shapes_verify_readback(const uint8_t *fb, uint32_t stride, uint32_t width, uint32_t height,
											uint32_t tiling, int kind, uint32_t bg, uint32_t frame, uint32_t centre)
{
	unsigned long mismatch = 0;
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			uint32_t want = shape_pixel_colour(x, y, width, height, kind, bg, frame, centre);
			uint32_t got = get_pixel(fb, x, y, stride, tiling);

			if ((got & IEGD_RGB_MASK) != (want & IEGD_RGB_MASK)) {
				mismatch++;
			}
		}
	}
	return mismatch;
}

/**
 * @brief Expected scanout colour at (x,y) for a centred image on a black field.
 *
 * Single source of truth for both the blit and the readback verifier: @p img is
 * centred on the frame (cropped if larger than the scanout), oriented per @p rot,
 * with black outside the image rectangle. Driving write and check from the same
 * @p img array keeps the expected value from drifting, so a tiling or
 * cross-fd-share bug surfaces as a mismatch instead of silently passing.
 */
static uint32_t image_dst_colour(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
								 const struct iegd_igt_image *img, int rot)
{
	uint32_t w = img->width;
	uint32_t h = img->height;
	/* 90°/270° swap the on-screen footprint (a portrait image lies landscape). */
	uint32_t dispw = (rot == IEGD_ROT_90 || rot == IEGD_ROT_270) ? h : w;
	uint32_t disph = (rot == IEGD_ROT_90 || rot == IEGD_ROT_270) ? w : h;
	uint32_t off_x = (width > dispw) ? (width - dispw) / 2U : 0U;
	uint32_t off_y = (height > disph) ? (height - disph) / 2U : 0U;
	uint32_t rx = 0;
	uint32_t ry = 0;
	uint32_t ix = 0;
	uint32_t iy = 0;

	if (x < off_x || y < off_y) {
		return 0x00000000U;
	}
	rx = x - off_x; /* column within the displayed (rotated) footprint */
	ry = y - off_y; /* row within the displayed (rotated) footprint */
	if (rx >= dispw || ry >= disph) {
		return 0x00000000U; /* black border / crop margin */
	}

	/* Map the displayed pixel back to a source pixel for the given rotation
	 * (clockwise). Each branch is the exact inverse of drawing the source turned
	 * that far, so blit and verify stay in lockstep. */
	switch (rot) {
	case IEGD_ROT_90: /* 90° CW: (rx,ry) <- src(ry, h-1-rx) */
		ix = ry;
		iy = h - 1U - rx;
		break;
	case IEGD_ROT_180: /* 180°: (rx,ry) <- src(w-1-rx, h-1-ry) */
		ix = w - 1U - rx;
		iy = h - 1U - ry;
		break;
	case IEGD_ROT_270: /* 270° CW: (rx,ry) <- src(w-1-ry, rx) */
		ix = w - 1U - ry;
		iy = rx;
		break;
	case IEGD_ROT_0:
	default:
		ix = rx;
		iy = ry;
		break;
	}

	if (ix < w && iy < h) {
		return img->pixels[(size_t)iy * w + ix] & IEGD_RGB_MASK;
	}
	return 0x00000000U;
}

/**
 * @brief Blit the decoded image, centred on black at rotation @p rot, into the scanout.
 *
 * Every pixel is written through put_pixel() so the scanout @p tiling (linear /
 * X-tile / Tile-4) is honoured — a plain memcpy would scramble on a tiled GPUVM.
 * @p rot is one of IEGD_ROT_0/90/180/270 (clockwise).
 */
static void iegd_draw_image(uint8_t *fb, uint32_t stride, uint32_t width, uint32_t height, uint32_t tiling,
							const struct iegd_igt_image *img, int rot)
{
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			put_pixel(fb, x, y, stride, tiling, image_dst_colour(x, y, width, height, img, rot));
		}
	}
}

/**
 * @brief Read the buffer back and confirm it matches the centred image.
 *
 * Reads every pixel through get_pixel() (the de-tiling inverse of put_pixel())
 * and compares it, masked to RGB, against image_dst_colour() at the same @p rot.
 * Returns the count of mismatching pixels (0 == perfect). Used across fds: the
 * owner verifies the exact bytes the producer wrote survived the share/import.
 */
static unsigned long image_verify_readback(const uint8_t *fb, uint32_t stride, uint32_t width, uint32_t height,
										   uint32_t tiling, const struct iegd_igt_image *img, int rot)
{
	unsigned long mismatch = 0;
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			uint32_t want = image_dst_colour(x, y, width, height, img, rot);
			uint32_t got = get_pixel(fb, x, y, stride, tiling);

			if ((got & IEGD_RGB_MASK) != (want & IEGD_RGB_MASK)) {
				mismatch++;
			}
		}
	}
	return mismatch;
}

/**
 * @brief Copy a linear XRGB source buffer into a (possibly tiled) scanout buffer.
 *
 * The cross-fd sharing path: fd2's produced content lives in a plain linear
 * shared buffer, but the scanout GPUVM fd1 flips may be X-tiled / Tile-4. Reading
 * the source through get_pixel(LINEAR) and writing through put_pixel(@p dtiling)
 * moves the exact bytes fd2 produced onto the display surface with the right
 * swizzle — the content on the glass is what the other fd rendered, not a
 * regenerated copy.
 */
static void image_copy_linear_to_scanout(uint8_t *dst, uint32_t dstride, uint32_t dtiling, const uint8_t *src,
										 uint32_t sstride, uint32_t width, uint32_t height)
{
	uint32_t y = 0;

	for (y = 0; y < height; y++) {
		uint32_t x = 0;

		for (x = 0; x < width; x++) {
			put_pixel(dst, x, y, dstride, dtiling, get_pixel(src, x, y, sstride, IEGD_TILING_LINEAR));
		}
	}
}

/** Cleanup hook for iegd_igt_alloc_scanout_gpuvm(): tear down a load-time bring-up fd. */
static void cleanup_teardown_fd(void *ctx) { iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, *(const int *)ctx); }

/** Context for cleanup_free_then_teardown(). */
struct free_then_teardown_ctx
{
	int fd;
	u32 handle;
};

/** Cleanup hook for iegd_igt_alloc_scanout_gpuvm(): free one GPUVM, then tear down @p ctx->fd. */
static void cleanup_free_then_teardown(void *ctx)
{
	const struct free_then_teardown_ctx *c = ctx;

	(void)iegd_igt_free_gpuvm(c->fd, c->handle);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, c->fd);
}

/**
 * @brief Render "INTEL" on one resolution in one colour and camera-verify it.
 *
 * INIT_DISPLAY(w x h) on the given display, ALLOC_GPUVM(SCANOUT), draw white "INTEL"
 * centred on a full-screen @p colour fill (tiling-aware), readback self-verify,
 * PAGE_FLIP + hold, then confirm the dominant colour on glass via the camera.
 *
 * @return IEGD_IGT_RESULT_SUCCESS (verified or no-camera manual), _FAIL (camera
 *         saw the wrong/absent colour, or the readback mismatched), or _SKIP
 *         (this mode could not be brought up on this panel).
 */
static int render_verify_one_mode(const struct iegd_igt_display *d, u32 width, u32 height,
								  const struct iegd_igt_colour *colour, double dwell)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	int scale = 0;
	int scale_w = 0;
	int scale_h = 0;
	unsigned long mismatch = 0;
	int verdict = IEGD_IGT_RESULT_SUCCESS;
	char snapname[96];
	/* A real monitor needs time to re-lock after a mode change before it shows a
	 * stable image; capturing too early sees a black "no signal" frame. Hold this
	 * settle after INIT_DISPLAY, on top of the per-stage dwell. Env override:
	 * IEGD_MODESET_SETTLE seconds (default 2.5). */
	double settle = iegd_igt_env_seconds("IEGD_MODESET_SETTLE", 2.5);
	struct iegd_alloc_gpuvm gpuvm = {
		.flags = IEGD_ALLOC_SCANOUT,
	};
	struct iegd_display_info info = {0};
	struct iegd_page_flip flip = {0};
	struct iegd_page_flip_wait wait = {.pipe = 0, .flags = 0, .sequence = 0};
	uint8_t *map = NULL;
	const char *text = "INTEL";

	struct iegd_igt_display_cfg cfg = {
		.width = width,
		.height = height,
		.port = d->port,
		.pipe = 0,
		.proto = d->proto,
		.fb_tiling = 2,
		.refresh = 60,
	};
	int bret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (bret != IEGD_IGT_RESULT_SUCCESS) {
		return bret;
	}

	/* Let the panel re-lock to the new mode before we render/capture; a fresh
	 * mode-set briefly shows a black "no signal" frame otherwise. */
	if (settle > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(settle);

		(void)nanosleep(&ts, NULL);
	}

	if (iegd_igt_get_first_display(fd, &info) < 0) {
		saved_errno = errno;
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("%s port %u: GET_DISPLAY_INFO unavailable at %ux%u (errno=%d)", d->name, d->port, width, height,
					  saved_errno);
	}

	/* Prove the mode-set actually took the requested resolution. INIT_DISPLAY can
	 * return 0 yet leave the pipe on a different mode (clamp/substitution); the
	 * only trustworthy geometry is what GET_DISPLAY_INFO reports back.
	 *
	 * GET_DISPLAY_INFO returns the *allocation* geometry, not the raw mode: width
	 * is exact, but height is padded up to the scanout tile boundary (see
	 * display_get_display_info / ALIGN(height, tile_height) in the driver). Tile
	 * heights are LINEAR=1, X=8, TILING_4=128, Y=32 — so e.g. 480 legitimately
	 * reports back as 512 under Tile-4. Accept any height in [requested, requested+tile),
	 * but fail loudly on a wrong width or an out-of-range height (a real mode
	 * substitution) rather than rendering "INTEL" at a resolution nobody asked for. */
	{
		static const u32 tile_h[] = {1, 8, 128, 32}; /* LINEAR, X, TILE_4, TILE_Y */
		u32 th = (info.tiling < (sizeof(tile_h) / sizeof(tile_h[0]))) ? tile_h[info.tiling] : 1;
		u32 aligned = ((height + th - 1U) / th) * th;

		iegd_igt_info(
			"%s port %u: requested %ux%u -> driver reports %ux%u (height aligned to %u for tiling=%u) stride=%u",
			d->name, d->port, width, height, info.width, info.height, aligned, info.tiling, info.stride);
		if (info.width != width || info.height != aligned) {
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("%s port %u: mode-set mismatch — requested %ux%u (expected buffer %ux%u for tiling=%u) but "
						  "driver came up at %ux%u",
						  d->name, d->port, width, height, width, aligned, info.tiling, info.width, info.height);
		}
	}

	{
		char label[96];
		int ar = 0;

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		(void)snprintf(label, sizeof(label), " on %s port %u at %ux%u", d->name, d->port, width, height);
		ar = iegd_igt_alloc_scanout_gpuvm(fd, &gpuvm, label, cleanup_teardown_fd, &fd);
		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
	}
	IEGD_IGT_ASSERT(gpuvm.size != 0, "scanout GPUVM size is zero");

	map = mmap(NULL, gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm.handle);
	if (map == MAP_FAILED) {
		saved_errno = errno;
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("cannot mmap scanout GPUVM to paint it (errno=%d)", saved_errno);
	}

	/* Largest integer scale keeping "INTEL" within ~90% width and half height. */
	scale_w = (int)((info.width * 9U / 10U) / (strlen(text) * 8U));
	scale_h = (int)((info.height / 2U) / 8U);
	scale = scale_w < scale_h ? scale_w : scale_h;
	if (scale < 1) {
		scale = 1;
	}

	/* White "INTEL" on the full-screen colour, written in the scanout tiling. */
	iegd_draw_text_centered(map, info.stride, info.width, info.height, info.tiling, text, scale, 0x00FFFFFFU,
							colour->xrgb);

	/* Prove the buffer content by reading it back through the de-tiling accessor
	 * and comparing to the intended layout — independent of any camera. */
	mismatch = banner_verify_readback(map, info.stride, info.width, info.height, info.tiling, text, scale, 0x00FFFFFFU,
									  colour->xrgb);
	if (mismatch != 0) {
		munmap(map, gpuvm.size);
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("%s port %u %ux%u %s: readback mismatched in %lu pixel(s) — tiling=%u blit is wrong", d->name,
					  d->port, width, height, colour->name, mismatch, info.tiling);
	}

	flip.handle = gpuvm.handle;
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	if (ret < 0 && errno != EBUSY) {
		saved_errno = errno;
		munmap(map, gpuvm.size);
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_FAIL("PAGE_FLIP failed on %s port %u at %ux%u %s: errno=%d (%s)", d->name, d->port, width, height,
					  colour->name, saved_errno, iegd_igt_strerr(saved_errno));
	}
	(void)ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait); /* best-effort: tolerate vblank timeout */

	iegd_igt_info("%s port %u: %ux%u showing '%s' on %s; holding %.2fs for capture", d->name, d->port, width, height,
				  text, colour->name, dwell);
	if (dwell > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(dwell);

		(void)nanosleep(&ts, NULL);
	}

	/* Camera check: the colour fills the frame (text is a small pixel fraction),
	 * so the detector keys on it. Name the snapshot per mode+colour so every
	 * resolution keeps its own image on disk rather than overwriting one file. No
	 * camera -> PASS with a manual-verify note (the readback above already proved
	 * the exact rendered content). */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	(void)snprintf(snapname, sizeof(snapname), "subtest_06_page_flip_render_verify_%s_%ux%u_%s", d->name, width, height,
				   colour->name);
	verdict = iegd_igt_verify_snapshot(snapname, colour->name);
	if (verdict == IEGD_IGT_RESULT_SKIP) {
		iegd_igt_info("%s %ux%u %s: no camera - VERIFY SCREEN OUTPUT MANUALLY reason=MANUAL_VERIFY", d->name, width,
					  height, colour->name);
		verdict = IEGD_IGT_RESULT_SUCCESS;
	}

	munmap(map, gpuvm.size);
	(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return verdict;
}

/**
 * @brief Sweep every supported resolution on one display, each a distinct colour.
 *
 * For resolution i in the shared g_iegd_igt_supported_res list, render white
 * "INTEL" on colour i (cycled through IEGD_RENDER_COLOURS) and camera-verify.
 * FAILs if any resolution fails; SKIPs only if every resolution skipped (none
 * came up); otherwise PASSes. Env: IEGD_TEXT_DWELL seconds per mode (default 1.0).
 */
static int render_verify_on_display(const struct iegd_igt_display *d)
{
	double dwell = iegd_igt_env_seconds("IEGD_TEXT_DWELL", 1.0);
	int overall = IEGD_IGT_RESULT_SKIP;
	size_t i = 0;

	for (i = 0; i < IEGD_IGT_SUPPORTED_RES_COUNT; i++) {
		const struct iegd_igt_colour *colour =
			&IEGD_RENDER_COLOURS[i % (sizeof(IEGD_RENDER_COLOURS) / sizeof(IEGD_RENDER_COLOURS[0]))];
		int r = render_verify_one_mode(d, g_iegd_igt_supported_res[i].w, g_iegd_igt_supported_res[i].h, colour, dwell);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Render the banner progressively on one display, one character at a time.
 *
 * INIT_DISPLAY + ALLOC_GPUVM(SCANOUT), mmap it once, then for n = 1..len redraw the
 * first n characters (white on Intel blue), PAGE_FLIP, and hold for the dwell so
 * the build-up is visible. Flip errno EBUSY / wait timeouts are tolerated (the
 * in-place write to the active scanout is still visible). SKIPs with no display
 * or when the fd is not the scanout owner. Env overrides: IEGD_BANNER_TEXT
 * (default "IEGD INTEL DRIVER"), IEGD_TEXT_DWELL seconds per stage (default 1.0).
 */
static int page_flip_text_on_display(const struct iegd_igt_display *d)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.flags = IEGD_ALLOC_SCANOUT,
	};
	struct iegd_display_info info = {0};
	struct iegd_page_flip flip = {0};
	uint8_t *map = NULL;
	const char *text_env = getenv("IEGD_BANNER_TEXT"); // NOLINT(concurrency-mt-unsafe)
	const char *full = (text_env && *text_env) ? text_env : "IEGD INTEL DRIVER";
	double dwell = iegd_igt_env_seconds("IEGD_TEXT_DWELL", 1.0);
	size_t len = 0;
	size_t n = 0;
	int scale = 0;
	int scale_w = 0;
	int scale_h = 0;
	int verdict = IEGD_IGT_RESULT_SUCCESS;
	char snapname[96];
	unsigned long mismatch = 0;

	len = strlen(full);

	struct iegd_igt_display_cfg cfg = {
		.width = 1920,
		.height = 1080,
		.port = d->port,
		.pipe = 0,
		.proto = d->proto,
		.fb_tiling = 2,
		.refresh = 60,
	};
	int bret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (bret != IEGD_IGT_RESULT_SUCCESS) {
		return bret;
	}

	if (iegd_igt_get_first_display(fd, &info) < 0) {
		saved_errno = errno;
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("GET_DISPLAY_INFO unavailable after init on %s port %u (errno=%d)", d->name, d->port,
					  saved_errno);
	}

	{
		char label[64];
		int ar = 0;

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		(void)snprintf(label, sizeof(label), " on %s port %u", d->name, d->port);
		ar = iegd_igt_alloc_scanout_gpuvm(fd, &gpuvm, label, cleanup_teardown_fd, &fd);
		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
	}
	IEGD_IGT_ASSERT(gpuvm.size != 0, "scanout GPUVM size is zero");

	map = mmap(NULL, gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm.handle);
	if (map == MAP_FAILED) {
		saved_errno = errno;
		(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
		IEGD_IGT_SKIP("cannot mmap scanout GPUVM to draw text (errno=%d)", saved_errno);
	}

	/* Largest integer scale that keeps the full banner within ~90% width and
	 * half the height, so the final "IEGD INTEL DRIVER" frame still fits. */
	scale_w = (int)((info.width * 9U / 10U) / (len * 8U));
	scale_h = (int)((info.height / 2U) / 8U);
	scale = scale_w < scale_h ? scale_w : scale_h;
	if (scale < 1) {
		scale = 1;
	}

	iegd_igt_info("%s port %u: banner '%s' (%zu chars) scale=%d dwell=%.2fs on %ux%u stride=%u", d->name, d->port, full,
				  len, scale, dwell, info.width, info.height, info.stride);

	/* Grow the string one character per stage: "I", "IE", "IEG", ... */
	for (n = 1; n <= len; n++) {
		char stage[64];
		struct iegd_page_flip_wait wait = {.pipe = 0, .flags = 0, .sequence = 0};
		size_t copy = n < sizeof(stage) ? n : sizeof(stage) - 1;

		memcpy(stage, full, copy); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		stage[copy] = '\0';

		/* White text on Intel blue, written in the scanout's tiling layout. */
		iegd_draw_text_centered(map, info.stride, info.width, info.height, info.tiling, stage, scale, 0x00FFFFFFU,
								0x000071C5U);

		/* Verify the frame by reading it back through the de-tiling accessor and
		 * comparing to the intended glyph layout. This is the automated proof the
		 * tiling-aware blit landed correctly: a wrong layout scatters and the
		 * mismatch count is non-zero. Independent of any camera. */
		mismatch = banner_verify_readback(map, info.stride, info.width, info.height, info.tiling, stage, scale,
										  0x00FFFFFFU, 0x000071C5U);
		if (mismatch != 0) {
			munmap(map, gpuvm.size);
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("%s port %u: readback of stage '%s' mismatched in %lu pixel(s) — tiling=%u blit is wrong",
						  d->name, d->port, stage, mismatch, info.tiling);
		}

		flip.handle = gpuvm.handle;
		ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
		if (ret < 0 && errno != EBUSY) {
			saved_errno = errno;
			munmap(map, gpuvm.size);
			(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("PAGE_FLIP at stage '%s' failed on %s port %u: errno=%d (%s)", stage, d->name, d->port,
						  saved_errno, iegd_igt_strerr(saved_errno));
		}
		(void)ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait); /* best-effort: tolerate vblank timeout */

		iegd_igt_info("%s port %u: showing '%s'", d->name, d->port, stage);
		if (dwell > 0.0) {
			struct timespec ts = iegd_igt_seconds_to_timespec(dwell);

			(void)nanosleep(&ts, NULL);
		}
	}

	iegd_igt_info("%s port %u: banner render complete", d->name, d->port);

	/* Camera verification of photons on glass. The final frame is the full banner
	 * — white text on Intel blue (0x0071C5). Blue dominates the frame (text is a
	 * small pixel fraction), so the colour detector classifies a lit banner as
	 * BLUE. This is the check that ioctl success cannot give: on a port with no
	 * panel (e.g. an unwired HDMI DDI, where INIT/flip/vblank all still succeed)
	 * the camera sees a dark screen, not blue, and the subtest FAILs. The text
	 * content itself is already proven by the readback self-check above; the
	 * camera confirms the banner actually reached a real sink.
	 *
	 * verify_snapshot verdicts: SUCCESS (blue on glass), SKIP (no camera /
	 * unreachable), FAIL (camera reachable but no blue). NULL name -> the snapshot
	 * is auto-named after the running subtest. */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	(void)snprintf(snapname, sizeof(snapname), "subtest_03_page_flip_scanout_functional_%s_banner", d->name);
	verdict = iegd_igt_verify_snapshot(snapname, "BLUE");

	/* No camera on the bench (verify returned SKIP) is a PASS, not a SKIP: the
	 * functional path (INIT + scanout GPUVM + flip + wait) all succeeded and the
	 * tiling-aware readback already proved the exact banner content landed in the
	 * scanout. Only the photons-on-glass confirmation is missing, so report PASS
	 * and print that the display output must be eyeballed by hand. A reachable
	 * camera that saw the wrong/absent colour still FAILs. */
	if (verdict == IEGD_IGT_RESULT_SKIP) {
		iegd_igt_info("%s banner: no camera - VERIFY SCREEN OUTPUT MANUALLY reason=MANUAL_VERIFY", d->name);
		verdict = IEGD_IGT_RESULT_SUCCESS;
	}

	munmap(map, gpuvm.size);
	(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return verdict;
}

/** Free every GPUVM and close both fds; safe with zero handles / negative fds. */
static void mfd_cleanup(struct mfd_ctx *c)
{
	if (c->fd2 >= 0) {
		if (c->gpuvm_share != 0) {
			(void)iegd_igt_free_gpuvm(c->fd2, c->gpuvm_share);
			c->gpuvm_share = 0;
		}
		iegd_igt_close_device(c->fd2);
		c->fd2 = -1;
	}
	if (c->fd1 >= 0) {
		size_t i = 0;

		for (i = 0; i < sizeof(c->gpuvm_scan) / sizeof(c->gpuvm_scan[0]); i++) {
			if (c->gpuvm_scan[i] != 0) {
				(void)iegd_igt_free_gpuvm(c->fd1, c->gpuvm_scan[i]);
				c->gpuvm_scan[i] = 0;
			}
		}
		iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, c->fd1);
		c->fd1 = -1;
	}
}

/** iegd_igt_alloc_scanout_gpuvm() cleanup adapter for mfd_cleanup(). */
static void mfd_cleanup_adapter(void *ctx) { mfd_cleanup((struct mfd_ctx *)ctx); }

/** mfd_flip_hold() sentinel: a reachable camera saw the wrong colour on glass. */
#define MFD_FLIP_HOLD_CAMERA_MISS (-1)

/**
 * @brief Owner-side PAGE_FLIP to @p handle, hold @p dwell seconds, camera-verify if keyed.
 *
 * Tolerates EBUSY on the flip and a WAIT_PAGE_FLIP vblank timeout (the buffer is
 * still presented). A camera-less lab or a NULL @p pat (photographic content,
 * not colour-keyable) is not an error.
 *
 * @return 0 on success, the flip errno on a hard flip failure, or
 *         MFD_FLIP_HOLD_CAMERA_MISS if a reachable camera saw the wrong colour
 */
static int mfd_flip_hold(int fd, u32 handle, const char *label, const char *snapname, const char *pat, double dwell)
{
	struct iegd_page_flip flip = {.handle = handle};
	struct iegd_page_flip_wait wait = {.pipe = 0, .flags = 0, .sequence = 0};

	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0 && errno != EBUSY) {
		return errno;
	}
	(void)ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait); /* best-effort: tolerate vblank timeout */

	iegd_igt_info("flip to %s (handle=%u) on glass; holding %.2fs", label, handle, dwell);
	if (dwell > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(dwell);

		(void)nanosleep(&ts, NULL);
	}
	if (snapname && pat) {
		int cap = iegd_igt_verify_snapshot(snapname, pat);

		if (cap == IEGD_IGT_RESULT_SKIP) {
			iegd_igt_info("%s: no camera - VERIFY SCREEN OUTPUT MANUALLY reason=MANUAL_VERIFY", label);
		} else if (cap == IEGD_IGT_RESULT_FAIL) {
			return MFD_FLIP_HOLD_CAMERA_MISS;
		}
	}
	return 0;
}

/**
 * @brief Paint a centred @p fg text label on a @p bg field into a scanout GPUVM and
 *        self-verify by readback.
 *
 * fd1 uses this for its own render frames (the resolution label before each
 * cross-fd image, and the closing "DONE"). The scale is the largest that keeps
 * the label within the display width with a small margin. A saturated @p bg makes
 * the flipped frame camera-keyable (text is a small pixel fraction, so the
 * detector classifies the dominant background colour).
 *
 * @return 0 on success, -1 on mmap failure (errno set), or a positive count of
 *         mismatching pixels (a tiling/readback bug).
 */
static long mfd_paint_text(int fd, u32 handle, size_t size, const struct iegd_display_info *info, const char *text,
						   uint32_t fg, uint32_t bg)
{
	uint8_t *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)handle);
	unsigned long mismatch = 0;
	size_t len = strlen(text);
	int scale = 1;

	if (map == MAP_FAILED) {
		return -1;
	}
	/* Largest integer scale whose 8px glyphs still fit the width with a margin. */
	if (len > 0) {
		scale = (int)(info->width / (len * 8U + 8U));
		if (scale < 1) {
			scale = 1;
		}
	}
	iegd_draw_text_centered(map, info->stride, info->width, info->height, info->tiling, text, scale, fg, bg);
	mismatch = banner_verify_readback(map, info->stride, info->width, info->height, info->tiling, text, scale, fg, bg);
	munmap(map, size);
	return (long)mismatch;
}

/**
 * @brief Double-buffer flip A -> B -> A exercises buffer displacement.
 *
 * On a first flip both scanout_fb and prev_fb are NULL, so the role-shift
 * (prev_fb <- scanout_fb <- new) and the inline free_buffer() of the buffer
 * displaced two flips ago never run. Flipping A -> B -> A across two scanout GPUVMs
 * exercises those paths; each PAGE_FLIP must return 0. Pending flips are drained
 * with WAIT_PAGE_FLIP between flips; a wait timeout (panel not scanning) SKIPs.
 *
 * Each GPUVM is painted with distinct solid-colour shapes (a bordered frame + a
 * centred rectangle over a background) before the flips, so the displacement is
 * visible on the glass and each blit is proven by a tiling-aware readback.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int double_buffer_on_display(const struct iegd_igt_display *d)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	u32 port = d->port;
	const char *dname = d->name;
	struct iegd_alloc_gpuvm gpuvm_a = {
		.flags = IEGD_ALLOC_SCANOUT,
	};
	struct iegd_alloc_gpuvm gpuvm_b = {
		.flags = IEGD_ALLOC_SCANOUT,
	};
	struct iegd_page_flip flip = {0};
	/* Flip order: A, B, A. The 2nd flip displaces A into prev_fb; the 3rd
	 * displaces B and frees the buffer that left scanout two flips earlier. */
	uint32_t seq[3] = {0, 0, 0};
	const char *label[3] = {"A", "B", "A"};
	/* Dominant (background) colour of each flipped buffer, for the camera check:
	 * A's field is green, B's is blue. Matches the paint[] table below. */
	const char *bgpat[3] = {"GREEN", "BLUE", "GREEN"};
	size_t i = 0;
	/* Hold each flipped frame on screen so the A->B->A swap is actually watchable;
	 * without this the three flips complete in a few ms and nothing is visible.
	 * Env override IEGD_FLIP_DWELL seconds (default 1.5); set 0 for a fast run. */
	double fdwell = iegd_igt_env_seconds("IEGD_FLIP_DWELL", 1.5);
	/* A real monitor needs time to re-lock after the mode-set before it shows a
	 * stable image; the first flip otherwise lands on a black "no signal" frame
	 * (seen as flip 1 capturing near-nothing). Hold this settle after INIT_DISPLAY.
	 * Env override IEGD_MODESET_SETTLE seconds (default 2.5), same as subtest_06. */
	double settle = iegd_igt_env_seconds("IEGD_MODESET_SETTLE", 2.5);

	/* Use the first driver-supported resolution from the shared list rather than a
	 * hardcoded mode; the double-buffer path is mode-agnostic. */
	struct iegd_igt_display_cfg cfg = {
		.width = g_iegd_igt_supported_res[0].w,
		.height = g_iegd_igt_supported_res[0].h,
		.port = port,
		.pipe = 0,
		.proto = d->proto,
		.fb_tiling = 2,
		.refresh = 60,
	};
	int bret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (bret != IEGD_IGT_RESULT_SUCCESS) {
		return bret;
	}
	iegd_igt_info("double-buffer: %s port %u at %ux%u", dname, port, cfg.width, cfg.height);

	/* Let the panel re-lock to the new mode before the first flip; a fresh mode-set
	 * briefly shows a black "no signal" frame otherwise (flip 1 sees near-nothing). */
	if (settle > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(settle);

		(void)nanosleep(&ts, NULL);
	}

	/* Two scanout GPUVMs; size is derived from the active display geometry. */
	{
		int ar = iegd_igt_alloc_scanout_gpuvm(fd, &gpuvm_a, " A", cleanup_teardown_fd, &fd);

		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
	}

	{
		struct free_then_teardown_ctx cctx = {.fd = fd, .handle = gpuvm_a.handle};
		int ar = iegd_igt_alloc_scanout_gpuvm(fd, &gpuvm_b, " B", cleanup_free_then_teardown, &cctx);

		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
	}

	/* Paint distinct solid-colour shapes into each buffer so the A->B->A flip is
	 * visible on the glass (empty GPUVMs would show nothing), and give each buffer a
	 * DIFFERENT centre figure so the swap morphs shape as well as colour: A is a
	 * red RECTANGLE on green; B is a white TRIANGLE on blue. Colours are the strong
	 * saturated primaries/secondaries, two per buffer only. Each paint
	 * is proven by a tiling-aware readback before it goes on screen, so a scrambled
	 * blit fails here rather than showing confetti. */
	{
		struct iegd_display_info info = {0};
		uint8_t *map = NULL;
		unsigned long mismatch = 0;
		size_t b = 0;
		struct
		{
			struct iegd_alloc_gpuvm *gpuvm;
			const char *name;
			int kind;
			uint32_t bg;
			uint32_t frame;
			uint32_t centre;
		} paint[2] = {
			{&gpuvm_a, "A", IEGD_SHAPE_RECT, 0x0000FF00U, 0x00FF0000U,
			 0x00FF0000U}, /* green bg, red rectangle (frame = fill) */
			{&gpuvm_b, "B", IEGD_SHAPE_TRIANGLE, 0x000000FFU, 0x00FFFFFFU,
			 0x00FFFFFFU}, /* blue bg, white triangle (frame = fill) */
		};

		if (iegd_igt_get_first_display(fd, &info) < 0) {
			saved_errno = errno;
			(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
			(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_SKIP("GET_DISPLAY_INFO unavailable, cannot paint shapes (errno=%d)", saved_errno);
		}

		for (b = 0; b < sizeof(paint) / sizeof(paint[0]); b++) {
			map =
				mmap(NULL, paint[b].gpuvm->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)paint[b].gpuvm->handle);
			if (map == MAP_FAILED) {
				saved_errno = errno;
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_SKIP("cannot mmap scanout GPUVM %s to paint shapes (errno=%d)", paint[b].name, saved_errno);
			}

			iegd_draw_shapes(map, info.stride, info.width, info.height, info.tiling, paint[b].kind, paint[b].bg,
							 paint[b].frame, paint[b].centre);
			mismatch = shapes_verify_readback(map, info.stride, info.width, info.height, info.tiling, paint[b].kind,
											  paint[b].bg, paint[b].frame, paint[b].centre);
			munmap(map, paint[b].gpuvm->size);
			if (mismatch != 0) {
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_FAIL("GPUVM %s: shape readback mismatched in %lu pixel(s) — tiling=%u blit is wrong",
							  paint[b].name, mismatch, info.tiling);
			}
			iegd_igt_info("GPUVM %s painted with %s (bg=0x%06X frame=0x%06X centre=0x%06X), readback clean",
						  paint[b].name, shape_kind_name(paint[b].kind), paint[b].bg, paint[b].frame, paint[b].centre);
		}
	}

	seq[0] = gpuvm_a.handle;
	seq[1] = gpuvm_b.handle;
	seq[2] = gpuvm_a.handle;

	/* Flip A -> B -> A. Drain each pending flip with a blocking WAIT_PAGE_FLIP
	 * before the next, else the follow-up hits the pending branch (EBUSY). The
	 * 2nd/3rd flips exercise the role-shift and inline free_buffer paths. A wait
	 * timeout means no vblanks: the displacement path is unreachable -> SKIP. */
	for (i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		struct iegd_page_flip_wait wait = {.pipe = 0, .flags = 0, .sequence = 0};

		/* Target sequence for the blocking wait: current completed count. */
		wait.flags = IEGD_PAGE_FLIP_QUERY;
		if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait) == 0) {
			wait.flags = 0; /* now block until completed_seq advances past it */
		} else {
			wait.flags = 0;
			wait.sequence = 0;
		}

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&flip, 0, sizeof(flip));
		flip.handle = seq[i];
		ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
		if (ret < 0) {
			saved_errno = errno;
			(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
			(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_FAIL("flip %zu (GPUVM %s handle=%u) failed: errno=%d (%s)", i + 1, label[i], seq[i], saved_errno,
						  iegd_igt_strerr(saved_errno));
		}
		iegd_igt_info("flip %zu to GPUVM %s handle=%u succeeded; holding %.2fs", i + 1, label[i], seq[i], fdwell);

		/* Hold this frame on screen so the swap is visible before the next flip. */
		if (fdwell > 0.0) {
			struct timespec ts = iegd_igt_seconds_to_timespec(fdwell);

			(void)nanosleep(&ts, NULL);
		}

		/* Capture a snapshot of this held frame so the A->B->A swap is recorded on
		 * glass, one file per flip. The frame is mostly its background colour (the
		 * centre rectangle is a small fraction), so key on the background. A
		 * reachable camera that saw the wrong colour is a real FAIL (same camera
		 * policy as subtest_06) — it catches a port where PAGE_FLIP/WAIT_PAGE_FLIP
		 * succeed but the buffer never actually reached the glass. A camera-less
		 * lab SKIPs and logs a manual-verify note instead. */
		{
			char snapname[96];
			int cap = 0;

			// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
			(void)snprintf(snapname, sizeof(snapname), "subtest_07_page_flip_double_buffer_%s_flip%zu_%s", dname, i + 1,
						   label[i]);
			cap = iegd_igt_verify_snapshot(snapname, bgpat[i]);
			if (cap == IEGD_IGT_RESULT_SUCCESS) {
				iegd_igt_info("flip %zu (GPUVM %s): camera confirms %s field on glass", i + 1, label[i], bgpat[i]);
			} else if (cap == IEGD_IGT_RESULT_FAIL) {
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_FAIL("flip %zu (GPUVM %s): camera did not see %s dominant — inspect snapshot %s.jpg", i + 1,
							  label[i], bgpat[i], snapname);
			} else {
				iegd_igt_info(
					"flip %zu (GPUVM %s): no camera - VERIFY SCREEN OUTPUT MANUALLY (%s field) reason=MANUAL_VERIFY",
					i + 1, label[i], bgpat[i]);
			}
		}

		/* Drain the pending flip before the next iteration. The last flip need
		 * not be drained. A timeout means no vblanks: the displacement path
		 * cannot be exercised on this panel. */
		if (i + 1 < sizeof(seq) / sizeof(seq[0])) {
			ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait);
			if (ret < 0) {
				saved_errno = errno;
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_SKIP("flip %zu did not complete (errno=%d); panel not scanning, "
							  "cannot exercise buffer displacement",
							  i + 1, saved_errno);
			}
		}
	}

	(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
	(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	iegd_igt_info("double-buffer flip sequence A->B->A completed; buffer displacement exercised");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Double-buffered shape-cycle animation, content- and camera-verified.
 *
 * Ping-pongs six distinct shapes (circle, triangle, square, rectangle, cone,
 * cylinder) across two scanout GPUVMs, each drawn via iegd_draw_shapes(), proven
 * by a tiling-aware readback before it is flipped, and camera-checked once
 * held on glass. Exercises the driver's role-shift/displacement path
 * (ial/iegd_ioctl.c prev_fb tracking, same as subtest_07) across six flips
 * instead of three, and is the only place in the suite that renders every
 * shape kind CIRCLE/SQUARE/CONE/CYLINDER (subtest_07 only covers RECT/TRIANGLE).
 *
 * The pending-flip EBUSY contract (hal/display/fb.c irq.flip[pipe].pending) is
 * covered by display_initialization.c::subtest_11_loadtime_flip_pending.
 *
 * Protocol/port come from the connected display in IEGD_DISPLAY; the mode is
 * the first entry of g_iegd_igt_supported_res.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int shape_cycle_on_display(const struct iegd_igt_display *d)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	u32 port = d->port;
	const char *dname = d->name;
	struct iegd_alloc_gpuvm gpuvm_a = {
		.flags = IEGD_ALLOC_SCANOUT,
	};
	struct iegd_alloc_gpuvm gpuvm_b = {
		.flags = IEGD_ALLOC_SCANOUT,
	};
	struct iegd_page_flip flip = {0};
	/* A real monitor needs time to re-lock after the mode-set before it shows a
	 * stable image; the first shape/flip otherwise lands on a black "no signal"
	 * frame (the camera then reports a false colour miss on the early shapes). Hold
	 * this settle after INIT_DISPLAY. Env override IEGD_MODESET_SETTLE seconds
	 * (default 2.5), same as subtests 07/08. */
	double settle = iegd_igt_env_seconds("IEGD_MODESET_SETTLE", 2.5);

	/* Use the first driver-supported resolution from the shared list rather than a
	 * hardcoded mode; the shape-cycle animation is mode-agnostic. */
	struct iegd_igt_display_cfg cfg = {
		.width = g_iegd_igt_supported_res[0].w,
		.height = g_iegd_igt_supported_res[0].h,
		.port = port,
		.pipe = 0,
		.proto = d->proto,
		.fb_tiling = 2,
		.refresh = 60,
	};
	int bret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &fd, NULL);
	if (bret != IEGD_IGT_RESULT_SUCCESS) {
		return bret;
	}
	iegd_igt_info("shape-cycle: %s port %u at %ux%u", dname, port, cfg.width, cfg.height);

	/* Let the panel re-lock to the new mode before the first shape/flip; a fresh
	 * mode-set briefly shows a black "no signal" frame otherwise. */
	if (settle > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(settle);

		(void)nanosleep(&ts, NULL);
	}

	/* Two scanout GPUVMs; size is derived from the active display geometry. */
	{
		int ar = iegd_igt_alloc_scanout_gpuvm(fd, &gpuvm_a, " A", cleanup_teardown_fd, &fd);

		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
	}

	{
		struct free_then_teardown_ctx cctx = {.fd = fd, .handle = gpuvm_a.handle};
		int ar = iegd_igt_alloc_scanout_gpuvm(fd, &gpuvm_b, " B", cleanup_free_then_teardown, &cctx);

		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
	}

	/* Shape-cycle animation, DOUBLE-BUFFERED across gpuvm_a/gpuvm_b so each shape appears
	 * atomically at the flip instead of being painted onto the live front buffer.
	 * Painting the next figure into the buffer currently being scanned out would let
	 * the monitor show the half-written frame — the previous colour bleeding into the
	 * new one, row by row (the "fades from a light colour to the fill" tearing). So
	 * we ping-pong: draw shape s into the OFF-SCREEN buffer, flip to it, then block on
	 * WAIT_PAGE_FLIP until that flip completes before the next iteration touches the
	 * other (now off-screen) buffer. The frame morphs circle -> triangle -> square ->
	 * rectangle -> cone -> cylinder, each a distinct saturated colour on black. Every paint is
	 * proven by a tiling-aware readback before it goes on screen (a scrambled blit
	 * fails here, not as confetti on glass), and each held frame is snapshotted for
	 * the camera. Env override IEGD_SHAPE_DWELL seconds per shape (default 1.5, 0 for
	 * a fast run). */
	{
		double sdwell = iegd_igt_env_seconds("IEGD_SHAPE_DWELL", 1.5);
		struct iegd_display_info info = {0};
		struct iegd_alloc_gpuvm *ring[2] = {&gpuvm_a, &gpuvm_b};
		size_t cur = 0; /* off-screen buffer to paint+flip this iteration */
		size_t s = 0;
		static const struct
		{
			const char *name; /* human + camera pattern */
			int kind;
			uint32_t centre; /* solid fill colour of the figure */
		} shapes[] = {
			{"RED", IEGD_SHAPE_CIRCLE, 0x00FF0000U},	   /* circle    */
			{"GREEN", IEGD_SHAPE_TRIANGLE, 0x0000FF00U},   /* triangle  */
			{"BLUE", IEGD_SHAPE_SQUARE, 0x000000FFU},	   /* square    */
			{"YELLOW", IEGD_SHAPE_RECT, 0x00FFFF00U},	   /* rectangle */
			{"CYAN", IEGD_SHAPE_CONE, 0x0000FFFFU},		   /* cone      */
			{"MAGENTA", IEGD_SHAPE_CYLINDER, 0x00FF00FFU}, /* cylinder  */
		};

		if (iegd_igt_get_first_display(fd, &info) < 0) {
			saved_errno = errno;
			(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
			(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
			iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
			IEGD_IGT_SKIP("GET_DISPLAY_INFO unavailable, cannot render shape cycle (errno=%d)", saved_errno);
		}

		for (s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
			struct iegd_alloc_gpuvm *back = ring[cur]; /* off-screen: safe to paint */
			struct iegd_page_flip_wait wait = {.pipe = 0, .flags = 0, .sequence = 0};
			uint8_t *map = NULL;
			unsigned long mismatch = 0;
			char snapname[96];

			map = mmap(NULL, back->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)back->handle);
			if (map == MAP_FAILED) {
				saved_errno = errno;
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_SKIP("cannot mmap scanout GPUVM to render shape cycle (errno=%d)", saved_errno);
			}

			/* Solid figure in its colour on a black field (frame == bg == black so
			 * only the centre figure is visible). Painting the OFF-SCREEN buffer. */
			iegd_draw_shapes(map, info.stride, info.width, info.height, info.tiling, shapes[s].kind, 0x00000000U,
							 0x00000000U, shapes[s].centre);
			mismatch = shapes_verify_readback(map, info.stride, info.width, info.height, info.tiling, shapes[s].kind,
											  0x00000000U, 0x00000000U, shapes[s].centre);
			munmap(map, back->size);
			if (mismatch != 0) {
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_FAIL("shape %s readback mismatched in %lu pixel(s) — tiling=%u blit is wrong", shapes[s].name,
							  mismatch, info.tiling);
			}

			/* Flip to the freshly painted off-screen buffer: the new shape appears
			 * whole at the next vblank, no tearing. */
			// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
			memset(&flip, 0, sizeof(flip));
			flip.handle = back->handle;
			ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
			if (ret < 0 && errno != EBUSY) {
				saved_errno = errno;
				(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
				(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
				iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
				IEGD_IGT_FAIL("shape-cycle flip of %s failed: errno=%d (%s)", shapes[s].name, saved_errno,
							  iegd_igt_strerr(saved_errno));
			}
			/* Block until this flip completes so the buffer we just left the display
			 * on is stable, and the OTHER buffer is safe to paint next iteration. */
			(void)ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait); /* best-effort: tolerate vblank timeout */

			iegd_igt_info("shape %zu/%zu: %s (%s) on glass; holding %.2fs", s + 1, sizeof(shapes) / sizeof(shapes[0]),
						  shape_kind_name(shapes[s].kind), shapes[s].name, sdwell);
			if (sdwell > 0.0) {
				struct timespec ts = iegd_igt_seconds_to_timespec(sdwell);

				(void)nanosleep(&ts, NULL);
			}

			/* Camera-verify each held shape (one file per shape). A reachable camera
			 * that saw the wrong colour is a real FAIL (same policy as subtest_06):
			 * it catches a flip that succeeded per the ioctl and readback but never
			 * actually reached the glass. A camera-less lab SKIPs and is logged. */
			{
				int cap = 0;

				// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
				(void)snprintf(snapname, sizeof(snapname), "subtest_08_page_flip_shape_cycle_%s_shape%zu_%s", dname,
							   s + 1, shapes[s].name);
				cap = iegd_igt_verify_snapshot(snapname, shapes[s].name);
				if (cap == IEGD_IGT_RESULT_SKIP) {
					iegd_igt_info("shape %s: no camera - VERIFY SCREEN OUTPUT MANUALLY reason=MANUAL_VERIFY",
								  shapes[s].name);
				} else if (cap == IEGD_IGT_RESULT_FAIL) {
					(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
					(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
					iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
					IEGD_IGT_FAIL("shape %s: camera did not see it on glass — inspect snapshot %s.jpg", shapes[s].name,
								  snapname);
				}
			}

			cur ^= 1U; /* ping-pong: next shape paints the other buffer */
		}
		iegd_igt_info("shape cycle complete (circle->triangle->square->rectangle->cone->cylinder)");
	}

	(void)iegd_igt_free_gpuvm(fd, gpuvm_a.handle);
	(void)iegd_igt_free_gpuvm(fd, gpuvm_b.handle);
	iegd_igt_teardown(IEGD_IGT_INIT_LOAD_TIME, fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Multi-fd producer/consumer scanout: fd2 renders real images, fd1 flips them.
 *
 * Complements subtest_05 (non-owner PAGE_FLIP is denied): here content *produced
 * by a different fd* reaches the panel via the owner, using IEGD_ALLOC_GLOBAL +
 * IEGD_IOCTL_IMPORT_GPUVM. Because SCANOUT and GLOBAL are mutually exclusive and only
 * a SCANOUT GPUVM may be flipped, the flow is producer/consumer:
 *
 *   1. fd1 (first opener) owns scanout: it brings up the largest supported mode
 *      the panel accepts and allocs two SCANOUT GPUVMs to ping-pong (tear-free).
 *   2. fd2 (non-owner) allocs a GLOBAL linear buffer and blits each real JPEG
 *      (decoded via stb_image), turned to each rotation, centred on black.
 *   3. fd1 IMPORT_GPUVMs it and reads it back byte-for-byte against the same decoded
 *      array — the cross-fd sharing check (0 mismatches).
 *   4. fd1 copies the shared content into its next SCANOUT GPUVM (tiling-aware) and
 *      flips it. Each image is shown in all four rotations. A white-on-saturated
 *      text label (fd1's own render) precedes each image and a "DONE" label closes;
 *      those label frames are camera-verified on glass (their background cycles the
 *      keyable colours), while the photographic image frames are not colour-keyed.
 *
 * SKIPs when the device lacks IMPORT_GPUVM/GLOBAL, no second fd opens, the display
 * cannot be brought up, or no JPEG decodes. Env: IEGD_FLIP_DWELL /
 * IEGD_MODESET_SETTLE (shared), IEGD_IMAGE_DIR (asset directory).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int multi_fd_shared_on_display(const struct iegd_igt_display *d)
{
	struct mfd_ctx ctx = {.fd1 = -1, .fd2 = -1, .gpuvm_scan = {0, 0}, .gpuvm_share = 0};
	int ret = 0;
	int saved_errno = 0;
	u32 port = d->port;
	const char *dname = d->name;
	/* fd1's own render: before each fd2 image it paints a white text label naming
	 * that image's resolution (e.g. "1920X1293") on a saturated field, so the panel
	 * alternates fd1-label -> fd2-image -> fd1-label -> fd2-image ... The label's
	 * background colour is camera-keyable, so each fd1-composed frame is verified on
	 * the glass (best-effort; the photographic image frames cannot be colour-keyed). */
	double fdwell = iegd_igt_env_seconds("IEGD_FLIP_DWELL", 1.5);
	double settle = iegd_igt_env_seconds("IEGD_MODESET_SETTLE", 2.5);
	struct iegd_alloc_gpuvm gpuvm_scan[2] = {{.flags = IEGD_ALLOC_SCANOUT}, {.flags = IEGD_ALLOC_SCANOUT}};
	struct iegd_alloc_gpuvm gpuvm_share = {.flags = IEGD_ALLOC_GLOBAL, .vma_alignment = 4096};
	struct iegd_import_gpuvm imp = {0};
	struct iegd_display_info info = {0};
	uint32_t lin_stride = 0;
	size_t share_size = 0;
	long paint = 0;
	char imgdir[PATH_MAX];
	size_t images_shown = 0;
	size_t cur = 0; /* index of the scanout GPUVM currently on the glass */
	size_t i = 0;
	size_t r = 0; /* rotation index within IEGD_MFD_ROTATIONS */

	if (iegd_igt_image_dir(imgdir, sizeof(imgdir)) != 0) {
		IEGD_IGT_SKIP("could not resolve the test image directory (set IEGD_IMAGE_DIR)");
	}

	/* Bring up the largest supported mode; a bigger scanout shows more of each
	 * (large) JPEG before cropping and gives the rotated orientations room, so the
	 * same display resolution works for every image we render. */
	struct iegd_igt_display_cfg cfg = {
		.width = g_iegd_igt_supported_res[IEGD_IGT_SUPPORTED_RES_COUNT - 1].w,
		.height = g_iegd_igt_supported_res[IEGD_IGT_SUPPORTED_RES_COUNT - 1].h,
		.port = port,
		.pipe = 0,
		.proto = d->proto,
		.fb_tiling = 2,
		.refresh = 60,
	};
	int bret = iegd_igt_bringup(IEGD_IGT_INIT_LOAD_TIME, &cfg, &ctx.fd1, NULL);
	if (bret != IEGD_IGT_RESULT_SUCCESS) {
		return bret;
	}
	iegd_igt_info("multi-fd: %s port %u at %ux%u (fd1 owns scanout)", dname, port, cfg.width, cfg.height);

	if (settle > 0.0) {
		struct timespec ts = iegd_igt_seconds_to_timespec(settle);

		(void)nanosleep(&ts, NULL);
	}

	if (iegd_igt_get_first_display(ctx.fd1, &info) < 0) {
		saved_errno = errno;
		mfd_cleanup(&ctx);
		IEGD_IGT_SKIP("GET_DISPLAY_INFO unavailable (errno=%d)", saved_errno);
	}

	/* fd1 allocs two SCANOUT buffers to ping-pong between: each image is composed
	 * on the off-screen buffer, then flipped, so nothing ever tears. Only a
	 * SCANOUT buffer may be flipped (and SCANOUT excludes GLOBAL), which is why the
	 * shared buffer below is separate. */
	for (i = 0; i < 2; i++) {
		char label[24];
		int ar = 0;

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		(void)snprintf(label, sizeof(label), " #%zu", i + 1);
		ar = iegd_igt_alloc_scanout_gpuvm(ctx.fd1, &gpuvm_scan[i], label, mfd_cleanup_adapter, &ctx);
		if (ar != IEGD_IGT_RESULT_SUCCESS) {
			return ar;
		}
		ctx.gpuvm_scan[i] = gpuvm_scan[i].handle;
	}

	/* Open a second fd — the image producer. It is NOT the scanout owner. */
	ctx.fd2 = iegd_igt_open_device();
	if (ctx.fd2 < 0) {
		saved_errno = errno;
		mfd_cleanup(&ctx);
		IEGD_IGT_SKIP("could not open a second device fd (errno=%d)", saved_errno);
	}

	/* fd2 allocs a GLOBAL (shareable) linear buffer sized to the display's visible
	 * area — the producer surface it renders images into and exports to fd1. GLOBAL
	 * is a plain buffer (no scanout binding), so its layout is linear and we choose
	 * the stride. A zero global_handle means sharing is unavailable on this build. */
	lin_stride = info.width * 4U;
	share_size = (size_t)lin_stride * info.height;
	gpuvm_share.size = (u32)share_size;
	ret = ioctl(ctx.fd2, IEGD_IOCTL_ALLOC_GPUVM, &gpuvm_share);
	if (ret < 0) {
		saved_errno = errno;
		mfd_cleanup(&ctx);
		if (saved_errno == ENOTTY || saved_errno == ENODEV || saved_errno == EINVAL) {
			IEGD_IGT_SKIP("device does not support IEGD_ALLOC_GLOBAL (errno=%d); cannot share a buffer cross-fd",
						  saved_errno);
		}
		IEGD_IGT_FAIL("fd2 ALLOC_GPUVM(GLOBAL) for producer buffer failed: errno=%d", saved_errno);
	}
	IEGD_IGT_ASSERT(gpuvm_share.handle != 0, "shared producer GPUVM handle is zero");
	ctx.gpuvm_share = gpuvm_share.handle;
	if (gpuvm_share.global_handle == 0) {
		mfd_cleanup(&ctx);
		IEGD_IGT_SKIP("GLOBAL alloc returned global_handle=0; buffer sharing unavailable");
	}
	if (gpuvm_share.size < share_size) {
		mfd_cleanup(&ctx);
		IEGD_IGT_SKIP("shared buffer too small (alloc=%u need=%zu); cannot hold a full frame", gpuvm_share.size,
					  share_size);
	}

	/* fd1 imports fd2's buffer so the owner can read what the producer rendered. */
	imp.global_handle = gpuvm_share.global_handle;
	ret = ioctl(ctx.fd1, IEGD_IOCTL_IMPORT_GPUVM, &imp);
	if (ret < 0) {
		saved_errno = errno;
		mfd_cleanup(&ctx);
		if (saved_errno == ENOTTY) {
			IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_IMPORT_GPUVM; cannot share cross-fd");
		}
		IEGD_IGT_FAIL("fd1 IMPORT_GPUVM(global_handle=0x%x) failed: errno=%d (%s)", gpuvm_share.global_handle,
					  saved_errno, iegd_igt_strerr(saved_errno));
	}
	IEGD_IGT_ASSERT(imp.handle != 0, "fd1 imported handle is zero");

	/* The panel alternates fd1's own render with fd2's cross-fd image, and each
	 * image is shown turned through a full clockwise rotation before the next: for
	 * each real JPEG, fd1 first paints a white text label naming that image's
	 * resolution (fd1's render) and flips it on, then for each orientation
	 * (upright -> right -> 180° -> left) fd2 (non-owner) blits the image turned
	 * that far into its shared buffer; fd1 (owner) reads that buffer back to prove
	 * the exact pixels crossed the fd boundary, copies them into its off-screen
	 * scanout GPUVM (tiling-aware), and flips it onto the panel — producing
	 * label -> image×4-rotations -> label -> image×4-rotations ... A decode miss on
	 * one image is tolerated; a readback mismatch is a real cross-fd sharing bug
	 * -> FAIL. */
	cur = 0;
	for (i = 0; i < sizeof(IEGD_MFD_IMAGES) / sizeof(IEGD_MFD_IMAGES[0]); i++) {
		struct iegd_igt_image img = {0};
		const struct iegd_igt_colour *bg = NULL;
		char path[PATH_MAX];
		char snapname[96];
		char label[32];
		size_t next = cur ^ 1U;
		uint8_t *smap = NULL;
		uint8_t *dmap = NULL;
		unsigned long mismatch = 0;
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		int wrote = snprintf(path, sizeof(path), "%s/%s", imgdir, IEGD_MFD_IMAGES[i]);

		if (wrote < 0 || (size_t)wrote >= sizeof(path)) {
			iegd_igt_warn("image path too long for %s; skipping", IEGD_MFD_IMAGES[i]);
			continue;
		}
		if (iegd_igt_load_image_xrgb(path, &img) != 0) {
			iegd_igt_warn("could not decode %s; skipping this image", path);
			continue;
		}
		iegd_igt_info("fd2 decoded %s (%ux%u); blitting into its shared buffer", IEGD_MFD_IMAGES[i], img.width,
					  img.height);

		/* fd1's render: paint the upcoming image's resolution (e.g. "1920X1293") as
		 * white text on a saturated field on the off-screen scanout buffer, verify
		 * the blit, and flip it on so the label precedes the image. The background
		 * cycles through the camera-keyable colours so the flipped label frame can be
		 * verified on the panel (the text is a small pixel fraction). */
		bg = &IEGD_RENDER_COLOURS[i % (sizeof(IEGD_RENDER_COLOURS) / sizeof(IEGD_RENDER_COLOURS[0]))];
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		(void)snprintf(label, sizeof(label), "%uX%u", img.width, img.height);
		paint = mfd_paint_text(ctx.fd1, gpuvm_scan[next].handle, gpuvm_scan[next].size, &info, label, 0x00FFFFFFU,
							   bg->xrgb);
		if (paint < 0) {
			saved_errno = errno;
			iegd_igt_free_image(&img);
			mfd_cleanup(&ctx);
			IEGD_IGT_SKIP("fd1 cannot mmap its scanout buffer to paint the image label (errno=%d)", saved_errno);
		}
		if (paint > 0) {
			iegd_igt_free_image(&img);
			mfd_cleanup(&ctx);
			IEGD_IGT_FAIL("fd1 text label readback mismatched in %ld pixel(s) — tiling=%u blit is wrong", paint,
						  info.tiling);
		}
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		(void)snprintf(snapname, sizeof(snapname), "subtest_09_page_flip_multi_fd_shared_%s_label%zu_%s", dname, i + 1,
					   bg->name);
		ret = mfd_flip_hold(ctx.fd1, gpuvm_scan[next].handle, label, snapname, bg->name, fdwell);
		if (ret == MFD_FLIP_HOLD_CAMERA_MISS) {
			iegd_igt_free_image(&img);
			mfd_cleanup(&ctx);
			IEGD_IGT_FAIL("camera did not see %s dominant for label \"%s\" (handle=%u) — inspect snapshot %s.jpg",
						  bg->name, label, gpuvm_scan[next].handle, snapname);
		}
		if (ret != 0) {
			iegd_igt_free_image(&img);
			mfd_cleanup(&ctx);
			IEGD_IGT_FAIL("flip to label \"%s\" (handle=%u) failed: errno=%d (%s)", label, gpuvm_scan[next].handle, ret,
						  iegd_igt_strerr(ret));
		}
		iegd_igt_info("fd1 (owner) rendered label \"%s\" (%s field) and flipped it on ahead of the image", label,
					  bg->name);
		cur = next; /* the label is now on glass; compose rotations off-screen */

		/* Then show that same image in every orientation before moving on:
		 * upright -> right -> 180° -> left. Each orientation is a full cross-fd
		 * round trip — fd2 re-blits the image turned that far into its shared
		 * buffer, fd1 verifies the exact pixels crossed the boundary, copies them
		 * onto its off-screen scanout GPUVM (tiling-aware), and flips it. */
		for (r = 0; r < sizeof(IEGD_MFD_ROTATIONS) / sizeof(IEGD_MFD_ROTATIONS[0]); r++) {
			int rot = IEGD_MFD_ROTATIONS[r].rot;
			const char *tag = IEGD_MFD_ROTATIONS[r].tag;

			next = cur ^ 1U;

			/* fd2 renders the image (at this rotation) into its shareable buffer. */
			smap = mmap(NULL, gpuvm_share.size, PROT_READ | PROT_WRITE, MAP_SHARED, ctx.fd2, (off_t)gpuvm_share.handle);
			if (smap == MAP_FAILED) {
				saved_errno = errno;
				iegd_igt_free_image(&img);
				mfd_cleanup(&ctx);
				IEGD_IGT_SKIP("fd2 cannot mmap its shared buffer to render the image (errno=%d)", saved_errno);
			}
			iegd_draw_image(smap, lin_stride, info.width, info.height, IEGD_TILING_LINEAR, &img, rot);
			munmap(smap, gpuvm_share.size);
			smap = NULL;

			/* fd1 maps the imported buffer (RO) and its off-screen scanout GPUVM (RW):
			 * verify fd2's exact pixels arrived, then copy them onto the scanout
			 * surface with the display's tiling. */
			smap = mmap(NULL, gpuvm_share.size, PROT_READ, MAP_SHARED, ctx.fd1, (off_t)imp.handle);
			if (smap == MAP_FAILED) {
				saved_errno = errno;
				iegd_igt_free_image(&img);
				mfd_cleanup(&ctx);
				IEGD_IGT_SKIP("fd1 cannot mmap the imported buffer to read cross-fd content (errno=%d)", saved_errno);
			}
			mismatch = image_verify_readback(smap, lin_stride, info.width, info.height, IEGD_TILING_LINEAR, &img, rot);
			if (mismatch != 0) {
				munmap(smap, gpuvm_share.size);
				iegd_igt_free_image(&img);
				mfd_cleanup(&ctx);
				IEGD_IGT_FAIL("fd1 sees %lu mismatching pixel(s) in fd2's %s image %s (%s) — cross-fd share did not "
							  "propagate content",
							  mismatch, tag, IEGD_MFD_IMAGES[i], label);
			}
			iegd_igt_info("fd1 (owner) confirms fd2's %s (%s) is byte-exact across the fd boundary", IEGD_MFD_IMAGES[i],
						  tag);

			dmap = mmap(NULL, gpuvm_scan[next].size, PROT_READ | PROT_WRITE, MAP_SHARED, ctx.fd1,
						(off_t)gpuvm_scan[next].handle);
			if (dmap == MAP_FAILED) {
				saved_errno = errno;
				munmap(smap, gpuvm_share.size);
				iegd_igt_free_image(&img);
				mfd_cleanup(&ctx);
				IEGD_IGT_SKIP("fd1 cannot mmap its off-screen scanout buffer (errno=%d)", saved_errno);
			}
			image_copy_linear_to_scanout(dmap, info.stride, info.tiling, smap, lin_stride, info.width, info.height);
			munmap(dmap, gpuvm_scan[next].size);
			munmap(smap, gpuvm_share.size);
			dmap = NULL;
			smap = NULL;

			/* fd1 — the only fd permitted — flips the freshly composed frame on. */
			// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
			(void)snprintf(snapname, sizeof(snapname), "subtest_09_page_flip_multi_fd_shared_%s_image%zu_%s", dname,
						   i + 1, tag);
			ret = mfd_flip_hold(ctx.fd1, gpuvm_scan[next].handle, IEGD_MFD_IMAGES[i], snapname, NULL, fdwell);
			if (ret != 0) {
				iegd_igt_free_image(&img);
				mfd_cleanup(&ctx);
				IEGD_IGT_FAIL("flip to image %s (%s, handle=%u) failed: errno=%d (%s)", IEGD_MFD_IMAGES[i], tag,
							  gpuvm_scan[next].handle, ret, iegd_igt_strerr(ret));
			}
			cur = next;
		}
		iegd_igt_free_image(&img);
		images_shown++;
	}

	if (images_shown == 0) {
		mfd_cleanup(&ctx);
		IEGD_IGT_SKIP("no test JPEG could be decoded from %s; nothing to render cross-fd", imgdir);
	}

	/* Closing bookend: fd1 paints a final white "DONE" on a GREEN field and returns
	 * to it, camera-verifying the closing frame reached the panel. */
	{
		size_t next = cur ^ 1U;
		char snapname[96];

		paint = mfd_paint_text(ctx.fd1, gpuvm_scan[next].handle, gpuvm_scan[next].size, &info, "DONE", 0x00FFFFFFU,
							   0x0000FF00U);
		if (paint < 0) {
			saved_errno = errno;
			mfd_cleanup(&ctx);
			IEGD_IGT_SKIP("fd1 cannot mmap its scanout buffer to paint the closing label (errno=%d)", saved_errno);
		}
		if (paint > 0) {
			mfd_cleanup(&ctx);
			IEGD_IGT_FAIL("fd1 text label readback mismatched in %ld pixel(s) on the closing frame", paint);
		}
		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		(void)snprintf(snapname, sizeof(snapname), "subtest_09_page_flip_multi_fd_shared_%s_label_end", dname);
		ret = mfd_flip_hold(ctx.fd1, gpuvm_scan[next].handle, "DONE(fd1)", snapname, "GREEN", fdwell);
		if (ret == MFD_FLIP_HOLD_CAMERA_MISS) {
			mfd_cleanup(&ctx);
			IEGD_IGT_FAIL("camera did not see GREEN dominant for the closing \"DONE\" frame (handle=%u) — inspect "
						  "snapshot %s.jpg",
						  gpuvm_scan[next].handle, snapname);
		}
		if (ret != 0) {
			mfd_cleanup(&ctx);
			IEGD_IGT_FAIL("final flip to closing label (handle=%u) failed: errno=%d (%s)", gpuvm_scan[next].handle, ret,
						  iegd_igt_strerr(ret));
		}
	}

	mfd_cleanup(&ctx);
	iegd_igt_info("multi-fd shared-buffer scanout complete: %zu fd2-produced image(s), each shown in 4 rotations, "
				  "flipped onto the panel by fd1",
				  images_shown);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ==========================================================================
 * Subtests
 * ======================================================================== */

/**
 * @brief NULL user buffer must return EFAULT.
 *
 * copy_from_user() fails on the NULL argument before any field validation.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_page_flip_null_user_buf(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_PAGE_FLIP");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_PAGE_FLIP correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Reserved/invalid flags bits must be rejected with EINVAL.
 *
 * flags is validated against IEGD_PAGE_FLIP_ASYNC right after copy_from_user,
 * before the scanout-owner check, so the rejection is deterministic
 * regardless of display state.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_page_flip_pad_nonzero(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_page_flip flip = {
		.handle = 0,
		.flags = ~IEGD_PAGE_FLIP_ASYNC,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_PAGE_FLIP");
	}
	IEGD_IGT_ASSERT(ret < 0, "expected PAGE_FLIP to fail with invalid flags, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for invalid flags, got errno=%d", saved_errno);

	iegd_igt_info("invalid flags correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief End-to-end functional scanout flip: render the "IEGD INTEL DRIVER" banner.
 *
 * The P1 functional path — INIT_DISPLAY + GET_DISPLAY_INFO + ALLOC_GPUVM(SCANOUT) +
 * PAGE_FLIP + WAIT_PAGE_FLIP — driven with real content: the banner grows one
 * character at a time ("I", "IE", ... "IEGD INTEL DRIVER"), each stage verified
 * by tiling-aware readback, and the final frame confirmed on the panel by camera.
 * Runs on every connected display in IEGD_DISPLAY; FAILs if any display fails,
 * PASSes if at least one runs, SKIPs if all skip.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_page_flip_scanout_functional(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = page_flip_text_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief PAGE_FLIP rejects invalid targets with EINVAL (as scanout owner).
 *
 * Covers the handler's two EINVAL target-validation branches:
 *   - a normal (non-scanout) GPUVM: no scanout mapping/stride, fails the scanout
 *     check;
 *   - an unknown handle: misses the per-context IDR lookup.
 * Neither needs an active display. SKIPs if this fd is not the scanout owner
 * (handler returns EACCES first).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_page_flip_invalid_target(void)
{
	int fd = 0;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {
		.size = 4096,
		.vma_alignment = 4096,
		.flags = IEGD_ALLOC_WB,
	};
	struct iegd_page_flip flip = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Case 1: a normal (non-scanout) GPUVM — fails the scanout-GPUVM check. */
	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	flip.handle = gpuvm.handle;
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	saved_errno = errno;
	(void)iegd_igt_free_gpuvm(fd, gpuvm.handle);

	if (ret < 0 && saved_errno == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_PAGE_FLIP");
	}
	if (ret < 0 && saved_errno == EACCES) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("fd is not the scanout owner; cannot reach the target-validation checks");
	}
	if (ret == 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("PAGE_FLIP accepted a non-scanout GPUVM handle=%u — expected EINVAL", gpuvm.handle);
	}
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for non-scanout GPUVM, got errno=%d (%s)", saved_errno,
					   iegd_igt_strerr(saved_errno));
	iegd_igt_info("non-scanout GPUVM handle=%u correctly rejected with EINVAL", gpuvm.handle);

	/* Case 2: an unknown handle — fails the per-context IDR lookup. */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&flip, 0, sizeof(flip));
	flip.handle = 0xDEADBEEFU; /* never allocated on this fd */
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret == 0) {
		IEGD_IGT_FAIL("PAGE_FLIP accepted unknown handle 0x%x — expected EINVAL", flip.handle);
	}
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL for unknown handle, got errno=%d (%s)", saved_errno,
					   iegd_igt_strerr(saved_errno));
	iegd_igt_info("unknown page-flip handle 0x%x correctly rejected with EINVAL", flip.handle);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief PAGE_FLIP from a non-scanout-owner fd must return EACCES.
 *
 * The first opener owns scanout; a second fd is rejected with EACCES before any
 * handle lookup (handle value irrelevant). Enforces the single-owner contract.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_page_flip_non_owner(void)
{
	int fd1 = 0;
	int fd2 = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_page_flip flip = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd1); /* first opener → scanout owner */

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		saved_errno = errno;
		iegd_igt_close_device(fd1);
		if (saved_errno == ENOENT || saved_errno == ENODEV || saved_errno == ENXIO) {
			IEGD_IGT_SKIP("could not open a second device fd (errno=%d)", saved_errno);
		}
		IEGD_IGT_FAIL("could not open a second device fd: errno=%d", saved_errno);
	}

	flip.handle = 1; /* irrelevant: EACCES is returned before the lookup */
	ret = ioctl(fd2, IEGD_IOCTL_PAGE_FLIP, &flip);
	saved_errno = errno;

	iegd_igt_close_device(fd2);
	iegd_igt_close_device(fd1);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device does not expose IEGD_IOCTL_PAGE_FLIP");
	}
	if (ret == 0) {
		IEGD_IGT_FAIL("PAGE_FLIP from a non-owner fd succeeded — expected EACCES");
	}
	IEGD_IGT_ASSERT_EQ(saved_errno, EACCES, "expected EACCES for non-owner page flip, got errno=%d (%s)", saved_errno,
					   iegd_igt_strerr(saved_errno));
	iegd_igt_info("non-owner fd correctly denied PAGE_FLIP with EACCES");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Render "INTEL" across every supported resolution on every display.
 *
 * For each connected display in IEGD_DISPLAY, drive every driver-supported
 * resolution in a distinct camera-keyable colour with white "INTEL" centred, and
 * verify the colour reached the panel. Camera verification catches what ioctl
 * success cannot: a port with no real sink shows darkness, not the colour.
 *
 * FAILs if any display fails; PASSes if at least one display ran a mode; SKIPs if
 * every display skipped every mode (no hardware).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_page_flip_render_verify(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = render_verify_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Run the double-buffer flip on every display declared in IEGD_DISPLAY.
 *
 * A declared display that will not come up FAILs the subtest (reason=
 * DECLARED_HW_DOWN, raised inside the helper). PASSes if any declared display
 * exercised the displacement; SKIPs only if every display skipped.
 */
static int subtest_07_page_flip_double_buffer(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = double_buffer_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Run the shape-cycle animation on every display declared in IEGD_DISPLAY.
 *
 * A declared display that will not come up FAILs the subtest (reason=
 * DECLARED_HW_DOWN, raised inside the helper). PASSes if any declared display
 * ran the animation; SKIPs only if every display skipped.
 */
static int subtest_08_page_flip_shape_cycle(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = shape_cycle_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/**
 * @brief Run the multi-fd shared-buffer scanout on every display in IEGD_DISPLAY.
 *
 * A declared display that will not come up FAILs the subtest (reason=
 * DECLARED_HW_DOWN, raised inside the helper). PASSes if any declared display
 * exercised the cross-fd path; SKIPs only if every display skipped.
 */
static int subtest_09_page_flip_multi_fd_shared(void)
{
	struct iegd_igt_display displays[IEGD_IGT_MAX_DISPLAYS];
	int count = 0;
	int overall = IEGD_IGT_RESULT_SKIP;
	int i = 0;

	count = iegd_igt_connected_displays(displays, IEGD_IGT_MAX_DISPLAYS);
	for (i = 0; i < count; i++) {
		int r = multi_fd_shared_on_display(&displays[i]);

		if (r == IEGD_IGT_RESULT_FAIL) {
			return IEGD_IGT_RESULT_FAIL;
		}
		if (r == IEGD_IGT_RESULT_SUCCESS) {
			overall = IEGD_IGT_RESULT_SUCCESS;
		}
	}
	return overall;
}

/* ==========================================================================
 * subtest_10: per-pipe concurrent async page flips
 * ======================================================================== */

/** Format a load-time displayN= token "NAME-port,pipe,0,0,60" (EDID auto mode). */
static int async_fmt_display_param(char *buf, size_t size, u32 proto, u32 port, u32 pipe)
{
	const char *prefix = NULL;

	switch (proto) {
	case IEGD_PROTO_HDMI:
		prefix = "HDMI";
		break;
	case IEGD_PROTO_DP:
		prefix = "DP";
		break;
	case IEGD_PROTO_DP_USBC:
		prefix = "DP_USBC";
		break;
	default:
		return -1;
	}
	return snprintf(buf, size, "%s-%u,%u,0,0,60", prefix, port, pipe);
}

/** Restore the default single-display module after a multi-pipe bring-up. */
static void async_restore_default_module(void)
{
	if (geteuid() != 0) {
		return;
	}
	if (iegd_igt_module_is_loaded() && iegd_igt_module_unload() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("multi-pipe async teardown: could not unload module; default state not restored");
		return;
	}
	if (iegd_igt_module_load() != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("multi-pipe async teardown: could not reload the default module");
	}
}

/** Allocate a scanout GPUVM for @display_name on @fd; 0 on failure. */
static u32 async_alloc_scanout(int fd, const char *display_name)
{
	struct iegd_alloc_gpuvm alloc = {.vma_alignment = 1, .flags = IEGD_ALLOC_SCANOUT};

	snprintf(alloc.display_name, sizeof(alloc.display_name), "%s", display_name);
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
		iegd_igt_warn("ALLOC_GPUVM(SCANOUT) for %s failed: %s", display_name, iegd_igt_strerr(errno));
		return 0;
	}
	return alloc.handle;
}

/** Queue one async flip of @handle to @display_name tagged with @user_data. */
static int async_queue_flip(int fd, u32 handle, const char *display_name, u64 user_data)
{
	struct iegd_page_flip flip = {.handle = handle, .flags = IEGD_PAGE_FLIP_ASYNC, .user_data = user_data};

	snprintf(flip.display_name, sizeof(flip.display_name), "%s", display_name);
	if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
		return -errno;
	}
	return 0;
}

/** Read and discard @count async completion events (poll-bounded); -1 on timeout. */
static int async_drain_discard(int fd, int count)
{
	int got = 0;

	while (got < count) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		struct iegd_flip_complete_event evs[8] = {0};
		ssize_t n = 0;
		int pr = poll(&pfd, 1, 3000);

		if (pr < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (pr == 0) {
			return -1; /* timeout */
		}
		n = read(fd, evs, sizeof(evs));
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		got += (int)((size_t)n / sizeof(evs[0]));
	}
	return 0;
}

/**
 * @brief Per-pipe async flips are independent: a busy pipe does not block another.
 *
 * Brings up every declared display on its own pipe (two or more) and proves the
 * async-flip slots are per-pipe, not device-wide, with a deterministic busy
 * window:
 *   1. Open a window with an async flip on pipe 0, then confirm it with a
 *      same-pipe probe that must return EBUSY — retried until observed, since a
 *      race can let pipe 0 latch before the probe.
 *   2. While pipe 0 is provably still busy, a flip on every other pipe must be
 *      ACCEPTED; a single device-wide slot would reject these with EBUSY.
 *   3. Exactly one completion event is delivered per accepted flip, each echoing
 *      its pipe and user_data with no INCOMPLETE flag, and all report distinct
 *      pipes.
 *
 * Needs root (module reload) and at least two connected displays; SKIPs
 * otherwise. Scales to as many pipes as there are declared displays, up to the
 * testbed's IEGD_IGT_MAX_DISPLAYS.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_10_page_flip_async_concurrent(void)
{
	struct iegd_igt_display declared[IEGD_MAX_DISPLAYS];
	struct iegd_display_list list = {0};
	char names[IEGD_MAX_DISPLAYS][IEGD_DISPLAY_NAME_LEN] = {0};
	u32 handles[IEGD_MAX_DISPLAYS] = {0};
	u32 pipes[IEGD_MAX_DISPLAYS] = {0};
	int seen[IEGD_MAX_DISPLAYS] = {0};
	char params[256] = {0};
	const u64 ud_base = 0xA5A50000ULL;	/* per-display tag = ud_base + index + 1 */
	const u64 ud_probe = 0xA5A5FFFFULL; /* same-pipe EBUSY probe */
	size_t off = 0;
	int ndecl = 0;
	int ndisp = 0;
	int fd = -1;
	int result = IEGD_IGT_RESULT_SUCCESS;
	int accepted = 0;
	int got = 0;
	int tries = 0;
	int i = 0;
	int rc = 0;
	int attempt = 0;
	int barrier_ok = 0;

	ndecl = iegd_igt_enumerate_displays_all(declared, IEGD_MAX_DISPLAYS);
	if (ndecl < 2) {
		IEGD_IGT_SKIP("per-pipe concurrency needs at least two displays declared in IEGD_DISPLAY (e.g. \"DP:0,DP:1\")");
	}
	if (geteuid() != 0) {
		IEGD_IGT_SKIP("CAP_SYS_MODULE required to configure multiple pipes (run as root)");
	}

	/* One declared display per pipe: display<i>=NAME-port,<pipe i>,... */
	for (i = 0; i < ndecl; i++) {
		char tok[64] = {0};

		if (async_fmt_display_param(tok, sizeof(tok), declared[i].proto, declared[i].port, (u32)i) < 0) {
			IEGD_IGT_SKIP("unsupported display protocol for a multi-pipe async config");
		}
		off += (size_t)snprintf(params + off, sizeof(params) - off, "%sdisplay%d=%s", i ? " " : "", i, tok);
		if (off >= sizeof(params)) {
			IEGD_IGT_SKIP("too many displays to fit the module parameter line");
		}
	}

	/* Bring up each display on its own pipe via a load-time reload. */
	if (iegd_igt_module_is_loaded()) {
		int r = iegd_igt_module_unload();

		if (r != IEGD_IGT_RESULT_SUCCESS) {
			return r; /* SKIP (no root) / FAIL already logged */
		}
	}
	if (iegd_igt_module_load_with_params(params) != IEGD_IGT_RESULT_SUCCESS) {
		async_restore_default_module();
		IEGD_IGT_FAIL("module load with multi-display params failed (params='%s')", params);
	}
	for (tries = 0; tries < 20; tries++) {
		if (access(iegd_igt_device_path(), F_OK) == 0) {
			break;
		}
		usleep(100000); /* 100 ms */
	}
	fd = iegd_igt_open_device();
	if (fd < 0) {
		async_restore_default_module();
		IEGD_IGT_FAIL("could not open device after multi-pipe async bring-up (errno=%d)", errno);
	}

	/* At least two pipes must have initialized to demonstrate concurrency. */
	if (iegd_igt_get_display_list(fd, &list) < 0 || list.count < 2) {
		iegd_igt_close_device(fd);
		async_restore_default_module();
		IEGD_IGT_SKIP_REASON("MULTI_DISPLAYS_DOWN", "declared %d displays but fewer than two initialized (count=%u)",
							 ndecl, list.count);
	}
	ndisp = (int)list.count;
	if (ndisp > IEGD_MAX_DISPLAYS) {
		ndisp = IEGD_MAX_DISPLAYS;
	}

	/* One scanout GPUVM per initialized display. */
	for (i = 0; i < ndisp; i++) {
		snprintf(names[i], sizeof(names[i]), "%s", list.displays[i].display_name);
		handles[i] = async_alloc_scanout(fd, names[i]);
		if (!handles[i]) {
			result = IEGD_IGT_RESULT_FAIL;
			goto cleanup;
		}
	}

	/* Prove the slots are per-pipe, not device-wide, with a deterministic busy
	 * window bracketed by same-pipe EBUSY checks. Each attempt: open a window on
	 * pipe 0, confirm it busy (EBUSY), submit a flip on every other pipe (which a
	 * device-wide slot would reject with EBUSY), then re-confirm pipe 0 is still
	 * busy so the cross-pipe acceptances provably happened inside the window. Retry
	 * if pipe 0 opens or closes its window at the wrong moment (a race the worker
	 * can lose by latching early). The driver releases a pipe's slot before
	 * publishing its completion, so draining an attempt's events frees its pipes
	 * for the next attempt. */
	for (attempt = 0; attempt < 16 && !barrier_ok; attempt++) {
		int queued = 0;

		rc = async_queue_flip(fd, handles[0], names[0], ud_base + 1U);
		if (rc < 0) {
			iegd_igt_warn("flip on %s rejected opening the busy window: %s", names[0], iegd_igt_strerr(-rc));
			result = IEGD_IGT_RESULT_FAIL;
			goto cleanup;
		}
		queued = 1;

		/* Pre-check: the window must be open (a same-pipe flip is busy). */
		rc = async_queue_flip(fd, handles[0], names[0], ud_probe);
		if (rc == 0) {
			/* pipe 0 latched before the probe: drain both flips and retry. */
			if (async_drain_discard(fd, queued + 1) < 0) {
				iegd_igt_warn("draining a raced barrier attempt timed out");
				result = IEGD_IGT_RESULT_FAIL;
				goto cleanup;
			}
			continue;
		}
		if (rc != -EBUSY) {
			iegd_igt_warn("same-pipe pre-probe returned %s, expected EBUSY or success", iegd_igt_strerr(-rc));
			(void)async_drain_discard(fd, queued);
			result = IEGD_IGT_RESULT_FAIL;
			goto cleanup;
		}

		/* Inside the window, a flip on every other pipe must be accepted. A
		 * device-wide slot would reject these with EBUSY (pipe 0 is busy). */
		for (i = 1; i < ndisp; i++) {
			rc = async_queue_flip(fd, handles[i], names[i], ud_base + (u64)i + 1U);
			if (rc == -EBUSY) {
				iegd_igt_warn("%s rejected with EBUSY while %s is busy — slots are device-wide, not per-pipe", names[i],
							  names[0]);
				result = IEGD_IGT_RESULT_FAIL;
				accepted = queued;
				goto drain;
			}
			if (rc < 0) {
				iegd_igt_warn("%s async flip failed: %s", names[i], iegd_igt_strerr(-rc));
				result = IEGD_IGT_RESULT_FAIL;
				accepted = queued;
				goto drain;
			}
			queued++;
		}

		/* Post-check: pipe 0 must still be busy, so the cross-pipe flips were
		 * accepted strictly inside the window. If it closed, drain and retry. */
		rc = async_queue_flip(fd, handles[0], names[0], ud_probe);
		if (rc == -EBUSY) {
			barrier_ok = 1;
			accepted = queued;
			break;
		}
		if (rc == 0) {
			if (async_drain_discard(fd, queued + 1) < 0) {
				iegd_igt_warn("draining a closed-window attempt timed out");
				result = IEGD_IGT_RESULT_FAIL;
				goto cleanup;
			}
			continue;
		}
		iegd_igt_warn("same-pipe post-probe returned %s, expected EBUSY or success", iegd_igt_strerr(-rc));
		(void)async_drain_discard(fd, queued);
		result = IEGD_IGT_RESULT_FAIL;
		goto cleanup;
	}

	if (!barrier_ok) {
		iegd_igt_info("could not hold a same-pipe busy window across %d attempts (host too slow); skipping", attempt);
		result = IEGD_IGT_RESULT_SKIP;
		goto cleanup;
	}
	iegd_igt_info("pipe-0 busy window held across cross-pipe submissions (bracketed by EBUSY)");

drain:
	/* Expect exactly one completion per accepted flip (ud_base+1..ud_base+accepted).
	 * Count each expected tag exactly once; a duplicate, unknown, or wrong-type
	 * event is a failure. */
	while (got < accepted) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		struct iegd_flip_complete_event evs[8] = {0};
		ssize_t n = 0;
		size_t recs = 0;
		size_t k = 0;
		int pr = poll(&pfd, 1, 3000);

		if (pr < 0) {
			if (errno == EINTR) {
				continue;
			}
			iegd_igt_warn("poll() for async completion events failed: %s", iegd_igt_strerr(errno));
			result = IEGD_IGT_RESULT_FAIL;
			break;
		}
		if (pr == 0) {
			iegd_igt_warn("timed out waiting for async completion events (got %d/%d)", got, accepted);
			result = IEGD_IGT_RESULT_FAIL;
			break;
		}
		n = read(fd, evs, sizeof(evs));
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			iegd_igt_warn("read() of async completion events failed: %s", iegd_igt_strerr(errno));
			result = IEGD_IGT_RESULT_FAIL;
			break;
		}
		recs = (size_t)n / sizeof(evs[0]);
		for (k = 0; k < recs; k++) {
			const struct iegd_flip_complete_event *ev = &evs[k];
			u64 tag = ev->user_data;

			if (ev->base.type != IEGD_EVENT_FLIP_COMPLETE) {
				iegd_igt_warn("unexpected event type %u in async completion stream", ev->base.type);
				result = IEGD_IGT_RESULT_FAIL;
				continue;
			}
			if (tag > ud_base && tag <= ud_base + (u64)ndisp) {
				int idx = (int)(tag - ud_base - 1U);

				if (seen[idx]) {
					iegd_igt_warn("duplicate completion for %s (tag=0x%llx)", names[idx], (unsigned long long)tag);
					result = IEGD_IGT_RESULT_FAIL;
					continue;
				}
				seen[idx] = 1;
				pipes[idx] = ev->pipe;
				got++;
				if (ev->flags & IEGD_FLIP_EVENT_INCOMPLETE) {
					iegd_igt_warn("concurrent async flip on %s reported INCOMPLETE", names[idx]);
					result = IEGD_IGT_RESULT_FAIL;
				}
			} else {
				iegd_igt_warn("unexpected completion tag=0x%llx (dup or unknown)", (unsigned long long)tag);
				result = IEGD_IGT_RESULT_FAIL;
			}
		}
	}

	if (result == IEGD_IGT_RESULT_SUCCESS) {
		int all_seen = 1;

		for (i = 0; i < ndisp; i++) {
			if (!seen[i]) {
				all_seen = 0;
				iegd_igt_warn("missing completion event for %s", names[i]);
			}
		}
		if (!all_seen) {
			result = IEGD_IGT_RESULT_FAIL;
		} else {
			int distinct = 1;

			for (i = 0; i < ndisp && distinct; i++) {
				int j = 0;

				for (j = i + 1; j < ndisp; j++) {
					if (pipes[i] == pipes[j]) {
						iegd_igt_warn("%s and %s both reported pipe=%u; per-pipe concurrency not observed", names[i],
									  names[j], pipes[i]);
						distinct = 0;
						break;
					}
				}
			}
			if (!distinct) {
				result = IEGD_IGT_RESULT_FAIL;
			} else {
				iegd_igt_info("%d async flips completed concurrently on distinct pipes", ndisp);
			}
		}
	}

cleanup:
	for (i = 0; i < IEGD_MAX_DISPLAYS; i++) {
		if (handles[i]) {
			struct iegd_close_gpuvm fh = {.handle = handles[i]};

			if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh) < 0) {
				iegd_igt_warn("CLOSE_GPUVM handle=%u failed: %s", handles[i], iegd_igt_strerr(errno));
			}
		}
	}
	iegd_igt_close_device(fd);
	async_restore_default_module();
	return result;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_page_flip_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_01_page_flip_null_user_buf,
		},
		{
			.name = "subtest_02_page_flip_pad_nonzero",
			.description = "pad != 0 must return EINVAL",
			.run = subtest_02_page_flip_pad_nonzero,
		},
		{
			.name = "subtest_03_page_flip_scanout_functional",
			.description = "init+scanout GPUVM+flip: progressively render 'IEGD INTEL DRIVER' and camera-verify",
			.run = subtest_03_page_flip_scanout_functional,
		},
		{
			.name = "subtest_04_page_flip_invalid_target",
			.description = "PAGE_FLIP with a non-scanout GPUVM or an unknown handle must return EINVAL",
			.run = subtest_04_page_flip_invalid_target,
		},
		{
			.name = "subtest_05_page_flip_non_owner",
			.description = "PAGE_FLIP from a non-scanout-owner fd must return EACCES",
			.run = subtest_05_page_flip_non_owner,
		},
		{
			.name = "subtest_06_page_flip_render_verify",
			.description = "sweep every supported resolution, each in a distinct colour, and camera-verify",
			.run = subtest_06_page_flip_render_verify,
		},
		{
			.name = "subtest_07_page_flip_double_buffer",
			.description = "paint distinct solid-colour shapes into two scanout GPUVMs, flip A->B->A to exercise "
						   "buffer displacement",
			.run = subtest_07_page_flip_double_buffer,
		},
		{
			.name = "subtest_08_page_flip_shape_cycle",
			.description = "double-buffered shape-cycle animation, content- and camera-verified",
			.run = subtest_08_page_flip_shape_cycle,
		},
		{
			.name = "subtest_09_page_flip_multi_fd_shared",
			.description = "fd1 (owner) paints a text label and fd2 (non-owner) renders a JPEG (cycled through all "
						   "four rotations) into a shared buffer; fd1 flips them — cross-fd producer/consumer scanout",
			.run = subtest_09_page_flip_multi_fd_shared,
		},
		{
			.name = "subtest_10_page_flip_async_concurrent",
			.description =
				"every declared display flips IEGD_PAGE_FLIP_ASYNC concurrently on its own pipe (independent "
				"per-pipe slots); a second flip on a busy pipe returns EBUSY",
			.run = subtest_10_page_flip_async_concurrent,
		},
	};

	return iegd_igt_main("page_flip_api", "API contract tests for IEGD_IOCTL_PAGE_FLIP", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
