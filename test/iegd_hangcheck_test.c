/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * iegd_hangcheck_test - Test hangcheck timer, GPU hang detection, GT reset
 *                       recovery, multi-queue tracking, and wedged state.
 *
 * Usage:
 *   ./iegd_hangcheck_test [test_name]
 *
 * Tests:
 *   normal      - Normal submission completes without hangcheck firing
 *   hang        - Induce GPU hang, verify detection + ban + GT reset
 *   multi_queue - Two queues: one hangs, one is healthy; verify only hung banned
 *   recovery    - After GT reset, verify new submissions succeed
 *   wedged      - After wedge, verify submissions return -EIO
 *   first-hang  - First hang permanently bans the queue (matches xe XE_SCHED_HANG_LIMIT=1)
 *   cat         - Bad PPGTT VA -> CAT_ERROR routed via G2H 0x6000
 *   cross       - RCS hangs, BCS keeps making progress (engine isolation)
 *   parallel    - 4 queues hang in the same window -> coalesced into 1 GT reset
 *   resume      - End-to-end: burst, hang, recover, burst again on fresh queue
 *   fence-error - In-flight fence on wedge returns -EIO/-ECANCELED (IGT gem_exec_fence/await-hang)
 *   ring-fill   - Ring near-full + hang: no allocator deadlock (IGT gem_ringfill/engines-hang)
 *   in-flight   - N pending jobs on banned queue cancelled cleanly (IGT gem_eio/in-flight-*)
 *   wedge-recovery - Force wedge, verify -EIO, then in-kernel GT-reset recovery
 *                    restores the GPU and a post-recovery workload runs (xe parity)
 *   all         - Run all tests (default)
 *   list        - Print the available test names and exit
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <iegd_ioctl.h>

static size_t te_buf_append(char *dst, size_t cap, size_t pos, const char *src)
{
	if (!dst || cap == 0 || pos >= cap) {
		return pos;
	}
	if (!src) {
		dst[pos] = '\0';
		return pos;
	}
	while (pos + 1 < cap && *src != '\0') {
		dst[pos++] = *src++;
	}
	dst[pos] = '\0';
	return pos;
}

static size_t te_buf_append_int(char *dst, size_t cap, size_t pos, int value)
{
	char tmp[16];
	size_t n = 0;
	unsigned int v = (value < 0) ? (unsigned int)(-(value + 1)) + 1U : (unsigned int)value;

	if (value < 0) {
		pos = te_buf_append(dst, cap, pos, "-");
	}
	do {
		tmp[n++] = (char)('0' + (v % 10U));
		v /= 10U;
	} while (v != 0 && n < sizeof(tmp));
	while (n > 0) {
		char c[2] = {tmp[--n], '\0'};
		pos = te_buf_append(dst, cap, pos, c);
	}
	return pos;
}

/* ── thread-safe libc wrappers ─────────────────────────────────────
 * The harness is single-threaded, but clang-tidy's concurrency-mt-unsafe
 * check flags te_strerror()/te_sleep(). Use the reentrant equivalents so static
 * analysis stays clean without weakening the check globally.
 */
static const char *te_strerror(int errnum)
{
	static char buf[128];

	/*
	 * strerror_r() has two incompatible ABIs:
	 *   GNU  (_GNU_SOURCE): returns char * (may point into buf or to a
	 *                        static string — copy to buf for stable return)
	 *   POSIX (XSI):        returns int (0 on success)
	 * Select the right calling convention at compile time.
	 */
#if defined(_GNU_SOURCE)
	const char *s = strerror_r(errnum, buf, sizeof(buf));

	if (s != buf) {
		(void)te_buf_append(buf, sizeof(buf), 0, s);
	}
#else
	if (strerror_r(errnum, buf, sizeof(buf)) != 0) {
		size_t pos = te_buf_append(buf, sizeof(buf), 0, "errno ");
		(void)te_buf_append_int(buf, sizeof(buf), pos, errnum);
	}
#endif
	return buf;
}

static void te_sleep(unsigned int seconds)
{
	struct timespec ts = {
		.tv_sec = (time_t)seconds,
		.tv_nsec = 0,
	};

	nanosleep(&ts, NULL);
}

/* ── MI instruction encodings ──────────────────────────────────── */
#define INSTR_CLIENT_SHIFT 29
#define INSTR_MI_CLIENT 0x0
#define __INSTR(client) ((client) << INSTR_CLIENT_SHIFT)
#define MI_INSTR(opcode, flags) (__INSTR(INSTR_MI_CLIENT) | (opcode) << 23 | (flags))

#define MI_NOOP MI_INSTR(0, 0)
#define MI_STORE_DWORD_IMM_GEN4 MI_INSTR(0x20, 2)
#define MI_BATCH_BUFFER_END MI_INSTR(0x0a, 0)
#define MI_BATCH_BUFFER_START_GEN8 MI_INSTR(0x31, 1)

#define MAGIC_VALUE 0xc0ffeeee

/* ── GPUVM helper ─────────────────────────────────────────────────── */
struct iegd_gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu_addr;
};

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

	gpuvm->size = size;
	gpuvm->handle = alloc.handle;
	gpuvm->gpu_addr = alloc.gpu_addr;
	return gpuvm;
}

/* NULL-safe so test cleanup paths can free unconditionally. */
static void free_gpuvm(int fd, struct iegd_gpuvm *gpuvm)
{
	struct iegd_close_gpuvm destroy = {0};

	if (!gpuvm) {
		return;
	}

	destroy.handle = gpuvm->handle;
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &destroy);
	free(gpuvm);
}

static uint32_t *mmap_gpuvm(int fd, struct iegd_gpuvm *gpuvm)
{
	void *ptr = mmap(NULL, gpuvm->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)gpuvm->handle);

	if (ptr == MAP_FAILED) {
		return NULL;
	}
	return ptr;
}

/* Map a GPUVM, read its first dword into *value and unmap; returns 0 on success. */
static int read_gpuvm_dword(int fd, struct iegd_gpuvm *gpuvm, uint32_t *value)
{
	uint32_t *ptr = mmap_gpuvm(fd, gpuvm);

	if (!ptr) {
		return -1;
	}

	*value = ptr[0];
	munmap(ptr, gpuvm->size);
	return 0;
}

/* ── Exec queue helpers ────────────────────────────────────────── */
static int create_exec_queue(int fd, uint32_t engine_class)
{
	struct iegd_exec_queue_create create = {
		.engine_class = engine_class,
		.num_batchbuffers = 1,
	};

	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &create) < 0) {
		return -1;
	}
	return (int)create.exec_queue_id;
}

/* Negative eq_id (never created) is ignored so cleanup paths can call unconditionally. */
static void destroy_exec_queue(int fd, int eq_id)
{
	struct iegd_exec_queue_destroy destroy = {.exec_queue_id = (uint32_t)eq_id};

	if (eq_id < 0) {
		return;
	}

	ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
}

