/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "iegd_ioctl.h"
#include "debug.h"

#define MIN_BUFFER_SIZE (4 * 1024)		  /* 4 KB */
#define MAX_BUFFER_SIZE (2 * 1024 * 1024) /* 2 MB */
#define MIN_ALIGNMENT 4096				  /* 4 KB minimum alignment */
#define MAX_ALIGNMENT (64 * 1024)		  /* 64 KB max alignment */

/* Structure to track allocated buffers */
struct buffer_info
{
	u32 handle;
	u64 gpu_addr;
	u32 size;
	void *mapped_addr;
};

/**
 * @brief Get a random number between min and max (inclusive).
 */
static u32 random_range(u32 min, u32 max) { return min + (rand() % (max - min + 1)); }

/**
 * @brief Get a random alignment value (power of 2).
 */
static u32 random_alignment(void)
{
	u32 align = MIN_ALIGNMENT;
	u32 multiplier = random_range(0, 4); /* 0 to 4 doubling steps */
	u32 i = 0;

	for (i = 0; i < multiplier; i++) {
		align *= 2;
		if (align > MAX_ALIGNMENT) {
			align = MAX_ALIGNMENT;
			break;
		}
	}

	return align;
}

/**
 * @brief Shuffle an array using Fisher-Yates algorithm.
 */
static void shuffle_indices(int *indices, int count)
{
	for (int i = count - 1; i > 0; i--) {
		int j = rand() % (i + 1);
		int temp = indices[i];
		indices[i] = indices[j];
		indices[j] = temp;
	}
}

/**
 * @brief Main entry point for the IEGD memory stress test program.
 *
 * Tests stress allocation, mapping, writing, and cleanup of multiple buffers.
 *
 * @return 0 on success, nonzero on error.
 */
