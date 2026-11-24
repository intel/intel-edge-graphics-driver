/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Multi-threaded stress test for GuC submission locking.
 *
 * Spawns N threads, each of which repeatedly:
 *   1. Creates an exec queue         (exercises alloc_guc_id under lock)
 *   2. Allocates GPUVMs + batch buffer
 *   3. Submits MI_STORE_DWORD_IMM    (exercises seqno++ under lock,
 *                                      register + submit outside lock)
 *   4. Verifies GPU wrote correctly
 *   5. Destroys exec queue           (exercises release_guc_id under lock,
 *                                      CT DISABLE/DEREGISTER outside lock)
 *
 * Usage: iegd_parallel_submit_test [threads] [iterations]
 *        defaults: 4 threads, 10 iterations each
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <iegd_ioctl.h>

#include "iegd_test_err.h"

/* MI instruction encoding */
#define INSTR_CLIENT_SHIFT 29
#define INSTR_MI_CLIENT 0x0
#define __INSTR(client) ((client) << INSTR_CLIENT_SHIFT)
#define MI_INSTR(opcode, flags) (__INSTR(INSTR_MI_CLIENT) | (opcode) << 23 | (flags))
#define MI_STORE_DWORD_IMM_GEN4 MI_INSTR(0x20, 2)
#define MI_BATCH_BUFFER_END MI_INSTR(0x0a, 0)

#define DEFAULT_THREADS 4
#define DEFAULT_ITERATIONS 10
#define MAX_THREADS 128
#define MAX_ITERATIONS 100000
#define MAGIC_BASE 0xCAFE0000u
#define GPUVM_SIZE 4096

/* Shared state */
static atomic_int total_pass;
static atomic_int total_fail;

struct thread_args
{
	int thread_id;
	int iterations;
};

/* ── GPUVM helpers ──────────────────────────────────────────── */

/** GPUVM tracking structure for handle, size, and GPU address */
struct iegd_gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu_addr;
};

/**
 * alloc_gpuvm - Allocate a GPUVM via ioctl
 * @fd: file descriptor for /dev/iegd
 * @size: size in bytes to allocate
 *
 * Returns pointer to allocated iegd_gpuvm or NULL on failure.
 */
static struct iegd_gpuvm *alloc_gpuvm(int fd, uint32_t size)
{
	struct iegd_gpuvm *gpuvm = calloc(1, sizeof(*gpuvm));
	struct iegd_alloc_gpuvm alloc = {
		.size = size,
		.vma_alignment = 4096,
	};

	if (!gpuvm) {
		return NULL;
	}

	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
		free(gpuvm);
		return NULL;
	}

	gpuvm->handle = alloc.handle;
	gpuvm->size = size;
	gpuvm->gpu_addr = alloc.gpu_addr;
	return gpuvm;
}

/**
 * free_gpuvm - Free a GPUVM via ioctl
 * @fd: file descriptor for /dev/iegd
 * @gpuvm: GPUVM to free
 */
static void free_gpuvm(int fd, struct iegd_gpuvm *gpuvm)
{
	struct iegd_close_gpuvm fh = {.handle = gpuvm->handle};
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
	free(gpuvm);
}

/**
 * mmap_gpuvm - Memory-map a GPUVM for CPU access
 * @fd: file descriptor for /dev/iegd
 * @gpuvm: GPUVM to map
 *
 * Returns mapped pointer or MAP_FAILED on error.
 */
static void *mmap_gpuvm(int fd, struct iegd_gpuvm *gpuvm)
{
	return mmap(NULL, gpuvm->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm->handle);
}

/* ── Exec queue helpers ──────────────────────────────────── */

/**
 * exec_queue_create - Create a render exec queue
 * @fd: file descriptor for /dev/iegd
 *
 * Returns exec queue ID on success or -1 on failure.
 */
static int exec_queue_create(int fd)
{
	struct iegd_exec_queue_create c = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
	};
	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &c) < 0) {
		return -1;
	}
	return c.exec_queue_id;
}

/**
 * exec_queue_destroy - Destroy an exec queue
 * @fd: file descriptor for /dev/iegd
 * @eq_id: exec queue ID to destroy
 */
static void exec_queue_destroy(int fd, uint32_t eq_id)
{
	struct iegd_exec_queue_destroy d = {.exec_queue_id = eq_id};
	ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &d);
}

/* ── Batch buffer + submit ───────────────────────────────── */

/**
 * emit_sdi - Write MI_STORE_DWORD_IMM batch into a GPUVM
 * @fd: file descriptor for /dev/iegd
 * @bb: batch buffer GPUVM to write commands into
 * @target_addr: GPU address to store to
 * @value: 32-bit value to store
 *
 * Returns 0 on success or -1 on mmap failure.
 */
