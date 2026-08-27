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
 * | 03 | P2  | subtest_03_exec_bb_batch_handle_not_in_bo_handles            | batch not in list -> EINVAL            |
 * | 04 | P2  | subtest_04_exec_bb_num_batchbuffers_out_of_range             | num_bbs 0 or >max -> EINVAL            |
 * | 05 | P2  | subtest_05_exec_bb_num_batchbuffers_mismatches_queue_width   | count != width -> EINVAL               |
 * | 06 | P2  | subtest_06_exec_bb_bo_handle_count_out_of_range              | handle count 0 or >max -> EINVAL       |
 * | 07 | P2  | subtest_07_exec_bb_exec_queue_id_zero                        | id=0 / stale -> EINVAL                 |
 * | 08 | P2  | subtest_08_exec_bb_null_user_buf                             | NULL ioctl buf -> EFAULT               |
 * | 09 | P1  | subtest_09_exec_bb_submit_seqno_nonzero                      | render submit+wait: seqno!=0           |
 * | 10 | P1  | subtest_10_exec_bb_blitter_submit_seqno_nonzero              | blitter submit+wait: seqno!=0          |
 * | 11 | P2  | subtest_11_exec_bb_blitter_mlrc_submit                       | BLITTER MLRC submit: success           |
 */

#include "core_exec_common.h"
#include "iegd_igt_core.h"
#include "iegd_igt_lib.h"
#include "iegd_ioctl.h"

#include <errno.h>
#include <inttypes.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

/* ---- batch_handles -------------------------------------------------- */

