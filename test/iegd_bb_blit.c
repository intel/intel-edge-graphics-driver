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

struct iegd_bo
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu_addr;
	uint32_t *map;
};

/**
 * iegd_new_bo - Allocate a new buffer object
 * @fd: Open file descriptor for /dev/iegd
 * @size: Size of the buffer to allocate
 * Returns: Pointer to allocated iegd_bo struct, or NULL on failure
 * Note: Caller is responsible for freeing the struct and destroying the BO via ioctl
 */
static struct iegd_bo *iegd_new_bo(int fd, uint32_t size)
{
	struct iegd_bo *bo = calloc(1, sizeof(*bo));
	struct iegd_alloc_bo alloc = {
		.size = size,
		.vma_alignment = 4096,
	};
	int ret = 0;

	if (!bo) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to allocate iegd_bo struct\n");
		return NULL;
	}

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_BO, &alloc);
	if (ret < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_ALLOC_BO failed: %s\n", IEGD_TEST_STRERR(errno));
		free(bo);
		return NULL;
	}

	bo->size = size;
	bo->handle = alloc.handle;
	bo->gpu_addr = alloc.gpu_addr;
	printf("  Allocated BO: handle=0x%x gpu_addr=0x%llx size=%u\n", bo->handle, (unsigned long long)bo->gpu_addr,
		   bo->size);
	return bo;
}

static void iegd_free_bo(int fd, struct iegd_bo *bo)
{
	struct iegd_bo_handle destroy = {
		.handle = bo->handle,
	};

	if (ioctl(fd, IEGD_IOCTL_FREE_BO, &destroy) < 0)
		(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_DESTROY_BO failed for handle 0x%x: %s\n", bo->handle,
					  IEGD_TEST_STRERR(errno));
	free(bo);
}

/**
 * iegd_mmap_bo - Map a buffer object into user space
 * @fd: Open file descriptor for /dev/iegd
 * @bo: Pointer to the iegd_bo struct representing the buffer to map
 * Returns: Pointer to the mapped memory, or NULL on failure
 * Note: Caller is responsible for unmapping the memory when done
 */
static void *iegd_mmap_bo(int fd, struct iegd_bo *bo)
{
	void *ptr = NULL;

	/*
	 * Our driver uses the BO handle as the mmap offset (via vm_pgoff).
	 * The handle is already page-aligned from the IDR allocator.
	 */
	ptr = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bo->handle);
	if (ptr == MAP_FAILED) {
		(void)dprintf(STDERR_FILENO, "ERROR: mmap failed for handle 0x%x: %s\n", bo->handle, IEGD_TEST_STRERR(errno));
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
 * fill_buf - Fill a buffer object with a specific byte value
 * @fd: Open file descriptor for /dev/iegd
 * @bo: Pointer to the iegd_bo struct representing the buffer to fill
 * @color: Byte value to fill the buffer with
 * Note: This function maps the buffer, fills it, and then unmaps it. Caller
 * should ensure the buffer is not in use by the GPU when calling this.
 */
static void fill_buf(int fd, struct iegd_bo *bo, uint8_t color)
{
	uint8_t *ptr = NULL;
	int i = 0;

	ptr = iegd_mmap_bo(fd, bo);
	if (!ptr) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to map BO for filling\n");
		return;
	}

	for (i = 0; i < (int)bo->size; i++)
		ptr[i] = color;

	munmap(ptr, bo->size);
}

/**
 * check_buf - Verify that a buffer object is filled with a specific byte value
 * @fd: Open file descriptor for /dev/iegd
 * @bo: Pointer to the iegd_bo struct representing the buffer to check
 * @expected: Byte value expected in the buffer
 * Returns: 0 if all bytes match the expected value, or -1 if a mismatch is found
 * Note: This function maps the buffer, checks its contents, and then unmaps it. Caller
 * should ensure the buffer is not in use by the GPU when calling this.
 */
static int check_buf(int fd, struct iegd_bo *bo, uint8_t expected)
{
	uint8_t *ptr = NULL;
	int i = 0, result = 0;

	ptr = iegd_mmap_bo(fd, bo);
	if (!ptr) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to map BO for checking\n");
		return -1;
	}

	for (i = 0; i < (int)bo->size; i++) {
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
		printf("  PASS: All %u bytes match expected 0x%02x\n", bo->size, expected);

	munmap(ptr, bo->size);
	return result;
}

