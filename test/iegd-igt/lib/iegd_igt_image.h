/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_image.h
 * @brief Minimal JPEG loader for IEGD-IGT tests.
 *
 * Thin wrapper over the vendored single-header stb_image decoder. The decoder
 * itself is not clean under the suite's -Wall -Wextra -Werror, so its
 * implementation is confined to iegd_igt_image.c (built with relaxed flags) and
 * only this narrow, warning-clean API is exposed to test translation units.
 */
#ifndef IEGD_IGT_IMAGE_H
#define IEGD_IGT_IMAGE_H

#include <stddef.h>
#include <stdint.h>

/**
 * @brief A decoded image in packed XRGB8888 (0x00RRGGBB) host memory.
 *
 * @c pixels is a row-major @c width * @c height array owned by the struct;
 * release it with iegd_igt_free_image(). The alpha byte is always 0 — callers
 * that compare against scanout content should mask to RGB.
 */
struct iegd_igt_image
{
	uint32_t *pixels; /**< width*height XRGB8888 pixels (0x00RRGGBB), or NULL */
	uint32_t width;	  /**< image width in pixels */
	uint32_t height;  /**< image height in pixels */
};

/**
 * @brief Decode a JPEG file into an XRGB8888 pixel array.
 *
 * @param path Path to a JPEG file.
 * @param out  Output image; populated only on success.
 * @return 0 on success, -1 on failure (decode error, unreadable file, OOM).
 */
int iegd_igt_load_image_xrgb(const char *path, struct iegd_igt_image *out);

/**
 * @brief Free the pixel buffer owned by @p img and zero the struct.
 *
 * Safe to call on an all-zero / already-freed struct (no-op).
 *
 * @param img Image to release (may be NULL).
 */
void iegd_igt_free_image(struct iegd_igt_image *img);

/**
 * @brief Resolve the directory that holds the test image assets.
 *
 * Uses $IEGD_IMAGE_DIR when set, otherwise derives the location from the test
 * binary path (the shared test/ directory that also holds stb_image.h).
 *
 * @param out Buffer to receive a null-terminated directory path (no trailing /).
 * @param n   Size of @p out in bytes.
 * @return 0 on success, -1 if the path could not be resolved / did not fit.
 */
int iegd_igt_image_dir(char *out, size_t n);

#endif /* IEGD_IGT_IMAGE_H */