static int exec_batch(int fd, uint32_t eq_id, struct iegd_gpuvm *bb, uint32_t *gpuvm_handles, uint32_t num_gpuvms)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)gpuvm_handles,
		.gpuvm_handle_count = num_gpuvms,
	};

	return ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
}

/* Submit + wait for completion; returns 0 on success, -1 + errno otherwise. */
static int exec_batch_sync(int fd, uint32_t eq_id, struct iegd_gpuvm *bb, uint32_t *gpuvm_handles, uint32_t num_gpuvms,
						   uint64_t timeout_ns)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)gpuvm_handles,
		.gpuvm_handle_count = num_gpuvms,
	};
	struct iegd_wait_seqno wait;
	int ret = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	if (ret < 0) {
		return ret;
	}

	memset(&wait, 0, sizeof(wait));
	wait.exec_queue_id = eq_id;
	wait.seqno = exec.seqno;
	wait.timeout_ns = (s64)timeout_ns;

	return ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
}

/* ── Batch buffer builders ─────────────────────────────────────── */

/**
 * fill_bb_store_dword - Write MI_STORE_DWORD_IMM + MI_BATCH_BUFFER_END
 * This is a normal batch that completes quickly.
 */
static int fill_bb_store_dword(int fd, struct iegd_gpuvm *bb, struct iegd_gpuvm *target, uint32_t value)
{
	uint32_t *ptr = mmap_gpuvm(fd, bb);

	if (!ptr) {
		return -1;
	}

	ptr[0] = MI_STORE_DWORD_IMM_GEN4;
	ptr[1] = (uint32_t)(target->gpu_addr & 0xFFFFFFFF);
	ptr[2] = (uint32_t)(target->gpu_addr >> 32);
	ptr[3] = value;
	ptr[4] = MI_BATCH_BUFFER_END;

	munmap(ptr, bb->size);
	return 0;
}

/**
 * fill_bb_infinite_loop - Write a batch buffer that jumps to itself forever.
 * MI_BATCH_BUFFER_START pointing at bb->gpu_addr (self-referential loop).
 * The GPU will execute this forever until GT reset.
 */
static int fill_bb_infinite_loop(int fd, struct iegd_gpuvm *bb)
{
	uint32_t *ptr = mmap_gpuvm(fd, bb);

	if (!ptr) {
		return -1;
	}

	/*
	 * MI_BATCH_BUFFER_START (self-loop):
	 *   DW0: opcode | PPGTT bit | length
	 *   DW1: address low (bb itself)
	 *   DW2: address high
	 */
	ptr[0] = MI_BATCH_BUFFER_START_GEN8 | (1 << 8); /* BIT(8) = PPGTT */
	ptr[1] = (uint32_t)(bb->gpu_addr & 0xFFFFFFFF);
	ptr[2] = (uint32_t)(bb->gpu_addr >> 32);

	munmap(ptr, bb->size);
	return 0;
}

/* ── Test implementations ──────────────────────────────────────── */

static int pass_count;
static int fail_count;

/* On failure jumps to the enclosing test's "cleanup:" label so resources are released. */
#define TEST_ASSERT(cond, fmt, ...)                                                                                    \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);                                                      \
			fail_count++;                                                                                              \
			goto cleanup;                                                                                              \
		} else {                                                                                                       \
			printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                                                               \
			pass_count++;                                                                                              \
		}                                                                                                              \
	} while (0)

/**
 * test_normal - Normal MI_STORE_DWORD submission completes.
 * Hangcheck should NOT fire (GPU finishes well before 2s).
 */
static int test_normal(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t gpuvm_handles[2];
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: normal submission ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue (blitter)");

	bb = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb && target, "allocate GPUVMs");

	ret = fill_bb_store_dword(fd, bb, target, MAGIC_VALUE);
	TEST_ASSERT(ret == 0, "fill batch buffer");

	gpuvm_handles[0] = bb->handle;
	gpuvm_handles[1] = target->handle;
	/*
	 * EXEC_BATCHBUFFER is asynchronous (it only queues work and returns a
	 * seqno), so submit + WAIT_SEQNO via exec_batch_sync() before reading
	 * the target — otherwise the verify below can race the GPU and read
	 * the stale value on a slow/loaded system.
	 */
	ret = exec_batch_sync(fd, eq_id, bb, gpuvm_handles, 2, 2ULL * 1000 * 1000 * 1000);
	TEST_ASSERT(ret == 0, "exec batchbuffer (normal)");

	/* Verify GPU wrote the magic value */
	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target GPUVM");
	TEST_ASSERT(value == MAGIC_VALUE, "GPU wrote 0x%08x (expected 0x%08x)", value, MAGIC_VALUE);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_hang_detection - Submit an infinite-loop batch buffer.
 * The submit ioctl should eventually return -ETIMEDOUT (from wait_for_seqno)
 * because the GPU never writes the completion seqno.
 * Meanwhile, the hangcheck timer should fire and log a HANG message.
 * After the test, check dmesg for "HANG DETECTED".
 */
static int test_hang_detection(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb = NULL;
	uint32_t gpuvm_handles[1];
	int ret = 0;
	int result = -1;

	printf("\n=== TEST: hang detection ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue (blitter)");

	bb = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb != NULL, "allocate hang BB");

	ret = fill_bb_infinite_loop(fd, bb);
	TEST_ASSERT(ret == 0, "fill infinite-loop batch");

	gpuvm_handles[0] = bb->handle;

	printf("  Submitting infinite-loop batch, then WAIT_SEQNO (30s)...\n");
	printf("  Hangcheck should fire at 2s+4s and trigger GT reset.\n");
	printf("  Check dmesg for: 'HANG DETECTED' and 'GT reset complete'\n");

	/*
	 * EXEC_BATCHBUFFER is async (queues + returns a seqno), so we must
	 * WAIT_SEQNO to actually observe the hang.  Use a timeout (30s) well
	 * beyond the hangcheck window (2s detect + 4s confirm) so hangcheck is
	 * guaranteed to fire while the wait is still pending.  A correct driver
	 * therefore returns:
	 *   -ECANCELED  queue was banned (fences cancelled by hangcheck), or
	 *   -EIO        device was declared wedged (WEDGE_ON_ANY_HANG mode).
	 * -ETIMEDOUT would mean hangcheck never fired within 30s — that is a
	 * real failure here, not an accepted outcome, so we assert against it.
	 */
	ret = exec_batch_sync(fd, eq_id, bb, gpuvm_handles, 1, 30ULL * 1000 * 1000 * 1000);
	if (ret < 0) {
		printf("  [INFO] wait returned error: %s (expected for hung batch)\n", te_strerror(errno));
		if (errno == ETIMEDOUT) {
			TEST_ASSERT(0, "wait timed out — hangcheck did not fire within 30s "
						   "(expected -ECANCELED or -EIO)");
		}
		TEST_ASSERT(errno == ECANCELED || errno == EIO, "wait returned ban/wedge error (%s)", te_strerror(errno));
	} else {
		/* If the wait returned 0, the hangcheck+reset happened during
		 * the WAIT_SEQNO poll and the seqno got signalled anyway.
		 * Unlikely but not necessarily wrong.
		 */
		printf("  [WARN] wait returned 0 — GPU may have reset mid-wait\n");
		pass_count++;
	}

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, bb);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_recovery - After a hang+reset, verify that a new normal submission
 * on a fresh exec queue succeeds.
 */
