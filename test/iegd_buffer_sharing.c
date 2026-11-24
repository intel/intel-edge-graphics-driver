/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * iegd_buffer_sharing - Cross-context buffer sharing test
 *
 * Thread 0 (exporter): opens /dev/iegd, allocates a shared buffer with
 *   IEGD_ALLOC_GLOBAL, then uses MI_STORE_DWORD_IMM to write a known
 *   value at offset 0.
 *
 * Thread 1 & 2 (importers): each opens /dev/iegd independently,
 *   imports the shared buffer via IEGD_IOCTL_IMPORT_GPUVM, then uses
 *   MI_STORE_DWORD_IMM to write a per-thread value at per-thread
 *   offsets (dword 1 and dword 2).
 *
 * After all threads finish, thread 0 mmaps the shared buffer and
 * verifies all three values.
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
#include <pthread.h>
#include <iegd_ioctl.h>

#include "iegd_test_err.h"

#define NUM_THREADS 3

/* MI instruction encodings */
#define INSTR_CLIENT_SHIFT 29
#define INSTR_MI_CLIENT 0x0
#define __INSTR(client) ((client) << INSTR_CLIENT_SHIFT)
#define MI_INSTR(opcode, flags) (__INSTR(INSTR_MI_CLIENT) | (opcode) << 23 | (flags))
#define MI_STORE_DWORD_IMM_GEN4 MI_INSTR(0x20, 2)
#define MI_BATCH_BUFFER_END MI_INSTR(0x0a, 0)

/* Per-thread SDI values — each thread writes its own signature */
static const uint32_t sdi_values[NUM_THREADS] = {
	0xAAAA0000,
	0xBBBB1111,
	0xCCCC2222,
};

struct iegd_gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu_addr;
};

/* Shared state between threads */
static uint32_t g_global_handle;	/* set by exporter */
static pthread_barrier_t g_barrier; /* sync: exporter done → importers go */
static pthread_barrier_t g_done;	/* sync: all SDIs done → exporter verifies */
static int g_results[NUM_THREADS];	/* per-thread pass/fail */
static int g_verify_pass;			/* set by exporter after verification */

/* ------------------------------------------------------------------ */
/* Helper functions (mirrors iegd_bb_sdi.c patterns)                  */
/* ------------------------------------------------------------------ */

/**
 * @brief Allocate and mmap a GPUVM.
 * @param fd    Device file descriptor.
 * @param size  Allocation size in bytes.
 * @param flags Allocation flags (e.g., IEGD_ALLOC_GLOBAL).
 * @return Allocated iegd_gpuvm on success, NULL on failure.
 */
static struct iegd_gpuvm *gpuvm_alloc(int fd, uint32_t size, uint32_t flags)
{
	struct iegd_alloc_gpuvm alloc = {
		.size = size,
		.vma_alignment = 4096,
		.flags = flags,
	};
	struct iegd_gpuvm *gpuvm = NULL;

	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
		(void)dprintf(STDERR_FILENO, "  ERROR: ALLOC_GPUVM failed: %s\n", IEGD_TEST_STRERR(errno));
		return NULL;
	}

	gpuvm = calloc(1, sizeof(*gpuvm));
	if (!gpuvm) {
		struct iegd_close_gpuvm h = {.handle = alloc.handle};
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
		return NULL;
	}

	gpuvm->handle = alloc.handle;
	gpuvm->size = size;
	gpuvm->gpu_addr = alloc.gpu_addr;

	/* Propagate global_handle for shared allocs */
	if (flags & IEGD_ALLOC_GLOBAL) {
		g_global_handle = alloc.global_handle;
	}

	return gpuvm;
}

/**
 * @brief Import a shared GPUVM by global handle.
 * @param fd            Device file descriptor.
 * @param global_handle Global handle from the exporting context.
 * @return Imported iegd_gpuvm on success, NULL on failure.
 */
