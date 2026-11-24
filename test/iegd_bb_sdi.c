/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#include <iegd_ioctl.h>

#include "iegd_test_err.h"

#define INSTR_CLIENT_SHIFT 29
#define INSTR_MI_CLIENT 0x0
#define __INSTR(client) ((client) << INSTR_CLIENT_SHIFT)
#define MI_INSTR(opcode, flags) (__INSTR(INSTR_MI_CLIENT) | (opcode) << 23 | (flags))
#define MI_NOOP MI_INSTR(0, 0)
#define MI_STORE_DWORD_IMM_GEN4 MI_INSTR(0x20, 2)
#define MI_BATCH_BUFFER_END MI_INSTR(0x0a, 0)

struct iegd_gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu_addr;
	uint32_t *map;
};

/**
 * iegd_new_gpuvm - Allocate a new GPUVM
 * @fd: Open file descriptor for /dev/iegd
 * @size: Size of the buffer to allocate
 * Returns: Pointer to allocated iegd_gpuvm struct, or NULL on failure
 */
static struct iegd_gpuvm *iegd_new_gpuvm(int fd, uint32_t size)
{
	struct iegd_gpuvm *gpuvm = calloc(1, sizeof(*gpuvm));
	struct iegd_alloc_gpuvm alloc = {
		.size = size,
		.vma_alignment = 4096,
	};
	int ret = 0;

	if (!gpuvm) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to allocate iegd_gpuvm struct\n");
		return NULL;
	}

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_ALLOC_GPUVM failed: %s\n", IEGD_TEST_STRERR(errno));
		free(gpuvm);
		return NULL;
	}

	gpuvm->size = size;
	gpuvm->handle = alloc.handle;
	gpuvm->gpu_addr = alloc.gpu_addr;
	printf("  Allocated GPUVM: handle=0x%x gpu_addr=0x%llx size=%u\n", gpuvm->handle,
		   (unsigned long long)gpuvm->gpu_addr, gpuvm->size);
	return gpuvm;
}

static void iegd_free_gpuvm(int fd, struct iegd_gpuvm *gpuvm)
{
	struct iegd_close_gpuvm destroy = {
		.handle = gpuvm->handle,
	};

	if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &destroy) < 0)
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_CLOSE_GPUVM failed for handle 0x%x: %s\n", gpuvm->handle,
					  IEGD_TEST_STRERR(errno));
	free(gpuvm);
}

/**
 * iegd_mmap_gpuvm - Map a GPUVM into user space
 * @fd: Open file descriptor for /dev/iegd
 * @gpuvm: Pointer to the GPUVM to map
 * Returns: Pointer to the mapped memory, or NULL on failure
 */
static void *iegd_mmap_gpuvm(int fd, struct iegd_gpuvm *gpuvm)
{
	void *ptr = NULL;

	/*
	 * Our driver uses the GPUVM handle as the mmap offset (via vm_pgoff).
	 * The handle is already page-aligned from the IDR allocator.
	 */
	ptr = mmap(NULL, gpuvm->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm->handle);
	if (ptr == MAP_FAILED) {
		(void)dprintf(STDERR_FILENO, "ERROR: mmap failed for handle 0x%x: %s\n", gpuvm->handle,
					  IEGD_TEST_STRERR(errno));
		return NULL;
	}
	return ptr;
}

/**
 * iegd_exec_queue_create_fn - Create an execution queue for a given engine class
 * @fd: Open file descriptor for /dev/iegd
 * @engine_class: Engine class to create the queue for (e.g. IEGD_ENGINE_CLASS_RENDER)
 * Returns: Exec queue ID on success, or negative value on failure
 */
static int iegd_exec_queue_create_fn(int fd, uint32_t engine_class)
{
	struct iegd_exec_queue_create create = {
		.engine_class = engine_class,
		.num_batchbuffers = 1,
	};
	int ret = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &create);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_EXEC_QUEUE_CREATE failed: %s\n", IEGD_TEST_STRERR(errno));
		return ret;
	}
	return create.exec_queue_id;
}

/**
 * iegd_exec_queue_destroy_fn - Destroy an execution queue
 * @fd: Open file descriptor for /dev/iegd
 * @exec_queue_id: ID of the execution queue to destroy
 */
static void iegd_exec_queue_destroy_fn(int fd, uint32_t exec_queue_id)
{
	struct iegd_exec_queue_destroy destroy = {
		.exec_queue_id = exec_queue_id,
	};

	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy) < 0)
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_EXEC_QUEUE_DESTROY failed: %s\n", IEGD_TEST_STRERR(errno));
}

/**
 * bb_out - Helper function to write a dword into the batch buffer and
 * advance the pointer
 * @map: Pointer to the batch buffer pointer (will be advanced)
 * @dword: The dword value to write into the batch buffer
 */
static inline void bb_out(uint32_t **map, uint32_t dword)
{
	**map = dword;
	(*map)++;
}

/**
 * emit_store_dword - Emit a MI_STORE_DWORD_IMM command into the batch buffer to
 * store a specific value into the target GPUVM's GPU address
 * @fd: Open file descriptor for /dev/iegd
 * bb: Pointer to the batch buffer GPUVM to write commands into
 * target: Pointer to the target GPUVM where the GPU should write the value
 * Returns: 0 on success, or negative value on failure
 */
