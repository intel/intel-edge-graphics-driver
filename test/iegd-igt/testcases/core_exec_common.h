/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file core_exec_common.h
 * @brief Common inline helpers shared across all exec testcase binaries.
 *
 * Included by core_exec_queue.c, core_exec_batchbuffer.c,
 * core_exec_submit.c, and core_exec_concurrent.c.  Contains MI encoding
 * macros, the two shared constants (EXEC_BB_SIZE, EXEC_QUEUE_MAX_INSTANCE),
 * and the GPUVM/queue helpers used by more than one testcase.  File-specific
 * constants and writeback-verification helpers live in the respective .c
 * files.
 *
 * All helpers are static inline; each translation unit compiles its own
 * copy with no link-time symbol collisions (each testcase is a separate
 * binary).
 */

#ifndef CORE_EXEC_COMMON_H
#define CORE_EXEC_COMMON_H

#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* MI instruction encoding                                             */
/* ------------------------------------------------------------------ */

#ifndef MI_INSTR
/** @brief Encode a MI instruction with the given opcode and flags. */
#define MI_INSTR(opcode, flags) (((unsigned int)(opcode) << 23) | (unsigned int)(flags))
/** @brief MI_NOOP (opcode 0x00): padding no-operation instruction. */
#define MI_NOOP MI_INSTR(0, 0)
/** @brief MI_BATCH_BUFFER_END (opcode 0x0A): terminates batch execution. */
#define MI_BATCH_BUFFER_END MI_INSTR(0x0a, 0)
/** @brief MI_STORE_DATA_IMM length field encoding for a payload of @p dw data DWORDs. */
#define MI_SDI_NUM_DW(dw) ((unsigned int)(dw) + 1U)
/**
 * @brief MI_STORE_DATA_IMM writing one 32-bit DWORD (opcode 0x20, length=2).
 *
 * Encoding: [ header | addr_lo | addr_hi | data ] — 4 DWORDs total.
 */
#define MI_STORE_DATA_IMM_1DW MI_INSTR(0x20, MI_SDI_NUM_DW(1))
#endif

/** @brief Low 32 bits of a 64-bit GPU address, for use in MI_STORE_DATA_IMM addr_lo fields. */
#define GPU_ADDR_LO32(addr) ((uint32_t)((addr) & 0xFFFFFFFFU))
/** @brief High 32 bits of a 64-bit GPU address, for use in MI_STORE_DATA_IMM addr_hi fields. */
#define GPU_ADDR_HI32(addr) ((uint32_t)((addr) >> 32))

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

/** Size of a batch or scratch GPUVM (one page). */
#define EXEC_BB_SIZE 4096U

/** Maximum num_batchbuffers accepted by the driver (IEGD_HW_ENGINE_MAX_INSTANCE). */
#define EXEC_QUEUE_MAX_INSTANCE 9U

/* ------------------------------------------------------------------ */
/* Result-code helpers                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Combine two iegd-igt result codes, preserving FAIL > INVALID > SKIP > SUCCESS precedence.
 *
 * Result codes are not bitmasks; bitwise OR can corrupt the value
 * (e.g. FAIL=1 | SKIP=77 == 77, hiding the failure).  Use this helper
 * whenever accumulating the return values of cleanup calls.
 *
 * @param a First result code.
 * @param b Second result code.
 * @return The higher-priority code.
 */
