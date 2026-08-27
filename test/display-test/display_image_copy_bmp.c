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

/* Load BMP file and convert to XRGB8888 format */
int load_bmp(const char *filename, uint32_t **pixels, uint32_t *width, uint32_t *height)
{
	FILE *fp = NULL;
	struct bmp_header header;
	struct bmp_info_header info;
	uint8_t *bmp_data = NULL;
	uint32_t *output = NULL;
	int32_t x = 0, y = 0;
	uint32_t row_size = 0;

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
	row_size = ((info.bits * info.width + 31) / 32) * 4;

	/* Allocate buffer for BMP data */
	bmp_data = malloc(row_size * (*height));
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
	if (fread(bmp_data, row_size * (*height), 1, fp) != 1) {
		fprintf(stderr, "Failed to read BMP pixel data\n");
		free(bmp_data);
		fclose(fp);
		return -1;
	}

	fclose(fp);

	/* Allocate output buffer */
	output = malloc((*width) * (*height) * sizeof(uint32_t));
	if (!output) {
		perror("malloc");
		free(bmp_data);
		return -1;
	}

	/* Convert BMP to XRGB8888 */
	/* BMP is stored bottom-up (unless height is negative) */
	int bottom_up = (info.height > 0);

	for (y = 0; y < (int32_t)(*height); y++) {
		uint32_t src_y = bottom_up ? (*height - 1 - y) : y;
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
			output[y * (*width) + x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
		}
	}

	free(bmp_data);
	*pixels = output;
	return 0;
}

static void free_bo_handle(int fd, u32 handle)
{
	struct iegd_bo_handle args = {.handle = handle, .reserved = 0};

	if (ioctl(fd, IEGD_IOCTL_FREE_BO, &args) < 0) {
		perror("IEGD_IOCTL_FREE_BO");
	}
}