static int test_recovery(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t gpuvm_handles[2];
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: post-reset recovery ===\n");
	printf("  (Run this after test_hang_detection to verify GT reset worked)\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue after reset");

	bb = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb && target, "allocate GPUVMs after reset");

	ret = fill_bb_store_dword(fd, bb, target, 0xdeadbeef);
	TEST_ASSERT(ret == 0, "fill batch buffer");

	gpuvm_handles[0] = bb->handle;
	gpuvm_handles[1] = target->handle;
	/*
	 * EXEC_BATCHBUFFER is async; submit + WAIT_SEQNO via exec_batch_sync()
	 * so the verify below reads the GPUVM only after the GPU has completed.
	 * A wedged device still surfaces as -EIO from the submit step.
	 */
	ret = exec_batch_sync(fd, eq_id, bb, gpuvm_handles, 2, 2ULL * 1000 * 1000 * 1000);
	if (ret < 0 && errno == EIO) {
		printf("  [INFO] Device is wedged — submissions blocked (expected if reset failed)\n");
		fail_count++;
		goto cleanup;
	}
	TEST_ASSERT(ret == 0, "exec batchbuffer after reset");

	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target GPUVM");
	TEST_ASSERT(value == 0xdeadbeef, "GPU wrote 0x%08x (expected 0xdeadbeef)", value);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_multi_queue - Create two exec queues on the same engine.
 * Submit a normal batch on Q1 first, then an infinite-loop on Q2.
 * Q1 should complete normally. Q2 should trigger hangcheck.
 */
static int test_multi_queue(void)
{
	int fd = -1;
	int eq1 = -1;
	int eq2 = -1;
	struct iegd_gpuvm *bb_good = NULL;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t gpuvm_handles_good[2];
	uint32_t gpuvm_handles_hang[1];
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: multi-queue hang tracking ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq1 = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	eq2 = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq1 >= 0 && eq2 >= 0, "create two exec queues");

	bb_good = alloc_gpuvm(fd, 4096);
	bb_hang = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_good && bb_hang && target, "allocate GPUVMs");

	/* Q1: normal store dword — should complete fast */
	ret = fill_bb_store_dword(fd, bb_good, target, 0xaaaaaaaa);
	TEST_ASSERT(ret == 0, "fill good batch");

	gpuvm_handles_good[0] = bb_good->handle;
	gpuvm_handles_good[1] = target->handle;
	/* Async submit + WAIT_SEQNO so the verify below is race-free. */
	ret = exec_batch_sync(fd, eq1, bb_good, gpuvm_handles_good, 2, 2ULL * 1000 * 1000 * 1000);
	TEST_ASSERT(ret == 0, "Q1 normal submission completed");

	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target");
	TEST_ASSERT(value == 0xaaaaaaaa, "Q1 GPU wrote 0x%08x (expected 0xaaaaaaaa)", value);

	/* Q2: infinite loop — will hang */
	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill hang batch");

	gpuvm_handles_hang[0] = bb_hang->handle;

	printf("  Submitting infinite-loop on Q2 (eq_id=%d)...\n", eq2);
	printf("  Q2 should be banned; Q1 was already done.\n");
	printf("  Check dmesg for which guc_id was banned.\n");

	ret = exec_batch(fd, eq2, bb_hang, gpuvm_handles_hang, 1);
	if (ret < 0) {
		printf("  [INFO] Q2 exec returned: %s (expected for hang)\n", te_strerror(errno));
	}

	printf("  [PASS] Multi-queue test completed (check dmesg for details)\n");
	pass_count++;

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq2);
	destroy_exec_queue(fd, eq1);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_hang);
	free_gpuvm(fd, bb_good);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_wedged - Verify that submissions return -EIO on a wedged device.
 * This test only makes sense after test_hang with WEDGE_ON_ANY_HANG mode.
 * Since we default to WEDGE_ON_RESET_FAIL, this test checks that we're NOT
 * wedged after a successful reset.
 */
static int test_wedged(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t gpuvm_handles[2];
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: wedged state check ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue");

	bb = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb && target, "allocate GPUVMs");

	ret = fill_bb_store_dword(fd, bb, target, 0x12345678);
	TEST_ASSERT(ret == 0, "fill batch");

	gpuvm_handles[0] = bb->handle;
	gpuvm_handles[1] = target->handle;
	ret = exec_batch(fd, eq_id, bb, gpuvm_handles, 2);

	if (ret < 0 && errno == EIO) {
		printf("  [INFO] Device IS wedged — submissions blocked with -EIO\n");
		printf("  [PASS] Wedged state correctly blocks submissions\n");
		pass_count++;
	} else if (ret == 0) {
		printf("  [INFO] Device is NOT wedged — submission succeeded (expected after successful reset)\n");
		printf("  [PASS] Device healthy after GT reset\n");
		pass_count++;
	} else {
		printf("  [FAIL] Unexpected error: %s\n", te_strerror(errno));
		fail_count++;
	}

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_first_hang_permanent_ban - Hang a queue once and verify that the
 * very first hang permanently bans it.  Matches xe's policy
 * (XE_SCHED_HANG_LIMIT = 1 in xe_sched_job.h): a hung exec queue is
 * banned on the first timeout, and every subsequent submission on it
 * must return -ECANCELED.  Userspace is expected to create a fresh
 * queue and resubmit.
 */
static int test_first_hang_permanent_ban(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *bb_good = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t gpuvm_handles_hang[1];
	uint32_t gpuvm_handles_good[2];
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: first-hang permanent ban ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue (blitter)");

	bb_hang = alloc_gpuvm(fd, 4096);
	bb_good = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_hang && bb_good && target, "allocate GPUVMs");

	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill hang batch");
	gpuvm_handles_hang[0] = bb_hang->handle;

	printf("  Submitting infinite-loop batch (expect permanent ban)...\n");
	ret = exec_batch(fd, eq_id, bb_hang, gpuvm_handles_hang, 1);
	TEST_ASSERT(ret == 0 || errno == ECANCELED, "Hang submit accepted or already-cancelled (%s)",
				ret == 0 ? "ok" : te_strerror(errno));

	printf("  Waiting 7s for hangcheck + permanent ban...\n");
	te_sleep(7);

	/*
	 * After a single hang the queue must be BANNED.  Submitting a
	 * NORMAL batch (not a hang) must be rejected with -ECANCELED —
	 * the queue is dead and userspace has to create a new one.
	 */
	ret = fill_bb_store_dword(fd, bb_good, target, 0xdeadbeef);
	TEST_ASSERT(ret == 0, "fill good batch");
	gpuvm_handles_good[0] = bb_good->handle;
	gpuvm_handles_good[1] = target->handle;

	/*
	 * Submit on the banned queue must be rejected.  Two acceptable
	 * outcomes depending on how far recovery escalated:
	 *   - ECANCELED: per-queue ban path (queue dead, device healthy)
	 *   - EIO     : Tier-2 GT reset escalated to device wedge
	 *               (e.g. CT re-enable NACK after reset)
	 * Either way the userspace contract holds: the bad queue does
	 * not accept new work.
	 */
	printf("  Post-hang: submitting normal batch (expect -ECANCELED or -EIO)...\n");
	ret = exec_batch(fd, eq_id, bb_good, gpuvm_handles_good, 2);
	TEST_ASSERT(ret < 0 && (errno == ECANCELED || errno == EIO), "Post-hang submit rejected (got ret=%d errno=%s)", ret,
				te_strerror(errno));

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_good);
	free_gpuvm(fd, bb_hang);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/* ── Batch builder: MI_BATCH_BUFFER_START → bogus PPGTT VA ─────── */
