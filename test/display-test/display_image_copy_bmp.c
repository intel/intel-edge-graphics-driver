/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
/*
 * Test program for displaying BMP images via copy ioctl
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include "iegd_ioctl.h"
#include "iegd_tiles_helper.h"

#pragma pack(push, 1)
struct bmp_header
{
	uint16_t type; /* Magic identifier: "BM" */
	uint32_t size; /* File size in bytes */
	uint16_t reserved1;
	uint16_t reserved2;
	uint32_t offset; /* Offset to image data */
};

struct bmp_info_header
{
	uint32_t size;			  /* Header size in bytes */
	int32_t width;			  /* Width of image */
	int32_t height;			  /* Height of image */
	uint16_t planes;		  /* Number of color planes */
	uint16_t bits;			  /* Bits per pixel */
	uint32_t compression;	  /* Compression type */
	uint32_t imagesize;		  /* Image size in bytes */
	int32_t xresolution;	  /* Pixels per meter */
	int32_t yresolution;	  /* Pixels per meter */
	uint32_t ncolors;		  /* Number of colors */
	uint32_t importantcolors; /* Important colors */
};
#pragma pack(pop)

/* Upper bound for each BMP allocation; 16384x16384 at 32bpp is 1 GiB */
#define MAX_BMP_ALLOC_SIZE ((size_t)1 << 30)

/* Load BMP file and convert to XRGB8888 format */
int load_bmp(const char *filename, uint32_t **pixels, uint32_t *width, uint32_t *height)
{
	FILE *fp = NULL;
	struct bmp_header header;
	struct bmp_info_header info;
	uint8_t *bmp_data = NULL;
	uint32_t *output = NULL;
	int32_t x = 0, y = 0;
	size_t row_size = 0;
	size_t bmp_size = 0;
	size_t out_size = 0;

	fp = fopen(filename, "rb");
	if (!fp) {
		perror("fopen");
		return -1;
	}

	/* Read BMP header */
	if (fread(&header, sizeof(header), 1, fp) != 1) {
		fprintf(stderr, "Failed to read BMP header\n");
		fclose(fp);
		return -1;
	}

	/* Verify BMP signature */
	if (header.type != 0x4D42) { /* "BM" */
		fprintf(stderr, "Not a valid BMP file\n");
		fclose(fp);
		return -1;
	}

	/* Read BMP info header */
	if (fread(&info, sizeof(info), 1, fp) != 1) {
		fprintf(stderr, "Failed to read BMP info header\n");
		fclose(fp);
		return -1;
	}

	/* Validate BMP format */
	if (info.bits != 24 && info.bits != 32) {
		fprintf(stderr, "Only 24-bit and 32-bit BMP files are supported (got %d-bit)\n", info.bits);
		fclose(fp);
		return -1;
	}

	if (info.compression != 0) {
		fprintf(stderr, "Compressed BMP files are not supported\n");
		fclose(fp);
		return -1;
	}

	if (info.width <= 0 || info.height == 0 || info.width > 16384 || info.height < -16384 || info.height > 16384) {
		fprintf(stderr, "BMP dimensions out of range: %dx%d\n", info.width, info.height);
		fclose(fp);
		return -1;
	}

	*width = (uint32_t)info.width;
	*height = (uint32_t)(info.height < 0 ? -info.height : info.height);

	printf("BMP Info: %dx%d, %d-bit\n", *width, *height, info.bits);

	/* Calculate row size with padding (rows are aligned to 4 bytes) */
	row_size = (((size_t)info.bits * (size_t)info.width + 31) / 32) * 4;
	bmp_size = row_size * (size_t)(*height);
	out_size = (size_t)(*width) * (size_t)(*height) * sizeof(uint32_t);

	if (bmp_size == 0 || bmp_size > MAX_BMP_ALLOC_SIZE || out_size == 0 || out_size > MAX_BMP_ALLOC_SIZE) {
		fprintf(stderr, "BMP image size out of range\n");
		fclose(fp);
		return -1;
	}

	/* Allocate buffer for BMP data */
	bmp_data = malloc(bmp_size);
	if (!bmp_data) {
		perror("malloc");
		fclose(fp);
		return -1;
	}

	/* Seek to pixel data */
	if (fseek(fp, header.offset, SEEK_SET) != 0) {
		fprintf(stderr, "Failed to seek to BMP pixel data\n");
		free(bmp_data);
		fclose(fp);
		return -1;
	}

	/* Read pixel data */
	if (fread(bmp_data, bmp_size, 1, fp) != 1) {
		fprintf(stderr, "Failed to read BMP pixel data\n");
		free(bmp_data);
		fclose(fp);
		return -1;
	}

	fclose(fp);

	/* Allocate output buffer */
	output = malloc(out_size);
	if (!output) {
		perror("malloc");
		free(bmp_data);
		return -1;
	}

	/* Convert BMP to XRGB8888 */
	/* BMP is stored bottom-up (unless height is negative) */
	int bottom_up = (info.height > 0);

	for (y = 0; y < (int32_t)(*height); y++) {
		size_t src_y = bottom_up ? (*height - 1 - (uint32_t)y) : (uint32_t)y;
		uint8_t *row = bmp_data + (src_y * row_size);

		for (x = 0; x < (int32_t)(*width); x++) {
			uint8_t b = 0, g = 0, r = 0, a = 0;

			if (info.bits == 24) {
				b = row[x * 3 + 0];
				g = row[x * 3 + 1];
				r = row[x * 3 + 2];
				a = 0xFF;
			} else { /* 32-bit */
				b = row[x * 4 + 0];
				g = row[x * 4 + 1];
				r = row[x * 4 + 2];
				a = row[x * 4 + 3];
			}

			/* XRGB8888 format */
			output[((size_t)y * (*width)) + (size_t)x] =
				((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
		}
	}

	free(bmp_data);
	*pixels = output;
	return 0;
}

static void free_gpuvm_handle(int fd, u32 handle)
{
	struct iegd_close_gpuvm args = {.handle = handle, .reserved = 0};

	if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &args) < 0) {
		perror("IEGD_IOCTL_CLOSE_GPUVM");
	}
}

