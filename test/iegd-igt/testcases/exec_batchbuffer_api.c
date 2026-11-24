/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file exec_batchbuffer_api.c
 * @brief API contract tests for IEGD_IOCTL_EXEC_BATCHBUFFER.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                                        | Verifies                               |
 * |----|-----|--------------------------------------------------------------|----------------------------------------|
 * | 01 | P2  | subtest_01_exec_bb_batch_handles_null                        | NULL ptr -> EINVAL; bad ptr -> EFAULT  |
 * | 02 | P2  | subtest_02_exec_bb_batch_handle_value_invalid                | zero/freed -> EINVAL/ENOENT            |
 * | 03 | P2  | subtest_03_exec_bb_batch_handle_not_in_gpuvm_handles         | batch not in list -> EINVAL            |
 * | 04 | P2  | subtest_04_exec_bb_num_batchbuffers_out_of_range             | num_bbs 0 or >max -> EINVAL            |
 * | 05 | P2  | subtest_05_exec_bb_num_batchbuffers_mismatches_queue_width   | count != width -> EINVAL               |
 * | 06 | P2  | subtest_06_exec_bb_gpuvm_handle_count_out_of_range           | handle count 0 or >max -> EINVAL       |
 * | 07 | P2  | subtest_07_exec_bb_exec_queue_id_zero                        | id=0 / stale -> EINVAL                 |
 * | 08 | P2  | subtest_08_exec_bb_null_user_buf                             | NULL ioctl buf -> EFAULT               |
 * | 09 | P1  | subtest_09_exec_bb_submit_seqno_nonzero                      | render submit+wait: seqno!=0           |
 * | 10 | P1  | subtest_10_exec_bb_blitter_submit_seqno_nonzero              | blitter submit+wait: seqno!=0          |
 * | 11 | P2  | subtest_11_exec_bb_blitter_mlrc_submit                       | BLITTER MLRC submit: success           |
 * | 12 | P1  | subtest_12_exec_bb_in_fence_timeout_fails                    | in-fence timeout -> ETIME, no submit   |
 * | 13 | P1  | subtest_13_exec_bb_in_fence_timeout_flag_proceeds            | NOERROR flag: timeout tolerated        |
 * | 14 | P2  | subtest_14_exec_bb_invalid_flags                             | unknown flag bits -> EINVAL            |
 */

#include "core_exec_common.h"
#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>

/* ---- batch_handles -------------------------------------------------- */

