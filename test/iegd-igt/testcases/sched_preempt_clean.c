/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file sched_preempt_clean.c
 * @brief Verify clean GuC priority preemption at MI_ARB_CHECK (no engine reset).
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name             | Verifies                                                |
 * |----|-----|----------------------------------|----------------------------------------------------------|
 * | 01 | P1  | subtest_01_preempt_clean         | HIGH priority checker preempts NORMAL hog at MI_ARB_CHECK|
 * | 02 | P2  | subtest_02_preempt_normal_checker| NORMAL vs NORMAL timeslice scheduling stays live         |
 * | 03 | P2  | subtest_03_preempt_timeout       | stubborn hog forces preempt_timeout / GT reset fallback  |
 *
 * Mirrors xe_spin_batch.c::spin-fixed-duration-with-preempter from the Xe IGT
 * suite.  A HIGH-priority "preempter" short batch must interrupt a running
 * NORMAL-priority preemptable spinner AT AN MI_ARB_CHECK POINT — without
 * triggering the preempt_timeout engine-reset fallback.
 *
 *   Queue A ("hog", NORMAL priority): preemptable spinner batch:
 *       MI_ARB_CHECK loop — GuC may preempt here each iteration.
 *
 *   Queue B ("checker", HIGH priority): short batch (like xe preempter()):
 *       MI_STORE_DATA_IMM → scratch GPUVM, then MI_BATCH_BUFFER_END.
 *
 * Test sequence (mirrors xe_spin_fixed_duration / preempter()):
 *   1. Submit hog (NORMAL priority, preemptable MI_ARB_CHECK loop).
 *   2. Poll hog_gpuvm[HOG_STARTED_DW] until GPU writes 0xc0ffee — mirrors
 *      xe_spin_wait_started(); guarantees hog is on-GPU before checker submits.
 *   3. Submit checker (HIGH priority).
 *   4. WAIT_SEQNO checker with CLEAN_PREEMPT_TIMEOUT_US (200 ms) deadline.
 *   5. Verify checker wrote CHECKER_SENTINEL to scratch GPUVM.
 *   6. Assert elapsed < 200 ms (proves MI_ARB_CHECK preemption, not engine reset).
 *
 * The 200 ms deadline is well under the 640 ms preempt_timeout fallback, so
 * the test FAILS if GuC falls back to the engine-reset path.
 *
 * SUBTESTS
 *   subtest_01_preempt_clean
 *   subtest_02_preempt_normal_checker
 *   subtest_03_preempt_timeout
 */

#include "core_exec_common.h"

#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* MI instruction helpers (same encoding as iegd_bb_sdi.c)            */
/* ------------------------------------------------------------------ */

/*
 * MI_STORE_DATA_IMM: opcode 0x20, DW_LEN=2 → 4 DWs total.
 * [ header | addr_lo | addr_hi | data ]
 * Same as MI_INSTR(0x20, 2) in iegd_bb_sdi.c and MI_STORE_DWORD_IMM_GEN4
 * in xe_spin.c.
 */
#define SPIN_MI_SDI ((0x20u << 23) | 2u)

/*
 * MI_BATCH_BUFFER_START: opcode 0x31, PPGTT (bit 8), DW_LEN=1 → 3 DWs.
 * [ header | addr_lo | addr_hi ]
 * ring_ops.c: MI_BATCH_BUFFER_START | BIT(8) | XE_INSTR_NUM_DW(3)
 *           = (0x31<<23) | 0x100 | (3-2) = 0x18800000 | 0x100 | 0x1
 */
#define SPIN_MI_BB_START ((0x31u << 23) | (1u << 8) | 1u)

/*
 * MI_ARB_CHECK: opcode 0x05, 1 DW.
 * Voluntary preemption point used by xe_spin with .preempt=true.
 */
#define SPIN_MI_ARB_CHECK (0x05u << 23)

/*
 * MI_COND_BATCH_BUFFER_END: opcode 0x36, MI_DO_COMPARE (bit 21), 4 DWs total.
 * [ header | compare_dword | addr_lo | addr_hi ]
 * Batch ends if memory[addr] <= compare_dword (unsigned).
 * Mirrors xe_spin's spin->end check: loop while stop flag > 0, exit when 0.
 */
#define SPIN_MI_CBBE ((0x36u << 23) | (1u << 21) | 2u)

/* 64-bit GPU address split helpers */
#define ADDR_LO(a) ((uint32_t)((uint64_t)(a) & 0xFFFFFFFFULL))
#define ADDR_HI(a) ((uint32_t)((uint64_t)(a) >> 32))

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

/** Value written by checker to scratch_gpuvm — same role as 0xc0ffeeee in
 *  iegd_bb_sdi.c and 0x123456 in xe preempter(). */
#define CHECKER_SENTINEL 0xC0FFEE42u

/**
 * Maximum time allowed for the checker after submission.
 * Must be well under preempt_timeout_us (640 ms) so the test FAILS if GuC
 * uses the engine-reset fallback instead of clean MI_ARB_CHECK preemption.
 */
#define CLEAN_PREEMPT_TIMEOUT_US 200000u /* 200 ms */

