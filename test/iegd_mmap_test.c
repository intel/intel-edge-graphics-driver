/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include "iegd_ioctl.h"
#include "debug.h"

#define BUFFER_SIZE (4 * 1024 * 1024) /* 4 MB */

/**
 * @brief Main entry point for the IEGD mmap test program.
 *
 * Tests buffer allocation, mmap, write, and cleanup functionality.
 *
 * @return 0 on success, nonzero on error.
 */
int main()
{
	int fd = 0;
	struct iegd_alloc_gpuvm alloc_args;
	struct iegd_close_gpuvm free_args = {0};
	void *mapped_addr = NULL;
	unsigned int *data = NULL;
	int ret = 0;
	int status = 0;
	pid_t child = 0;
	size_t mapped_size = 0;
	size_t i = 0;

	INFO("IEGD Buffer mmap Test\n");
	INFO("=====================\n");

	/* Open the device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", strerror(errno));
		ERR("Make sure the iegd driver is loaded and /dev/iegd exists\n");
		ERR("You can load the driver with: sudo insmod ../iegd.ko\n");
		return 1;
	}

	/* Allocate a buffer */
	INFO("\nAllocating %d byte buffer...\n", BUFFER_SIZE);
	memset(&alloc_args, 0, sizeof(alloc_args));
	alloc_args.size = BUFFER_SIZE;
	alloc_args.vma_alignment = 4096; /* Page-aligned */

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_ALLOC_GPUVM failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	INFO("✓ Buffer allocated successfully\n");
	INFO("  Handle:     0x%08x\n", alloc_args.handle);
	INFO("  GPU Addr:   0x%016llx\n", (unsigned long long)alloc_args.gpu_addr);
	INFO("  Size:       %u bytes\n", (unsigned int)alloc_args.size);

	/* Map the buffer to user space */
	INFO("\nMapping buffer to user space...\n");
	mapped_addr = mmap(NULL, BUFFER_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
	if (mapped_addr == MAP_FAILED) {
		ERR("mmap failed: %s\n", strerror(errno));
		ERR("  Handle: 0x%08x\n", alloc_args.handle);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	INFO("✓ Buffer mapped successfully at %p\n", mapped_addr);
	mapped_size = BUFFER_SIZE;

	/* Write 0xdeadbeef to the buffer */
	INFO("\nWriting 0xdeadbeef to buffer...\n");
	data = (unsigned int *)mapped_addr;
	for (i = 0; i < BUFFER_SIZE / sizeof(unsigned int); i++) {
		data[i] = 0xdeadbeef;
	}

	INFO("✓ Wrote 0xdeadbeef to %zu integers\n", BUFFER_SIZE / sizeof(unsigned int));

	/* Verify all values are 0xdeadbeef */
	INFO("\nVerifying buffer contents...\n");
	int verify_failed = 0;
	for (i = 0; i < BUFFER_SIZE / sizeof(unsigned int); i++) {
		if (data[i] != 0xdeadbeef) {
			ERR("Verification failed at index %zu (byte 0x%zx): expected 0xdeadbeef, got 0x%08x\n", i,
				i * sizeof(*data), data[i]);
			verify_failed = 1;
			break;
		}
	}

	if (!verify_failed) {
		INFO("✓ Verification passed! All values are 0xdeadbeef\n");
	} else {
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	/* Fork to trigger VMA duplication/open+close path */
	INFO("\nForking child process to validate shared mapping...\n");
	child = fork();
	if (child < 0) {
		ERR("fork failed: %s\n", strerror(errno));
		munmap(mapped_addr, mapped_size);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	if (child == 0) {
		unsigned int child_before = data[0];
		data[0] = 0xC0FFEE00;
		INFO("Child: read 0x%08x and wrote 0x%08x at [0]\n", child_before, data[0]);
		_exit(0);
	}

	ret = waitpid(child, &status, 0);
	if (ret < 0) {
		ERR("waitpid failed: %s\n", strerror(errno));
		munmap(mapped_addr, mapped_size);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		ERR("Child process failed (status=%d)\n", status);
		munmap(mapped_addr, mapped_size);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	/* Validate shared mapping: data[0] should contain child's written value */
	INFO("Validating shared mapping: checking if data[0] == 0xC0FFEE00...\n");
	if (data[0] != 0xC0FFEE00) {
		ERR("✗ Shared mapping FAILED: parent reads 0x%08x, expected 0xC0FFEE00 (child's value)\n", data[0]);
		ERR("  This indicates the mapping is NOT properly shared between parent and child\n");
		munmap(mapped_addr, mapped_size);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	INFO("✓ Shared mapping validated: parent successfully read child's written value\n");
	INFO("✓ Child process completed; parent now reads [0] = 0x%08x\n", data[0]);

	/* Unmap the buffer */
	INFO("\nUnmapping buffer...\n");
	ret = munmap(mapped_addr, mapped_size);
	if (ret < 0) {
		ERR("munmap failed: %s\n", strerror(errno));
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}
	INFO("✓ Buffer unmapped successfully\n");

	/* Free the buffer */
	INFO("\nFreeing buffer...\n");
	free_args.handle = alloc_args.handle;
	ret = ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_CLOSE_GPUVM failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	INFO("✓ Buffer freed successfully\n");

	/* Test: mmap with SMALLER size than buffer (should fail with EINVAL) */
	INFO("\n\nTest: mmap with smaller size than buffer\n");
	INFO("=========================================\n");

	memset(&alloc_args, 0, sizeof(alloc_args));
	alloc_args.size = BUFFER_SIZE;
	alloc_args.vma_alignment = 4096;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_ALLOC_GPUVM failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	INFO("Allocated %d byte buffer (handle=0x%08x)\n", BUFFER_SIZE, alloc_args.handle);

	/* Try to mmap with half the buffer size (should fail) */
	size_t small_size = BUFFER_SIZE / 2;
	INFO("Attempting to mmap with size %zu bytes (half of %d)...\n", small_size, BUFFER_SIZE);

	void *small_mapped = mmap(NULL, small_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
	if (small_mapped == MAP_FAILED) {
		if (errno == EINVAL) {
			INFO("✓ mmap with smaller size correctly rejected with EINVAL\n");
		} else {
			ERR("mmap failed with unexpected error: %s (expected EINVAL)\n", strerror(errno));
			free_args.handle = alloc_args.handle;
			ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
			close(fd);
			return 1;
		}
	} else {
		ERR("✗ mmap with smaller size should have failed but succeeded!\n");
		munmap(small_mapped, small_size);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	free_args.handle = alloc_args.handle;
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
	INFO("✓ Buffer freed successfully\n");

	/* Test: mmap with LARGER size than buffer (should fail with EINVAL) */
	INFO("\n\nTest: mmap with larger size than buffer\n");
	INFO("========================================\n");

	memset(&alloc_args, 0, sizeof(alloc_args));
	alloc_args.size = BUFFER_SIZE;
	alloc_args.vma_alignment = 4096;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_ALLOC_GPUVM failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	INFO("Allocated %d byte buffer (handle=0x%08x)\n", BUFFER_SIZE, alloc_args.handle);

	/* Try to mmap with double the buffer size (should fail) */
	size_t large_size = BUFFER_SIZE * 2;
	INFO("Attempting to mmap with size %zu bytes (double of %d)...\n", large_size, BUFFER_SIZE);

	void *large_mapped = mmap(NULL, large_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
	if (large_mapped == MAP_FAILED) {
		if (errno == EINVAL) {
			INFO("✓ mmap with larger size correctly rejected with EINVAL\n");
		} else {
			ERR("mmap failed with unexpected error: %s (expected EINVAL)\n", strerror(errno));
			free_args.handle = alloc_args.handle;
			ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
			close(fd);
			return 1;
		}
	} else {
		ERR("✗ mmap with larger size should have failed but succeeded!\n");
		munmap(large_mapped, large_size);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	free_args.handle = alloc_args.handle;
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
	INFO("✓ Buffer freed successfully\n");

	/* Test: allocate and mmap a WC buffer */
	INFO("\n\nTest: WC buffer allocation and mmap\n");
	INFO("====================================\n");

	memset(&alloc_args, 0, sizeof(alloc_args));
	alloc_args.size = BUFFER_SIZE;
	alloc_args.vma_alignment = 4096;
	alloc_args.flags = 0; /* WC is default */

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_ALLOC_GPUVM (WC) failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	INFO("✓ WC buffer allocated (handle=0x%08x, gpu_addr=0x%016llx)\n", alloc_args.handle,
		 (unsigned long long)alloc_args.gpu_addr);

	/* Map the WC buffer to user space */
	void *wc_mapped = mmap(NULL, BUFFER_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
	if (wc_mapped == MAP_FAILED) {
		ERR("mmap (WC) failed: %s\n", strerror(errno));
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	INFO("✓ WC buffer mapped at %p\n", wc_mapped);

	/* Write pattern and verify */
	INFO("Writing 0xCAFEBABE to WC buffer...\n");
	data = (unsigned int *)wc_mapped;
	for (i = 0; i < BUFFER_SIZE / sizeof(unsigned int); i++) {
		data[i] = 0xCAFEBABE;
	}

	verify_failed = 0;
	for (i = 0; i < BUFFER_SIZE / sizeof(unsigned int); i++) {
		if (data[i] != 0xCAFEBABE) {
			ERR("WC verification failed at index %zu (byte 0x%zx): expected 0xCAFEBABE, got 0x%08x\n", i,
				i * sizeof(*data), data[i]);
			verify_failed = 1;
			break;
		}
	}

	if (!verify_failed) {
		INFO("✓ WC buffer verification passed\n");
	} else {
		munmap(wc_mapped, BUFFER_SIZE);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	munmap(wc_mapped, BUFFER_SIZE);
	free_args.handle = alloc_args.handle;
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
	INFO("✓ WC buffer cleaned up successfully\n");

	/* Test: allocate and mmap a WB buffer (explicit IEGD_ALLOC_WB flag) */
	INFO("\n\nTest: WB buffer allocation and mmap\n");
	INFO("====================================\n");

	memset(&alloc_args, 0, sizeof(alloc_args));
	alloc_args.size = BUFFER_SIZE;
	alloc_args.vma_alignment = 4096;
	alloc_args.flags = IEGD_ALLOC_WB;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_ALLOC_GPUVM (WB) failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	INFO("✓ WB buffer allocated (handle=0x%08x, gpu_addr=0x%016llx)\n", alloc_args.handle,
		 (unsigned long long)alloc_args.gpu_addr);

	void *wb_mapped = mmap(NULL, BUFFER_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
	if (wb_mapped == MAP_FAILED) {
		ERR("mmap (WB) failed: %s\n", strerror(errno));
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	INFO("✓ WB buffer mapped at %p\n", wb_mapped);

	INFO("Writing 0x12345678 to WB buffer...\n");
	data = (unsigned int *)wb_mapped;
	for (i = 0; i < BUFFER_SIZE / sizeof(unsigned int); i++) {
		data[i] = 0x12345678;
	}

	verify_failed = 0;
	for (i = 0; i < BUFFER_SIZE / sizeof(unsigned int); i++) {
		if (data[i] != 0x12345678) {
			ERR("WB verification failed at index %zu (byte 0x%zx): expected 0x12345678, got 0x%08x\n", i,
				i * sizeof(*data), data[i]);
			verify_failed = 1;
			break;
		}
	}

	if (!verify_failed) {
		INFO("✓ WB buffer verification passed\n");
	} else {
		munmap(wb_mapped, BUFFER_SIZE);
		free_args.handle = alloc_args.handle;
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		close(fd);
		return 1;
	}

	munmap(wb_mapped, BUFFER_SIZE);
	free_args.handle = alloc_args.handle;
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
	INFO("✓ WB buffer cleaned up successfully\n");

	/* Close the device */
	close(fd);

	INFO("\n✓ All tests passed successfully!\n");
	return 0;
}