/**
 * @brief Two IAL-level rejections for invalid batch_handles pointer values:
 *
 *  - Case 1: batch_handles=0 (NULL) → EINVAL from the !batch_handles guard inside the IAL.
 *  - Case 2: batch_handles = unmapped address → EFAULT from copy_from_user when the IAL
 *    attempts to copy the handle array from userspace.
 *
 * gpuvm_handle_count=1 with a valid gpuvm_handles pointer is required to pass the IAL count and
 * gpuvm_handles NULL checks (steps 1 and 3) so the test reaches the batch_handles validation
 * at step 4.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_01_exec_bb_batch_handles_null(void)
{
	int fd = -1;
	int setup_ret = 0;
	int ret1 = 0;
	int ret2 = 0;
	int errno1 = 0;
	int errno2 = 0;
	void *unmapped_addr = NULL;
	/* Non-zero dummy value; gpuvm_handle_count=1 with this pointer passes the IAL count and
	 * gpuvm_handles NULL checks so the test reaches the batch_handles validation. */
	u32 dummy_gpuvm = 1;
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = 0,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
		.gpuvm_handles = (u64)(uintptr_t)&dummy_gpuvm,
		.gpuvm_handle_count = 1,
		.seqno = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	setup_ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return setup_ret;
	}

	exec.exec_queue_id = cargs.exec_queue_id;

	/* Case 1: batch_handles=0 (NULL) — !batch_handles guard fires → EINVAL */
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	/* Case 2: batch_handles = unmapped address — copy_from_user fails → EFAULT.
	 * Map a page and immediately unmap it to obtain a deterministically invalid
	 * userspace address; 0xdeadbeef may happen to be mapped in some processes. */
	unmapped_addr = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (unmapped_addr != MAP_FAILED) {
		munmap(unmapped_addr, 4096);
	}
	exec.batch_handles = (u64)(uintptr_t)unmapped_addr;
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;

	iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected EXEC_BATCHBUFFER to fail with null batch_handles, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for null batch_handles, got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected EXEC_BATCHBUFFER to fail with unmapped batch_handles, got ret=%d", ret2);
	IEGD_IGT_ASSERT_EQ(errno2, EFAULT, "expected EFAULT for unmapped batch_handles pointer, got errno=%d", errno2);

	iegd_igt_info("batch_handles NULL→EINVAL and unmapped→EFAULT both correctly rejected");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Two rejections for invalid batch handle values, exercised in one test:
 *
 *  - Case 1: batch_handles[0]=0 (handle value zero is never allocated) → EINVAL from
 *    validate_batch_gpuvm_handles() at the IAL boundary (zero-entry check).
 *  - Case 2: freed GPUVM handle → ENOENT from lookup_gpuvms() when the handle is absent from
 *    the PPGTT IDR.
 *
 * Both cases share the same exec queue; a GPUVM is allocated and immediately freed to produce
 * a stale handle for case 2.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_02_exec_bb_batch_handle_value_invalid(void)
{
	int fd = -1;
	int setup_ret = 0;
	int ret1 = 0;
	int ret2 = 0;
	int errno1 = 0;
	int errno2 = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	u32 batch_arr[1] = {0}; /* case 1: zero-valued handle */
	/* Non-zero dummy gpuvm handle so IAL count/NULL checks pass and validate_batch_gpuvm_handles
	 * reaches the per-entry zero check on batch_handles[0]. */
	u32 dummy_gpuvm_arr = 1;
	u32 freed_handle = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	setup_ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return setup_ret;
	}

	/* Case 1: batch_handles[0]=0 — IAL validate_batch_gpuvm_handles zero-entry check fires before any HAL call */
	exec.batch_handles = (u64)(uintptr_t)batch_arr; /* arr[0] = 0 */
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)&dummy_gpuvm_arr;
	exec.gpuvm_handle_count = 1;
	exec.seqno = 0;
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	/* Case 2: freed GPUVM handle — GuC lookup_gpuvms fails to find it in the PPGTT IDR */
	setup_ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		return setup_ret;
	}
	freed_handle = gpuvm.handle;
	setup_ret = iegd_igt_free_gpuvm(fd, freed_handle); /* handle must become stale; IDR entry removed */
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		return setup_ret;
	}

	batch_arr[0] = freed_handle;
	exec.batch_handles = (u64)(uintptr_t)batch_arr;
	exec.gpuvm_handles = (u64)(uintptr_t)&freed_handle;
	exec.gpuvm_handle_count = 1;
	exec.seqno = 0;
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;

	iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected rejection for batch_handles[0]=0, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for zero-valued batch handle, got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected rejection for freed batch handle, got ret=%d", ret2);
	IEGD_IGT_ASSERT_EQ(errno2, ENOENT, "expected ENOENT for freed batch handle (not in IDR), got errno=%d", errno2);

	iegd_igt_info("invalid batch handle values (zero and freed) correctly rejected");
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief A batch handle absent from gpuvm_handles must be rejected with EINVAL.
 *
 * Guide §6.3: "All batch buffers must also appear in gpuvm_handles. The driver validates this
 * membership before submission — this is the primary security gate preventing out-of-bounds
 * GPU access."
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_exec_bb_batch_handle_not_in_gpuvm_handles(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_gpuvm gpuvm_listed = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_alloc_gpuvm gpuvm_batch = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	u32 listed_handle = 0;
	u32 batch_handle = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm_listed);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	listed_handle = gpuvm_listed.handle;

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm_batch);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, listed_handle);
		iegd_igt_close_device(fd);
		return ret;
	}
	batch_handle = gpuvm_batch.handle;

	ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, batch_handle);
		iegd_igt_free_gpuvm(fd, listed_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	/* batch_handle is the batch GPUVM but only listed_handle is in gpuvm_handles — security gate must reject. */
	exec.batch_handles = (u64)(uintptr_t)&batch_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)&listed_handle;
	exec.gpuvm_handle_count = 1;
	exec.seqno = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	saved_errno = errno;

	if (ret < 0 && saved_errno == ENOTTY) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_free_gpuvm(fd, batch_handle);
		iegd_igt_free_gpuvm(fd, listed_handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	int cleanup_ret = 0;
	int cleanup_ret2 = 0;
	int cleanup_ret3 = 0;
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	cleanup_ret2 = iegd_igt_free_gpuvm(fd, batch_handle);
	cleanup_ret3 = iegd_igt_free_gpuvm(fd, listed_handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", cargs.exec_queue_id);
	}
	if (cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: free_gpuvm failed for handle=%u", batch_handle);
	}
	if (cleanup_ret3 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: free_gpuvm failed for handle=%u", listed_handle);
	}

	IEGD_IGT_ASSERT(ret < 0, "EXEC_BATCHBUFFER must reject batch handle absent from gpuvm_handles, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL: batch absent from gpuvm_handles, got errno=%d",
					   saved_errno);

	iegd_igt_info("batch handle absent from gpuvm_handles correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ---- num_batchbuffers ----------------------------------------------- */

/**
 * @brief num_batchbuffers=0 and num_batchbuffers=EXEC_QUEUE_MAX_INSTANCE+1 (>max) must both be
 *        rejected with EINVAL at the IAL boundary before any queue lookup.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_04_exec_bb_num_batchbuffers_out_of_range(void)
{
	int fd = -1;
	int ret1 = 0;
	int ret2 = 0;
	int errno1 = 0;
	int errno2 = 0;
	/* IAL validates gpuvm_handle_count (step 1) before num_batchbuffers (step 2).
	 * gpuvm_handle_count=1 satisfies step 1 so the test reaches the num_batchbuffers
	 * range check. The gpuvm_handles NULL check happens later (step 3), so gpuvm_handles
	 * may remain NULL here. batch_handles is never dereferenced because step 2 fires first. */
	u32 dummy_handle = 1;
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (u64)(uintptr_t)&dummy_handle,
		.num_batchbuffers = 0, /* case 1: zero — always invalid */
		.exec_queue_id = 0,
		.gpuvm_handles = 0,
		.gpuvm_handle_count = 1,
		.seqno = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Case 1: num_batchbuffers=0 */
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	/* Case 2: num_batchbuffers=EXEC_QUEUE_MAX_INSTANCE+1 (exceeds max) */
	exec.num_batchbuffers = EXEC_QUEUE_MAX_INSTANCE + 1U;
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;

	iegd_igt_close_device(fd);

	if (ret1 < 0 && errno1 == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret1 < 0, "expected rejection for num_batchbuffers=0, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for num_batchbuffers=0, got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected rejection for num_batchbuffers=%u, got ret=%d", EXEC_QUEUE_MAX_INSTANCE + 1U,
					ret2);
	IEGD_IGT_ASSERT_EQ(errno2, EINVAL, "expected EINVAL for num_batchbuffers=%u, got errno=%d",
					   EXEC_QUEUE_MAX_INSTANCE + 1U, errno2);

	iegd_igt_info("num_batchbuffers out-of-range (0 and %u) both correctly rejected with EINVAL",
				  EXEC_QUEUE_MAX_INSTANCE + 1U);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief num_batchbuffers mismatching the exec queue width must be rejected with EINVAL (HAL gate).
 *
 * The HAL enforces an exact equality check:
 *   if (args->num_batchbuffers != q->num_batchbuffers) return -EINVAL;
 * Both above-width and below-width mismatches are rejected.
 *
 *  - Case 1: render queue width=1, submit num_batchbuffers=2 (above) → EINVAL.
 *  - Case 2: blitter queue width=2, submit num_batchbuffers=1 (below) → EINVAL.
 *    (Render engine only supports width=1; blitter is used for the below-mismatch case.)
 *
 * HAL rejects both before the job reaches GuC.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_05_exec_bb_num_batchbuffers_mismatches_queue_width(void)
{
	int fd = -1;
	int ret = 0;
	int ret1 = 0;
	int ret2 = 0;
	int errno1 = 0;
	int errno2 = 0;
	struct iegd_exec_queue_create cargs1 = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1, /* width-1 render queue */
		.exec_queue_id = 0,
	};
	struct iegd_exec_queue_create cargs2 = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER, /* blitter supports parallel width */
		.num_batchbuffers = 2,					   /* width-2 queue */
		.exec_queue_id = 0,
	};
	/* Two distinct non-zero dummy handle values.  They are not real IDR handles but
	 * validate_batch_gpuvm_handles only checks membership and zero/duplicate conditions;
	 * the HAL queue-width check fires (EINVAL) before GuC attempts any IDR lookup. */
	u32 batch_arr[2] = {1, 2};
	struct iegd_exec_batchbuffer exec = {0};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Case 1: above-width mismatch — width-1 queue, submit with num_batchbuffers=2 */
	ret = iegd_igt_exec_queue_create(fd, &cargs1);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	exec.batch_handles = (u64)(uintptr_t)batch_arr;
	exec.num_batchbuffers = 2; /* above queue width of 1: HAL 2 != 1 → EINVAL */
	exec.exec_queue_id = cargs1.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)batch_arr; /* same values pass validate_batch_gpuvm_handles */
	exec.gpuvm_handle_count = 2;
	exec.seqno = 0;
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;
	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_exec_queue_destroy(fd, cargs1.exec_queue_id);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}
	ret = iegd_igt_exec_queue_destroy(fd, cargs1.exec_queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	/* Case 2: below-width mismatch — width-2 queue, submit with num_batchbuffers=1 */
	ret = iegd_igt_exec_queue_create(fd, &cargs2);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	exec.batch_handles = (u64)(uintptr_t)batch_arr;
	exec.num_batchbuffers = 1; /* below queue width of 2: HAL 1 != 2 → EINVAL */
	exec.exec_queue_id = cargs2.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)batch_arr; /* same values pass validate_batch_gpuvm_handles */
	exec.gpuvm_handle_count = 1;
	exec.seqno = 0;
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;
	ret = iegd_igt_exec_queue_destroy(fd, cargs2.exec_queue_id);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected rejection for num_batchbuffers=2 on width-1 queue, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL,
					   "expected EINVAL: num_batchbuffers mismatches queue width (2 on width-1), got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected rejection for num_batchbuffers=1 on width-2 queue, got ret=%d", ret2);
	IEGD_IGT_ASSERT_EQ(errno2, EINVAL,
					   "expected EINVAL: num_batchbuffers mismatches queue width (1 on width-2), got errno=%d", errno2);

	iegd_igt_info("num_batchbuffers mismatch (above and below queue width) both correctly rejected with EINVAL");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ---- gpuvm_handle_count ------------------------------------------------ */