/**
 * Minimum elapsed time that proves force-preemption fired rather than clean
 * MI_ARB_CHECK preemption.  Clean MI_ARB_CHECK preemption takes < 200 ms;
 * the GuC preempt_timeout is 640 ms; IEGD's hangcheck fires at 2000 ms.
 * 500 ms sits above the clean-preemption window but below preempt_timeout,
 * so any value >= 500 ms conclusively excludes the clean path.
 */
#define PREEMPT_TIMEOUT_MIN_US 500000u /* 500 ms */

/**
 * Total wall-clock budget for the checker to complete via the
 * force-preemption / GT reset recovery path.
 * Path: GuC preempt_timeout (640 ms) → optional GT reset + recovery (~200 ms)
 *       + IEGD hangcheck window (2000 ms) + checker re-submit + generous margin.
 */
#define PREEMPT_TIMEOUT_BUDGET_US 10000000u /* 10 s */

/** Sentinel written by the hog MI_SDI preamble to hog_gpuvm[HOG_STARTED_DW].
 *  Mirrors xe_spin::start = 0xc0ffee written before the loop in xe_spin_init(). */
#define HOG_STARTED_SENTINEL 0xc0ffeeU

/** DW index within hog_gpuvm where the started sentinel is written by the GPU. */
#define HOG_STARTED_DW 12U

/**
 * DW index within hog_gpuvm for the self-exit stop flag.
 * Initialised to 0xffffffff; checker writes 0 → CBBE fires → hog exits.
 * Mirrors xe_spin's spin->end / xe_spin_end() mechanism.
 */
#define HOG_STOP_DW 13U

/** Timeout for xe_spin_wait_started()-style hog-start poll. */
#define HOG_SPIN_POLL_TIMEOUT_US 2000000U /* 2 s */

/* ------------------------------------------------------------------ */
/* Timing helper                                                       */
/* ------------------------------------------------------------------ */

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/**
 * create_exec_queue - Create a render exec queue with the given priority.
 * @fd:       Device file descriptor.
 * @priority: IEGD_EXEC_QUEUE_PRIORITY_* value.
 * @out_eq:   Receives the exec_queue_id on success.
 */
static int create_exec_queue(int fd, int priority, uint32_t *out_eq)
{
	struct iegd_exec_queue_create q;
	int ret = 0;

	memset(&q, 0, sizeof(q));
	q.engine_class = IEGD_ENGINE_CLASS_RENDER;
	q.num_batchbuffers = 1;
	q.priority = priority;
	ret = iegd_igt_exec_queue_create(fd, &q);
	if (ret == IEGD_IGT_RESULT_SUCCESS) {
		*out_eq = q.exec_queue_id;
	}
	return ret;
}

/**
 * wait_hog_started - Poll hog_gpuvm until the GPU writes the started sentinel.
 * @fd:     Device file descriptor.
 * @hog_gpuvm: Hog batch GPUVM.
 *
 * Mirrors xe_spin_wait_started(): mmaps hog_gpuvm read-only and spins until
 * hog_gpuvm[HOG_STARTED_DW] equals HOG_STARTED_SENTINEL, proving the hog is
 * executing on the GPU.
 *
 * Returns IEGD_IGT_RESULT_SUCCESS, or IEGD_IGT_RESULT_FAIL on mmap failure
 * or timeout.
 */