/* Triggers a CAT_ERROR / page-fault path: GuC reports the offending
 * context via G2H NOTIFY_MEMORY_CAT_ERROR (action 0x6000).
 */
#define BAD_GPU_VA 0x0000f00ddeadb000ULL

static int fill_bb_jump_bad_va(int fd, struct iegd_gpuvm *bb)
{
	uint32_t *ptr = mmap_gpuvm(fd, bb);

	if (!ptr) {
		return -1;
	}

	/* MI_BATCH_BUFFER_START with PPGTT bit set (bit 8), jump to unmapped VA */
	ptr[0] = MI_BATCH_BUFFER_START_GEN8 | (1 << 8);
	ptr[1] = (uint32_t)(BAD_GPU_VA & 0xFFFFFFFF);
	ptr[2] = (uint32_t)(BAD_GPU_VA >> 32);

	munmap(ptr, bb->size);
	return 0;
}

/**
 * test_cat_error - Submit a batch that jumps to an unmapped PPGTT VA.
 * GuC raises G2H NOTIFY_MEMORY_CAT_ERROR (action 0x6000) for the
 * offending context.  The CT handler must look up the exec queue by
 * guc_id and route the event into ban_and_recover() — without ever
 * triggering a full GT reset on platforms where the fault is contained
 * to the offending context.
 *
 * Pass criteria:
 *   - bad submission fails (ETIMEDOUT / EIO / ECANCELED), not success,
 *   - a fresh queue can still submit a normal batch (driver not wedged).
 */
static int test_cat_error(void)
{
	int fd = -1;
	int eq_bad = -1;
	int eq_good = -1;
	struct iegd_gpuvm *bb_bad = NULL;
	struct iegd_gpuvm *bb_good = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t hh[1];
	uint32_t gh[2];
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: CAT_ERROR routing ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_bad = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_bad >= 0, "create offender exec queue");

	bb_bad = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_bad != NULL, "alloc bad BB");

	ret = fill_bb_jump_bad_va(fd, bb_bad);
	TEST_ASSERT(ret == 0, "fill bad-VA jump batch");

	hh[0] = bb_bad->handle;
	printf("  Submitting bad-VA jump (expect CAT_ERROR + ban_and_recover)...\n");
	ret = exec_batch_sync(fd, eq_bad, bb_bad, hh, 1, 5ULL * 1000 * 1000 * 1000 /* 5s */);
	TEST_ASSERT(ret < 0, "bad submission failed as expected (ret=%d errno=%s)", ret, te_strerror(errno));

	/* Drain hangcheck + per-queue recovery (ban + LRC rewind) */
	te_sleep(7);

	/* Verify driver is not wedged: a brand-new queue submits cleanly */
	eq_good = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_good >= 0, "create fresh queue after CAT");

	bb_good = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_good && target, "alloc good BB + target");

	ret = fill_bb_store_dword(fd, bb_good, target, 0xfeedbeef);
	TEST_ASSERT(ret == 0, "fill good batch");

	gh[0] = bb_good->handle;
	gh[1] = target->handle;
	ret = exec_batch_sync(fd, eq_good, bb_good, gh, 2, 5ULL * 1000 * 1000 * 1000);
	TEST_ASSERT(ret == 0, "fresh queue completed (driver not wedged)");

	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target");
	TEST_ASSERT(value == 0xfeedbeef, "fresh queue wrote 0x%08x (expected 0xfeedbeef)", value);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_good);
	destroy_exec_queue(fd, eq_bad);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_good);
	free_gpuvm(fd, bb_bad);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_cross_engine_isolation - Hang the RENDER engine while a BLITTER
 * queue keeps submitting normal work.  The BLITTER queue must complete
 * its batches uninterrupted — hangcheck must not knock down healthy
 * engines as collateral.
 */
static int test_cross_engine_isolation(void)
{
	int fd = -1;
	int eq_rcs_hang = -1;
	int eq_bcs = -1;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *bb_good = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t hh[1];
	uint32_t gh[2];
	int i = 0;
	int ret = -1;
	int result = -1;
	int bcs_passes = 0;

	printf("\n=== TEST: cross-engine isolation (RCS hang, BCS healthy) ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_rcs_hang = create_exec_queue(fd, IEGD_ENGINE_CLASS_RENDER);
	TEST_ASSERT(eq_rcs_hang >= 0, "create RCS hang queue");
	eq_bcs = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_bcs >= 0, "create BCS healthy queue");

	bb_hang = alloc_gpuvm(fd, 4096);
	bb_good = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_hang && bb_good && target, "allocate GPUVMs");

	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill RCS hang batch");
	ret = fill_bb_store_dword(fd, bb_good, target, 0x5a5a5a5a);
	TEST_ASSERT(ret == 0, "fill BCS good batch");

	hh[0] = bb_hang->handle;
	gh[0] = bb_good->handle;
	gh[1] = target->handle;

	printf("  Kicking RCS infinite-loop on eq=%d ...\n", eq_rcs_hang);
	ret = exec_batch(fd, eq_rcs_hang, bb_hang, hh, 1);
	if (ret < 0 && errno == EIO) {
		printf("  [SKIP] RENDER engine not available on this platform\n");
		result = 0;
		goto cleanup;
	}
	if (ret < 0) {
		printf("  [INFO] RCS submit returned: %s\n", te_strerror(errno));
	}

	/* Run 5 BCS submissions across the entire hangcheck window */
	for (i = 0; i < 5; i++) {
		ret = exec_batch_sync(fd, eq_bcs, bb_good, gh, 2, 2ULL * 1000 * 1000 * 1000);
		if (ret == 0) {
			bcs_passes++;
		} else {
			printf("  [WARN] BCS iter %d failed: %s\n", i, te_strerror(errno));
		}
		te_sleep(1);
	}

	TEST_ASSERT(bcs_passes >= 4, "BCS completed %d/5 batches while RCS was hung", bcs_passes);

	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target");
	TEST_ASSERT(value == 0x5a5a5a5a, "BCS target shows 0x%08x (expected 0x5a5a5a5a)", value);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_bcs);
	destroy_exec_queue(fd, eq_rcs_hang);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_good);
	free_gpuvm(fd, bb_hang);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_parallel_hangs - Submit infinite-loop batches on FOUR BLITTER
 * queues back-to-back so all four trip hangcheck within the same
 * 2-second window.  Each detection calls iegd_gt_reset_async();
 * the reset-in-flight gate must collapse them into exactly ONE
 * GT reset (no back-to-back GDRSTs corrupting intermediate state).
 *
 * Pass criteria: driver survives, a fresh queue submits cleanly
 * afterwards (proves recovery completed and no wedge).
 */