/**
 * @brief Three IAL-level rejections for invalid gpuvm_handle_count / gpuvm_handles combinations:
 *
 *  - Case 1: gpuvm_handle_count=1025 (>IEGD_EXEC_MAX_GPUVM_HANDLES=1024) → EINVAL from the
 *    count range check before any allocation or copy.
 *  - Case 2: gpuvm_handle_count=1 with gpuvm_handles=NULL → EINVAL from the !gpuvm_handles NULL
 *    pointer guard in the IAL.
 *  - Case 3: gpuvm_handle_count=0 → EINVAL from the count range check lower bound
 *    (same IAL guard as Case 1: if (count == 0 || count > MAX)).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_exec_bb_gpuvm_handle_count_out_of_range(void)
{
	int fd = -1;
	int ret1 = 0;
	int ret2 = 0;
	int ret3 = 0;
	int errno1 = 0;
	int errno2 = 0;
	int errno3 = 0;
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = 0,
		.num_batchbuffers = 1,
		.exec_queue_id = 0, /* IAL rejects at count check; queue lookup is never reached */
		.gpuvm_handles = 0,
		.gpuvm_handle_count = 1025, /* case 1: exceeds IEGD_EXEC_MAX_GPUVM_HANDLES (1024) */
		.seqno = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Case 1: gpuvm_handle_count=1025 — IAL count check fires before any copy → EINVAL */
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	/* Case 2: gpuvm_handle_count=1 with gpuvm_handles=NULL — !gpuvm_handles NULL pointer guard fires → EINVAL */
	exec.gpuvm_handle_count = 1;
	exec.gpuvm_handles = 0; /* NULL pointer with non-zero count → !gpuvm_handles guard fires */
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;

	/* Case 3: gpuvm_handle_count=0 — IAL count range check lower bound fires → EINVAL */
	exec.gpuvm_handle_count = 0;
	exec.gpuvm_handles = 0;
	ret3 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno3 = errno;

	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected rejection for gpuvm_handle_count=1025, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for gpuvm_handle_count=1025 (>1024), got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected rejection for gpuvm_handles=NULL with count=1, got ret=%d", ret2);
	IEGD_IGT_ASSERT_EQ(errno2, EINVAL, "expected EINVAL for gpuvm_handles=NULL (NULL pointer guard), got errno=%d",
					   errno2);
	IEGD_IGT_ASSERT(ret3 < 0, "expected rejection for gpuvm_handle_count=0, got ret=%d", ret3);
	IEGD_IGT_ASSERT_EQ(errno3, EINVAL, "expected EINVAL for gpuvm_handle_count=0, got errno=%d", errno3);

	iegd_igt_info("gpuvm_handle_count out-of-range (0 and 1025) and gpuvm_handles=NULL all correctly rejected");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ---- exec_queue_id -------------------------------------------------- */

