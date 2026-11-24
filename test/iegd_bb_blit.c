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

#define XY_FAST_COPY_BLT ((2 << 29) | (0x42 << 22) | 0x8)
#define XY_FAST_COPY_SRC_TILING_Yf (1 << 31)
#define XY_FAST_COPY_DST_TILING_Yf (1 << 30)
#define XY_FAST_COPY_COLOR_DEPTH_32 (3 << 24)

#define INSTR_CLIENT_SHIFT 29
#define INSTR_MI_CLIENT 0x0
#define __INSTR(client) ((client) << INSTR_CLIENT_SHIFT)
#define MI_INSTR(opcode, flags) (__INSTR(INSTR_MI_CLIENT) | (opcode) << 23 | (flags))
#define MI_NOOP MI_INSTR(0, 0)
#define MI_BATCH_BUFFER_END MI_INSTR(0x0a, 0)

#define WIDTH 64
#define HEIGHT 64
#define STRIDE (WIDTH * 4)
#define SIZE (HEIGHT * STRIDE)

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
 * Note: Caller is responsible for freeing the struct and destroying the GPUVM via ioctl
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
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_DESTROY_GPUVM failed for handle 0x%x: %s\n", gpuvm->handle,
					  IEGD_TEST_STRERR(errno));
	free(gpuvm);
}

/**
 * iegd_mmap_gpuvm - Map a GPUVM into user space
 * @fd: Open file descriptor for /dev/iegd
 * @gpuvm: Pointer to the iegd_gpuvm struct representing the buffer to map
 * Returns: Pointer to the mapped memory, or NULL on failure
 * Note: Caller is responsible for unmapping the memory when done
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
 * iegd_exec_queue_create_fn - Create an execution queue for the blitter engine
 * @fd: Open file descriptor for /dev/iegd
 * Returns: Exec queue ID on success, or negative value on failure
 * Note: Caller is responsible for destroying the exec queue when done
 */
static int iegd_exec_queue_create_fn(int fd)
{
	struct iegd_exec_queue_create create = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER,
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
 * @exec_queue_id: ID of the exec queue to destroy
 * Note: This should be called to clean up any exec queues created with
 * iegd_exec_queue_create_fn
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
 * fill_buf - Fill a GPUVM with a specific byte value
 * @fd: Open file descriptor for /dev/iegd
 * @gpuvm: Pointer to the iegd_gpuvm struct representing the buffer to fill
 * @color: Byte value to fill the buffer with
 * Note: This function maps the buffer, fills it, and then unmaps it. Caller
 * should ensure the buffer is not in use by the GPU when calling this.
 */
static void fill_buf(int fd, struct iegd_gpuvm *gpuvm, uint8_t color)
{
	uint8_t *ptr = NULL;
	int i = 0;

	ptr = iegd_mmap_gpuvm(fd, gpuvm);
	if (!ptr) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to map GPUVM for filling\n");
		return;
	}

	for (i = 0; i < (int)gpuvm->size; i++)
		ptr[i] = color;

	munmap(ptr, gpuvm->size);
}

/**
 * check_buf - Verify that a GPUVM is filled with a specific byte value
 * @fd: Open file descriptor for /dev/iegd
 * @gpuvm: Pointer to the iegd_gpuvm struct representing the buffer to check
 * @expected: Byte value expected in the buffer
 * Returns: 0 if all bytes match the expected value, or -1 if a mismatch is found
 * Note: This function maps the buffer, checks its contents, and then unmaps it. Caller
 * should ensure the buffer is not in use by the GPU when calling this.
 */
static int check_buf(int fd, struct iegd_gpuvm *gpuvm, uint8_t expected)
{
	uint8_t *ptr = NULL;
	int i = 0, result = 0;

	ptr = iegd_mmap_gpuvm(fd, gpuvm);
	if (!ptr) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to map GPUVM for checking\n");
		return -1;
	}

	for (i = 0; i < (int)gpuvm->size; i++) {
		if (ptr[i] != expected) {
			(void)dprintf(STDERR_FILENO,
						  "  FAIL: Data verification failed at byte %d: "
						  "got 0x%02x expected 0x%02x\n",
						  i, ptr[i], expected);
			result = -1;
			break;
		}
	}

	if (result == 0)
		printf("  PASS: All %u bytes match expected 0x%02x\n", gpuvm->size, expected);

	munmap(ptr, gpuvm->size);
	return result;
}

/**
 * bb_out - Helper function to emit a dword into the batch buffer
 * @gpuvm: Pointer to the iegd_gpuvm struct representing the batch buffer
 * @dword: 32-bit value to emit into the batch buffer
 */
static inline void bb_out(struct iegd_gpuvm *gpuvm, uint32_t dword)
{
	*gpuvm->map = dword;
	gpuvm->map++;
}

/**
 * emit_blit - Emit commands for an XY_FAST_COPY_BLT from src to dst into the batch buffer
 * @fd: Open file descriptor for /dev/iegd
 * bb: Pointer to the iegd_gpuvm struct representing the batch buffer to emit into
 * src: Pointer to the iegd_gpuvm struct representing the source GPUVM
 * dst: Pointer to the iegd_gpuvm struct representing the destination GPUVM
 * Returns: 0 on success, or -1 on failure
 */