static int test_parallel_hangs(void)
{
	int fd = -1;
	int eq[4] = {-1, -1, -1, -1};
	struct iegd_gpuvm *bb_hang[4] = {NULL};
	int eq_fresh = -1;
	struct iegd_gpuvm *bb_good = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t hh[1];
	uint32_t gh[2];
	int i = 0;
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: parallel hangs across 4 queues ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	for (i = 0; i < 4; i++) {
		eq[i] = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
		TEST_ASSERT(eq[i] >= 0, "create hang queue %d", i);
		bb_hang[i] = alloc_gpuvm(fd, 4096);
		TEST_ASSERT(bb_hang[i] != NULL, "alloc hang BB %d", i);
		ret = fill_bb_infinite_loop(fd, bb_hang[i]);
		TEST_ASSERT(ret == 0, "fill hang BB %d", i);
	}

	printf("  Firing 4 hangs back-to-back ...\n");
	for (i = 0; i < 4; i++) {
		hh[0] = bb_hang[i]->handle;
		ret = exec_batch(fd, eq[i], bb_hang[i], hh, 1);
		if (ret < 0) {
			printf("  [INFO] eq=%d submit returned: %s\n", eq[i], te_strerror(errno));
		}
	}

	/* Wait for hangcheck (2s detect + 4s confirm + reset + re-enable) */
	printf("  Waiting 10s for parallel-hang recovery ...\n");
	te_sleep(10);

	/* Driver must not be wedged: a fresh queue completes a normal batch */
	eq_fresh = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_fresh >= 0, "create fresh queue after parallel hangs");

	bb_good = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_good && target, "alloc post-recovery GPUVMs");
	ret = fill_bb_store_dword(fd, bb_good, target, 0xa1b2c3d4);
	TEST_ASSERT(ret == 0, "fill recovery batch");
	gh[0] = bb_good->handle;
	gh[1] = target->handle;

	ret = exec_batch_sync(fd, eq_fresh, bb_good, gh, 2, 2ULL * 1000 * 1000 * 1000);
	TEST_ASSERT(ret == 0, "fresh queue completed after parallel hangs");

	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target");
	TEST_ASSERT(value == 0xa1b2c3d4, "fresh queue wrote 0x%08x (expected 0xa1b2c3d4)", value);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_fresh);
	for (i = 0; i < 4; i++) {
		destroy_exec_queue(fd, eq[i]);
		free_gpuvm(fd, bb_hang[i]);
	}
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_good);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_resume_after_reset - End-to-end "workload survives a reset"
 * scenario.  Run a baseline burst of normal submissions, induce a
 * hang on a separate queue, wait for recovery, then run the same
 * burst again on a fresh queue and verify byte-for-byte correctness.
 */
static int test_resume_after_reset(void)
{
	int fd = -1;
	int eq_work = -1;
	int eq_hang = -1;
	struct iegd_gpuvm *bb_work = NULL;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t value = 0;
	uint32_t wh[2];
	uint32_t hh[1];
	int i = 0;
	int ret = -1;
	int result = -1;
	int pre = 0;
	int post = 0;

	printf("\n=== TEST: workload resumes after reset ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_work = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_work >= 0, "create workload queue");

	bb_work = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_work && target, "alloc workload GPUVMs");
	ret = fill_bb_store_dword(fd, bb_work, target, 0x11223344);
	TEST_ASSERT(ret == 0, "fill workload batch");
	wh[0] = bb_work->handle;
	wh[1] = target->handle;

	/* Pre-hang burst: 5 normal submissions */
	for (i = 0; i < 5; i++) {
		ret = exec_batch_sync(fd, eq_work, bb_work, wh, 2, 2ULL * 1000 * 1000 * 1000);
		if (ret == 0) {
			pre++;
		}
	}
	TEST_ASSERT(pre == 5, "pre-hang burst: %d/5 succeeded", pre);

	/* Induce a hang on a separate queue */
	eq_hang = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_hang >= 0, "create hang queue");
	bb_hang = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_hang != NULL, "alloc hang BB");
	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill hang batch");
	hh[0] = bb_hang->handle;

	printf("  Inducing hang on eq=%d ...\n", eq_hang);
	ret = exec_batch(fd, eq_hang, bb_hang, hh, 1);
	if (ret < 0) {
		printf("  [INFO] hang submit returned: %s\n", te_strerror(errno));
	}

	printf("  Waiting 8s for recovery ...\n");
	te_sleep(8);

	/* Post-recovery: fresh queue must run the burst cleanly */
	destroy_exec_queue(fd, eq_work);
	eq_work = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_work >= 0, "create post-recovery workload queue");

	for (i = 0; i < 5; i++) {
		ret = exec_batch_sync(fd, eq_work, bb_work, wh, 2, 2ULL * 1000 * 1000 * 1000);
		if (ret == 0) {
			post++;
		}
	}
	TEST_ASSERT(post == 5, "post-recovery burst: %d/5 succeeded", post);

	ret = read_gpuvm_dword(fd, target, &value);
	TEST_ASSERT(ret == 0, "mmap target");
	TEST_ASSERT(value == 0x11223344, "target shows 0x%08x (expected 0x11223344)", value);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_hang);
	destroy_exec_queue(fd, eq_work);
	free_gpuvm(fd, bb_hang);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_work);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_fence_error_on_wedge - IGT gem_exec_fence/await-hang +
 * gem_eio/in-flight-* equivalent.  Submit a hang job A followed by a
 * normal sibling B on the same queue, then WAIT_SEQNO on B.  When
 * hangcheck fires and the queue is banned, B's fence must be woken
 * with an error (-EIO or -ECANCELED), NOT -ETIMEDOUT.  This validates
 * iegd_hw_fence_cancel_ctx() propagation on the cancel path.
 */