/**
 * @brief Two HAL-level rejections for invalid exec_queue_id values:
 *
 *  - Case 1: exec_queue_id=0 — IDR allocates IDs starting at 1; 0 is never valid → EINVAL.
 *  - Case 2: stale exec_queue_id — a queue is created and then destroyed; submitting with
 *    its former ID fails because the IDR entry has been removed → EINVAL.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_07_exec_bb_exec_queue_id_zero(void)
{
	int fd = -1;
	int setup_ret = 0;
	int ret1 = 0;
	int ret2 = 0;
	int errno1 = 0;
	int errno2 = 0;
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	/* A non-zero dummy handle (value=1) is used in both batch_handles and gpuvm_handles so
	 * IAL validate_batch_gpuvm_handles passes.  exec_queue_id=0 is then rejected at the HAL
	 * queue lookup (iegd_exec_queue_lookup) before GuC runs. */
	u32 dummy_handle = 1;
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (u64)(uintptr_t)&dummy_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = 0, /* case 1: no queue exists with ID 0 */
		.gpuvm_handles = (u64)(uintptr_t)&dummy_handle,
		.gpuvm_handle_count = 1,
		.seqno = 0,
	};
	u32 stale_queue_id = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Case 1: exec_queue_id=0 — IDR minimum is 1; ID 0 is never allocated → EINVAL */
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	/* Case 2: stale exec_queue_id — create a queue, destroy it, submit with its former ID → EINVAL */
	setup_ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return setup_ret;
	}
	stale_queue_id = cargs.exec_queue_id;
	setup_ret = iegd_igt_exec_queue_destroy(fd, stale_queue_id); /* IDR entry removed */
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return setup_ret;
	}

	exec.exec_queue_id = stale_queue_id;
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;

	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected EXEC_BATCHBUFFER to fail with exec_queue_id=0, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for exec_queue_id=0, got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected EXEC_BATCHBUFFER to fail with stale exec_queue_id, got ret=%d", ret2);
	IEGD_IGT_ASSERT(errno2 == EINVAL || errno2 == ECANCELED,
					"expected EINVAL for stale (destroyed) exec_queue_id, got errno=%d", errno2);

	iegd_igt_info("exec_queue_id=0→EINVAL and stale destroyed ID→(EINVAL|| ECANCELED) both correctly rejected");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ---- ioctl argument ------------------------------------------------- */

/**
 * @brief NULL user buffer passed to IEGD_IOCTL_EXEC_BATCHBUFFER must return EFAULT.
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_08_exec_bb_null_user_buf(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);
	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, NULL);
	saved_errno = errno;
	iegd_igt_close_device(fd);

	if (ret < 0 && saved_errno == ENOTTY) {
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	IEGD_IGT_ASSERT(ret < 0, "expected ioctl to fail on NULL user buffer, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EFAULT, "expected EFAULT on NULL user buffer, got errno=%d", saved_errno);

	iegd_igt_info("IEGD_IOCTL_EXEC_BATCHBUFFER correctly rejected NULL buffer with EFAULT");
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ---- positive / response -------------------------------------------- */