static struct iegd_gpuvm *gpuvm_import(int fd, uint32_t global_handle)
{
	struct iegd_import_gpuvm imp = {
		.global_handle = global_handle,
	};
	struct iegd_gpuvm *gpuvm = NULL;

	if (ioctl(fd, IEGD_IOCTL_IMPORT_GPUVM, &imp) < 0) {
		(void)dprintf(STDERR_FILENO, "  ERROR: IMPORT_GPUVM failed: %s\n", IEGD_TEST_STRERR(errno));
		return NULL;
	}

	gpuvm = calloc(1, sizeof(*gpuvm));
	if (!gpuvm) {
		struct iegd_close_gpuvm h = {.handle = imp.handle};
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
		return NULL;
	}

	gpuvm->handle = imp.handle;
	gpuvm->size = 4096; /* same size as exporter's alloc */
	gpuvm->gpu_addr = imp.gpu_addr;
	return gpuvm;
}

/**
 * @brief Unmap and free a GPUVM.
 * @param fd Device file descriptor.
 * @param gpuvm GPUVM to free.
 */
static void gpuvm_free(int fd, struct iegd_gpuvm *gpuvm)
{
	struct iegd_close_gpuvm h = {.handle = gpuvm->handle};

	if (ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h) < 0) {
		(void)dprintf(STDERR_FILENO, "  ERROR: CLOSE_GPUVM handle 0x%x: %s\n", gpuvm->handle, IEGD_TEST_STRERR(errno));
	}
	free(gpuvm);
}

/**
 * @brief Map a GPUVM into userspace.
 * @param fd Device file descriptor.
 * @param gpuvm GPUVM to map.
 * @return Mapped pointer on success, NULL on failure.
 */
static void *gpuvm_mmap(int fd, struct iegd_gpuvm *gpuvm)
{
	void *ptr = mmap(NULL, gpuvm->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm->handle);
	if (ptr == MAP_FAILED) {
		(void)dprintf(STDERR_FILENO, "  ERROR: mmap handle 0x%x: %s\n", gpuvm->handle, IEGD_TEST_STRERR(errno));
		return NULL;
	}
	return ptr;
}

/**
 * @brief Create a GPU execution queue.
 * @param fd           Device file descriptor.
 * @param engine_class Engine class for the queue.
 * @return Execution queue ID on success, -1 on failure.
 */
static int eq_create(int fd, uint32_t engine_class)
{
	struct iegd_exec_queue_create c = {
		.engine_class = engine_class,
		.num_batchbuffers = 1,
	};

	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &c) < 0) {
		(void)dprintf(STDERR_FILENO, "  ERROR: EXEC_QUEUE_CREATE: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	return c.exec_queue_id;
}

/**
 * @brief Destroy a GPU execution queue.
 * @param fd    Device file descriptor.
 * @param eq_id Execution queue ID to destroy.
 */
static void eq_destroy(int fd, uint32_t eq_id)
{
	struct iegd_exec_queue_destroy d = {.exec_queue_id = eq_id};

	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &d) < 0) {
		(void)dprintf(STDERR_FILENO, "  ERROR: EXEC_QUEUE_DESTROY: %s\n", IEGD_TEST_STRERR(errno));
	}
}

/**
 * @brief Emit a dword into a batchbuffer and advance the pointer.
 * @param p  Pointer to the current batchbuffer write position.
 * @param dw Dword value to emit.
 */
static inline void bb_out(uint32_t **p, uint32_t dw)
{
	**p = dw;
	(*p)++;
}

/**
 * emit_sdi - Build a batch buffer that writes @value at @gpu_addr + @dword_offset*4
 */
static int emit_sdi(int fd, struct iegd_gpuvm *bb, uint64_t gpu_addr, uint32_t dword_offset, uint32_t value)
{
	uint32_t *base = NULL, *ptr = NULL;
	uint64_t target = gpu_addr + (uint64_t)dword_offset * 4;

	base = gpuvm_mmap(fd, bb);
	if (!base) {
		return -1;
	}

	ptr = base;
	bb_out(&ptr, MI_STORE_DWORD_IMM_GEN4);
	bb_out(&ptr, (uint32_t)(target & 0xFFFFFFFF));
	bb_out(&ptr, (uint32_t)(target >> 32));
	bb_out(&ptr, value);
	bb_out(&ptr, MI_BATCH_BUFFER_END);

	munmap(base, bb->size);
	return 0;
}