static int emit_blit(int fd, struct iegd_gpuvm *bb, struct iegd_gpuvm *src, struct iegd_gpuvm *dst)
{
	uint32_t cmd_bits = 0;
	uint32_t br13_bits = 0;
	uint32_t *ptr = NULL;

	ptr = iegd_mmap_gpuvm(fd, bb);
	if (!ptr) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to map batch buffer GPUVM\n");
		return -1;
	}

	bb->map = ptr;
	printf("  Emitting XY_FAST_COPY_BLT from src (gpu_addr=0x%llx) to dst (gpu_addr=0x%llx)\n",
		   (unsigned long long)src->gpu_addr, (unsigned long long)dst->gpu_addr);

	cmd_bits |= XY_FAST_COPY_BLT;
	bb_out(bb, cmd_bits);

	br13_bits |= XY_FAST_COPY_SRC_TILING_Yf | XY_FAST_COPY_DST_TILING_Yf;
	br13_bits |= XY_FAST_COPY_COLOR_DEPTH_32;
	br13_bits |= (0xcc << 16) | STRIDE;
	bb_out(bb, br13_bits);

	bb_out(bb, 0);						/* dst x1,y1 */
	bb_out(bb, (HEIGHT << 16) | WIDTH); /* dst x2,y2 */

	bb_out(bb, (uint32_t)(dst->gpu_addr & 0xFFFFFFFF)); /* dst addr low */
	bb_out(bb, (uint32_t)(dst->gpu_addr >> 32));		/* dst addr high */

	bb_out(bb, 0);			/* src x1,y1 */
	bb_out(bb, STRIDE / 4); /* src pitch */

	bb_out(bb, (uint32_t)(src->gpu_addr & 0xFFFFFFFF)); /* src addr low */
	bb_out(bb, (uint32_t)(src->gpu_addr >> 32));		/* src addr high */

	bb_out(bb, MI_BATCH_BUFFER_END);
	bb_out(bb, 0); /* padding */

	munmap(ptr, bb->size);
	return 0;
}

/**
 * iegd_exec_batchbuffer_fn - Submit a batch buffer for execution on the GPU
 * @fd: Open file descriptor for /dev/iegd
 * eq_id: ID of the exec queue to submit to
 * bb: Pointer to the iegd_gpuvm struct representing the batch buffer to execute
 * gpuvm_handles: Array of GPUVM handles that the batch buffer references
 * num_gpuvms: Number of GPUVM handles in the gpuvm_handles array
 * Returns: 0 on success, or -1 on failure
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

int main(void)
{
	struct iegd_gpuvm *gpuvm_src = NULL, *gpuvm_dst = NULL, *bb = NULL;
	uint32_t gpuvm_handles[3];
	int fd = 0, eq_id = 0, ret = -1;

	printf("IEGD XY_FAST_COPY_BLT Test\n");
	printf("==========================\n\n");

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}

	/* 1. Create exec queue (blitter engine) */
	printf("1. Creating exec queue (blitter)...\n");
	eq_id = iegd_exec_queue_create_fn(fd);
	if (eq_id < 0)
		goto err_close;
	printf("  Exec queue ID: %d\n", eq_id);

	/* 2. Allocate source and destination GPUVMs */
	printf("2. Allocating source GPUVM (%u bytes)...\n", SIZE);
	gpuvm_src = iegd_new_gpuvm(fd, SIZE);
	if (!gpuvm_src)
		goto err_eq;

	printf("3. Allocating destination GPUVM (%u bytes)...\n", SIZE);
	gpuvm_dst = iegd_new_gpuvm(fd, SIZE);
	if (!gpuvm_dst)
		goto err_eq;

	/* 3. Fill source with 0xCC, destination with 0xFF */
	printf("4. Filling source GPUVM with 0xCC, destination with 0xFF...\n");
	fill_buf(fd, gpuvm_src, 0xCC);
	fill_buf(fd, gpuvm_dst, 0xFF);

	/* 4. Allocate batch buffer */
	printf("5. Allocating batch buffer GPUVM...\n");
	bb = iegd_new_gpuvm(fd, 4096);
	if (!bb)
		goto err_eq;

	/* 5. Emit blit commands */
	printf("6. Emitting XY_FAST_COPY_BLT commands...\n");
	ret = emit_blit(fd, bb, gpuvm_src, gpuvm_dst);
	if (ret < 0)
		goto err_eq;

	/* 6. Submit batch buffer */
	printf("7. Submitting batch buffer...\n");
	gpuvm_handles[0] = gpuvm_src->handle;
	gpuvm_handles[1] = gpuvm_dst->handle;
	gpuvm_handles[2] = bb->handle;
	ret = iegd_exec_batchbuffer_fn(fd, eq_id, bb, gpuvm_handles, 3);
	if (ret < 0)
		goto err_eq;
	printf("  Submitted OK\n");

	/* 7. Wait for GPU */
	usleep(50000); /* 50ms */

	/* 8. Verify destination GPUVM has source data */
	printf("8. Verifying destination GPUVM contents (expect 0xCC)...\n");
	ret = check_buf(fd, gpuvm_dst, 0xCC);
	if (ret == 0) {
		printf("\n=== TEST PASSED ===\n");
	} else {
		printf("\n=== TEST FAILED ===\n");
	}

	/* Cleanup */
	printf("9. Cleaning up...\n");
err_eq:
	iegd_exec_queue_destroy_fn(fd, eq_id);
	if (gpuvm_src)
		iegd_free_gpuvm(fd, gpuvm_src);
	if (gpuvm_dst)
		iegd_free_gpuvm(fd, gpuvm_dst);
	if (bb)
		iegd_free_gpuvm(fd, bb);
err_close:
	close(fd);
	return ret < 0 ? 1 : 0;
}