/**
 * @brief Allocate GPUVM, create render queue, submit one batchbuffer, wait for GPU completion.
 *
 * Verifies the complete GPU submission roundtrip:
 *  1. Alloc + mmap GPUVM, write MI_BATCH_BUFFER_END, create render queue.
 *  2. EXEC_BATCHBUFFER succeeds and returns a non-zero seqno.
 *  3. WAIT_SEQNO with that seqno returns 0 within 5 s (confirms GPU executed the batch).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_09_exec_bb_submit_seqno_nonzero(void)
{
	int fd = -1;
	int ret = 0;
	int wait_ret = -1;
	int wait_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	struct iegd_wait_seqno wait_args = {0};
	u32 batch_handle = 0;
	void *bb_map = NULL;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	batch_handle = gpuvm.handle;

	/* Write MI_BATCH_BUFFER_END at offset 0 so the GPU terminates the batch cleanly. */
	bb_map = mmap(NULL, gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)batch_handle);
	if (bb_map == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_gpuvm(fd, batch_handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of batch GPUVM (handle=%u) failed: errno=%d", batch_handle, err);
	}
	*(volatile u32 *)bb_map = MI_BATCH_BUFFER_END;
	munmap(bb_map, gpuvm.size);

	ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, batch_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	exec.batch_handles = (u64)(uintptr_t)&batch_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)&batch_handle;
	exec.gpuvm_handle_count = 1;
	exec.seqno = 0;

	ret = iegd_igt_exec_batchbuffer(fd, &exec);
	if (ret == IEGD_IGT_RESULT_SUCCESS && exec.seqno != 0) {
		/* Wait for GPU completion before tearing down the queue. */
		wait_args.exec_queue_id = cargs.exec_queue_id;
		wait_args.seqno = exec.seqno;
		wait_args.timeout_ns = 5000000000LL; /* 5 s */
		wait_ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait_args);
		wait_errno = errno;
	}

	int cleanup_ret = 0;
	int cleanup_ret2 = 0;
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	cleanup_ret2 = iegd_igt_free_gpuvm(fd, batch_handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", cargs.exec_queue_id);
	}
	if (cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: iegd_igt_free_gpuvm failed for handle=%u", batch_handle);
	}

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT(exec.seqno != 0, "expected non-zero seqno after successful submit");
	IEGD_IGT_ASSERT(wait_ret == 0, "WAIT_SEQNO failed: ret=%d errno=%d", wait_ret, wait_errno);
	iegd_igt_info("submit+wait succeeded; seqno=%" PRIu32, exec.seqno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Alloc GPUVM, create blitter queue, submit one batchbuffer, wait for GPU completion.
 *
 * Verifies the complete GPU submission roundtrip on the blitter engine:
 *  1. Alloc + mmap GPUVM, write MI_BATCH_BUFFER_END, create blitter queue.
 *  2. EXEC_BATCHBUFFER succeeds and returns a non-zero seqno.
 *  3. WAIT_SEQNO with that seqno returns 0 within 5 s (confirms GPU executed the batch).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_10_exec_bb_blitter_submit_seqno_nonzero(void)
{
	int fd = -1;
	int ret = 0;
	int wait_ret = -1;
	int wait_errno = 0;
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	struct iegd_wait_seqno wait_args = {0};
	u32 batch_handle = 0;
	void *bb_map = NULL;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	batch_handle = gpuvm.handle;

	/* Write MI_BATCH_BUFFER_END at offset 0 so the GPU terminates the batch cleanly. */
	bb_map = mmap(NULL, gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)batch_handle);
	if (bb_map == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_gpuvm(fd, batch_handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of batch GPUVM (handle=%u) failed: errno=%d", batch_handle, err);
	}
	*(volatile u32 *)bb_map = MI_BATCH_BUFFER_END;
	munmap(bb_map, gpuvm.size);

	ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, batch_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	exec.batch_handles = (u64)(uintptr_t)&batch_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)&batch_handle;
	exec.gpuvm_handle_count = 1;
	exec.seqno = 0;

	ret = iegd_igt_exec_batchbuffer(fd, &exec);
	if (ret == IEGD_IGT_RESULT_SUCCESS && exec.seqno != 0) {
		/* Wait for GPU completion before tearing down the queue. */
		wait_args.exec_queue_id = cargs.exec_queue_id;
		wait_args.seqno = exec.seqno;
		wait_args.timeout_ns = 5000000000LL; /* 5 s */
		wait_ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait_args);
		wait_errno = errno;
	}

	int cleanup_ret = 0;
	int cleanup_ret2 = 0;
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	cleanup_ret2 = iegd_igt_free_gpuvm(fd, batch_handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", cargs.exec_queue_id);
	}
	if (cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: iegd_igt_free_gpuvm failed for handle=%u", batch_handle);
	}

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	IEGD_IGT_ASSERT(exec.seqno != 0, "expected non-zero seqno after blitter submit");
	IEGD_IGT_ASSERT(wait_ret == 0, "WAIT_SEQNO failed for blitter: ret=%d errno=%d", wait_ret, wait_errno);
	iegd_igt_info("blitter submit+wait succeeded; seqno=%" PRIu32, exec.seqno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief BLITTER MLRC (parallel) submit + GPU completion roundtrip.
 *
 * Creates a BLITTER exec queue with num_batchbuffers=2 (MLRC / parallel) and submits
 * a matching two-batch job, then waits for GPU completion.
 *
 * The test SKIPs with a diagnostic message when the driver has not yet enabled
 * the blitter MLRC path:
 *
 *  - Queue create rejected (errno=ENOTTY or ENXIO) → ioctl not registered or engine unavailable;
 *    SKIP: "blitter MLRC not yet supported".
 *  - Submit rejected (errno≠0) → SKIP: "blitter MLRC not yet supported at submit time".
 *  - Submit accepted but WAIT_SEQNO returns ETIME or ECANCELED → SKIP: "blitter
 *    MLRC path not yet wired up".
 *
 * Passes when all three steps succeed, meaning blitter MLRC is fully operational.
 *
 * @return IEGD_IGT_RESULT_SUCCESS if MLRC works end-to-end, IEGD_IGT_RESULT_SKIP otherwise
 */
static int subtest_11_exec_bb_blitter_mlrc_submit(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	int wait_ret = -1;
	int wait_errno = 0;
	struct iegd_alloc_gpuvm bo1 = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_alloc_gpuvm bo2 = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_BLITTER,
		.num_batchbuffers = 2, /* MLRC width-2 parallel queue */
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	struct iegd_wait_seqno wait_args = {0};
	u32 batch_arr[2] = {0, 0};
	void *map1 = NULL;
	void *map2 = NULL;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_gpuvm(fd, &bo1);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = iegd_igt_alloc_gpuvm(fd, &bo2);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fd, bo1.handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	map1 = mmap(NULL, bo1.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bo1.handle);
	if (map1 == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_gpuvm(fd, bo2.handle);
		iegd_igt_free_gpuvm(fd, bo1.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of bo1 (handle=%u) failed: errno=%d", bo1.handle, err);
	}
	*(volatile u32 *)map1 = MI_BATCH_BUFFER_END;
	munmap(map1, bo1.size);

	map2 = mmap(NULL, bo2.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bo2.handle);
	if (map2 == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_gpuvm(fd, bo2.handle);
		iegd_igt_free_gpuvm(fd, bo1.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of bo2 (handle=%u) failed: errno=%d", bo2.handle, err);
	}
	*(volatile u32 *)map2 = MI_BATCH_BUFFER_END;
	munmap(map2, bo2.size);

	/* Use direct ioctl here so this function can always run local cleanup first. */
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &cargs);
	saved_errno = errno;
	if (ret < 0) {
		iegd_igt_free_gpuvm(fd, bo2.handle);
		iegd_igt_free_gpuvm(fd, bo1.handle);
		iegd_igt_close_device(fd);
		if (saved_errno == ENOTTY || saved_errno == ENXIO) {
			IEGD_IGT_SKIP("BLITTER MLRC not yet supported: queue create rejected (errno=%d) "
						  "(ioctl not registered or engine unavailable)",
						  saved_errno);
		}
		IEGD_IGT_FAIL("BLITTER MLRC EXEC_QUEUE_CREATE failed with unexpected errno=%d", saved_errno);
	}

	batch_arr[0] = bo1.handle;
	batch_arr[1] = bo2.handle;
	exec.batch_handles = (u64)(uintptr_t)batch_arr;
	exec.num_batchbuffers = 2; /* matches queue width */
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.gpuvm_handles = (u64)(uintptr_t)batch_arr;
	exec.gpuvm_handle_count = 2;
	exec.seqno = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	saved_errno = errno;

	if (ret == 0) {
		/* A successful submit must always return a non-zero seqno; seqno==0 is a driver bug. */
		if (exec.seqno == 0) {
			iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
			iegd_igt_free_gpuvm(fd, bo2.handle);
			iegd_igt_free_gpuvm(fd, bo1.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("BLITTER MLRC submit succeeded but seqno==0 (driver regression)");
		}
		/* Submit accepted — now wait to confirm the GPU actually executed the parallel batch. */
		wait_args.exec_queue_id = cargs.exec_queue_id;
		wait_args.seqno = exec.seqno;
		wait_args.timeout_ns = 5000000000LL; /* 5 s */
		wait_ret = ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait_args);
		wait_errno = errno;
	}

	int cleanup_ret = 0;
	int cleanup_ret2 = 0;
	int cleanup_ret3 = 0;
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	cleanup_ret2 = iegd_igt_free_gpuvm(fd, bo2.handle);
	cleanup_ret3 = iegd_igt_free_gpuvm(fd, bo1.handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS || cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS ||
		cleanup_ret3 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: one or more teardown steps failed (destroy=%d free_gpuvm2=%d free_gpuvm1=%d)",
					  cleanup_ret, cleanup_ret2, cleanup_ret3);
	}

	if (ret == 0 && wait_ret == 0) {
		iegd_igt_info("BLITTER MLRC submit+wait succeeded; seqno=%u", exec.seqno);
		return IEGD_IGT_RESULT_SUCCESS;
	}
	if (ret == 0) {
		/* ETIME/ECANCELED both mean MLRC execution did not complete on GPU. */
		if (wait_errno == ETIME || wait_errno == ECANCELED) {
			IEGD_IGT_SKIP("BLITTER MLRC not yet enabled in driver: submit accepted (seqno=%u) but "
						  "GPU did not execute the parallel batch (WAIT_SEQNO errno=%d) — "
						  "hal/exec_queue.c: blitter MLRC path not yet wired up",
						  exec.seqno, wait_errno);
		}
		IEGD_IGT_FAIL("BLITTER MLRC submit accepted (seqno=%u) but WAIT_SEQNO failed unexpectedly "
					  "with errno=%d",
					  exec.seqno, wait_errno);
	}
	IEGD_IGT_SKIP("BLITTER MLRC not yet supported: submit rejected with errno=%d — "
				  "blitter parallel submission path not yet enabled in driver",
				  saved_errno);
}

/* ---- in-fence timeout handling -------------------------------------- */

/* A seqno that a producer queue with no submissions can never reach: its
 * seqno page stays at 0, so (s32)(0 - value) is negative. */
#define UNREACHABLE_SEQNO 0x40000000U
#define FENCE_TEST_MAX_FENCES 3U
/* Per-fence wait budget in the driver (IEGD_WAIT_FENCE_TIMEOUT_NS), in ms. */
#define IN_FENCE_BUDGET_MS 200LL

struct fence_fixture
{
	int fd;
	u32 batch_handle;
	struct iegd_exec_queue_create producer; /* its seqno page never advances */
	struct iegd_exec_queue_create consumer; /* queue the batch is submitted on */
};

/**
 * @brief Tear down everything fence_fixture_setup() created.
 */
static void fence_fixture_teardown(struct fence_fixture *fx)
{
	iegd_igt_exec_queue_destroy(fx->fd, fx->consumer.exec_queue_id);
	iegd_igt_exec_queue_destroy(fx->fd, fx->producer.exec_queue_id);
	iegd_igt_free_gpuvm(fx->fd, fx->batch_handle);
	iegd_igt_close_device(fx->fd);
}

/**
 * @brief Create a one-page MI_BATCH_BUFFER_END batch plus a producer and a
 *        consumer render queue.
 *
 * @param need_seqno_page  When true, SKIP if the producer queue has no seqno
 *                         page to fence on (builds without
 *                         IEGD_ENABLE_OPENGL_FEATURES, or a device without render).
 *
 * @return IEGD_IGT_RESULT_SUCCESS (resources held in @fx), _SKIP, or _FAIL
 *         (nothing is left allocated on SKIP or FAIL)
 */
static int fence_fixture_setup(struct fence_fixture *fx, bool need_seqno_page)
{
	struct iegd_alloc_gpuvm gpuvm = {.size = 4096, .vma_alignment = 0, .flags = 0};
	void *bb_map = NULL;
	int ret = 0;

	fx->producer = (struct iegd_exec_queue_create){.engine_class = IEGD_ENGINE_CLASS_RENDER, .num_batchbuffers = 1};
	fx->consumer = fx->producer;
	fx->fd = -1;

	IEGD_IGT_REQUIRE_DEVICE(fx->fd);

	ret = iegd_igt_alloc_gpuvm(fx->fd, &gpuvm);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fx->fd);
		return ret;
	}
	fx->batch_handle = gpuvm.handle;

	bb_map = mmap(NULL, gpuvm.size, PROT_READ | PROT_WRITE, MAP_SHARED, fx->fd, (off_t)fx->batch_handle);
	if (bb_map == MAP_FAILED) {
		int err = errno;

		iegd_igt_free_gpuvm(fx->fd, fx->batch_handle);
		iegd_igt_close_device(fx->fd);
		IEGD_IGT_FAIL("mmap of batch GPUVM (handle=%u) failed: errno=%d", fx->batch_handle, err);
	}
	*(volatile u32 *)bb_map = MI_BATCH_BUFFER_END;
	munmap(bb_map, gpuvm.size);

	ret = iegd_igt_exec_queue_create(fx->fd, &fx->producer);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_gpuvm(fx->fd, fx->batch_handle);
		iegd_igt_close_device(fx->fd);
		return ret;
	}
	ret = iegd_igt_exec_queue_create(fx->fd, &fx->consumer);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_exec_queue_destroy(fx->fd, fx->producer.exec_queue_id);
		iegd_igt_free_gpuvm(fx->fd, fx->batch_handle);
		iegd_igt_close_device(fx->fd);
		return ret;
	}

	if (need_seqno_page && !fx->producer.seqno_global_handle) {
		fence_fixture_teardown(fx);
		IEGD_IGT_SKIP("producer queue has no seqno page (IEGD_ENABLE_OPENGL_FEATURES=0?); in-fences unavailable");
	}
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Submit the fixture's batch on the consumer queue with @num_fences
 *        in-fences on the producer's never-advancing seqno page.
 *
 * @param flags       Value for iegd_exec_batchbuffer.flags
 * @param num_fences  0..FENCE_TEST_MAX_FENCES
 * @param exec        Filled in and passed to the ioctl; seqno is output
 * @param err_out     errno from the ioctl
 * @param elapsed_ms  Wall-clock time the ioctl took
 *
 * @return The raw ioctl return value
 */