static int emit_store_dword(int fd, struct iegd_gpuvm *bb, struct iegd_gpuvm *target)
{
	uint32_t *ptr = NULL;

	ptr = iegd_mmap_gpuvm(fd, bb);
	if (!ptr)
		return -1;

	bb->map = ptr;

	/* MI_STORE_DWORD_IMM: write 0xc0ffeeee to target GPUVM's GPU address */
	bb_out(&bb->map, MI_STORE_DWORD_IMM_GEN4);
	bb_out(&bb->map, (uint32_t)(target->gpu_addr & 0xFFFFFFFF));
	bb_out(&bb->map, (uint32_t)(target->gpu_addr >> 32));
	bb_out(&bb->map, 0xc0ffeeee);
	bb_out(&bb->map, MI_BATCH_BUFFER_END);

	munmap(ptr, bb->size);
	return 0;
}

/**
 * iegd_exec_batchbuffer_fn - Submit a batch buffer for execution on a given exec queue
 * @fd: Open file descriptor for /dev/iegd
 * eq_id: ID of the exec queue to submit to
 * bb: Pointer to the batch buffer GPUVM containing the commands to execute
 * gpuvm_handles: Array of GPUVM handles that the batch buffer references (for validation)
 * num_gpuvms: Number of GPUVM handles in the array
 * Returns: 0 on success, or negative value on failure
 */
static int iegd_exec_batchbuffer_fn(int fd, uint32_t eq_id, struct iegd_gpuvm *bb, uint32_t *gpuvm_handles,
									uint32_t num_gpuvms)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)gpuvm_handles,
		.gpuvm_handle_count = num_gpuvms,
	};

	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec) < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_EXEC_BATCHBUFFER failed: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	struct iegd_wait_seqno wait = {
		.exec_queue_id = eq_id, .seqno = exec.seqno, .timeout_ns = 5LL * 1000000000LL, /* 5 s watchdog */
	};
	if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
		if (errno == ETIME) {
			(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_WAIT_SEQNO timed out (GPU hang?): %s\n",
						  IEGD_TEST_STRERR(errno));
		} else {
			(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_WAIT_SEQNO failed: %s\n", IEGD_TEST_STRERR(errno));
		}
		return -1;
	}
	return 0;
}

/**
 * check_buf - Map the target GPUVM and check if it contains the expected value
 * @fd: Open file descriptor for /dev/iegd
 * gpuvm: Pointer to the target GPUVM to check
 * expected: The expected dword value that the GPU should have written into the GPUVM
 * Returns: 0 if the value matches, or -1 if it does not match or on error
 */
static int check_buf(int fd, struct iegd_gpuvm *gpuvm, uint32_t expected)
{
	uint32_t *ptr = NULL;
	int result = 0;

	ptr = iegd_mmap_gpuvm(fd, gpuvm);
	if (!ptr)
		return -1;

	if (*ptr == expected) {
		printf("  PASS: GPU wrote 0x%08x (expected 0x%08x)\n", *ptr, expected);
	} else {
		printf("  FAIL: GPU wrote 0x%08x (expected 0x%08x)\n", *ptr, expected);
		result = -1;
	}

	munmap(ptr, gpuvm->size);
	return result;
}

int main(void)
{
	struct iegd_gpuvm *gpuvm = NULL, *bb = NULL;
	uint32_t gpuvm_handles[2];
	int fd = 0, eq_id = 0, ret = -1;

	printf("IEGD MI_STORE_DWORD_IMM Test\n");
	printf("============================\n\n");

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}

	/* 1. Allocate target GPUVM (GPU will write into this) */
	printf("1. Allocating target GPUVM (4096 bytes)...\n");
	gpuvm = iegd_new_gpuvm(fd, 4096);
	if (!gpuvm)
		goto err_close;

	/* 2. Allocate batch buffer GPUVM */
	printf("2. Allocating batch buffer GPUVM...\n");
	bb = iegd_new_gpuvm(fd, 4096);
	if (!bb)
		goto err_close;

	/* 3. Create exec queue (render engine) */
	printf("3. Creating exec queue (render)...\n");
	eq_id = iegd_exec_queue_create_fn(fd, IEGD_ENGINE_CLASS_RENDER);
	if (eq_id < 0)
		goto err_close;
	printf("  Exec queue ID: %d\n", eq_id);

	/* 4. Emit MI_STORE_DWORD_IMM into batch buffer */
	printf("4. Emitting MI_STORE_DWORD_IMM (write 0xc0ffeeee to target GPUVM)...\n");
	ret = emit_store_dword(fd, bb, gpuvm);
	if (ret < 0)
		goto err_eq;

	/* 5. Submit batch buffer */
	printf("5. Submitting batch buffer...\n");
	gpuvm_handles[0] = gpuvm->handle;
	gpuvm_handles[1] = bb->handle;
	ret = iegd_exec_batchbuffer_fn(fd, eq_id, bb, gpuvm_handles, 2);
	if (ret < 0)
		goto err_eq;
	printf("  Submitted OK\n");

	/* 6. Wait a bit for GPU to execute */
	usleep(50000); /* 50ms */

	/* 7. Verify GPU wrote the expected value */
	printf("6. Verifying target GPUVM contents...\n");
	ret = check_buf(fd, gpuvm, 0xc0ffeeee);
	if (ret == 0) {
		printf("\n=== TEST PASSED ===\n");
	} else {
		printf("\n=== TEST FAILED ===\n");
	}

	/* Cleanup */
	printf("7. Cleaning up...\n");
err_eq:
	iegd_exec_queue_destroy_fn(fd, eq_id);
err_close:
	if (gpuvm)
		iegd_free_gpuvm(fd, gpuvm);
	if (bb)
		iegd_free_gpuvm(fd, bb);
	close(fd);
	return ret < 0 ? 1 : 0;
}
