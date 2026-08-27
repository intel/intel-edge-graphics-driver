/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * JPEG loading for IEGD-IGT tests, wrapping the vendored stb_image decoder.
 *
 * The decoder is the same single-header library the display render tests use
 * (test/stb_image.h). It is not warning-clean under the suite's
 * -Wall -Wextra -Werror, so this translation unit is built with relaxed flags
 * (see the Makefile) and exposes only the narrow API in iegd_igt_image.h.
 */

#include "iegd_igt_image.h"

#include <libgen.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Decode JPEG only — smaller, and avoids the codec paths that trip the strict
 * warning set. STB_IMAGE_IMPLEMENTATION emits the definitions here, once. */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#include "test/stb_image.h"

int iegd_igt_load_image_xrgb(const char *path, struct iegd_igt_image *out)
{
	int w = 0;
	int h = 0;
	int channels = 0;
	unsigned char *rgba = NULL;
	uint32_t *pixels = NULL;
	long count = 0;
	long i = 0;

	if (!path || !out) {
		return -1;
	}

	/* Force 4 channels (RGBA) so the byte layout is fixed regardless of the
	 * source JPEG's component count — exactly how iegd_render_test loads them. */
	rgba = stbi_load(path, &w, &h, &channels, 4);
	if (!rgba || w <= 0 || h <= 0) {
		if (rgba) {
			stbi_image_free(rgba);
		}
		return -1;
	}

	/* Guard the pixel-count multiply against overflow before allocating: don't
	 * assume 64-bit long or rely on the decoder's internal dimension cap. Bound
	 * each dimension so w*h and the byte size (count * 4) cannot wrap SIZE_MAX,
	 * which would otherwise undersize the buffer and let the loop below write out
	 * of bounds. 1<<14 per side keeps count*4 <= 2^30 (safe even on 32-bit
	 * size_t) while sitting far above any real frame (4K is 3840x2160). */
	if (w > (1 << 14) || h > (1 << 14)) {
		stbi_image_free(rgba);
		return -1;
	}

	count = (long)w * (long)h;
	pixels = malloc((size_t)count * sizeof(*pixels));
	if (!pixels) {
		stbi_image_free(rgba);
		return -1;
	}

	/* RGBA (stb) -> XRGB8888 (0x00RRGGBB), alpha dropped. */
	for (i = 0; i < count; i++) {
		uint32_t r = rgba[i * 4 + 0];
		uint32_t g = rgba[i * 4 + 1];
		uint32_t b = rgba[i * 4 + 2];

		pixels[i] = (r << 16) | (g << 8) | b;
	}

	stbi_image_free(rgba);

	out->pixels = pixels;
	out->width = (uint32_t)w;
	out->height = (uint32_t)h;
	return 0;
}

void iegd_igt_free_image(struct iegd_igt_image *img)
{
	if (!img) {
		return;
	}
	free(img->pixels);
	img->pixels = NULL;
	img->width = 0;
	img->height = 0;
}

int iegd_igt_image_dir(char *out, size_t n)
{
	/* NOLINTNEXTLINE(concurrency-mt-unsafe) - single-threaded test helper */
	const char *env = getenv("IEGD_IMAGE_DIR");
	char exe[PATH_MAX];
	ssize_t len = 0;
	char *dir = NULL;
	int wrote = 0;

	if (!out || n == 0) {
		return -1;
	}

	if (env && *env) {
		wrote = snprintf(out, n, "%s", env);
		return (wrote > 0 && (size_t)wrote < n) ? 0 : -1;
	}

	/* exe = <root>/test/iegd-igt/<objdir>/bin/<test>; the JPEG assets live in
	 * <root>/test/ alongside stb_image.h. dirname four times climbs
	 * bin -> <objdir> -> iegd-igt -> test. */
	len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (len <= 0) {
		return -1;
	}
	exe[len] = '\0';

	/* NOLINTNEXTLINE(concurrency-mt-unsafe) - single-threaded test helper */
	dir = dirname(exe); /* .../<objdir>/bin */
	/* NOLINTNEXTLINE(concurrency-mt-unsafe) - single-threaded test helper */
	dir = dirname(dir); /* .../<objdir> */
	/* NOLINTNEXTLINE(concurrency-mt-unsafe) - single-threaded test helper */
	dir = dirname(dir); /* .../iegd-igt */
	/* NOLINTNEXTLINE(concurrency-mt-unsafe) - single-threaded test helper */
	dir = dirname(dir); /* .../test */

	wrote = snprintf(out, n, "%s", dir);
	return (wrote > 0 && (size_t)wrote < n) ? 0 : -1;
}