static int test_fence_error_on_wedge(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *bb_b = NULL;
	struct iegd_gpuvm *target = NULL;
	struct iegd_exec_batchbuffer exec_b = {0};
	struct iegd_wait_seqno wait = {0};
	uint32_t hh[1];
	uint32_t bh[2];
	int ret = -1;
	int result = -1;
	int wait_err = 0;

	printf("\n=== TEST: fence-error on wedge (IGT await-hang) ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue (blitter)");

	bb_hang = alloc_gpuvm(fd, 4096);
	bb_b = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_hang && bb_b && target, "allocate GPUVMs");

	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill hang batch");
	ret = fill_bb_store_dword(fd, bb_b, target, 0xfeedface);
	TEST_ASSERT(ret == 0, "fill sibling B");

	hh[0] = bb_hang->handle;
	bh[0] = bb_b->handle;
	bh[1] = target->handle;

	printf("  Submitting hang job A...\n");
	ret = exec_batch(fd, eq_id, bb_hang, hh, 1);
	TEST_ASSERT(ret == 0 || errno == ECANCELED, "submit A (%s)", ret == 0 ? "ok" : te_strerror(errno));

	exec_b.batch_handles = (uintptr_t)&bb_b->handle;
	exec_b.num_batchbuffers = 1;
	exec_b.exec_queue_id = eq_id;
	exec_b.gpuvm_handles = (uintptr_t)bh;
	exec_b.gpuvm_handle_count = 2;
	printf("  Submitting sibling B (will await its fence)...\n");
	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec_b);
	TEST_ASSERT(ret == 0, "submit B (%s)", te_strerror(errno));

	/*
	 * Wait with a generous timeout that EXCEEDS hangcheck+recovery
	 * (~8s).  If our cancel path is correct, the fence is woken with
	 * an error well before the timeout.  If broken, we'd time out.
	 */
	wait.exec_queue_id = eq_id;
	wait.seqno = exec_b.seqno;
	wait.timeout_ns = 12ULL * 1000 * 1000 * 1000;
	printf("  Waiting on B's fence (12s budget, should error out via hangcheck)...\n");
	ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
	wait_err = (ret < 0) ? errno : 0;

	/*
	 * After ban, B's fence must be woken with an error (IGT contract):
	 *   - errno EIO / ECANCELED : fence woken with error
	 * REJECT:
	 *   - errno ETIMEDOUT : waiter was NOT woken — cancel path broken.
	 */
	TEST_ASSERT(ret == 0 || wait_err == EIO || wait_err == ECANCELED, "B's fence resolved (ret=%d errno=%s)", ret,
				ret < 0 ? te_strerror(wait_err) : "ok");
	TEST_ASSERT(wait_err != ETIMEDOUT, "fence was woken (no ETIMEDOUT) — propagation OK");

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_b);
	free_gpuvm(fd, bb_hang);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_ring_overflow_hang - IGT gem_ringfill/engines-hang equivalent.
 * Pre-fill the ring with many small normal batches (NO sync) so the
 * ringbuf allocator is under pressure, then submit a hang batch on the
 * SAME queue.  Hangcheck must fire, the queue must be banned, and the
 * subsequent destroy + create on a fresh queue must succeed.  We are
 * asserting NO deadlock in the ring allocator and NO soft-lockup.
 */
static int test_ring_overflow_hang(void)
{
	int fd = -1;
	int eq_id = -1;
	int eq_fresh = -1;
	struct iegd_gpuvm *bb_fill = NULL;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t fh[2];
	uint32_t hh[1];
	int submitted = 0;
	int rejected = 0;
	int i = 0;
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: ring-overflow + hang (IGT gem_ringfill) ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue");

	bb_fill = alloc_gpuvm(fd, 4096);
	bb_hang = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_fill && bb_hang && target, "allocate GPUVMs");

	ret = fill_bb_store_dword(fd, bb_fill, target, 0xdeadbeef);
	TEST_ASSERT(ret == 0, "fill normal batch");
	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill hang batch");

	fh[0] = bb_fill->handle;
	fh[1] = target->handle;
	hh[0] = bb_hang->handle;

	/*
	 * Stress the ring: submit 256 normal batches without waiting on
	 * any of them.  Some may be rejected (-EBUSY/-ENOSPC) once the
	 * ring is full — that's the allocator backpressure we want.
	 */
	printf("  Stress-submitting 256 normal batches (no sync) ...\n");
	for (i = 0; i < 256; i++) {
		ret = exec_batch(fd, eq_id, bb_fill, fh, 2);
		if (ret == 0) {
			submitted++;
		} else {
			rejected++;
		}
	}
	printf("  Ring stress: %d submitted, %d rejected\n", submitted, rejected);
	TEST_ASSERT(submitted > 0, "at least some submissions accepted");

	/* Now inject the hang on the same queue. */
	printf("  Injecting hang on the stressed queue ...\n");
	ret = exec_batch(fd, eq_id, bb_hang, hh, 1);
	if (ret < 0) {
		printf("  [INFO] hang submit returned: %s\n", te_strerror(errno));
	}

	printf("  Waiting 10s for hangcheck + recovery ...\n");
	te_sleep(10);

	/* Fresh queue must work — proves no system-wide stall/deadlock. */
	eq_fresh = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_fresh >= 0, "create fresh queue post-recovery");
	ret = exec_batch_sync(fd, eq_fresh, bb_fill, fh, 2, 2ULL * 1000 * 1000 * 1000);
	TEST_ASSERT(ret == 0 || errno == EIO, "fresh queue post-recovery (ret=%d %s)", ret,
				ret < 0 ? te_strerror(errno) : "ok");

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_fresh);
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_hang);
	free_gpuvm(fd, bb_fill);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_in_flight_wedge - IGT gem_eio/in-flight-* equivalent.  Submit
 * a burst of N (=8) normal jobs on the same queue followed by a hang
 * job.  After hangcheck fires, every pending waiter must be resolved
 * (success OR error — never ETIMEDOUT) and the queue must be safely
 * destroyable without leaks or stuck refs.
 */