/**
 * bb_out - Helper function to emit a dword into the batch buffer
 * @bo: Pointer to the iegd_bo struct representing the batch buffer
 * @dword: 32-bit value to emit into the batch buffer
 */
static inline void bb_out(struct iegd_bo *bo, uint32_t dword)
{
	*bo->map = dword;
	bo->map++;
}

/**
 * emit_blit - Emit commands for an XY_FAST_COPY_BLT from src to dst into the batch buffer
 * @fd: Open file descriptor for /dev/iegd
 * bb: Pointer to the iegd_bo struct representing the batch buffer to emit into
 * src: Pointer to the iegd_bo struct representing the source buffer object
 * dst: Pointer to the iegd_bo struct representing the destination buffer object
 * Returns: 0 on success, or -1 on failure
 */
static int emit_blit(int fd, struct iegd_bo *bb, struct iegd_bo *src, struct iegd_bo *dst)
{
	uint32_t cmd_bits = 0;
	uint32_t br13_bits = 0;
	uint32_t *ptr = NULL;

	ptr = iegd_mmap_bo(fd, bb);
	if (!ptr) {
		(void)dprintf(STDERR_FILENO, "ERROR: Failed to map batch buffer BO\n");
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
 * bb: Pointer to the iegd_bo struct representing the batch buffer to execute
 * bo_handles: Array of buffer object handles that the batch buffer references
 * num_bos: Number of buffer object handles in the bo_handles array
 * Returns: 0 on success, or -1 on failure
 */
static int iegd_exec_batchbuffer_fn(int fd, uint32_t eq_id, struct iegd_bo *bb, uint32_t *bo_handles, uint32_t num_bos)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.bo_handles = (uintptr_t)bo_handles,
		.bo_handle_count = num_bos,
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
	struct iegd_bo *bo_src = NULL, *bo_dst = NULL, *bb = NULL;
	uint32_t bo_handles[3];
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

	/* 2. Allocate source and destination BOs */
	printf("2. Allocating source BO (%u bytes)...\n", SIZE);
	bo_src = iegd_new_bo(fd, SIZE);
	if (!bo_src)
		goto err_eq;

	printf("3. Allocating destination BO (%u bytes)...\n", SIZE);
	bo_dst = iegd_new_bo(fd, SIZE);
	if (!bo_dst)
		goto err_eq;

	/* 3. Fill source with 0xCC, destination with 0xFF */
	printf("4. Filling source BO with 0xCC, destination with 0xFF...\n");
	fill_buf(fd, bo_src, 0xCC);
	fill_buf(fd, bo_dst, 0xFF);

	/* 4. Allocate batch buffer */
	printf("5. Allocating batch buffer BO...\n");
	bb = iegd_new_bo(fd, 4096);
	if (!bb)
		goto err_eq;

	/* 5. Emit blit commands */
	printf("6. Emitting XY_FAST_COPY_BLT commands...\n");
	ret = emit_blit(fd, bb, bo_src, bo_dst);
	if (ret < 0)
		goto err_eq;

	/* 6. Submit batch buffer */
	printf("7. Submitting batch buffer...\n");
	bo_handles[0] = bo_src->handle;
	bo_handles[1] = bo_dst->handle;
	bo_handles[2] = bb->handle;
	ret = iegd_exec_batchbuffer_fn(fd, eq_id, bb, bo_handles, 3);
	if (ret < 0)
		goto err_eq;
	printf("  Submitted OK\n");

	/* 7. Wait for GPU */
	usleep(50000); /* 50ms */

	/* 8. Verify destination BO has source data */
	printf("8. Verifying destination BO contents (expect 0xCC)...\n");
	ret = check_buf(fd, bo_dst, 0xCC);
	if (ret == 0) {
		printf("\n=== TEST PASSED ===\n");
	} else {
		printf("\n=== TEST FAILED ===\n");
	}

	/* Cleanup */
	printf("9. Cleaning up...\n");
err_eq:
	iegd_exec_queue_destroy_fn(fd, eq_id);
	if (bo_src)
		iegd_free_bo(fd, bo_src);
	if (bo_dst)
		iegd_free_bo(fd, bo_dst);
	if (bb)
		iegd_free_bo(fd, bb);
err_close:
	close(fd);
	return ret < 0 ? 1 : 0;
}