/**
 * @brief Execute a batchbuffer on the GPU.
 * @param fd      Device file descriptor.
 * @param eq_id   Execution queue ID.
 * @param bb      Batchbuffer GPUVM.
 * @param handles Array of GPUVM handles referenced by the batchbuffer.
 * @param nhandle Number of handles.
 * @return 0 on success, -1 on failure.
 */
static int exec_bb(int fd, uint32_t eq_id, struct iegd_gpuvm *bb, uint32_t *handles, uint32_t num_handles)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)handles,
		.gpuvm_handle_count = num_handles,
	};

	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec) < 0) {
		(void)dprintf(STDERR_FILENO, "  ERROR: EXEC_BATCHBUFFER: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	struct iegd_wait_seqno wait = {
		.exec_queue_id = eq_id, .seqno = exec.seqno, .timeout_ns = 5LL * 1000000000LL, /* 5 s watchdog */
	};
	if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
		if (errno == ETIME) {
			(void)dprintf(STDERR_FILENO, "  ERROR: WAIT_SEQNO timed out (GPU hang?): %s\n", IEGD_TEST_STRERR(errno));
		} else {
			(void)dprintf(STDERR_FILENO, "  ERROR: WAIT_SEQNO: %s\n", IEGD_TEST_STRERR(errno));
		}
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Thread entry point                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Thread entry point for exporter/importer test threads.
 * @param arg Pointer to the thread's integer ID.
 * @return NULL on thread exit.
 */
static void *thread_fn(void *arg)
{
	int tid = (int)(intptr_t)arg;
	struct iegd_gpuvm *shared_gpuvm = NULL;
	struct iegd_gpuvm *bb = NULL;
	uint32_t handles[2];
	int fd = -1, eq_id = -1;

	g_results[tid] = -1; /* assume failure */

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "  T%d: open /dev/iegd: %s\n", tid, IEGD_TEST_STRERR(errno));
		goto out_no_fd;
	}

	if (tid == 0) {
		/* --- Exporter --- */
		printf("  T%d: allocating shared buffer...\n", tid);
		shared_gpuvm = gpuvm_alloc(fd, 4096, IEGD_ALLOC_GLOBAL);
		if (!shared_gpuvm) {
			g_global_handle = 0;
			pthread_barrier_wait(&g_barrier);
			goto out;
		}
		printf("  T%d: global_handle=0x%x gpu_addr=0x%llx\n", tid, g_global_handle,
			   (unsigned long long)shared_gpuvm->gpu_addr);

		/* Signal importers that global_handle is ready */
		pthread_barrier_wait(&g_barrier);
	} else {
		/* --- Importer --- */
		pthread_barrier_wait(&g_barrier);

		printf("  T%d: importing global_handle=0x%x...\n", tid, g_global_handle);
		shared_gpuvm = gpuvm_import(fd, g_global_handle);
		if (!shared_gpuvm) {
			goto out;
		}
		printf("  T%d: imported handle=0x%x gpu_addr=0x%llx\n", tid, shared_gpuvm->handle,
			   (unsigned long long)shared_gpuvm->gpu_addr);
	}

	/* Allocate a per-thread batch buffer */
	bb = gpuvm_alloc(fd, 4096, 0);
	if (!bb) {
		goto out;
	}

	/* Create exec queue (blitter engine) */
	eq_id = eq_create(fd, IEGD_ENGINE_CLASS_BLITTER);
	if (eq_id < 0) {
		goto out;
	}

	/* Build SDI: write sdi_values[tid] at dword offset tid */
	if (emit_sdi(fd, bb, shared_gpuvm->gpu_addr, tid, sdi_values[tid]) < 0) {
		goto out;
	}

	/* Submit */
	handles[0] = shared_gpuvm->handle;
	handles[1] = bb->handle;
	if (exec_bb(fd, eq_id, bb, handles, 2) < 0) {
		goto out;
	}

	printf("  T%d: SDI submitted (value=0x%08x at dword %d)\n", tid, sdi_values[tid], tid);

	g_results[tid] = 0;

	/* Wait for all threads to finish SDI before anyone cleans up */
	pthread_barrier_wait(&g_done);

	/* Exporter verifies the shared buffer after all SDIs complete */
	if (tid == 0) {
		uint32_t *ptr = NULL;

		ptr = gpuvm_mmap(fd, shared_gpuvm);
		if (!ptr) {
			(void)dprintf(STDERR_FILENO, "  T0: mmap for verify failed\n");
			g_verify_pass = 0;
		} else {
			g_verify_pass = 1;
			for (int i = 0; i < NUM_THREADS; i++) {
				uint32_t got = ptr[i];
				uint32_t exp = sdi_values[i];

				if (got == exp) {
					printf("  dword[%d]: 0x%08x == 0x%08x  PASS\n", i, got, exp);
				} else {
					printf("  dword[%d]: 0x%08x != 0x%08x  FAIL\n", i, got, exp);
					g_verify_pass = 0;
				}
			}
			munmap(ptr, shared_gpuvm->size);
		}
	}

	goto out_cleanup;