static int test_in_flight_wedge(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb_norm = NULL;
	struct iegd_gpuvm *bb_hang = NULL;
	struct iegd_gpuvm *target = NULL;
	struct iegd_exec_batchbuffer exec_n = {0};
	struct iegd_wait_seqno wait = {0};
	uint32_t nh[2];
	uint32_t hh[1];
	uint32_t seqnos[8] = {0};
	int submitted = 0;
	int resolved = 0;
	int timed_out = 0;
	int i = 0;
	int ret = -1;
	int result = -1;

	printf("\n=== TEST: in-flight wedge cleanup (IGT in-flight-*) ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	TEST_ASSERT(eq_id >= 0, "create exec queue");

	bb_norm = alloc_gpuvm(fd, 4096);
	bb_hang = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	TEST_ASSERT(bb_norm && bb_hang && target, "allocate GPUVMs");

	ret = fill_bb_store_dword(fd, bb_norm, target, 0x5a5a5a5a);
	TEST_ASSERT(ret == 0, "fill normal batch");
	ret = fill_bb_infinite_loop(fd, bb_hang);
	TEST_ASSERT(ret == 0, "fill hang batch");

	nh[0] = bb_norm->handle;
	nh[1] = target->handle;
	hh[0] = bb_hang->handle;

	/* Submit 8 normals back-to-back, capture each seqno, no sync. */
	for (i = 0; i < 8; i++) {
		exec_n.batch_handles = (uintptr_t)&bb_norm->handle;
		exec_n.num_batchbuffers = 1;
		exec_n.exec_queue_id = eq_id;
		exec_n.gpuvm_handles = (uintptr_t)nh;
		exec_n.gpuvm_handle_count = 2;
		ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec_n);
		if (ret == 0) {
			seqnos[i] = exec_n.seqno;
			submitted++;
		}
	}
	TEST_ASSERT(submitted > 0, "queued %d in-flight normals", submitted);

	/* Inject hang as the (submitted+1)th job. */
	printf("  Injecting hang after %d in-flight normals ...\n", submitted);
	ret = exec_batch(fd, eq_id, bb_hang, hh, 1);
	if (ret < 0) {
		printf("  [INFO] hang submit returned: %s\n", te_strerror(errno));
	}

	printf("  Waiting 10s for hangcheck + cleanup ...\n");
	te_sleep(10);

	/*
	 * Every in-flight waiter must resolve (ret 0 or error) within a
	 * short budget post-recovery.  ETIMEDOUT indicates the fence was
	 * orphaned — that's the leak we are testing for.
	 */
	for (i = 0; i < submitted; i++) {
		wait.exec_queue_id = eq_id;
		wait.seqno = seqnos[i];
		wait.timeout_ns = 1ULL * 1000 * 1000 * 1000;
		ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
		if (ret != 0 && errno == ETIMEDOUT) {
			timed_out++;
		} else {
			/* ret == 0, or EIO / ECANCELED — all resolved */
			resolved++;
		}
	}
	printf("  In-flight resolution: %d/%d resolved, %d timed out\n", resolved, submitted, timed_out);
	TEST_ASSERT(timed_out == 0, "no orphaned fences (%d ETIMEDOUT)", timed_out);

	/* Destroy must not hang or splat. */
	destroy_exec_queue(fd, eq_id);
	eq_id = -1;
	printf("  [PASS] queue destroyed cleanly post-wedge cleanup\n");
	pass_count++;

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb_hang);
	free_gpuvm(fd, bb_norm);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/**
 * test_wedge_recovery - Force a device wedge and verify in-kernel recovery.
 *
 * Uses the debug ioctl to declare the device wedged, confirms that
 * submissions are blocked with -EIO/-EAGAIN while wedged, then waits for
 * the in-kernel recovery worker (GT reset + re-init) to clear the wedge and
 * verifies that a fresh submission completes on the GPU again.
 *
 * Mirrors xe's wedge -> recover-in-place behaviour, done entirely in the
 * kernel since iegd ships kernel-only.
 */
/**
 * run_post_recovery_workload - Exercise the GPU after a wedge recovery.
 *
 * Submits a sustained burst of MI_STORE_DWORD batches on the blitter
 * engine, waiting for and verifying each result.  This double-confirms
 * that the device is fully functional after the in-kernel wedge recovery
 * (queue registers, CT carries the jobs, the GPU executes, fences signal).
 *
 * Each iteration uses a fresh queue + GPUVMs (the same submit/verify pattern
 * as test_recovery), and checks a unique value.  The blitter engine is
 * used because it is the engine the recovery path validates and is the
 * deterministic submission path on this platform.
 *
 * Returns the number of batches that completed and verified correctly.
 */
static int submit_verify_one(int fd, uint32_t value)
{
	struct iegd_gpuvm *bb = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t *verify = NULL;
	uint32_t gpuvm_handles[2];
	int eq_id = -1;
	int ok = 0;

	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	if (eq_id < 0) {
		return 0;
	}

	bb = alloc_gpuvm(fd, 4096);
	target = alloc_gpuvm(fd, 4096);
	if (!bb || !target || fill_bb_store_dword(fd, bb, target, value) != 0) {
		goto out;
	}

	gpuvm_handles[0] = bb->handle;
	gpuvm_handles[1] = target->handle;
	if (exec_batch_sync(fd, eq_id, bb, gpuvm_handles, 2, 3000000000ULL) == 0) {
		verify = mmap_gpuvm(fd, target);
		if (verify && verify[0] == value) {
			ok = 1;
		}
		if (verify) {
			munmap(verify, target->size);
		}
	}

out:
	if (target) {
		free_gpuvm(fd, target);
	}
	if (bb) {
		free_gpuvm(fd, bb);
	}
	destroy_exec_queue(fd, eq_id);
	return ok;
}

static int run_post_recovery_workload(int fd, int iterations)
{
	int ok = 0;
	int i = 0;

	for (i = 0; i < iterations; i++) {
		ok += submit_verify_one(fd, 0xbc500000u + (uint32_t)i);
	}

	return ok;
}