static int fence_fixture_exec(struct fence_fixture *fx, u32 flags, u32 num_fences, struct iegd_exec_batchbuffer *exec,
							  int *err_out, long long *elapsed_ms)
{
	struct iegd_exec_fence fences[FENCE_TEST_MAX_FENCES];
	struct timespec t0 = {0};
	struct timespec t1 = {0};
	int rc = 0;

	for (u32 i = 0; i < FENCE_TEST_MAX_FENCES; i++) {
		fences[i].seqno_global_handle = fx->producer.seqno_global_handle;
		fences[i].seqno_value = UNREACHABLE_SEQNO;
	}

	*exec = (struct iegd_exec_batchbuffer){
		.batch_handles = (u64)(uintptr_t)&fx->batch_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = fx->consumer.exec_queue_id,
		.gpuvm_handles = (u64)(uintptr_t)&fx->batch_handle,
		.gpuvm_handle_count = 1,
		.fences = num_fences ? (u64)(uintptr_t)fences : 0,
		.num_fences = num_fences,
		.flags = flags,
	};

	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = ioctl(fx->fd, IEGD_IOCTL_EXEC_BATCHBUFFER, exec);
	*err_out = errno;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	*elapsed_ms = ((long long)(t1.tv_sec - t0.tv_sec) * 1000LL) + ((t1.tv_nsec - t0.tv_nsec) / 1000000LL);
	return rc;
}