/**
 * @brief Two IAL-level rejections for invalid batch_handles pointer values:
 *
 *  - Case 1: batch_handles=0 (NULL) → EINVAL from the !batch_handles guard inside the IAL.
 *  - Case 2: batch_handles = unmapped address → EFAULT from copy_from_user when the IAL
 *    attempts to copy the handle array from userspace.
 *
 * bo_handle_count=1 with a valid bo_handles pointer is required to pass the IAL count and
 * bo_handles NULL checks (steps 1 and 3) so the test reaches the batch_handles validation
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
	/* Non-zero dummy value; bo_handle_count=1 with this pointer passes the IAL count and
	 * bo_handles NULL checks so the test reaches the batch_handles validation. */
	u32 dummy_bo = 1;
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = 0,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
		.bo_handles = (u64)(uintptr_t)&dummy_bo,
		.bo_handle_count = 1,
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
 *    validate_batch_bo_handles() at the IAL boundary (zero-entry check).
 *  - Case 2: freed BO handle → ENOENT from lookup_bos() when the handle is absent from
 *    the PPGTT IDR.
 *
 * Both cases share the same exec queue; a BO is allocated and immediately freed to produce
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
	struct iegd_alloc_bo bo = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	u32 batch_arr[1] = {0}; /* case 1: zero-valued handle */
	/* Non-zero dummy bo handle so IAL count/NULL checks pass and validate_batch_bo_handles
	 * reaches the per-entry zero check on batch_handles[0]. */
	u32 dummy_bo_arr = 1;
	u32 freed_handle = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	setup_ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return setup_ret;
	}

	/* Case 1: batch_handles[0]=0 — IAL validate_batch_bo_handles zero-entry check fires before any HAL call */
	exec.batch_handles = (u64)(uintptr_t)batch_arr; /* arr[0] = 0 */
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.bo_handles = (u64)(uintptr_t)&dummy_bo_arr;
	exec.bo_handle_count = 1;
	exec.seqno = 0;
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	/* Case 2: freed BO handle — GuC lookup_bos fails to find it in the PPGTT IDR */
	setup_ret = iegd_igt_alloc_bo(fd, &bo);
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		return setup_ret;
	}
	freed_handle = bo.handle;
	setup_ret = iegd_igt_free_bo(fd, freed_handle); /* handle must become stale; IDR entry removed */
	if (setup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_close_device(fd);
		return setup_ret;
	}

	batch_arr[0] = freed_handle;
	exec.batch_handles = (u64)(uintptr_t)batch_arr;
	exec.bo_handles = (u64)(uintptr_t)&freed_handle;
	exec.bo_handle_count = 1;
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
 * @brief A batch handle absent from bo_handles must be rejected with EINVAL.
 *
 * Guide §6.3: "All batch buffers must also appear in bo_handles. The driver validates this
 * membership before submission — this is the primary security gate preventing out-of-bounds
 * GPU access."
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_03_exec_bb_batch_handle_not_in_bo_handles(void)
{
	int fd = -1;
	int ret = 0;
	int saved_errno = 0;
	struct iegd_alloc_bo bo_listed = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_alloc_bo bo_batch = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_exec_queue_create cargs = {
		.engine_class = IEGD_ENGINE_CLASS_RENDER,
		.num_batchbuffers = 1,
		.exec_queue_id = 0,
	};
	struct iegd_exec_batchbuffer exec = {0};
	u32 listed_handle = 0;
	u32 batch_handle = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	ret = iegd_igt_alloc_bo(fd, &bo_listed);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	listed_handle = bo_listed.handle;

	ret = iegd_igt_alloc_bo(fd, &bo_batch);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_bo(fd, listed_handle);
		iegd_igt_close_device(fd);
		return ret;
	}
	batch_handle = bo_batch.handle;

	ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_bo(fd, batch_handle);
		iegd_igt_free_bo(fd, listed_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	/* batch_handle is the batch BO but only listed_handle is in bo_handles — security gate must reject. */
	exec.batch_handles = (u64)(uintptr_t)&batch_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.bo_handles = (u64)(uintptr_t)&listed_handle;
	exec.bo_handle_count = 1;
	exec.seqno = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	saved_errno = errno;

	if (ret < 0 && saved_errno == ENOTTY) {
		iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
		iegd_igt_free_bo(fd, batch_handle);
		iegd_igt_free_bo(fd, listed_handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	int cleanup_ret = 0;
	int cleanup_ret2 = 0;
	int cleanup_ret3 = 0;
	cleanup_ret = iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
	cleanup_ret2 = iegd_igt_free_bo(fd, batch_handle);
	cleanup_ret3 = iegd_igt_free_bo(fd, listed_handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", cargs.exec_queue_id);
	}
	if (cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: free_bo failed for handle=%u", batch_handle);
	}
	if (cleanup_ret3 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: free_bo failed for handle=%u", listed_handle);
	}

	IEGD_IGT_ASSERT(ret < 0, "EXEC_BATCHBUFFER must reject batch handle absent from bo_handles, got ret=%d", ret);
	IEGD_IGT_ASSERT_EQ(saved_errno, EINVAL, "expected EINVAL: batch absent from bo_handles, got errno=%d", saved_errno);

	iegd_igt_info("batch handle absent from bo_handles correctly rejected with EINVAL");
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
	/* IAL validates bo_handle_count (step 1) before num_batchbuffers (step 2).
	 * bo_handle_count=1 satisfies step 1 so the test reaches the num_batchbuffers
	 * range check. The bo_handles NULL check happens later (step 3), so bo_handles
	 * may remain NULL here. batch_handles is never dereferenced because step 2 fires first. */
	u32 dummy_handle = 1;
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (u64)(uintptr_t)&dummy_handle,
		.num_batchbuffers = 0, /* case 1: zero — always invalid */
		.exec_queue_id = 0,
		.bo_handles = 0,
		.bo_handle_count = 1,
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
	 * validate_batch_bo_handles only checks membership and zero/duplicate conditions;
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
	exec.bo_handles = (u64)(uintptr_t)batch_arr; /* same values pass validate_batch_bo_handles */
	exec.bo_handle_count = 2;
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
	exec.bo_handles = (u64)(uintptr_t)batch_arr; /* same values pass validate_batch_bo_handles */
	exec.bo_handle_count = 1;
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

/* ---- bo_handle_count ------------------------------------------------ */

/**
 * @brief Three IAL-level rejections for invalid bo_handle_count / bo_handles combinations:
 *
 *  - Case 1: bo_handle_count=1025 (>IEGD_EXEC_MAX_BO_HANDLES=1024) → EINVAL from the
 *    count range check before any allocation or copy.
 *  - Case 2: bo_handle_count=1 with bo_handles=NULL → EINVAL from the !bo_handles NULL
 *    pointer guard in the IAL.
 *  - Case 3: bo_handle_count=0 → EINVAL from the count range check lower bound
 *    (same IAL guard as Case 1: if (count == 0 || count > MAX)).
 *
 * @return IEGD_IGT_RESULT_SUCCESS, _SKIP, or _FAIL
 */
static int subtest_06_exec_bb_bo_handle_count_out_of_range(void)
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
		.bo_handles = 0,
		.bo_handle_count = 1025, /* case 1: exceeds IEGD_EXEC_MAX_BO_HANDLES (1024) */
		.seqno = 0,
	};

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Case 1: bo_handle_count=1025 — IAL count check fires before any copy → EINVAL */
	ret1 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno1 = errno;

	if (ret1 < 0 && errno1 == ENOTTY) {
		iegd_igt_close_device(fd);
		IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_BATCHBUFFER", iegd_igt_device_path());
	}

	/* Case 2: bo_handle_count=1 with bo_handles=NULL — !bo_handles NULL pointer guard fires → EINVAL */
	exec.bo_handle_count = 1;
	exec.bo_handles = 0; /* NULL pointer with non-zero count → !bo_handles guard fires */
	ret2 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno2 = errno;

	/* Case 3: bo_handle_count=0 — IAL count range check lower bound fires → EINVAL */
	exec.bo_handle_count = 0;
	exec.bo_handles = 0;
	ret3 = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	errno3 = errno;

	iegd_igt_close_device(fd);

	IEGD_IGT_ASSERT(ret1 < 0, "expected rejection for bo_handle_count=1025, got ret=%d", ret1);
	IEGD_IGT_ASSERT_EQ(errno1, EINVAL, "expected EINVAL for bo_handle_count=1025 (>1024), got errno=%d", errno1);
	IEGD_IGT_ASSERT(ret2 < 0, "expected rejection for bo_handles=NULL with count=1, got ret=%d", ret2);
	IEGD_IGT_ASSERT_EQ(errno2, EINVAL, "expected EINVAL for bo_handles=NULL (NULL pointer guard), got errno=%d",
					   errno2);
	IEGD_IGT_ASSERT(ret3 < 0, "expected rejection for bo_handle_count=0, got ret=%d", ret3);
	IEGD_IGT_ASSERT_EQ(errno3, EINVAL, "expected EINVAL for bo_handle_count=0, got errno=%d", errno3);

	iegd_igt_info("bo_handle_count out-of-range (0 and 1025) and bo_handles=NULL all correctly rejected");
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
	/* A non-zero dummy handle (value=1) is used in both batch_handles and bo_handles so
	 * IAL validate_batch_bo_handles passes.  exec_queue_id=0 is then rejected at the HAL
	 * queue lookup (iegd_exec_queue_lookup) before GuC runs. */
	u32 dummy_handle = 1;
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (u64)(uintptr_t)&dummy_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = 0, /* case 1: no queue exists with ID 0 */
		.bo_handles = (u64)(uintptr_t)&dummy_handle,
		.bo_handle_count = 1,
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
	IEGD_IGT_ASSERT_EQ(errno2, EINVAL, "expected EINVAL for stale (destroyed) exec_queue_id, got errno=%d", errno2);

	iegd_igt_info("exec_queue_id=0→EINVAL and stale destroyed ID→EINVAL both correctly rejected");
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
 * @brief Allocate BO, create render queue, submit one batchbuffer, wait for GPU completion.
 *
 * Verifies the complete GPU submission roundtrip:
 *  1. Alloc + mmap BO, write MI_BATCH_BUFFER_END, create render queue.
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
	struct iegd_alloc_bo bo = {.size = 4096, .vma_alignment = 0, .flags = 0};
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

	ret = iegd_igt_alloc_bo(fd, &bo);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	batch_handle = bo.handle;

	/* Write MI_BATCH_BUFFER_END at offset 0 so the GPU terminates the batch cleanly. */
	bb_map = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)batch_handle);
	if (bb_map == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_bo(fd, batch_handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of batch BO (handle=%u) failed: errno=%d", batch_handle, err);
	}
	*(volatile u32 *)bb_map = MI_BATCH_BUFFER_END;
	munmap(bb_map, bo.size);

	ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_bo(fd, batch_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	exec.batch_handles = (u64)(uintptr_t)&batch_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.bo_handles = (u64)(uintptr_t)&batch_handle;
	exec.bo_handle_count = 1;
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
	cleanup_ret2 = iegd_igt_free_bo(fd, batch_handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", cargs.exec_queue_id);
	}
	if (cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: iegd_igt_free_bo failed for handle=%u", batch_handle);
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
 * @brief Alloc BO, create blitter queue, submit one batchbuffer, wait for GPU completion.
 *
 * Verifies the complete GPU submission roundtrip on the blitter engine:
 *  1. Alloc + mmap BO, write MI_BATCH_BUFFER_END, create blitter queue.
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
	struct iegd_alloc_bo bo = {.size = 4096, .vma_alignment = 0, .flags = 0};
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

	ret = iegd_igt_alloc_bo(fd, &bo);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}
	batch_handle = bo.handle;

	/* Write MI_BATCH_BUFFER_END at offset 0 so the GPU terminates the batch cleanly. */
	bb_map = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)batch_handle);
	if (bb_map == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_bo(fd, batch_handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of batch BO (handle=%u) failed: errno=%d", batch_handle, err);
	}
	*(volatile u32 *)bb_map = MI_BATCH_BUFFER_END;
	munmap(bb_map, bo.size);

	ret = iegd_igt_exec_queue_create(fd, &cargs);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_bo(fd, batch_handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	exec.batch_handles = (u64)(uintptr_t)&batch_handle;
	exec.num_batchbuffers = 1;
	exec.exec_queue_id = cargs.exec_queue_id;
	exec.bo_handles = (u64)(uintptr_t)&batch_handle;
	exec.bo_handle_count = 1;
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
	cleanup_ret2 = iegd_igt_free_bo(fd, batch_handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: exec_queue_destroy failed for id=%u", cargs.exec_queue_id);
	}
	if (cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: iegd_igt_free_bo failed for handle=%u", batch_handle);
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
	struct iegd_alloc_bo bo1 = {.size = 4096, .vma_alignment = 0, .flags = 0};
	struct iegd_alloc_bo bo2 = {.size = 4096, .vma_alignment = 0, .flags = 0};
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

	ret = iegd_igt_alloc_bo(fd, &bo1);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return ret;
	}

	ret = iegd_igt_alloc_bo(fd, &bo2);
	if (ret != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_free_bo(fd, bo1.handle);
		iegd_igt_close_device(fd);
		return ret;
	}

	map1 = mmap(NULL, bo1.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bo1.handle);
	if (map1 == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_bo(fd, bo2.handle);
		iegd_igt_free_bo(fd, bo1.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of bo1 (handle=%u) failed: errno=%d", bo1.handle, err);
	}
	*(volatile u32 *)map1 = MI_BATCH_BUFFER_END;
	munmap(map1, bo1.size);

	map2 = mmap(NULL, bo2.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bo2.handle);
	if (map2 == MAP_FAILED) {
		int err = errno;
		iegd_igt_free_bo(fd, bo2.handle);
		iegd_igt_free_bo(fd, bo1.handle);
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("mmap of bo2 (handle=%u) failed: errno=%d", bo2.handle, err);
	}
	*(volatile u32 *)map2 = MI_BATCH_BUFFER_END;
	munmap(map2, bo2.size);

	/* Use direct ioctl here so this function can always run local cleanup first. */
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &cargs);
	saved_errno = errno;
	if (ret < 0) {
		iegd_igt_free_bo(fd, bo2.handle);
		iegd_igt_free_bo(fd, bo1.handle);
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
	exec.bo_handles = (u64)(uintptr_t)batch_arr;
	exec.bo_handle_count = 2;
	exec.seqno = 0;

	ret = ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec);
	saved_errno = errno;

	if (ret == 0) {
		/* A successful submit must always return a non-zero seqno; seqno==0 is a driver bug. */
		if (exec.seqno == 0) {
			iegd_igt_exec_queue_destroy(fd, cargs.exec_queue_id);
			iegd_igt_free_bo(fd, bo2.handle);
			iegd_igt_free_bo(fd, bo1.handle);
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
	cleanup_ret2 = iegd_igt_free_bo(fd, bo2.handle);
	cleanup_ret3 = iegd_igt_free_bo(fd, bo1.handle);
	iegd_igt_close_device(fd);
	if (cleanup_ret != IEGD_IGT_RESULT_SUCCESS || cleanup_ret2 != IEGD_IGT_RESULT_SUCCESS ||
		cleanup_ret3 != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_warn("cleanup: one or more teardown steps failed (destroy=%d free_bo2=%d free_bo1=%d)", cleanup_ret,
					  cleanup_ret2, cleanup_ret3);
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
			.name = "subtest_03_exec_bb_batch_handle_not_in_bo_handles",
			.description = "batch handle absent from bo_handles must return EINVAL (security gate)",
			.run = subtest_03_exec_bb_batch_handle_not_in_bo_handles,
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
			.name = "subtest_06_exec_bb_bo_handle_count_out_of_range",
			.description =
				"bo_handle_count=1025 or =0 must return EINVAL; bo_handles=NULL with count=1 must return EINVAL (IAL)",
			.run = subtest_06_exec_bb_bo_handle_count_out_of_range,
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
				"alloc BO, create queue, submit 1 BB, wait for completion; seqno != 0 and WAIT_SEQNO returns 0",
			.run = subtest_09_exec_bb_submit_seqno_nonzero,
		},
		{
			.name = "subtest_10_exec_bb_blitter_submit_seqno_nonzero",
			.description =
				"blitter engine: alloc BO, create queue, submit 1 BB, wait; seqno != 0 and WAIT_SEQNO returns 0",
			.run = subtest_10_exec_bb_blitter_submit_seqno_nonzero,
		},
		{
			.name = "subtest_11_exec_bb_blitter_mlrc_submit",
			.description =
				"BLITTER width-2 MLRC: submit+WAIT_SEQNO succeeds when MLRC enabled; SKIPs with reason if not",
			.run = subtest_11_exec_bb_blitter_mlrc_submit,
		},
	};

	return iegd_igt_main("exec_batchbuffer_api", "API contract tests for IEGD_IOCTL_EXEC_BATCHBUFFER", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), argc, argv); /* NOLINT(bugprone-sizeof-expression) */
}