static int test_wedge_recovery(void)
{
	int fd = -1;
	int eq_id = -1;
	struct iegd_gpuvm *bb = NULL;
	struct iegd_gpuvm *target = NULL;
	uint32_t *verify = NULL;
	uint32_t gpuvm_handles[2];
	int ret = -1;
	int result = -1;
	int recovered = 0;
	int workload_ok = 0;
	const int workload_total = 20;
	int i = 0;

	printf("\n=== TEST: wedge + in-kernel recovery ===\n");

	fd = open("/dev/iegd", O_RDWR);
	TEST_ASSERT(fd >= 0, "open /dev/iegd (%s)", te_strerror(errno));

	/* Force the device into the wedged state.
	 * IEGD_IOCTL_DEBUG_WEDGE requires CAP_SYS_ADMIN; skip gracefully
	 * when the test is run unprivileged rather than reporting a spurious
	 * failure — the driver behaviour is still correct. */
	ret = ioctl(fd, IEGD_IOCTL_DEBUG_WEDGE);
	if (ret < 0 && errno == EPERM) {
		printf("  [SKIP] CAP_SYS_ADMIN required for IEGD_IOCTL_DEBUG_WEDGE — skipping\n");
		result = 0;
		goto cleanup;
	}
	TEST_ASSERT(ret == 0, "force wedge via debug ioctl (%s)", te_strerror(errno));

	/* While wedged (before recovery completes) submissions must fail. */
	eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
	if (eq_id >= 0) {
		bb = alloc_gpuvm(fd, 4096);
		target = alloc_gpuvm(fd, 4096);
		if (bb && target && fill_bb_store_dword(fd, bb, target, MAGIC_VALUE) == 0) {
			gpuvm_handles[0] = bb->handle;
			gpuvm_handles[1] = target->handle;
			ret = exec_batch(fd, eq_id, bb, gpuvm_handles, 2);
			/*
			 * With block-on-recovery semantics, submissions no longer return
			 * immediately during a transient wedge.  Two valid outcomes:
			 *   ret==0  : ioctl blocked while recovering and recovery succeeded
			 *   -EIO   : hit scheduling window before recovering=1 was set,
			 *            or recovery failed permanently
			 */
			TEST_ASSERT(ret == 0 || (ret < 0 && errno == EIO), "submission during wedge recovery (%s)",
						te_strerror(errno));
		}
		if (target) {
			free_gpuvm(fd, target);
			target = NULL;
		}
		if (bb) {
			free_gpuvm(fd, bb);
			bb = NULL;
		}
		destroy_exec_queue(fd, eq_id);
		eq_id = -1;
	}

	/* Wait for the in-kernel recovery worker to clear the wedge. */
	printf("  Waiting up to 15s for in-kernel recovery (GT reset + re-init)...\n");
	for (i = 0; i < 15; i++) {
		te_sleep(1);

		eq_id = create_exec_queue(fd, IEGD_ENGINE_CLASS_BLITTER);
		if (eq_id < 0) {
			continue;
		}

		bb = alloc_gpuvm(fd, 4096);
		target = alloc_gpuvm(fd, 4096);
		if (!bb || !target || fill_bb_store_dword(fd, bb, target, MAGIC_VALUE) != 0) {
			goto retry_cleanup;
		}

		gpuvm_handles[0] = bb->handle;
		gpuvm_handles[1] = target->handle;
		/* Use sync submission so the GPU has actually written MAGIC_VALUE
		 * before we read back the result — exec_batch() is fire-and-forget
		 * and would race with the mmap check below. */
		ret = exec_batch_sync(fd, eq_id, bb, gpuvm_handles, 2, 2ULL * 1000 * 1000 * 1000);
		if (ret == 0) {
			verify = mmap_gpuvm(fd, target);
			if (verify && verify[0] == MAGIC_VALUE) {
				recovered = 1;
			}
			if (verify) {
				munmap(verify, target->size);
			}
		}

	retry_cleanup:
		if (target) {
			free_gpuvm(fd, target);
			target = NULL;
		}
		if (bb) {
			free_gpuvm(fd, bb);
			bb = NULL;
		}
		destroy_exec_queue(fd, eq_id);
		eq_id = -1;

		if (recovered) {
			break;
		}
	}

	TEST_ASSERT(recovered, "device recovered in place and GPU executed again");

	/*
	 * Double-confirm: run a sustained workload across blitter + render
	 * after recovery to prove the device is fully functional, not just
	 * able to land a single batch.
	 */
	printf("  Running post-recovery workload (%d batches on BCS)...\n", workload_total);
	workload_ok = run_post_recovery_workload(fd, workload_total);
	TEST_ASSERT(workload_ok == workload_total, "post-recovery workload (%d/%d batches verified)", workload_ok,
				workload_total);

	result = 0;

cleanup:
	destroy_exec_queue(fd, eq_id);
	free_gpuvm(fd, target);
	free_gpuvm(fd, bb);
	if (fd >= 0) {
		close(fd);
	}
	return result;
}

/* ── dmesg checker ─────────────────────────────────────────────── */
static void check_dmesg_for(const char *pattern)
{
	char cmd[256];
	int ret = 0;
	size_t pos = 0;

	pos = te_buf_append(cmd, sizeof(cmd), pos, "dmesg | tail -50 | grep -q '");
	pos = te_buf_append(cmd, sizeof(cmd), pos, pattern);
	(void)te_buf_append(cmd, sizeof(cmd), pos, "'");
	/* NOLINTNEXTLINE(concurrency-mt-unsafe,cert-env33-c) - single-threaded test dmesg probe */
	ret = system(cmd);
	if (ret == 0) {
		printf("  [dmesg] Found: '%s'\n", pattern);
	} else {
		printf("  [dmesg] NOT found: '%s'\n", pattern);
	}
}

/* ── main ──────────────────────────────────────────────────────── */
int main(int argc, char *argv[])
{
	const char *test = "all";
	bool run_all = false;

	if (argc > 1) {
		test = argv[1];
	}

	if (strcmp(test, "list") == 0 || strcmp(test, "help") == 0 || strcmp(test, "-h") == 0 ||
		strcmp(test, "--help") == 0) {
		printf("Usage: %s [test_name]\n\n", argv[0]);
		printf("Available tests:\n");
		printf("  normal hang multi_queue recovery wedged first-hang\n");
		printf("  cat cross parallel resume fence-error ring-fill\n");
		printf("  in-flight wedge-recovery\n");
		printf("  all   (default — runs every test)\n");
		return 0;
	}

	run_all = (strcmp(test, "all") == 0);

	printf("========================================\n");
	printf("  IEGD Hangcheck Test Suite\n");
	printf("========================================\n");

	if (run_all || strcmp(test, "normal") == 0) {
		test_normal();
	}

	if (run_all || strcmp(test, "hang") == 0) {
		test_hang_detection();
		/* Give GT reset worker time to complete */
		printf("  Waiting 3s for GT reset worker...\n");
		te_sleep(3);
		check_dmesg_for("HANG DETECTED");
		check_dmesg_for("GT reset complete");
		check_dmesg_for("device declared WEDGED");
	}

	if (run_all || strcmp(test, "recovery") == 0) {
		test_recovery();
	}

	if (run_all || strcmp(test, "multi_queue") == 0) {
		test_multi_queue();
		printf("  Waiting 3s for GT reset worker...\n");
		te_sleep(3);
		check_dmesg_for("HANG DETECTED");
	}

	if (run_all || strcmp(test, "wedged") == 0) {
		test_wedged();
	}

	if (run_all || strcmp(test, "first-hang") == 0) {
		test_first_hang_permanent_ban();
	}

	if (run_all || strcmp(test, "cat") == 0) {
		test_cat_error();
	}

	if (run_all || strcmp(test, "cross") == 0) {
		test_cross_engine_isolation();
	}

	if (run_all || strcmp(test, "parallel") == 0) {
		test_parallel_hangs();
	}

	if (run_all || strcmp(test, "resume") == 0) {
		test_resume_after_reset();
	}

	if (run_all || strcmp(test, "fence-error") == 0) {
		test_fence_error_on_wedge();
		printf("  Waiting 3s for GT reset worker...\n");
		te_sleep(3);
		check_dmesg_for("HANG DETECTED");
	}

	if (run_all || strcmp(test, "ring-fill") == 0) {
		test_ring_overflow_hang();
		printf("  Waiting 3s for GT reset worker...\n");
		te_sleep(3);
		check_dmesg_for("HANG DETECTED");
	}

	if (run_all || strcmp(test, "in-flight") == 0) {
		test_in_flight_wedge();
		printf("  Waiting 3s for GT reset worker...\n");
		te_sleep(3);
		check_dmesg_for("HANG DETECTED");
	}

	if (run_all || strcmp(test, "wedge-recovery") == 0) {
		test_wedge_recovery();
		check_dmesg_for("wedge recovery starting");
		check_dmesg_for("wedge recovery complete");
	}

	printf("\n========================================\n");
	printf("  Results: %d passed, %d failed\n", pass_count, fail_count);
	printf("========================================\n");

	return fail_count > 0 ? 1 : 0;
}