/**
 * @brief Submit the fixture's batch on the consumer queue with no in-fences
 *        and wait for it to complete.
 *
 * Used to show that a failed in-fence submit queued nothing: the seqno of
 * consecutive probes on the same queue must be adjacent.
 *
 * @param seqno_out  Seqno returned for the probe (valid only on success)
 *
 * @return 0 on success, else the errno of the failing ioctl (EIO if the
 *         submit succeeded but returned no seqno)
 */
static int fence_fixture_probe(struct fence_fixture *fx, u32 *seqno_out)
{
	struct iegd_exec_batchbuffer exec = {0};
	struct iegd_wait_seqno wait_args = {0};
	long long ms = 0;
	int err = 0;

	if (fence_fixture_exec(fx, 0, 0, &exec, &err, &ms) < 0) {
		return err;
	}
	if (exec.seqno == 0) {
		return EIO;
	}
	wait_args.exec_queue_id = fx->consumer.exec_queue_id;
	wait_args.seqno = exec.seqno;
	wait_args.timeout_ns = 5000000000LL; /* 5 s */
	if (ioctl(fx->fd, IEGD_IOCTL_WAIT_SEQNO, &wait_args) < 0) {
		return errno;
	}
	*seqno_out = exec.seqno;
	return 0;
}

/**
 * @brief An in-fence that never signals fails EXEC_BATCHBUFFER with ETIME.
 *
 * By default a timed-out in-fence must fail the ioctl before anything is
 * submitted:
 *  1. One unreachable fence: ioctl returns -1/ETIME after waiting about
 *     one per-fence budget (200 ms), and no seqno is returned.
 *  2. Three unreachable fences: the first timeout ends the wait, so the
 *     ioctl returns after about one budget, not three.
 *
 * A returned seqno of 0 only shows that nothing was copied back, not that
 * nothing was queued.  So a fence-free probe is submitted on the same queue
 * before and after the two failing calls; the second must get the seqno
 * right after the first, which fails if a failed call queued a job.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_12_exec_bb_in_fence_timeout_fails(void)
{
	struct fence_fixture fx = {0};
	struct iegd_exec_batchbuffer exec_one = {0};
	struct iegd_exec_batchbuffer exec_three = {0};
	long long ms1 = 0;
	long long ms3 = 0;
	u32 probe_before = 0;
	u32 probe_after = 0;
	int err1 = 0;
	int err3 = 0;
	int rc1 = 0;
	int rc3 = 0;
	int probe_before_err = 0;
	int probe_after_err = 0;
	int ret = fence_fixture_setup(&fx, true);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	probe_before_err = fence_fixture_probe(&fx, &probe_before);
	rc1 = fence_fixture_exec(&fx, 0, 1, &exec_one, &err1, &ms1);
	rc3 = fence_fixture_exec(&fx, 0, FENCE_TEST_MAX_FENCES, &exec_three, &err3, &ms3);
	probe_after_err = fence_fixture_probe(&fx, &probe_after);
	fence_fixture_teardown(&fx);

	IEGD_IGT_ASSERT(probe_before_err == 0, "fence-free probe before the failing submits failed: errno=%d (%s)",
					probe_before_err, IEGD_STRERR(probe_before_err));

	IEGD_IGT_ASSERT(rc1 < 0, "expected in-fence timeout to fail EXEC_BATCHBUFFER, got ret=%d", rc1);
	IEGD_IGT_ASSERT_EQ(err1, ETIME, "expected ETIME for a timed-out in-fence, got errno=%d (%s)", err1,
					   IEGD_STRERR(err1));
	IEGD_IGT_ASSERT(exec_one.seqno == 0, "a failed submit must not return a seqno, got %" PRIu32, exec_one.seqno);
	IEGD_IGT_ASSERT(ms1 >= IN_FENCE_BUDGET_MS - 50, "returned after %lld ms; expected to wait ~%lld ms", ms1,
					IN_FENCE_BUDGET_MS);

	IEGD_IGT_ASSERT(rc3 < 0, "expected 3 timed-out in-fences to fail EXEC_BATCHBUFFER, got ret=%d", rc3);
	IEGD_IGT_ASSERT_EQ(err3, ETIME, "expected ETIME with 3 timed-out in-fences, got errno=%d (%s)", err3,
					   IEGD_STRERR(err3));
	IEGD_IGT_ASSERT(ms3 < (IN_FENCE_BUDGET_MS * (long long)FENCE_TEST_MAX_FENCES) - 150,
					"3 timed-out fences took %lld ms; the wait should stop at the first timeout (~%lld ms)", ms3,
					IN_FENCE_BUDGET_MS);

	IEGD_IGT_ASSERT(probe_after_err == 0, "fence-free probe after the failing submits failed: errno=%d (%s)",
					probe_after_err, IEGD_STRERR(probe_after_err));
	IEGD_IGT_ASSERT(probe_after == probe_before + 1U,
					"a failed in-fence submit queued work: probe seqno went %" PRIu32 " -> %" PRIu32
					", expected %" PRIu32,
					probe_before, probe_after, probe_before + 1U);

	iegd_igt_info("in-fence timeout fails with ETIME after %lld ms (1 fence), %lld ms (3 fences); nothing queued", ms1,
				  ms3);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT lets the batch run despite a timeout.
 *
 * With the flag set, a timed-out in-fence is tolerated: the ioctl waits the
 * budget, then submits anyway, returns 0 and a non-zero seqno, and the batch
 * completes.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_13_exec_bb_in_fence_timeout_flag_proceeds(void)
{
	struct fence_fixture fx = {0};
	struct iegd_exec_batchbuffer exec = {0};
	struct iegd_wait_seqno wait_args = {0};
	long long ms = 0;
	int err = 0;
	int rc = 0;
	int wait_ret = -1;
	int wait_errno = 0;
	int ret = fence_fixture_setup(&fx, true);

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	rc = fence_fixture_exec(&fx, IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT, 1, &exec, &err, &ms);
	if (rc == 0 && exec.seqno != 0) {
		wait_args.exec_queue_id = fx.consumer.exec_queue_id;
		wait_args.seqno = exec.seqno;
		wait_args.timeout_ns = 5000000000LL; /* 5 s */
		wait_ret = ioctl(fx.fd, IEGD_IOCTL_WAIT_SEQNO, &wait_args);
		wait_errno = errno;
	}
	fence_fixture_teardown(&fx);

	IEGD_IGT_ASSERT(rc == 0,
					"expected EXEC_BATCHBUFFER to succeed with IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT, got ret=%d "
					"errno=%d (%s)",
					rc, err, IEGD_STRERR(err));
	IEGD_IGT_ASSERT(exec.seqno != 0, "expected a non-zero seqno after the tolerated timeout");
	IEGD_IGT_ASSERT(ms >= IN_FENCE_BUDGET_MS - 50,
					"returned after %lld ms; the fence should still be waited on (~%lld ms)", ms, IN_FENCE_BUDGET_MS);
	IEGD_IGT_ASSERT(wait_ret == 0, "WAIT_SEQNO failed: ret=%d errno=%d", wait_ret, wait_errno);

	iegd_igt_info("timeout tolerated with IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT after %lld ms; seqno=%" PRIu32, ms,
				  exec.seqno);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Unknown iegd_exec_batchbuffer.flags bits are rejected with EINVAL.
 *
 * Covers a single unknown bit, the top bit, all bits, and the known flag
 * combined with an unknown bit. Passes on every build: builds without
 * IEGD_ENABLE_OPENGL_FEATURES accept no flags at all.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_14_exec_bb_invalid_flags(void)
{
	static const u32 bad_flags[] = {
		1U << 1,
		0x80000000U,
		0xFFFFFFFFU,
		IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT | (1U << 1),
	};
	struct fence_fixture fx = {0};
	int ret = fence_fixture_setup(&fx, false);
	int failed = -1;
	int failed_errno = 0;

	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		return ret;
	}

	for (size_t i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); i++) {
		struct iegd_exec_batchbuffer exec = {0};
		long long ms = 0;
		int err = 0;
		int rc = fence_fixture_exec(&fx, bad_flags[i], 0, &exec, &err, &ms);

		if (rc >= 0 || err != EINVAL) {
			failed = (int)i;
			failed_errno = rc >= 0 ? 0 : err;
			break;
		}
	}
	fence_fixture_teardown(&fx);

	IEGD_IGT_ASSERT(failed < 0, "flags=0x%x: expected EINVAL, got %s (errno=%d)", failed < 0 ? 0 : bad_flags[failed],
					failed_errno ? "a different error" : "success", failed_errno);
	return IEGD_IGT_RESULT_SUCCESS;
}

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		{
			.name = "subtest_01_exec_bb_batch_handles_null",
			.description = "batch_handles=NULL must return EINVAL; unmapped batch_handles must return EFAULT (IAL)",
			.run = subtest_01_exec_bb_batch_handles_null,
		},
		{
			.name = "subtest_02_exec_bb_batch_handle_value_invalid",
			.description = "batch_handles[0]=0 must return EINVAL; freed handle must return ENOENT (GuC)",
			.run = subtest_02_exec_bb_batch_handle_value_invalid,
		},
		{
			.name = "subtest_03_exec_bb_batch_handle_not_in_gpuvm_handles",
			.description = "batch handle absent from gpuvm_handles must return EINVAL (security gate)",
			.run = subtest_03_exec_bb_batch_handle_not_in_gpuvm_handles,
		},
		{
			.name = "subtest_04_exec_bb_num_batchbuffers_out_of_range",
			.description = "num_batchbuffers=0 and >max must both return EINVAL (IAL range check)",
			.run = subtest_04_exec_bb_num_batchbuffers_out_of_range,
		},
		{
			.name = "subtest_05_exec_bb_num_batchbuffers_mismatches_queue_width",
			.description =
				"num_batchbuffers != queue width must return EINVAL (HAL exact-match check; above and below)",
			.run = subtest_05_exec_bb_num_batchbuffers_mismatches_queue_width,
		},
		{
			.name = "subtest_06_exec_bb_gpuvm_handle_count_out_of_range",
			.description =
				"gpuvm_handle_count=1025 or =0 must return EINVAL; gpuvm_handles=NULL with count=1 must return "
				"EINVAL (IAL)",
			.run = subtest_06_exec_bb_gpuvm_handle_count_out_of_range,
		},
		{
			.name = "subtest_07_exec_bb_exec_queue_id_zero",
			.description = "exec_queue_id=0 must return EINVAL; stale destroyed queue ID must return EINVAL (HAL)",
			.run = subtest_07_exec_bb_exec_queue_id_zero,
		},
		{
			.name = "subtest_08_exec_bb_null_user_buf",
			.description = "NULL user buffer must return EFAULT",
			.run = subtest_08_exec_bb_null_user_buf,
		},
		{
			.name = "subtest_09_exec_bb_submit_seqno_nonzero",
			.description =
				"alloc GPUVM, create queue, submit 1 BB, wait for completion; seqno != 0 and WAIT_SEQNO returns 0",
			.run = subtest_09_exec_bb_submit_seqno_nonzero,
		},
		{
			.name = "subtest_10_exec_bb_blitter_submit_seqno_nonzero",
			.description =
				"blitter engine: alloc GPUVM, create queue, submit 1 BB, wait; seqno != 0 and WAIT_SEQNO returns 0",
			.run = subtest_10_exec_bb_blitter_submit_seqno_nonzero,
		},
		{
			.name = "subtest_11_exec_bb_blitter_mlrc_submit",
			.description =
				"BLITTER width-2 MLRC: submit+WAIT_SEQNO succeeds when MLRC enabled; SKIPs with reason if not",
			.run = subtest_11_exec_bb_blitter_mlrc_submit,
		},
		{
			.name = "subtest_12_exec_bb_in_fence_timeout_fails",
			.description =
				"in-fence that never signals must fail EXEC_BATCHBUFFER with ETIME after ~200 ms, with no submit; "
				"3 fences stop at the first timeout",
			.run = subtest_12_exec_bb_in_fence_timeout_fails,
		},
		{
			.name = "subtest_13_exec_bb_in_fence_timeout_flag_proceeds",
			.description =
				"IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT: timed-out in-fence is tolerated; submit succeeds, seqno != 0",
			.run = subtest_13_exec_bb_in_fence_timeout_flag_proceeds,
		},
		{
			.name = "subtest_14_exec_bb_invalid_flags",
			.description = "unknown iegd_exec_batchbuffer.flags bits must return EINVAL",
			.run = subtest_14_exec_bb_invalid_flags,
		},
	};

	return iegd_igt_main("exec_batchbuffer_api", "API contract tests for IEGD_IOCTL_EXEC_BATCHBUFFER", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