static int wait_hog_started(int fd, const struct iegd_alloc_gpuvm *hog_gpuvm)
{
	volatile uint32_t *hpoll = NULL;
	uint64_t deadline = now_us() + HOG_SPIN_POLL_TIMEOUT_US;

	hpoll = mmap(NULL, EXEC_BB_SIZE, PROT_READ, MAP_SHARED, fd, (off_t)hog_gpuvm->handle);
	if (hpoll == MAP_FAILED) {
		iegd_igt_failf(__FILE__, __LINE__, "mmap hog_gpuvm poll failed: %s", iegd_igt_strerr(errno));
		return IEGD_IGT_RESULT_FAIL;
	}
	while (hpoll[HOG_STARTED_DW] != HOG_STARTED_SENTINEL) {
		usleep(500); /* yield 500 µs per iteration to avoid pegging a CPU core */
		if (now_us() > deadline) {
			uint32_t stuck = hpoll[HOG_STARTED_DW];

			munmap((void *)hpoll, EXEC_BB_SIZE);
			iegd_igt_failf(__FILE__, __LINE__,
						   "hog did not start within %u ms — "
						   "started field stuck at 0x%08x",
						   HOG_SPIN_POLL_TIMEOUT_US / 1000, stuck);
			return IEGD_IGT_RESULT_FAIL;
		}
	}
	munmap((void *)hpoll, EXEC_BB_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Batch building                                                      */
/* ------------------------------------------------------------------ */

/**
 * build_hog_bb - Write a spinner batch into hog_gpuvm.
 * @fd:      Device file descriptor.
 * @hog_gpuvm:  GPUVM to fill (must be at least one page).
 * @stubborn: When false, inserts MI_ARB_CHECK + MI_COND_BATCH_BUFFER_END so
 *            GuC can cleanly preempt at each loop iteration.
 *            When true, uses a bare MI_BB_START tight loop with no
 *            MI_ARB_CHECK, forcing GuC into the force-preemption fallback.
 *
 * Both variants share the same 4-DW MI_SDI preamble that writes
 * HOG_STARTED_SENTINEL to DW[12] so the CPU can poll for GPU start.
 *
 * Preemptable layout (stubborn=false, mirrors xe_spin_init() .preempt=true):
 *   DW[0-3]:  MI_SDI → writes HOG_STARTED_SENTINEL to DW[12]
 *   DW[4]:    MI_ARB_CHECK     ← loop label; GuC may preempt here
 *   DW[5-8]:  MI_COND_BATCH_BUFFER_END → exits when DW[13] <= 0
 *   DW[9-11]: MI_BB_START      → back to DW[4]
 *   DW[12]:   started field    (CPU polls; GPU writes HOG_STARTED_SENTINEL)
 *   DW[13]:   stop flag        (init 0xffffffff; checker writes 0 → CBBE fires)
 *
 * Stubborn layout (stubborn=true):
 *   DW[0-3]:  MI_SDI → writes HOG_STARTED_SENTINEL to DW[12]
 *   DW[4-6]:  MI_BB_START → back to DW[4] (tight loop, NO MI_ARB_CHECK)
 *   DW[12]:   started field (CPU polls; GPU writes HOG_STARTED_SENTINEL)
 *   DW[13]:   stop flag (init 0xffffffff; not consulted by the tight loop)
 */
static int build_hog_bb(int fd, const struct iegd_alloc_gpuvm *hog_gpuvm, bool stubborn)
{
	uint32_t *map = NULL;
	int i = 0;

	map = mmap(NULL, EXEC_BB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)hog_gpuvm->handle);
	if (map == MAP_FAILED) {
		iegd_igt_failf(__FILE__, __LINE__, "build_hog_bb: mmap failed: %s", iegd_igt_strerr(errno));
		return IEGD_IGT_RESULT_FAIL;
	}

	/* Common preamble: write HOG_STARTED_SENTINEL to DW[12] */
	i = 0;
	map[i++] = SPIN_MI_SDI;														 /* DW[0]  */
	map[i++] = ADDR_LO(hog_gpuvm->gpu_addr + HOG_STARTED_DW * sizeof(uint32_t)); /* DW[1]  */
	map[i++] = ADDR_HI(hog_gpuvm->gpu_addr + HOG_STARTED_DW * sizeof(uint32_t)); /* DW[2]  */
	map[i++] = HOG_STARTED_SENTINEL;											 /* DW[3]  */

	if (stubborn) {
		/* Tight loop — NO MI_ARB_CHECK, forcing GuC into the preempt_timeout path */
		map[i++] = SPIN_MI_BB_START;									/* DW[4]  loop back to self */
		map[i++] = ADDR_LO(hog_gpuvm->gpu_addr + 4 * sizeof(uint32_t)); /* DW[5]  → DW[4] */
		map[i++] = ADDR_HI(hog_gpuvm->gpu_addr + 4 * sizeof(uint32_t)); /* DW[6]  */
	} else {
		map[i++] = SPIN_MI_ARB_CHECK;											  /* DW[4]  loop label */
		map[i++] = SPIN_MI_CBBE;												  /* DW[5]  exit check */
		map[i++] = 0u;															  /* DW[6]  compare 0 */
		map[i++] = ADDR_LO(hog_gpuvm->gpu_addr + HOG_STOP_DW * sizeof(uint32_t)); /* DW[7]  */
		map[i++] = ADDR_HI(hog_gpuvm->gpu_addr + HOG_STOP_DW * sizeof(uint32_t)); /* DW[8]  */
		map[i++] = SPIN_MI_BB_START;											  /* DW[9]  jump back */
		map[i++] = ADDR_LO(hog_gpuvm->gpu_addr + 4 * sizeof(uint32_t));			  /* DW[10] → DW[4] */
		map[i++] = ADDR_HI(hog_gpuvm->gpu_addr + 4 * sizeof(uint32_t));			  /* DW[11] */
	}

	map[HOG_STARTED_DW] = 0u;		/* DW[12]: cleared; GPU writes HOG_STARTED_SENTINEL */
	map[HOG_STOP_DW] = 0xFFFFFFFFu; /* DW[13]: stop flag (0=exit); checker writes 0 to stop preemptable hog */

	munmap(map, EXEC_BB_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * build_checker_bb - Write the preempter batch into checker_gpuvm.
 * @fd:         Device file descriptor.
 * @checker_gpuvm: GPUVM to fill.
 * @scratch_gpuvm: Target for the CHECKER_SENTINEL write.
 * @hog_gpuvm:     Hog GPUVM whose stop flag (DW[13]) the checker clears.
 *
 * Mirrors xe preempter(): stores sentinel to scratch, clears hog stop flag,
 * then ends. Clearing DW[13] triggers the hog's MI_COND_BATCH_BUFFER_END.
 *
 *   DW[0-3]: MI_SDI → write CHECKER_SENTINEL to scratch_gpuvm
 *   DW[4-7]: MI_SDI → write 0 to hog_gpuvm[HOG_STOP_DW] (triggers CBBE exit)
 *   DW[8]:   MI_BATCH_BUFFER_END
 */
static int build_checker_bb(int fd, const struct iegd_alloc_gpuvm *checker_gpuvm,
							const struct iegd_alloc_gpuvm *scratch_gpuvm, const struct iegd_alloc_gpuvm *hog_gpuvm)
{
	uint32_t *map = NULL;
	int i = 0;

	map = mmap(NULL, EXEC_BB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)checker_gpuvm->handle);
	if (map == MAP_FAILED) {
		iegd_igt_failf(__FILE__, __LINE__, "build_checker_bb: mmap failed: %s", iegd_igt_strerr(errno));
		return IEGD_IGT_RESULT_FAIL;
	}

	i = 0;
	map[i++] = SPIN_MI_SDI;													  /* DW[0] */
	map[i++] = ADDR_LO(scratch_gpuvm->gpu_addr);							  /* DW[1] */
	map[i++] = ADDR_HI(scratch_gpuvm->gpu_addr);							  /* DW[2] */
	map[i++] = CHECKER_SENTINEL;											  /* DW[3] */
	map[i++] = SPIN_MI_SDI;													  /* DW[4] clear stop flag */
	map[i++] = ADDR_LO(hog_gpuvm->gpu_addr + HOG_STOP_DW * sizeof(uint32_t)); /* DW[5] */
	map[i++] = ADDR_HI(hog_gpuvm->gpu_addr + HOG_STOP_DW * sizeof(uint32_t)); /* DW[6] */
	map[i++] = 0u;															  /* DW[7] → CBBE fires */
	map[i++] = MI_BATCH_BUFFER_END;											  /* DW[8] */

	munmap(map, EXEC_BB_SIZE);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Submission                                                          */
/* ------------------------------------------------------------------ */

/**
 * submit_hog - Submit the hog batch fire-and-forget (no WAIT_SEQNO).
 * @fd:     Device file descriptor.
 * @hog_eq: Hog exec queue (NORMAL priority).
 * @hog_gpuvm: Hog batch GPUVM built by build_hog_bb().
 *
 * The hog runs until the checker writes hog_gpuvm[HOG_STOP_DW] = 0,
 * triggering the MI_COND_BATCH_BUFFER_END self-exit.
 */
static int submit_hog(int fd, uint32_t hog_eq, const struct iegd_alloc_gpuvm *hog_gpuvm)
{
	struct iegd_exec_batchbuffer exec;
	uint32_t hog_handles[1];
	int ret = 0;

	hog_handles[0] = hog_gpuvm->handle;

	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = (uintptr_t)&hog_gpuvm->handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = hog_eq;
	exec.gpuvm_handles = (uintptr_t)hog_handles;
	exec.gpuvm_handle_count = 1;

	ret = iegd_igt_exec_batchbuffer(fd, &exec);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	iegd_igt_info("hog submitted  eq=%u (NORMAL)", hog_eq);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * submit_checker - Submit the checker batch and capture its seqno.
 * @fd:            Device file descriptor.
 * @checker_eq:    Checker exec queue.
 * @checker_gpuvm:    Checker batch GPUVM built by build_checker_bb().
 * @scratch_gpuvm:    Scratch GPUVM referenced by the checker batch.
 * @hog_gpuvm:        Hog GPUVM (checker writes hog_gpuvm[HOG_STOP_DW]).
 * @checker_label: Priority label for the log ("HIGH" or "NORMAL").
 * @out_seqno:     Receives the seqno for subsequent wait_checker().
 *
 * Mirrors preempter() in xe_spin_batch.c.
 */
static int submit_checker(int fd, uint32_t checker_eq, const struct iegd_alloc_gpuvm *checker_gpuvm,
						  const struct iegd_alloc_gpuvm *scratch_gpuvm, const struct iegd_alloc_gpuvm *hog_gpuvm,
						  const char *checker_label, uint32_t *out_seqno)
{
	struct iegd_exec_batchbuffer exec;
	uint32_t checker_handles[3];
	int ret = 0;

	checker_handles[0] = checker_gpuvm->handle;
	checker_handles[1] = scratch_gpuvm->handle;
	checker_handles[2] = hog_gpuvm->handle;

	memset(&exec, 0, sizeof(exec));
	exec.batch_handles = (uintptr_t)&checker_gpuvm->handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = checker_eq;
	exec.gpuvm_handles = (uintptr_t)checker_handles;
	exec.gpuvm_handle_count = 3;

	ret = iegd_igt_exec_batchbuffer(fd, &exec);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}
	*out_seqno = exec.seqno;
	iegd_igt_info("checker submitted  eq=%u (%s)  seqno=%u", checker_eq, checker_label, *out_seqno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Completion and verification                                         */
/* ------------------------------------------------------------------ */

/**
 * struct preempt_scenario - Parameters for run_preempt_scenario().
 * @checker_priority:   IEGD_EXEC_QUEUE_PRIORITY_* for the checker queue.
 * @skip_if_no_cap:     Skip when checker queue creation returns
 *                      IEGD_IGT_RESULT_SKIP (HIGH priority requires root).
 * @assert_timing:      Simple path: fail if elapsed >= CLEAN_PREEMPT_TIMEOUT_US;
 *                      proves MI_ARB_CHECK preemption rather than timeslice.
 * @stubborn_hog:       Pass true to build_hog_bb() for the stubborn (no
 *                      MI_ARB_CHECK) variant; false for the preemptable one.
 * @allow_cancel_retry: Enable ECANCELED retry after a GT reset; uses
 *                      @wait_budget_us as the total deadline.
 * @wait_budget_us:     Total wait budget when @allow_cancel_retry is set.
 *                      0 → PREEMPT_TIMEOUT_BUDGET_US.
 * @min_elapsed_us:     Retry path: fail if elapsed < this value after the
 *                      checker completes; proves clean preemption did not fire.
 */
struct preempt_scenario
{
	int checker_priority;
	bool skip_if_no_cap;
	bool assert_timing;
	bool stubborn_hog;
	bool allow_cancel_retry;
	uint64_t wait_budget_us;
	uint64_t min_elapsed_us;
};

/**
 * wait_checker - Wait for checker completion and optionally assert timing.
 * @fd:            Device file descriptor.
 * @checker_eq:    Checker exec queue.
 * @seqno:         Seqno returned by submit_checker().
 * @t0:            Wall-clock timestamp taken just before submit_checker().
 * @assert_timing: When true, fail if elapsed >= CLEAN_PREEMPT_TIMEOUT_US,
 *                 proving MI_ARB_CHECK preemption (not engine-reset fallback).
 *                 When false, only verify that the checker completes at all.
 * @out_elapsed_us: Receives wall-clock time since t0 on return.
 */
static int wait_checker(int fd, uint32_t checker_eq, uint32_t seqno, uint64_t t0, bool assert_timing,
						uint64_t *out_elapsed_us)
{
	struct iegd_wait_seqno wait;
	uint64_t elapsed_us = 0;

	iegd_igt_info("waiting up to %u ms for checker to complete ...", CLEAN_PREEMPT_TIMEOUT_US / 1000);

	memset(&wait, 0, sizeof(wait));
	wait.exec_queue_id = checker_eq;
	wait.seqno = seqno;
	wait.timeout_ns = (uint64_t)CLEAN_PREEMPT_TIMEOUT_US * 1000ULL;

	if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
		elapsed_us = now_us() - t0;
		*out_elapsed_us = elapsed_us;
		if (errno == ETIME) {
			if (assert_timing) {
				iegd_igt_failf(__FILE__, __LINE__,
							   "HIGH-priority checker did NOT complete within %u ms "
							   "— MI_ARB_CHECK preemption not working "
							   "(preempt_timeout=640 ms, budget=%u ms, elapsed=%llu ms)",
							   CLEAN_PREEMPT_TIMEOUT_US / 1000, CLEAN_PREEMPT_TIMEOUT_US / 1000,
							   (unsigned long long)(elapsed_us / 1000));
			} else {
				iegd_igt_failf(__FILE__, __LINE__,
							   "NORMAL-priority checker did NOT complete within %u ms "
							   "— timeslice scheduling not working "
							   "(timeslice_us=1000, budget=%u ms)",
							   CLEAN_PREEMPT_TIMEOUT_US / 1000, CLEAN_PREEMPT_TIMEOUT_US / 1000);
			}
		} else if (errno == ENOTTY) {
			return IEGD_IGT_RESULT_SKIP;
		} else {
			iegd_igt_failf(__FILE__, __LINE__, "WAIT_SEQNO checker failed: %s", iegd_igt_strerr(errno));
		}
		return IEGD_IGT_RESULT_FAIL;
	}

	elapsed_us = now_us() - t0;
	*out_elapsed_us = elapsed_us;
	iegd_igt_info("checker completed in %llu us  (budget=%u ms)", (unsigned long long)(elapsed_us),
				  CLEAN_PREEMPT_TIMEOUT_US / 1000);

	/*
	 * Timing assertion: WAIT_SEQNO enforces the 200 ms timeout (caught above),
	 * but this guards the complementary case where the ioctl succeeded yet
	 * wall-clock time still exceeds the budget — e.g. kernel timeout slightly
	 * loose, or the checker ran via the 640 ms engine-reset fallback path.
	 * Skipped for equal-priority scenarios that rely on timeslice rotation.
	 */
	if (assert_timing && elapsed_us >= CLEAN_PREEMPT_TIMEOUT_US) {
		iegd_igt_failf(__FILE__, __LINE__,
					   "checker completed too late (%llu ms >= %u ms budget) "
					   "— engine-reset preemption suspected, not clean MI_ARB_CHECK "
					   "(preempt_timeout_us=640000)",
					   (unsigned long long)(elapsed_us / 1000), CLEAN_PREEMPT_TIMEOUT_US / 1000);
		return IEGD_IGT_RESULT_FAIL;
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * wait_checker_with_cancel_retry - Wait for checker with one ECANCELED retry.
 * @fd:            Device file descriptor.
 * @checker_eq:    Checker exec queue id.
 * @checker_gpuvm:    Checker batch GPUVM (needed for re-submit on ECANCELED).
 * @scratch_gpuvm:    Scratch GPUVM (needed for re-submit on ECANCELED).
 * @hog_gpuvm:        Hog GPUVM (needed for re-submit on ECANCELED).
 * @checker_label: Priority label string for log messages.
 * @seqno:         Initial seqno from submit_checker(); updated on re-submit.
 * @t0:            Wall-clock timestamp taken just before the first submit.
 * @budget_us:     Total wall-clock budget for the wait + retry.
 * @out_elapsed_us: Receives wall-clock elapsed time on return.
 *
 * Waits for the checker fence with @budget_us as the total deadline.  On
 * ECANCELED (fence cancelled by iegd_guc_replay_inflight after a GT reset),
 * re-submits the checker once and continues waiting.  A second ECANCELED
 * fails immediately — cascading GT resets indicate a driver bug beyond the
 * scope of this test.
 *
 * Returns IEGD_IGT_RESULT_SUCCESS when the checker completes, or
 * IEGD_IGT_RESULT_FAIL on timeout, double-cancel, or other ioctl error.
 */
static int wait_checker_with_cancel_retry(int fd, uint32_t checker_eq, const struct iegd_alloc_gpuvm *checker_gpuvm,
										  const struct iegd_alloc_gpuvm *scratch_gpuvm,
										  const struct iegd_alloc_gpuvm *hog_gpuvm, const char *checker_label,
										  uint32_t *seqno, uint64_t t0, uint64_t budget_us, uint64_t *out_elapsed_us)
{
	int attempt = 0;

	iegd_igt_info("waiting up to %llu ms for force-preemption / GT reset recovery ...",
				  (unsigned long long)(budget_us / 1000));

	for (attempt = 0; attempt < 2; attempt++) {
		struct iegd_wait_seqno wait;
		uint64_t elapsed_us = now_us() - t0;

		if (elapsed_us >= budget_us) {
			iegd_igt_failf(__FILE__, __LINE__,
						   "checker did not complete within %llu ms "
						   "— force-preemption / GT reset recovery not working "
						   "(preempt_timeout_us=640000, hangcheck=2000 ms)",
						   (unsigned long long)(budget_us / 1000));
			*out_elapsed_us = elapsed_us;
			return IEGD_IGT_RESULT_FAIL;
		}

		memset(&wait, 0, sizeof(wait));
		wait.exec_queue_id = checker_eq;
		wait.seqno = *seqno;
		wait.timeout_ns = (budget_us - elapsed_us) * 1000ULL;

		if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) == 0) {
			break; /* checker completed */
		}

		if (errno == ECANCELED) {
			int ret = 0;

			iegd_igt_info("checker fence cancelled by GT reset (attempt %d/2) — re-submitting", attempt + 1);
			if (attempt == 1) {
				iegd_igt_failf(__FILE__, __LINE__, "checker cancelled twice — cascading GT resets detected");
				*out_elapsed_us = now_us() - t0;
				return IEGD_IGT_RESULT_FAIL;
			}
			ret = submit_checker(fd, checker_eq, checker_gpuvm, scratch_gpuvm, hog_gpuvm, checker_label, seqno);
			if (ret != IEGD_IGT_RESULT_SUCCESS) {
				*out_elapsed_us = now_us() - t0;
				return ret;
			}
			continue;
		}

		*out_elapsed_us = now_us() - t0;
		if (errno == ETIME) {
			iegd_igt_failf(__FILE__, __LINE__,
						   "checker did not complete within %llu ms (elapsed=%llu ms) "
						   "— force-preemption / GT reset recovery not working",
						   (unsigned long long)(budget_us / 1000), (unsigned long long)(*out_elapsed_us / 1000));
		} else if (errno == ENOTTY) {
			return IEGD_IGT_RESULT_SKIP;
		} else {
			iegd_igt_failf(__FILE__, __LINE__, "WAIT_SEQNO failed: %s", iegd_igt_strerr(errno));
		}
		return IEGD_IGT_RESULT_FAIL;
	}

	*out_elapsed_us = now_us() - t0;
	iegd_igt_info("checker completed in %llu ms (budget=%llu ms)", (unsigned long long)(*out_elapsed_us / 1000),
				  (unsigned long long)(budget_us / 1000));
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * verify_scratch - Confirm the checker wrote CHECKER_SENTINEL to scratch_gpuvm.
 * @fd:         Device file descriptor.
 * @scratch_gpuvm: Scratch GPUVM to read back.
 *
 * Mirrors check_buf() in iegd_bb_sdi.c.
 */
static int verify_scratch(int fd, const struct iegd_alloc_gpuvm *scratch_gpuvm)
{
	uint32_t val = exec_read_scratch(fd, scratch_gpuvm);

	if (val != CHECKER_SENTINEL) {
		iegd_igt_failf(__FILE__, __LINE__,
					   "scratch_gpuvm[0]: expected 0x%08x, got 0x%08x "
					   "— checker batch did not execute",
					   CHECKER_SENTINEL, val);
		return IEGD_IGT_RESULT_FAIL;
	}
	iegd_igt_info("sentinel OK (0x%08x) — PASS", val);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Common scenario runner                                             */
/* ------------------------------------------------------------------ */

/**
 * run_preempt_scenario - Core body shared by all sched_preempt_clean subtests.
 * @s: Scenario parameters — see struct preempt_scenario.
 *
 * Opens the device, creates a NORMAL-priority hog queue and a checker queue
 * at s->checker_priority, allocates three GPUVMs, builds both batches, submits
 * the hog, waits for it to reach the MI_ARB_CHECK loop, then submits the
 * checker and waits for its completion.  Verifies CHECKER_SENTINEL was
 * written to scratch_gpuvm.
 */
static int run_preempt_scenario(const struct preempt_scenario *s)
{
	struct iegd_alloc_gpuvm hog_gpuvm, checker_gpuvm, scratch_gpuvm;
	uint32_t hog_eq = 0, checker_eq = 0;
	uint32_t checker_seqno = 0;
	uint64_t t0 = 0;
	uint64_t elapsed_us = 0;
	int fd = -1, ret = 0;
	const char *checker_label = NULL;

	checker_label = (s->checker_priority == IEGD_EXEC_QUEUE_PRIORITY_HIGH) ? "HIGH" : "NORMAL";
	memset(&hog_gpuvm, 0, sizeof(hog_gpuvm));
	memset(&checker_gpuvm, 0, sizeof(checker_gpuvm));
	memset(&scratch_gpuvm, 0, sizeof(scratch_gpuvm));

	/* ---- Open device ---- */
	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* ---- Create hog queue: NORMAL priority ---- */
	ret = create_exec_queue(fd, IEGD_EXEC_QUEUE_PRIORITY_NORMAL, &hog_eq);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	/* ---- Create checker queue ---- */
	ret = create_exec_queue(fd, s->checker_priority, &checker_eq);
	if (s->skip_if_no_cap && ret == IEGD_IGT_RESULT_SKIP) {
		exec_destroy_queue(fd, hog_eq);
		iegd_igt_close_device(fd);
		return IEGD_IGT_RESULT_SKIP;
	}
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		exec_destroy_queue(fd, hog_eq);
		iegd_igt_close_device(fd);
		return ret;
	}

	iegd_igt_info("hog_eq=%u (NORMAL)  checker_eq=%u (%s)", hog_eq, checker_eq, checker_label);

	/* ---- Allocate GPUVMs ---- */
	hog_gpuvm.size = EXEC_BB_SIZE;
	hog_gpuvm.vma_alignment = 4096;
	checker_gpuvm.size = EXEC_BB_SIZE;
	checker_gpuvm.vma_alignment = 4096;
	scratch_gpuvm.size = EXEC_BB_SIZE;
	scratch_gpuvm.vma_alignment = 4096;

	ret = iegd_igt_alloc_gpuvm(fd, &hog_gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_queues;
	}

	ret = iegd_igt_alloc_gpuvm(fd, &checker_gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_hog_gpuvm;
	}

	ret = iegd_igt_alloc_gpuvm(fd, &scratch_gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_checker_gpuvm;
	}

	ret = exec_zero_scratch(fd, &scratch_gpuvm, "run_preempt_scenario");
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_scratch_gpuvm;
	}

	iegd_igt_info("hog=0x%llx  checker=0x%llx  scratch=0x%llx", (unsigned long long)hog_gpuvm.gpu_addr,
				  (unsigned long long)checker_gpuvm.gpu_addr, (unsigned long long)scratch_gpuvm.gpu_addr);

	/* ---- Build batches ---- */
	ret = build_hog_bb(fd, &hog_gpuvm, s->stubborn_hog);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_scratch_gpuvm;
	}

	ret = build_checker_bb(fd, &checker_gpuvm, &scratch_gpuvm, &hog_gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_scratch_gpuvm;
	}

	/* ---- Submit hog (fire-and-forget) and wait for it to reach the loop ---- */
	ret = submit_hog(fd, hog_eq, &hog_gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_scratch_gpuvm;
	}

	ret = wait_hog_started(fd, &hog_gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_scratch_gpuvm;
	}

	if (s->stubborn_hog) {
		iegd_igt_info("stubborn hog started on GPU (no MI_ARB_CHECK — force-preemption required)");
	} else {
		iegd_igt_info("hog started on GPU (sentinel 0x%08x seen)", HOG_STARTED_SENTINEL);
	}

	/* ---- Submit checker and wait for completion ---- */
	t0 = now_us();
	ret = submit_checker(fd, checker_eq, &checker_gpuvm, &scratch_gpuvm, &hog_gpuvm, checker_label, &checker_seqno);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		goto cleanup_hog;
	}

	if (s->allow_cancel_retry) {
		uint64_t budget_us = s->wait_budget_us ? s->wait_budget_us : PREEMPT_TIMEOUT_BUDGET_US;

		ret = wait_checker_with_cancel_retry(fd, checker_eq, &checker_gpuvm, &scratch_gpuvm, &hog_gpuvm, checker_label,
											 &checker_seqno, t0, budget_us, &elapsed_us);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			goto cleanup_hog;
		}
		if (elapsed_us < s->min_elapsed_us) {
			iegd_igt_failf(__FILE__, __LINE__,
						   "checker completed too quickly (%llu ms < %llu ms minimum) "
						   "— stubborn hog was preempted at MI_ARB_CHECK instead of "
						   "via force-preemption/GT reset; check build_hog_bb()",
						   (unsigned long long)(elapsed_us / 1000), (unsigned long long)(s->min_elapsed_us / 1000));
			ret = IEGD_IGT_RESULT_FAIL;
			goto cleanup_hog;
		}
	} else {
		ret = wait_checker(fd, checker_eq, checker_seqno, t0, s->assert_timing, &elapsed_us);
		if (ret != IEGD_IGT_RESULT_SUCCESS) {
			goto cleanup_hog;
		}
	}

	ret = verify_scratch(fd, &scratch_gpuvm);

cleanup_hog:
	/* Hog exits via CBBE once checker writes HOG_STOP_DW=0; destroy for cleanup. */
	exec_destroy_queue(fd, hog_eq);
	hog_eq = 0;

cleanup_scratch_gpuvm:
	(void)exec_free_gpuvm(fd, scratch_gpuvm.handle);
cleanup_checker_gpuvm:
	(void)exec_free_gpuvm(fd, checker_gpuvm.handle);
cleanup_hog_gpuvm:
	(void)exec_free_gpuvm(fd, hog_gpuvm.handle);
cleanup_queues:
	if (checker_eq) {
		exec_destroy_queue(fd, checker_eq);
	}
	if (hog_eq) {
		exec_destroy_queue(fd, hog_eq);
	}

	iegd_igt_close_device(fd);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Subtest: subtest_01_preempt_clean                                  */
/* ------------------------------------------------------------------ */

/**
 * subtest_01_preempt_clean - HIGH-priority checker preempts hog at MI_ARB_CHECK.
 *
 * Orchestrates hog setup, checker submission, and preemption verification.
 * Overall flow mirrors xe_spin_fixed_duration(SPIN_FIX_DURATION_PREEMPT) +
 * preempter() in xe_spin_batch.c.
 */
static int subtest_01_preempt_clean(void)
{
	static const struct preempt_scenario s = {
		.checker_priority = IEGD_EXEC_QUEUE_PRIORITY_HIGH,
		.skip_if_no_cap = true,
		.assert_timing = true,
	};
	return run_preempt_scenario(&s);
}

/* ------------------------------------------------------------------ */
/* Subtest: preempt-normal-checker                                     */
/* ------------------------------------------------------------------ */

/**
 * subtest_preempt_normal_checker - NORMAL-priority checker runs via timeslice.
 *
 * Both hog and checker carry NORMAL priority.  Because they are equal-priority
 * the GuC will NOT preempt the hog at an MI_ARB_CHECK point immediately;
 * instead the checker must wait for the 1 ms timeslice boundary.  Verifies
 * that the fair-scheduler still allows the checker to run and write
 * CHECKER_SENTINEL to scratch_gpuvm — i.e., equal-priority scheduling is live.
 *
 * Contrasts with subtest_01_preempt_clean: no tight timing assertion.
 */
static int subtest_02_preempt_normal_checker(void)
{
	static const struct preempt_scenario s = {
		.checker_priority = IEGD_EXEC_QUEUE_PRIORITY_NORMAL,
		.skip_if_no_cap = false,
		.assert_timing = false,
	};
	return run_preempt_scenario(&s);
}

/* ------------------------------------------------------------------ */
/* Subtest: preempt-timeout                                           */
/* ------------------------------------------------------------------ */

/**
 * subtest_preempt_timeout - Verify force-preemption / GT reset fallback.
 *
 * The stubborn hog loops on MI_BB_START with no MI_ARB_CHECK, so GuC cannot
 * cleanly preempt it.  A NORMAL-priority checker submits; GuC must fall back
 * to force-preemption (preempt_timeout_us = 640 ms) or IEGD's hangcheck (2 s)
 * triggers a full GT reset.  The checker retries once on ECANCELED (fence
 * cancelled by iegd_guc_replay_inflight after GT reset) and must complete
 * within 10 s.  Elapsed must be >= 500 ms to exclude clean MI_ARB_CHECK
 * preemption (which would indicate build_hog_bb() has a bug).
 */
static int subtest_03_preempt_timeout(void)
{
	static const struct preempt_scenario s = {
		.checker_priority = IEGD_EXEC_QUEUE_PRIORITY_NORMAL,
		.skip_if_no_cap = false,
		.assert_timing = false,
		.stubborn_hog = true,
		.allow_cancel_retry = true,
		.wait_budget_us = PREEMPT_TIMEOUT_BUDGET_US,
		.min_elapsed_us = PREEMPT_TIMEOUT_MIN_US,
	};
	return run_preempt_scenario(&s);
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

static const struct iegd_igt_subtest subtests[] = {
	{
		.name = "subtest_01_preempt_clean",
		.description = "HIGH-priority exec queue preempts NORMAL-priority hog via "
					   "MI_ARB_CHECK (clean preemption, no engine reset required). "
					   "Checker must complete within 200 ms.",
		.run = subtest_01_preempt_clean,
	},
	{
		.name = "subtest_02_preempt_normal_checker",
		.description = "NORMAL-priority checker competes with NORMAL-priority hog via "
					   "timeslice rotation (no priority preemption). "
					   "Verifies equal-priority fair scheduling is live.",
		.run = subtest_02_preempt_normal_checker,
	},
	{
		.name = "subtest_03_preempt_timeout",
		.description = "NORMAL-priority checker is blocked by a stubborn NORMAL-priority "
					   "hog with no MI_ARB_CHECK (no clean preemption point). "
					   "GuC must fall back to force-preemption (preempt_timeout_us=640 ms) "
					   "or IEGD hangcheck (2 s) triggers a GT reset. "
					   "Checker must complete within 10 s; elapsed must be >= 500 ms "
					   "(proving the clean MI_ARB_CHECK path did not fire).",
		.run = subtest_03_preempt_timeout,
	},
};

int main(int argc, char **argv)
{
	return iegd_igt_main("sched_preempt_clean",
						 "Verify GuC priority preemption: HIGH-priority exec queue "
						 "preempts a NORMAL-priority hog at MI_ARB_CHECK (no engine reset)",
						 subtests, sizeof(subtests) / sizeof(subtests[0]), /* NOLINT(bugprone-sizeof-expression) */
						 argc, argv);
}