int main(int argc, char **argv)
{
	int fd = 0, ret = 0;
	struct iegd_display_info display_info;
	struct iegd_alloc_bo alloc_bo = {0};
	struct iegd_page_flip flip = {0};
	uint32_t pipe = 0;
	uint32_t *image_data = NULL;
	uint32_t *fb_buffer = NULL;
	uint32_t img_width = 0, img_height = 0;
	uint32_t x = 0, y = 0;
	struct iegd_page_flip_wait wb;
	size_t fb_size = 0;

	if (argc < 2) {
		fprintf(stderr, "Usage: %s [-p pipe] <image.bmp>\n", argv[0]);
		return 1;
	}

	{
		int opt = 0;

		while ((opt = getopt(argc, argv, "p:")) != -1) { // NOLINT(concurrency-mt-unsafe)
			if (opt == 'p') {
				char *end = NULL;
				unsigned long val = strtoul(optarg, &end, 10);

				if (*end != '\0' || val > IEGD_MAX_PIPE) {
					fprintf(stderr, "Invalid pipe '%s' (must be 0-%u)\n", optarg, IEGD_MAX_PIPE);
					return 1;
				}
				pipe = (uint32_t)val;
			} else {
				fprintf(stderr, "Usage: %s [-p pipe] <image.bmp>\n", argv[0]);
				return 1;
			}
		}
		if (optind >= argc) {
			fprintf(stderr, "Usage: %s [-p pipe] <image.bmp>\n", argv[0]);
			return 1;
		}
	}

	wb = (struct iegd_page_flip_wait){.pipe = pipe, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};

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

	/* Query active display geometry for scanout BO allocation */
	ret = ioctl(fd, IEGD_IOCTL_GET_DISPLAY_INFO, &display_info);
	if (ret < 0) {
		perror("IEGD_IOCTL_GET_DISPLAY_INFO");
		close(fd);
		free(image_data);
		return 1;
	}

	if (display_info.stride % sizeof(uint32_t) != 0) {
		fprintf(stderr, "Invalid scanout stride (not 4-byte aligned): %u\n", display_info.stride);
		close(fd);
		free(image_data);
		return 1;
	}
	if (display_info.stride < display_info.width * sizeof(uint32_t)) {
		fprintf(stderr, "Invalid scanout stride (too small for width): stride=%u width=%u\n", display_info.stride,
				display_info.width);
		close(fd);
		free(image_data);
		return 1;
	}
	if (display_info.height != 0 && (size_t)display_info.stride > SIZE_MAX / display_info.height) {
		fprintf(stderr, "Scanout size overflow: stride=%u height=%u\n", display_info.stride, display_info.height);
		close(fd);
		free(image_data);
		return 1;
	}
	fb_size = (size_t)display_info.stride * display_info.height;
	if (!fb_size) {
		fprintf(stderr, "Invalid scanout size derived from display info\n");
		close(fd);
		free(image_data);
		return 1;
	}

	alloc_bo.size = 0; /* ignored for IEGD_ALLOC_SCANOUT */
	alloc_bo.vma_alignment = 1;
	alloc_bo.flags = IEGD_ALLOC_SCANOUT;
	alloc_bo.pad = 0;
	ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, &alloc_bo);
	if (ret < 0) {
		int saved_errno = errno;
		if (saved_errno == EACCES) {
			fprintf(stderr, "IEGD_IOCTL_ALLOC_BO(SCANOUT): not the display owner "
							"(another process holds scanout/page-flip permission)\n");
		} else {
			perror("IEGD_IOCTL_ALLOC_BO(SCANOUT)");
		}
		close(fd);
		free(image_data);
		return (saved_errno == EACCES) ? 0 : 1;
	}

	printf("Display: %ux%u stride=%u tiling=%u, scanout BO handle=0x%x size=%u bytes\n", display_info.width,
		   display_info.height, display_info.stride, display_info.tiling, alloc_bo.handle, alloc_bo.size);

	if (alloc_bo.size < fb_size) {
		fprintf(stderr, "Allocated scanout BO too small: alloc=%u required=%zu\n", alloc_bo.size, fb_size);
		free_bo_handle(fd, alloc_bo.handle);
		close(fd);
		free(image_data);
		return 1;
	}

	fb_buffer = mmap(NULL, alloc_bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc_bo.handle);
	if (fb_buffer == MAP_FAILED) {
		perror("mmap");
		free_bo_handle(fd, alloc_bo.handle);
		close(fd);
		free(image_data);
		return 1;
	}

	/* Clear framebuffer buffer to black */
	memset(fb_buffer, 0, alloc_bo.size);

	/* Center the image on the screen */
	uint32_t offset_x = (display_info.width > img_width) ? (display_info.width - img_width) / 2 : 0;
	uint32_t offset_y = (display_info.height > img_height) ? (display_info.height - img_height) / 2 : 0;

	/* Copy image to framebuffer buffer (centered or cropped) */
	for (y = 0; y < img_height && (y + offset_y) < display_info.height; y++) {
		for (x = 0; x < img_width && (x + offset_x) < display_info.width; x++) {
			uint32_t img_idx = y * img_width + x;
			put_pixel(fb_buffer, x + offset_x, y + offset_y, display_info.stride, display_info.tiling,
					  image_data[img_idx]);
		}
	}

	/*
	 * Rendering is complete in fb_buffer (back buffer). Now present it:
	 * query completed_seq, flip to front, then wait for vblank confirmation.
	 */
	printf("Displaying image (%ux%u) centered at (%u, %u)...\n", img_width, img_height, offset_x, offset_y);
	do {
		ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		perror("IEGD_IOCTL_WAIT_PAGE_FLIP(query)");
		munmap(fb_buffer, alloc_bo.size);
		free_bo_handle(fd, alloc_bo.handle);
		free(image_data);
		close(fd);
		return 1;
	}
	wb.flags = 0;

	flip.handle = alloc_bo.handle;
	flip.pad = 0;
	ret = ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip);
	if (ret < 0) {
		perror("IEGD_IOCTL_PAGE_FLIP");
		munmap(fb_buffer, alloc_bo.size);
		free_bo_handle(fd, alloc_bo.handle);
		free(image_data);
		close(fd);
		return 1;
	}

	do {
		ret = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wb);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		perror("IEGD_IOCTL_WAIT_PAGE_FLIP");
		munmap(fb_buffer, alloc_bo.size);
		free_bo_handle(fd, alloc_bo.handle);
		free(image_data);
		close(fd);
		return 1;
	}

	printf("Image displayed successfully. Press Enter to exit...\n");
	getchar();

	munmap(fb_buffer, alloc_bo.size);
	free_bo_handle(fd, alloc_bo.handle);
	free(image_data);
	close(fd);
	return 0;
}