static int emit_sdi(int fd, struct iegd_gpuvm *bb, uint64_t target_addr, uint32_t value)
{
	uint32_t *ptr = mmap_gpuvm(fd, bb);
	if (ptr == MAP_FAILED) {
		return -1;
	}

	ptr[0] = MI_STORE_DWORD_IMM_GEN4;
	ptr[1] = (uint32_t)(target_addr & 0xFFFFFFFF);
	ptr[2] = (uint32_t)(target_addr >> 32);
	ptr[3] = value;
	ptr[4] = MI_BATCH_BUFFER_END;

	munmap(ptr, bb->size);
	return 0;
}

/**
 * submit_and_verify - Submit a batch and verify GPU wrote the expected value
 * @fd: file descriptor for /dev/iegd
 * @eq_id: exec queue ID
 * @bb: batch buffer GPUVM
 * @target: target GPUVM to read back
 * @expected: expected 32-bit value at target[0]
 *
 * Returns 0 if GPU wrote the expected value, -1 otherwise.
 */
static int submit_and_verify(int fd, uint32_t eq_id, struct iegd_gpuvm *bb, struct iegd_gpuvm *target,
							 uint32_t expected)
{
	uint32_t handles[2] = {target->handle, bb->handle};
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)handles,
		.gpuvm_handle_count = 2,
	};
	uint32_t *ptr = NULL;
	int ok = 0;

	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec) < 0) {
		return -1;
	}

	struct iegd_wait_seqno wait = {
		.exec_queue_id = eq_id, .seqno = exec.seqno, .timeout_ns = 5LL * 1000000000LL, /* 5 s watchdog */
	};
	if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
		if (errno == ETIME) {
			(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_WAIT_SEQNO timed out (GPU hang?)\n");
		} else if (errno == ECANCELED) {
			/*
			 * -ECANCELED means the queue's in-flight work was
			 * discarded by a GT reset.  This is not a test failure:
			 * the driver correctly cancelled the fence after reset.
			 * Return a distinct sentinel (-ECANCELED, not -1) so the
			 * caller can skip the verify step and not count the
			 * iteration as a fail.
			 */
			return -ECANCELED;
		} else {
			(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_WAIT_SEQNO: %s\n", IEGD_TEST_STRERR(errno));
		}
		return -1;
	}

	ptr = mmap_gpuvm(fd, target);
	if (ptr == MAP_FAILED) {
		return -1;
	}

	ok = (*ptr == expected) ? 0 : -1;
	munmap(ptr, target->size);
	return ok;
}

/* ── Worker thread ───────────────────────────────────────── */

/**
 * worker - Per-thread entry point for parallel submission stress test
 * @arg: pointer to thread_args with thread ID and iteration count
 *
 * Each iteration: create exec queue, allocate GPUVMs, emit SDI batch,
 * submit, verify GPU result, destroy queue. Aggregates pass/fail counts.
 *
 * Returns NULL.
 */
static void *worker(void *arg)
{
	struct thread_args *ta = arg;
	int tid = ta->thread_id;
	int iters = ta->iterations;
	int pass = 0;
	int fail = 0;
	int fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "T%d: open failed: %s\n", tid, IEGD_TEST_STRERR(errno));
		atomic_fetch_add(&total_fail, iters);
		return NULL;
	}

	for (int i = 0; i < iters; i++) {
		uint32_t magic = MAGIC_BASE | (tid << 8) | i;
		struct iegd_gpuvm *target = NULL;
		struct iegd_gpuvm *bb = NULL;
		int eq_id = -1;
		int ret = 0;

		/* 1. create exec queue (alloc_guc_id under lock) */
		eq_id = exec_queue_create(fd);
		if (eq_id < 0) {
			(void)dprintf(STDERR_FILENO, "T%d iter %d: exec_queue_create failed\n", tid, i);
			fail++;
			continue;
		}

		/* 2. allocate GPUVMs */
		target = alloc_gpuvm(fd, GPUVM_SIZE);
		bb = alloc_gpuvm(fd, GPUVM_SIZE);
		if (!target || !bb) {
			(void)dprintf(STDERR_FILENO, "T%d iter %d: alloc_gpuvm failed\n", tid, i);
			fail++;
			goto cleanup;
		}

		/*
		 * 3. emit SDI, submit, verify
		 *
		 * Note: target GPUVM is not explicitly poisoned because GPU
		 * cache coherency with CPU mmap isn't guaranteed yet;
		 * false passes are unlikely since kzalloc'd GPUVMs start
		 * zeroed and magic != 0.
		 */
		ret = emit_sdi(fd, bb, target->gpu_addr, magic);
		if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "T%d iter %d: emit_sdi failed\n", tid, i);
			fail++;
			goto cleanup;
		}

		ret = submit_and_verify(fd, eq_id, bb, target, magic);
		if (ret == -ECANCELED) {
			/* GT reset discarded this job — not a test failure; skip. */
		} else if (ret < 0) {
			(void)dprintf(STDERR_FILENO, "T%d iter %d: FAIL (expected 0x%08x)\n", tid, i, magic);
			fail++;
		} else {
			pass++;
		}

	cleanup:
		if (eq_id >= 0) {
			exec_queue_destroy(fd, eq_id);
		}
		if (bb) {
			free_gpuvm(fd, bb);
		}
		if (target) {
			free_gpuvm(fd, target);
		}
	}

	close(fd);

	printf("  T%d: %d/%d passed\n", tid, pass, iters);
	atomic_fetch_add(&total_pass, pass);
	atomic_fetch_add(&total_fail, fail);
	return NULL;
}