int main()
{
	int fd = 0;
	struct sysinfo si;
	unsigned long long ram_size = 0;
	unsigned long long target_size = 0;
	unsigned long long allocated_size = 0;
	struct buffer_info *buffers = NULL;
	int buffer_count = 0;
	int buffer_capacity = 1000; /* Initial capacity */
	int ret = 0;
	int *free_order = NULL;

	/* Seed random number generator */
	srand((unsigned int)time(NULL));

	INFO("IEGD Memory Stress Test\n");
	INFO("========================\n");

	/* Get system RAM size */
	if (sysinfo(&si) != 0) {
		ERR("Failed to get system info: %s\n", strerror(errno));
		return 1;
	}

	ram_size = (unsigned long long)si.totalram * si.mem_unit;
	target_size = (ram_size * 3) / 4; /* 3/4 of RAM */

	if (target_size == 0) {
		ERR("Computed target_size is zero (ram_size=%llu); cannot run stress test\n", ram_size);
		return 1;
	}

	INFO("\nSystem Information:\n");
	INFO("  Total RAM:     %llu MB\n", ram_size / (1024 * 1024));
	INFO("  Target alloc:  %llu MB (75%% of RAM)\n", target_size / (1024 * 1024));
	INFO("  Strategy:      Allocate until failure or target reached\n");

	/* Open the device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", strerror(errno));
		ERR("Make sure the iegd driver is loaded and /dev/iegd exists\n");
		ERR("You can load the driver with: sudo insmod ../iegd.ko\n");
		return 1;
	}

	INFO("✓ Opened /dev/iegd\n");

	/* Allocate buffer tracking array */
	buffers = (struct buffer_info *)calloc(buffer_capacity, sizeof(struct buffer_info));
	if (!buffers) {
		ERR("Failed to allocate buffer tracking array\n");
		close(fd);
		return 1;
	}

	INFO("\nStarting buffer allocation stress test...\n");
	INFO("=========================================\n");

	/* Allocation loop */
	int allocation_num = 0;
	while (allocated_size < target_size) {
		struct iegd_alloc_gpuvm alloc_args;
		u32 buffer_size = 0;
		u32 alignment = 0;
		void *mapped_addr = NULL;

		/* Expand buffer array if needed */
		if (buffer_count >= buffer_capacity) {
			buffer_capacity *= 2;
			struct buffer_info *new_buffers =
				(struct buffer_info *)realloc(buffers, buffer_capacity * sizeof(struct buffer_info));
			if (!new_buffers) {
				ERR("Failed to expand buffer tracking array\n");
				break;
			}
			buffers = new_buffers;
		}

		/* Generate random buffer size and alignment */
		buffer_size = random_range(MIN_BUFFER_SIZE, MAX_BUFFER_SIZE);
		alignment = random_alignment();

		allocation_num++;

		/* Allocate buffer */
		memset(&alloc_args, 0, sizeof(alloc_args));
		alloc_args.size = buffer_size;
		alloc_args.vma_alignment = alignment;

		ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
		if (ret < 0) {
			INFO("\n✗ Allocation failed after %d buffers: %s\n", buffer_count, strerror(errno));
			INFO("  Requested size: %u bytes, alignment: %u\n", buffer_size, alignment);
			break;
		}

		/* Map the buffer to user space */
		mapped_addr = mmap(NULL, buffer_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
		if (mapped_addr == MAP_FAILED) {
			INFO("\n✗ Mapping failed after %d buffers: %s\n", buffer_count, strerror(errno));
			/* Free the allocated buffer */
			struct iegd_close_gpuvm free_args = {0};
			free_args.handle = alloc_args.handle;
			ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
			break;
		}

		/* Write data to the buffer */
		unsigned int *data = (unsigned int *)mapped_addr;
		u32 pattern = (u32)rand();
		for (size_t i = 0; i < buffer_size / sizeof(unsigned int); i++) {
			data[i] = pattern;
		}

		/* Store buffer information */
		buffers[buffer_count].handle = alloc_args.handle;
		buffers[buffer_count].gpu_addr = alloc_args.gpu_addr;
		buffers[buffer_count].size = buffer_size;
		buffers[buffer_count].mapped_addr = mapped_addr;
		buffer_count++;

		allocated_size += buffer_size;

		/* Progress update every 100 allocations */
		if (allocation_num % 100 == 0) {
			INFO("  Allocated %d buffers, total: %llu MB / %llu MB (%.1f%%)\n", buffer_count,
				 allocated_size / (1024 * 1024), target_size / (1024 * 1024),
				 (double)allocated_size * 100.0 / (double)target_size);
		}
	}

	INFO("\n✓ Allocation phase complete!\n");
	INFO("  Total buffers:     %d\n", buffer_count);
	INFO("  Total allocated:   %llu MB\n", allocated_size / (1024 * 1024));
	INFO("  Target was:        %llu MB\n", target_size / (1024 * 1024));
	INFO("  Percentage:        %.1f%%\n", (double)allocated_size * 100.0 / (double)target_size);
	INFO("  Reached target:    %s\n", allocated_size >= target_size ? "Yes" : "No (allocation/mmap failed)");

	if (buffer_count == 0) {
		ERR("\nNo buffers were allocated!\n");
		free(buffers);
		close(fd);
		return 1;
	}

	/* Create random order for freeing buffers */
	INFO("\nCreating random free order...\n");
	free_order = (int *)malloc(buffer_count * sizeof(int));
	if (!free_order) {
		ERR("Failed to allocate free order array\n");
		/* Fall back to sequential freeing */
		free_order = (int *)malloc(buffer_count * sizeof(int));
		if (!free_order) {
			ERR("Failed to allocate free order array even for sequential\n");
			free(buffers);
			close(fd);
			return 1;
		}
		for (int i = 0; i < buffer_count; i++) {
			free_order[i] = i;
		}
	} else {
		/* Initialize indices */
		for (int i = 0; i < buffer_count; i++) {
			free_order[i] = i;
		}
		/* Shuffle for random order */
		shuffle_indices(free_order, buffer_count);
	}

	INFO("✓ Random order created\n");

	/* Free all buffers in random order */
	INFO("\nFreeing buffers in random order...\n");
	INFO("====================================\n");
	int freed_count = 0;
	for (int i = 0; i < buffer_count; i++) {
		int idx = free_order[i];
		struct iegd_close_gpuvm free_args = {0};

		/* Unmap first */
		ret = munmap(buffers[idx].mapped_addr, buffers[idx].size);
		if (ret < 0) {
			ERR("✗ Failed to unmap buffer %d (handle 0x%08x): %s\n", idx, buffers[idx].handle, strerror(errno));
			continue;
		}

		/* Then free */
		free_args.handle = buffers[idx].handle;
		ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		if (ret < 0) {
			ERR("✗ Failed to free buffer %d (handle 0x%08x): %s\n", idx, buffers[idx].handle, strerror(errno));
			continue;
		}

		freed_count++;

		/* Progress update every 100 frees */
		if ((i + 1) % 100 == 0) {
			INFO("  Freed %d / %d buffers\n", i + 1, buffer_count);
		}
	}

	INFO("\n✓ Freeing phase complete!\n");
	INFO("  Buffers freed:    %d / %d\n", freed_count, buffer_count);

	/* Clean up */
	free(free_order);
	free(buffers);
	close(fd);

	INFO("\n✓ Memory stress test completed successfully!\n");

	if (freed_count != buffer_count) {
		ERR("\n✗ Warning: Not all buffers were freed (%d / %d)\n", freed_count, buffer_count);
		return 1;
	}

	return 0;
}