out_no_fd:
	/*
	 * If we failed before reaching g_barrier (e.g. open() or exporter
	 * alloc failed), we must still participate so other threads don't
	 * block forever.
	 */
	pthread_barrier_wait(&g_barrier);

out:
	/* Must still hit the done barrier so other threads don't block forever */
	pthread_barrier_wait(&g_done);

out_cleanup:
	if (eq_id >= 0) {
		eq_destroy(fd, eq_id);
	}
	if (bb) {
		gpuvm_free(fd, bb);
	}
	if (shared_gpuvm) {
		gpuvm_free(fd, shared_gpuvm);
	}
	if (fd >= 0) {
		close(fd);
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Main — spawn threads, verify results                               */
/**
 * @brief Entry point for the buffer-sharing test.
 * @return 0 on success, 1 on failure.
 */
int main(void)
{
	pthread_t threads[NUM_THREADS];
	int pass = 1;

	printf("IEGD Buffer Sharing Test\n");
	printf("========================\n\n");

	pthread_barrier_init(&g_barrier, NULL, NUM_THREADS);
	pthread_barrier_init(&g_done, NULL, NUM_THREADS);

	/* Spawn threads */
	for (int i = 0; i < NUM_THREADS; i++) {
		int err = pthread_create(&threads[i], NULL, thread_fn, (void *)(intptr_t)i);
		if (err) {
			(void)dprintf(STDERR_FILENO, "ERROR: pthread_create T%d: %s\n", i, IEGD_TEST_STRERR(err));
			/* Join already-started threads before cleanup */
			for (int j = 0; j < i; j++)
				pthread_join(threads[j], NULL);
			pthread_barrier_destroy(&g_barrier);
			pthread_barrier_destroy(&g_done);
			return 1;
		}
	}

	/* Wait for all threads */
	for (int i = 0; i < NUM_THREADS; i++) {
		pthread_join(threads[i], NULL);
	}

	pthread_barrier_destroy(&g_barrier);
	pthread_barrier_destroy(&g_done);

	printf("\n--- Checking thread submission results ---\n");
	for (int i = 0; i < NUM_THREADS; i++) {
		if (g_results[i] != 0) {
			printf("  T%d: FAIL (submission error)\n", i);
			pass = 0;
		}
	}

	if (!pass) {
		printf("\n=== TEST FAILED (submission errors) ===\n");
		return 1;
	}

	if (!g_verify_pass) {
		printf("\n=== TEST FAILED (verification) ===\n");
		return 1;
	}

	printf("\n=== TEST PASSED ===\n");
	return 0;
}