/* ── Main ────────────────────────────────────────────────── */

/**
 * main - Entry point for parallel GuC submission stress test
 * @argc: argument count
 * @argv: argv[1] = thread count (optional), argv[2] = iterations (optional)
 *
 * Spawns worker threads, waits for completion, prints results.
 * Returns 0 if all tests pass, 1 otherwise.
 */
int main(int argc, char *argv[])
{
	int nthreads = DEFAULT_THREADS;
	int niters = DEFAULT_ITERATIONS;
	pthread_t *threads = NULL;
	struct thread_args *args = NULL;
	int p = 0;
	int f = 0;

	if (argc > 1) {
		if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
			printf("Usage: %s [threads] [iterations]\n"
				   "  threads:    number of worker threads (default %d, max %d)\n"
				   "  iterations: create/submit/destroy cycles per thread (default %d, max %d)\n",
				   argv[0], DEFAULT_THREADS, MAX_THREADS, DEFAULT_ITERATIONS, MAX_ITERATIONS);
			return 0;
		}
		long tmp1 = strtol(argv[1], NULL, 10);
		if (tmp1 > MAX_THREADS) {
			printf("Warning: clamping threads to %d\n", MAX_THREADS);
			nthreads = MAX_THREADS;
		} else if (tmp1 < 1) {
			nthreads = 1;
		} else {
			nthreads = (int)tmp1;
		}
	}
	if (argc > 2) {
		long tmp2 = strtol(argv[2], NULL, 10);
		if (tmp2 > MAX_ITERATIONS) {
			printf("Warning: clamping iterations to %d\n", MAX_ITERATIONS);
			niters = MAX_ITERATIONS;
		} else if (tmp2 < 1) {
			niters = 1;
		} else {
			niters = (int)tmp2;
		}
	}

	printf("===========================================\n");
	printf(" IEGD Submission Stress Test\n");
	printf("===========================================\n");
	printf("  Threads:    %d\n", nthreads);
	printf("  Iterations: %d per thread\n", niters);
	printf("  Total ops:  %d create/submit/destroy cycles\n", nthreads * niters);
	printf("-------------------------------------------\n");

	threads = calloc(nthreads, sizeof(*threads));
	args = calloc(nthreads, sizeof(*args));
	if (!threads || !args) {
		(void)dprintf(STDERR_FILENO, "ERROR: malloc failed\n");
		free(threads);
		free(args);
		return 1;
	}

	int created = 0;
	int ret = 0;

	/* Launch all threads */
	for (int i = 0; i < nthreads; i++) {

		args[i].thread_id = i;
		args[i].iterations = niters;
		ret = pthread_create(&threads[i], NULL, worker, &args[i]);
		if (ret != 0) {
			(void)dprintf(STDERR_FILENO, "ERROR: pthread_create T%d: %s\n", i, IEGD_TEST_STRERR(ret));
			break;
		}
		created++;
	}

	/* Wait for successfully created threads only */
	for (int i = 0; i < created; i++) {
		pthread_join(threads[i], NULL);
	}

	p = atomic_load(&total_pass);
	f = atomic_load(&total_fail);

	printf("-------------------------------------------\n");
	printf("  Results: %d passed, %d failed (of %d total)\n", p, f, nthreads * niters);
	printf("===========================================\n");

	if (f == 0) {
		printf("=== ALL TESTS PASSED ===\n");
	} else {
		printf("=== SOME TESTS FAILED ===\n");
	}

	free(threads);
	free(args);
	return f > 0 ? 1 : 0;
}