static inline int exec_err_combine(int a, int b)
{
	if (a == IEGD_IGT_RESULT_FAIL || b == IEGD_IGT_RESULT_FAIL) {
		return IEGD_IGT_RESULT_FAIL;
	}
	if (a == IEGD_IGT_RESULT_INVALID || b == IEGD_IGT_RESULT_INVALID) {
		return IEGD_IGT_RESULT_INVALID;
	}
	if (a == IEGD_IGT_RESULT_SKIP || b == IEGD_IGT_RESULT_SKIP) {
		return IEGD_IGT_RESULT_SKIP;
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Basic GPUVM and queue helpers                                          */
/* ------------------------------------------------------------------ */

/**
 * @brief Allocate a 4 KiB noop batch GPUVM.
 *
 * Issues IEGD_IOCTL_ALLOC_GPUVM for one page, mmaps it, and writes
 * MI_NOOP followed by MI_BATCH_BUFFER_END at offset 0.  On mmap
 * failure the GPUVM is freed before the test FAIL macro is invoked.
 *
 * @param fd    Open device file descriptor.
 * @param alloc Output: populated with handle, gpu_addr, and size.
 * @return IEGD_IGT_RESULT_SUCCESS; does not return on mmap failure.
 */
static inline int exec_setup_noop_bb(int fd, struct iegd_alloc_gpuvm *alloc)
{
	uint32_t *bb_map = NULL;
	int ret = 0;

	memset(alloc, 0, sizeof(*alloc)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	alloc->size = EXEC_BB_SIZE;
	alloc->vma_alignment = 4096;

	ret = iegd_igt_alloc_gpuvm(fd, alloc);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	bb_map = mmap(NULL, EXEC_BB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc->handle);
	if (bb_map == MAP_FAILED) {
		(void)iegd_igt_free_gpuvm(fd, alloc->handle);
		IEGD_IGT_FAIL("exec_setup_noop_bb: mmap failed for handle=%u: %s", alloc->handle, iegd_igt_strerr(errno));
	}

	bb_map[0] = MI_NOOP;
	bb_map[1] = MI_BATCH_BUFFER_END;
	munmap(bb_map, EXEC_BB_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Issue IEGD_IOCTL_CLOSE_GPUVM for the given handle.
 *
 * @param fd     Open device file descriptor.
 * @param handle GPUVM handle returned by a prior IEGD_IOCTL_ALLOC_GPUVM call.
 * @return Return value of iegd_igt_free_gpuvm().
 */
static inline int exec_free_gpuvm(int fd, uint32_t handle) { return iegd_igt_free_gpuvm(fd, handle); }

/**
 * @brief Create a SLRC exec queue (num_batchbuffers = 1).
 *
 * @param fd           Open device file descriptor.
 * @param engine_class IEGD_ENGINE_CLASS_RENDER or IEGD_ENGINE_CLASS_BLITTER.
 * @param eq_id_out    Output: exec_queue_id assigned by the driver.
 * @return IEGD_IGT_RESULT_SUCCESS on success, FAIL/SKIP otherwise.
 */
static inline int exec_create_queue(int fd, uint32_t engine_class, uint32_t *eq_id_out)
{
	struct iegd_exec_queue_create q;
	int ret = 0;

	memset(&q, 0, sizeof(q)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	q.engine_class = engine_class;
	q.num_batchbuffers = 1;

	ret = iegd_igt_exec_queue_create(fd, &q);
	if (ret == IEGD_IGT_RESULT_SUCCESS) {
		*eq_id_out = q.exec_queue_id;
	}
	return ret;
}

/**
 * @brief Issue IEGD_IOCTL_EXEC_QUEUE_DESTROY for the given queue ID.
 *
 * @param fd    Open device file descriptor.
 * @param eq_id exec_queue_id to destroy.
 * @return IEGD_IGT_RESULT_SUCCESS on success, FAIL otherwise.
 */
static inline int exec_destroy_queue(int fd, uint32_t eq_id) { return iegd_igt_exec_queue_destroy(fd, eq_id); }

/** Poll interval while waiting for an async exec-queue teardown to free its id. */
#define EXEC_QUEUE_RECYCLE_POLL_MS 20U
/** Max time to wait for EXEC_QUEUE_DESTROY's async teardown worker to recycle an id. */
#define EXEC_QUEUE_RECYCLE_TIMEOUT_S 3

/**
 * @brief Create a queue, retrying until its id equals @p expected_id or a timeout expires.
 *
 * EXEC_QUEUE_DESTROY only bans the id and defers the actual IDR-slot release
 * to an async worker (see exec_queue_async_destroy_work_fn() in
 * hal/exec_queue.c), so a create issued immediately after a destroy is not
 * guaranteed to observe the recycled id. Repeatedly create — destroying any
 * non-matching queue before retrying — until @p expected_id appears or the
 * timeout elapses, so tests can assert on eventual id recycling without
 * assuming a synchronous teardown.
 *
 * @param fd            Open device file descriptor.
 * @param engine_class  Engine class to create.
 * @param expected_id   exec_queue_id the caller expects the recycled slot to reuse.
 * @param eq_id_out     Output: exec_queue_id from the last create attempt (matches
 *                      @p expected_id unless the timeout elapsed first).
 * @return IEGD_IGT_RESULT_SUCCESS if every create attempt succeeded (regardless of
 *         whether @p expected_id was matched — the caller checks *eq_id_out),
 *         FAIL/SKIP if a create attempt itself failed.
 */
static inline int exec_create_queue_wait_recycled(int fd, uint32_t engine_class, uint32_t expected_id,
												  uint32_t *eq_id_out)
{
	struct timespec start;
	struct timespec now;
	uint32_t eq_id = 0;
	int ret = 0;

	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		struct timespec req = {.tv_sec = 0, .tv_nsec = (long)EXEC_QUEUE_RECYCLE_POLL_MS * 1000000L};

		ret = exec_create_queue(fd, engine_class, &eq_id);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			return ret;
		}
		if (eq_id == expected_id) {
			*eq_id_out = eq_id;
			return IEGD_IGT_RESULT_SUCCESS;
		}

		(void)exec_destroy_queue(fd, eq_id);
		nanosleep(&req, NULL);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while ((now.tv_sec - start.tv_sec) < EXEC_QUEUE_RECYCLE_TIMEOUT_S);

	*eq_id_out = eq_id;
	return IEGD_IGT_RESULT_FAIL;
}

/**
 * @brief Create an MLRC exec queue with @p num_batchbuffers LRC slots.
 *
 * @param fd               Open device file descriptor.
 * @param engine_class     IEGD_ENGINE_CLASS_RENDER or IEGD_ENGINE_CLASS_BLITTER.
 * @param num_batchbuffers Number of parallel LRC slots (1–EXEC_QUEUE_MAX_INSTANCE).
 * @param eq_id_out        Output: exec_queue_id assigned by the driver.
 * @return IEGD_IGT_RESULT_SUCCESS on success, FAIL/SKIP otherwise.
 */
static inline int exec_create_queue_n(int fd, uint32_t engine_class, uint32_t num_batchbuffers, uint32_t *eq_id_out)
{
	struct iegd_exec_queue_create q;
	int ret = 0;

	memset(&q, 0, sizeof(q)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	q.engine_class = engine_class;
	q.num_batchbuffers = num_batchbuffers;

	ret = iegd_igt_exec_queue_create(fd, &q);
	if (ret == IEGD_IGT_RESULT_SUCCESS) {
		*eq_id_out = q.exec_queue_id;
	}
	return ret;
}

/**
 * @brief Submit the noop batch GPUVM on a SLRC exec queue.
 *
 * Issues EXEC_BATCHBUFFER with num_batchbuffers=1 and the GPUVM's GPU VA
 * as the batch address.
 *
 * @param fd        Open device file descriptor.
 * @param eq_id     Target exec_queue_id (num_batchbuffers must be 1).
 * @param alloc     Batch GPUVM prepared by exec_setup_noop_bb().
 * @param seqno_out Output: seqno from the ioctl; may be NULL.
 * @return IEGD_IGT_RESULT_SUCCESS on success, FAIL/SKIP otherwise.
 */
static inline int exec_submit_noop(int fd, uint32_t eq_id, const struct iegd_alloc_gpuvm *alloc, uint64_t *seqno_out)
{
	struct iegd_exec_batchbuffer exec;
	uint32_t gpuvm_handles[1];
	int ret = 0;

	gpuvm_handles[0] = alloc->handle;

	memset(&exec, 0, sizeof(exec)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	exec.batch_handles = (u64)(uintptr_t)gpuvm_handles;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = eq_id;
	exec.gpuvm_handles = (u64)(uintptr_t)gpuvm_handles;
	exec.gpuvm_handle_count = 1;

	ret = iegd_igt_exec_batchbuffer(fd, &exec);
	if (ret == IEGD_IGT_RESULT_SUCCESS && seqno_out) {
		*seqno_out = exec.seqno;
	}
	return ret;
}

/**
 * @brief Submit the noop batch GPUVM on an exec queue with @p num_batchbuffers LRC slots.
 *
 * Issues EXEC_BATCHBUFFER with the specified num_batchbuffers.  Use this
 * for MLRC queues where the submission width must match the queue width.
 *
 * @param fd               Open device file descriptor.
 * @param eq_id            Target exec_queue_id.
 * @param alloc            Batch GPUVM prepared by exec_setup_noop_bb().
 * @param num_batchbuffers Must match the queue's num_batchbuffers.
 * @param seqno_out        Output: seqno from the ioctl; may be NULL.
 * @return IEGD_IGT_RESULT_SUCCESS on success, FAIL/SKIP otherwise.
 */
static inline int exec_submit_noop_n(int fd, uint32_t eq_id, const struct iegd_alloc_gpuvm *alloc,
									 uint32_t num_batchbuffers, uint64_t *seqno_out)
{
	/* For MLRC queues batch_handles is a userspace pointer to an array of
	 * num_batchbuffers u32 handles; all slots point at the same noop GPUVM. */
	uint32_t batch_handles_arr[EXEC_QUEUE_MAX_INSTANCE];
	struct iegd_exec_batchbuffer exec;
	uint32_t gpuvm_handles[1];
	uint32_t i = 0;
	int ret = 0;

	if (num_batchbuffers > EXEC_QUEUE_MAX_INSTANCE) {
		IEGD_IGT_FAIL("exec_submit_noop_n: num_batchbuffers=%u exceeds max=%u", num_batchbuffers,
					  EXEC_QUEUE_MAX_INSTANCE);
	}

	for (i = 0; i < num_batchbuffers; i++) {
		batch_handles_arr[i] = alloc->handle;
	}

	gpuvm_handles[0] = alloc->handle;

	memset(&exec, 0, sizeof(exec)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	exec.batch_handles = (u64)(uintptr_t)batch_handles_arr;
	exec.num_batchbuffers = num_batchbuffers;
	exec.exec_queue_id = eq_id;
	exec.gpuvm_handles = (u64)(uintptr_t)gpuvm_handles;
	exec.gpuvm_handle_count = 1;

	ret = iegd_igt_exec_batchbuffer(fd, &exec);
	if (ret == IEGD_IGT_RESULT_SUCCESS && seqno_out) {
		*seqno_out = exec.seqno;
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/* GPU-execution verification helpers                                   */
/*                                                                      */
/* Construct an MI_STORE_DATA_IMM batch, submit it, and read back the   */
/* scratch DWORD to confirm the GPU actually executed the batch.  Used  */
/* to detect silent scheduling failures where the driver returns a      */
/* non-zero seqno despite the context never being scheduled.            */
/* ------------------------------------------------------------------ */

/** Sentinel written by the GPU to confirm real batch execution. */
#define EXEC_WRITEBACK_SENTINEL 0xDEADBEEFU

/**
 * @brief Allocate a batch GPUVM that stores EXEC_WRITEBACK_SENTINEL to @p alloc_scratch.
 *
 * Encodes a four-DWORD MI_STORE_DATA_IMM sequence targeting
 * @p alloc_scratch->gpu_addr, terminated by MI_BATCH_BUFFER_END.
 *
 * @param fd            Open device file descriptor.
 * @param alloc_bb      Output: populated batch GPUVM (one page).
 * @param alloc_scratch Pre-allocated scratch GPUVM; its gpu_addr is baked in.
 * @return IEGD_IGT_RESULT_SUCCESS on success; does not return on mmap failure.
 */
static inline int exec_setup_wb_bb(int fd, struct iegd_alloc_gpuvm *alloc_bb,
								   const struct iegd_alloc_gpuvm *alloc_scratch)
{
	uint32_t *bb_map = NULL;
	int ret = 0;

	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(alloc_bb, 0, sizeof(*alloc_bb));
	alloc_bb->size = EXEC_BB_SIZE;
	alloc_bb->vma_alignment = 4096;
	ret = iegd_igt_alloc_gpuvm(fd, alloc_bb);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	bb_map = mmap(NULL, EXEC_BB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc_bb->handle);
	if (bb_map == MAP_FAILED) {
		(void)iegd_igt_free_gpuvm(fd, alloc_bb->handle);
		IEGD_IGT_FAIL("exec_setup_wb_bb: mmap failed: %s", iegd_igt_strerr(errno));
	}

	bb_map[0] = MI_STORE_DATA_IMM_1DW;
	bb_map[1] = GPU_ADDR_LO32(alloc_scratch->gpu_addr);
	bb_map[2] = GPU_ADDR_HI32(alloc_scratch->gpu_addr);
	bb_map[3] = EXEC_WRITEBACK_SENTINEL;
	bb_map[4] = MI_BATCH_BUFFER_END;
	munmap(bb_map, EXEC_BB_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Zero the first DWORD of a scratch GPUVM.
 *
 * Prevents false passes when a recycled page already contains the sentinel.
 *
 * @param fd            Open device file descriptor.
 * @param alloc_scratch Scratch GPUVM to clear.
 * @param label         Caller prefix used in the mmap failure diagnostic.
 * @return IEGD_IGT_RESULT_SUCCESS on success; does not return on mmap failure.
 */
static inline int exec_zero_scratch(int fd, const struct iegd_alloc_gpuvm *alloc_scratch, const char *label)
{
	uint32_t *sc = mmap(NULL, EXEC_BB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc_scratch->handle);

	if (sc == MAP_FAILED) {
		IEGD_IGT_FAIL("%s: mmap scratch (zero) failed: %s", label, iegd_igt_strerr(errno));
	}
	sc[0] = 0U;
	munmap(sc, EXEC_BB_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Read the first DWORD of a scratch GPUVM.
 *
 * Aborts the test via IEGD_IGT_FAIL if mmap fails; does not return on
 * mmap failure.
 *
 * @param fd            Open device file descriptor.
 * @param alloc_scratch Scratch GPUVM to read.
 * @return scratch[0] on success; does not return on mmap failure.
 */
static inline uint32_t exec_read_scratch(int fd, const struct iegd_alloc_gpuvm *alloc_scratch)
{
	uint32_t *scratch_map = NULL;
	uint32_t val = 0;

	scratch_map = mmap(NULL, EXEC_BB_SIZE, PROT_READ, MAP_SHARED, fd, (off_t)alloc_scratch->handle);
	if (scratch_map == MAP_FAILED) {
		IEGD_IGT_FAIL("exec_read_scratch: mmap failed for handle=%u: %s", alloc_scratch->handle,
					  iegd_igt_strerr(errno));
	}

	val = scratch_map[0];
	munmap(scratch_map, EXEC_BB_SIZE);
	return val;
}

#endif /* CORE_EXEC_COMMON_H */