static int discover_all_displays(int fd, struct iegd_display_info *displays, int max_displays)
{
	struct iegd_display_list list = {0};
	int count = 0;

	if (ioctl(fd, IEGD_IOCTL_GET_DISPLAY_LIST, &list) < 0) {
		return -1;
	}
	count = (int)list.count;
	if (count > max_displays) {
		count = max_displays;
	}
	memcpy(displays, list.displays, (size_t)count * sizeof(*displays));
	return count;
}

#define MAX_BMP_OUTPUT_DISPLAYS 4

struct bmp_output_display
{
	struct iegd_display_info info;
	struct iegd_alloc_gpuvm alloc_gpuvm;
	uint32_t *fb_buffer;
};

int main(int argc, char **argv)
{
	int fd = 0, ret = 0;
	uint32_t *image_data = NULL;
	uint32_t img_width = 0, img_height = 0;
	uint32_t x = 0, y = 0;
	char *selector = NULL;
	struct bmp_output_display displays[MAX_BMP_OUTPUT_DISPLAYS] = {{{0}}};
	int display_count = 0;
	int display_denied = 0;

	if (argc < 2) {
		fprintf(stderr, "Usage: %s [-d display] <image.bmp>\n", argv[0]);
		return 1;
	}

	{
		int opt = 0;

		while ((opt = getopt(argc, argv, "d:")) != -1) { // NOLINT(concurrency-mt-unsafe)
			if (opt == 'd') {
				selector = optarg;
			} else {
				fprintf(stderr, "Usage: %s [-d display] <image.bmp>\n", argv[0]);
				return 1;
			}
		}
		if (optind >= argc) {
			fprintf(stderr, "Usage: %s [-d display] <image.bmp>\n", argv[0]);
			return 1;
		}
	}

	/* Load BMP file */
	printf("Loading BMP file: %s\n", argv[optind]);
	if (load_bmp(argv[optind], &image_data, &img_width, &img_height) < 0) {
		fprintf(stderr, "Failed to load BMP file\n");
		return 1;
	}

	/* Open device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		perror("open");
		free(image_data);
		return 1;
	}

	if (selector && selector[0] != '\0') {
		struct iegd_display_info found[MAX_BMP_OUTPUT_DISPLAYS] = {{0}};

		display_count = discover_all_displays(fd, found, MAX_BMP_OUTPUT_DISPLAYS);
		if (display_count < 0) {
			perror("IEGD_IOCTL_GET_DISPLAY_LIST");
			close(fd);
			free(image_data);
			return 1;
		}
		for (int i = 0; i < display_count; i++) {
			if (strcmp(found[i].display_name, selector) == 0) {
				displays[0].info = found[i];
				display_count = 1;
				break;
			}
		}
		if (display_count != 1 || strcmp(displays[0].info.display_name, selector) != 0) {
			fprintf(stderr, "Display %s not found\n", selector);
			close(fd);
			free(image_data);
			return 1;
		}
	} else {
		struct iegd_display_info found[MAX_BMP_OUTPUT_DISPLAYS] = {{0}};
		display_count = discover_all_displays(fd, found, MAX_BMP_OUTPUT_DISPLAYS);
		if (display_count < 0) {
			perror("IEGD_IOCTL_GET_DISPLAY_LIST");
			close(fd);
			free(image_data);
			return 1;
		}
		for (int i = 0; i < display_count; i++) {
			displays[i].info = found[i];
		}
	}

	if (display_count == 0) {
		fprintf(stderr, "No active displays found\n");
		close(fd);
		free(image_data);
		return 1;
	}

	for (int d = 0; d < display_count; d++) {
		struct bmp_output_display *disp = &displays[d];
		char target_name[IEGD_DISPLAY_NAME_LEN] = {0};
		size_t fb_size = 0;

		snprintf(target_name, sizeof(target_name), "%s", disp->info.display_name);

		printf("Output display: %s (index %u)%s\n", disp->info.display_name, disp->info.display_index,
			   selector ? "" : " [default/all enabled]");

		if (disp->info.stride % sizeof(uint32_t) != 0 || disp->info.stride < disp->info.width * sizeof(uint32_t) ||
			(disp->info.height != 0 && (size_t)disp->info.stride > SIZE_MAX / disp->info.height)) {
			fprintf(stderr, "Invalid scanout geometry for %s\n", disp->info.display_name);
			ret = -1;
			goto cleanup;
		}
		fb_size = (size_t)disp->info.stride * disp->info.height;
		if (!fb_size) {
			fprintf(stderr, "Invalid scanout size derived from display info for %s\n", disp->info.display_name);
			ret = -1;
			goto cleanup;
		}

		disp->alloc_gpuvm.size = 0; /* ignored for IEGD_ALLOC_SCANOUT */
		disp->alloc_gpuvm.vma_alignment = 1;
		disp->alloc_gpuvm.flags = IEGD_ALLOC_SCANOUT;
		snprintf(disp->alloc_gpuvm.display_name, sizeof(disp->alloc_gpuvm.display_name), "%s", target_name);
		disp->alloc_gpuvm.pad = 0;

		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &disp->alloc_gpuvm);
		if (ret < 0) {
			if (errno == EACCES) {
				fprintf(stderr, "IEGD_IOCTL_ALLOC_GPUVM(SCANOUT): not the display owner "
								"(another process holds scanout/page-flip permission)\n");
				display_denied = 1;
			} else {
				perror("IEGD_IOCTL_ALLOC_GPUVM(SCANOUT)");
			}
			goto cleanup;
		}

		printf("Display: %ux%u stride=%u tiling=%u, scanout GPUVM handle=0x%x size=%u bytes\n", disp->info.width,
			   disp->info.height, disp->info.stride, disp->info.tiling, disp->alloc_gpuvm.handle,
			   disp->alloc_gpuvm.size);

		if (disp->alloc_gpuvm.size < fb_size) {
			fprintf(stderr, "Allocated scanout GPUVM too small for %s\n", disp->info.display_name);
			ret = -1;
			goto cleanup;
		}

		disp->fb_buffer =
			mmap(NULL, disp->alloc_gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)disp->alloc_gpuvm.handle);
		if (disp->fb_buffer == MAP_FAILED) {
			disp->fb_buffer = NULL;
			perror("mmap");
			ret = -1;
			goto cleanup;
		}

		memset(disp->fb_buffer, 0, disp->alloc_gpuvm.size);

		uint32_t offset_x = (disp->info.width > img_width) ? (disp->info.width - img_width) / 2 : 0;
		uint32_t offset_y = (disp->info.height > img_height) ? (disp->info.height - img_height) / 2 : 0;

		for (y = 0; y < img_height && (y + offset_y) < disp->info.height; y++) {
			for (x = 0; x < img_width && (x + offset_x) < disp->info.width; x++) {
				uint32_t img_idx = (y * img_width) + x;
				put_pixel(disp->fb_buffer, x + offset_x, y + offset_y, disp->info.stride, disp->info.tiling,
						  image_data[img_idx]);
			}
		}

		struct iegd_page_flip_wait wb = {.flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
		struct iegd_page_flip flip = {.handle = disp->alloc_gpuvm.handle, .flags = 0};
		snprintf(wb.display_name, sizeof(wb.display_name), "%s", target_name);
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", target_name);

		printf("Displaying image (%ux%u) centered at (%u, %u) on %s...\n", img_width, img_height, offset_x, offset_y,
			   disp->info.display_name);
		do {
			ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
		} while (ret < 0 && errno == EINTR);
		if (ret < 0) {
			perror("IEGD_IOCTL_WAIT_PAGE_FLIP(query)");
			goto cleanup;
		}
		wb.flags = 0;

		ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
		if (ret < 0) {
			perror("IEGD_IOCTL_PAGE_FLIP");
			goto cleanup;
		}

		do {
			ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
		} while (ret < 0 && errno == EINTR);
		if (ret < 0) {
			perror("IEGD_IOCTL_WAIT_PAGE_FLIP");
			goto cleanup;
		}
	}

	printf("Image displayed successfully. Press Enter to exit...\n");
	getchar();

cleanup:
	for (int d = 0; d < display_count; d++) {
		if (displays[d].fb_buffer && displays[d].fb_buffer != MAP_FAILED) {
			munmap(displays[d].fb_buffer, displays[d].alloc_gpuvm.size);
		}
		if (displays[d].alloc_gpuvm.handle) {
			free_gpuvm_handle(fd, displays[d].alloc_gpuvm.handle);
		}
	}
	if (image_data) {
		free(image_data);
	}
	if (fd >= 0) {
		close(fd);
	}
	if (display_denied) {
		return 0;
	}
	return ret < 0 ? 1 : 0;
}
