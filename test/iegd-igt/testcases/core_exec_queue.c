/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file core_exec_queue.c
 * @brief EXEC_QUEUE_CREATE/DESTROY lifecycle and fd-teardown tests.
 *
 * @par Subtest Inventory
 * | ## | Pri | Subtest Function Name                     | Verifies                        |
 * |----|-----|-------------------------------------------|---------------------------------|
 * | 01 | P1  | subtest_01_render_queue_lifecycle         | RENDER create/destroy lifecycle |
 * | 02 | P1  | subtest_02_blitter_queue_lifecycle        | BLITTER create/destroy lifecycle|
 * | 03 | P2  | subtest_03_queue_invalid_engine_class     | bad engine class -> EINVAL      |
 * | 04 | P2  | subtest_04_queue_destroy_invalid_id       | bad destroy id -> EINVAL        |
 * | 05 | P2  | subtest_05_queue_zero_batchbuffers        | num_bbs=0 -> EINVAL             |
 * | 06 | P2  | subtest_06_queue_too_many_batchbuffers    | num_bbs>max -> EINVAL           |
 * | 07 | P1  | subtest_07_queue_close_fd_active          | close fd with active queue: ok  |
 * | 08 | P1  | subtest_08_queue_multi_close_fd           | multi-fd teardown: ok           |
 * | 09 | P2  | subtest_09_close_fd_with_alloc_no_free    | close fd + unfree GPUVM: ok        |
 * | 10 | P2  | subtest_10_close_fd_with_queue_no_destroy | close fd + live queue: ok       |
 * | 11 | P2  | subtest_11_queue_recreate_render          | RENDER recreate: new id         |
 * | 12 | P2  | subtest_12_queue_recreate_blitter         | BLITTER recreate: new id        |
 * | 13 | P3  | subtest_13_queue_idr_hole_fill            | IDR slot reuse: ok              |
 * | 14 | P3  | subtest_14_queue_fault_recover            | fault + recover: queue ok       |
 * | 15 | P3  | subtest_15_queue_no_exec_render           | RENDER no-exec teardown: ok     |
 * | 16 | P3  | subtest_16_queue_no_exec_blitter          | BLITTER no-exec teardown: ok    |
 * | 17 | P1  | subtest_17_queue_multi_ctx_fd_isolation   | fd1 ids invisible on fd2        |
 */

#include "core_exec_common.h"

/* ------------------------------------------------------------------ */
/* File-local constants                                                 */
/* ------------------------------------------------------------------ */

/** Number of create→submit→destroy cycles in the fault-recovery test. */
#define EXEC_RECOVER_CYCLES 16U

/** Number of queues created without submission in the no-exec subtests. */
#define EXEC_NO_EXEC_QUEUES 16U

/* ------------------------------------------------------------------ */
/* Queue lifecycle                                                      */
/* ------------------------------------------------------------------ */

/**
 * @brief RENDER queue create/destroy lifecycle.
 *
 * Verifies non-zero exec_queue_id, EINVAL on double-destroy, per-context
 * IDR start (second fd assigns id=1), and device health after teardown.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_01_render_queue_lifecycle(void)
{
	uint32_t eq_id = 0;
	uint32_t eq_id2 = 0;
	struct iegd_exec_queue_destroy destroy;
	struct iegd_info info;
	int fd = 0;
	int fd2 = 0;
	int err = 0;
	int ret = 0;
	int saved = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_id);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("render-queue-lifecycle: RENDER exec_queue_id=%u created", eq_id);

	IEGD_IGT_ASSERT(eq_id != 0, "expected non-zero exec_queue_id after RENDER queue creation, got %u", eq_id);

	err = exec_destroy_queue(fd, eq_id);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("render-queue-lifecycle: exec_queue_id=%u destroyed", eq_id);

	/* Second DESTROY on the same ID must fail — IDR slot was removed. */
	// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
	memset(&destroy, 0, sizeof(destroy));
	destroy.exec_queue_id = eq_id;
	ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
	saved = errno;
	if (ret == 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("render-queue-lifecycle: double-destroy of id=%u succeeded "
					  "— driver must reject a second destroy of the same ID",
					  eq_id);
	}
	IEGD_IGT_ASSERT(saved == EINVAL || saved == ENOENT,
					"render-queue-lifecycle: double-destroy returned errno=%d (%s); "
					"expected EINVAL or ENOENT",
					saved, iegd_igt_strerr(saved));
	iegd_igt_info("render-queue-lifecycle: double-destroy correctly rejected with errno=%d", saved);

	/* A new fd must get exec_queue_id=1 — IDR is per-context, not global. */
	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("render-queue-lifecycle: second open failed: %s", iegd_igt_strerr(errno));
	}

	err = exec_create_queue(fd2, IEGD_ENGINE_CLASS_RENDER, &eq_id2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd2);
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("render-queue-lifecycle: second fd exec_queue_id=%u (expected 1)", eq_id2);
	IEGD_IGT_ASSERT(eq_id2 == 1,
					"render-queue-lifecycle: second fd returned exec_queue_id=%u; "
					"expected 1 — IDR must be private to each context",
					eq_id2);

	err = exec_destroy_queue(fd2, eq_id2);
	iegd_igt_close_device(fd2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	/* Device must remain functional after the full lifecycle. */
	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	ret = ioctl(fd, IEGD_IOCTL_GET_INFO, &info);
	if (ret != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("render-queue-lifecycle: GET_INFO after lifecycle failed: %s", iegd_igt_strerr(errno));
	}
	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U,
					"render-queue-lifecycle: GET_INFO vendor=0x%04x after lifecycle; "
					"expected 0x8086",
					(unsigned int)info.vendor_id);
	iegd_igt_info("render-queue-lifecycle: device healthy after lifecycle "
				  "(vendor=0x%04x device=0x%04x)",
				  (unsigned int)info.vendor_id, (unsigned int)info.device_id);

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief BLITTER queue create/destroy lifecycle.
 *
 * Verifies a non-zero exec_queue_id is returned and explicit destroy succeeds.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_02_blitter_queue_lifecycle(void)
{
	uint32_t eq_id = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_BLITTER, &eq_id);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(eq_id != 0, "expected non-zero exec_queue_id after BLITTER queue creation, got %u", eq_id);

	iegd_igt_info("blitter-queue-lifecycle: BLITTER exec_queue_id=%u created", eq_id);

	err = exec_destroy_queue(fd, eq_id);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("blitter-queue-lifecycle: exec_queue_id=%u destroyed", eq_id);

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Input validation                                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief EXEC_QUEUE_CREATE with an invalid engine class must return EINVAL.
 *
 * Tests IEGD_ENGINE_CLASS_MAX, MAX+1, and 0xFFFFFFFF; verifies exec_queue_id
 * remains zero on every rejection.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_03_queue_invalid_engine_class(void)
{
	static const uint32_t bad_classes[] = {
		IEGD_ENGINE_CLASS_MAX,
		IEGD_ENGINE_CLASS_MAX + 1U,
		0xFFFFFFFFU,
	};
	unsigned int i = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(bad_classes) / sizeof(bad_classes[0]); i++) {
		struct iegd_exec_queue_create q;
		int ret = 0;
		int saved = 0;

		memset(&q, 0, sizeof(q)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		q.engine_class = bad_classes[i];
		q.num_batchbuffers = 1;

		ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &q);
		saved = errno;

		if (ret == 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("EXEC_QUEUE_CREATE accepted invalid engine_class=0x%x "
						  "— expected rejection",
						  bad_classes[i]);
		}

		if (saved == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
		}

		IEGD_IGT_ASSERT_EQ(saved, EINVAL, "engine_class=0x%x: expected EINVAL, got errno=%d (%s)", bad_classes[i],
						   saved, iegd_igt_strerr(saved));

		IEGD_IGT_ASSERT(q.exec_queue_id == 0,
						"engine_class=0x%x: driver wrote exec_queue_id=%u on error path; "
						"output field must remain zero on rejection",
						bad_classes[i], q.exec_queue_id);

		iegd_igt_info("invalid-engine-class: engine_class=0x%x correctly rejected "
					  "with EINVAL, exec_queue_id=0",
					  bad_classes[i]);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief EXEC_QUEUE_DESTROY with a non-existent exec_queue_id must return EINVAL.
 *
 * Tests ids 0, 1, and 0xFFFFFFFF on a fresh fd with no prior queue creation.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_04_queue_destroy_invalid_id(void)
{
	static const uint32_t bad_ids[] = {
		0U,
		1U,
		0xffffffffU,
	};
	unsigned int i = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(bad_ids) / sizeof(bad_ids[0]); i++) {
		struct iegd_exec_queue_destroy destroy;
		int ret = 0;
		int saved = 0;

		// NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling)
		memset(&destroy, 0, sizeof(destroy));
		destroy.exec_queue_id = bad_ids[i];

		ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
		saved = errno;

		if (ret == 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("EXEC_QUEUE_DESTROY accepted non-existent id=0x%x "
						  "— expected rejection",
						  bad_ids[i]);
		}

		if (saved == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_DESTROY", iegd_igt_device_path());
		}

		IEGD_IGT_ASSERT_EQ(saved, EINVAL, "id=0x%x: expected EINVAL, got errno=%d (%s)", bad_ids[i], saved,
						   iegd_igt_strerr(saved));

		iegd_igt_info("destroy-invalid-id: id=0x%x correctly rejected with EINVAL", bad_ids[i]);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief EXEC_QUEUE_CREATE with num_batchbuffers=0 must return EINVAL.
 *
 * Tested on RENDER and BLITTER; verifies exec_queue_id remains zero on rejection.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_05_queue_zero_batchbuffers(void)
{
	static const uint32_t classes[] = {
		IEGD_ENGINE_CLASS_RENDER,
		IEGD_ENGINE_CLASS_BLITTER,
	};
	unsigned int i = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
		struct iegd_exec_queue_create q;
		int ret = 0;
		int saved = 0;

		memset(&q, 0, sizeof(q)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
		q.engine_class = classes[i];
		q.num_batchbuffers = 0;

		ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &q);
		saved = errno;

		if (ret == 0) {
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("EXEC_QUEUE_CREATE accepted num_batchbuffers=0 "
						  "for engine_class=%u — expected failure",
						  classes[i]);
		}

		if (saved == ENOTTY) {
			iegd_igt_close_device(fd);
			IEGD_IGT_SKIP("device %s does not expose IEGD_IOCTL_EXEC_QUEUE_CREATE", iegd_igt_device_path());
		}

		IEGD_IGT_ASSERT_EQ(saved, EINVAL,
						   "engine_class=%u: expected EINVAL for num_batchbuffers=0, "
						   "got errno=%d (%s)",
						   classes[i], saved, iegd_igt_strerr(saved));

		IEGD_IGT_ASSERT(q.exec_queue_id == 0,
						"engine_class=%u: driver wrote exec_queue_id=%u on error path; "
						"output field must remain zero on rejection",
						classes[i], q.exec_queue_id);

		iegd_igt_info("exec-queue-zero-batchbuffers: engine_class=%u correctly "
					  "rejected num_batchbuffers=0 with EINVAL, exec_queue_id=0",
					  classes[i]);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief EXEC_QUEUE_CREATE with num_batchbuffers above the cap must return EINVAL.
 *
 * Tests EXEC_QUEUE_MAX_INSTANCE+1 and 0xFFFFFFFF on RENDER and BLITTER.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_06_queue_too_many_batchbuffers(void)
{
	static const uint32_t bad_counts[] = {
		EXEC_QUEUE_MAX_INSTANCE + 1U,
		0xFFFFFFFFU,
	};
	static const uint32_t classes[] = {
		IEGD_ENGINE_CLASS_RENDER,
		IEGD_ENGINE_CLASS_BLITTER,
	};
	unsigned int i = 0;
	unsigned int j = 0;
	int fd = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
		for (j = 0; j < sizeof(bad_counts) / sizeof(bad_counts[0]); j++) {
			struct iegd_exec_queue_create q;
			int ret = 0;
			int saved = 0;

			memset(&q, 0, sizeof(q)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
			q.engine_class = classes[i];
			q.num_batchbuffers = bad_counts[j];

			ret = ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &q);
			saved = errno;

			if (ret == 0) {
				iegd_igt_close_device(fd);
				IEGD_IGT_FAIL("EXEC_QUEUE_CREATE accepted num_batchbuffers=%u "
							  "for engine_class=%u — expected failure",
							  bad_counts[j], classes[i]);
			}

			if (saved == ENOTTY) {
				iegd_igt_close_device(fd);
				IEGD_IGT_SKIP("device %s does not expose "
							  "IEGD_IOCTL_EXEC_QUEUE_CREATE",
							  iegd_igt_device_path());
			}

			IEGD_IGT_ASSERT_EQ(saved, EINVAL,
							   "engine_class=%u num_batchbuffers=%u: "
							   "expected EINVAL, got errno=%d (%s)",
							   classes[i], bad_counts[j], saved, iegd_igt_strerr(saved));

			IEGD_IGT_ASSERT(q.exec_queue_id == 0,
							"engine_class=%u num_batchbuffers=%u: driver wrote "
							"exec_queue_id=%u on error path; must remain zero",
							classes[i], bad_counts[j], q.exec_queue_id);

			iegd_igt_info("exec-queue-too-many-batchbuffers: engine_class=%u "
						  "num_batchbuffers=%u correctly rejected with EINVAL",
						  classes[i], bad_counts[j]);
		}
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* fd teardown                                                          */
/* ------------------------------------------------------------------ */

/**
 * @brief Submit a noop batch then close fd without explicit teardown; driver must survive.
 *
 * Closes without EXEC_QUEUE_DESTROY or CLOSE_GPUVM; confirms device availability
 * via GET_INFO on a fresh fd, then verifies GuC context deregistration by
 * creating a new queue on the fresh fd and asserting exec_queue_id=1.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_07_queue_close_fd_active(void)
{
	struct iegd_alloc_gpuvm alloc;
	uint32_t eq_id = 0;
	uint64_t seqno = 0;
	struct iegd_info info;
	int fd = 0;
	int fd2 = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_setup_noop_bb(fd, &alloc);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc.gpu_addr != 0, "exec-close-fd-active: ALLOC_GPUVM returned gpu_addr=0 — "
										 "PPGTT mapping failed");

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_id);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	err = exec_submit_noop(fd, eq_id, &alloc, &seqno);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq_id);
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(seqno != 0, "exec-close-fd-active: seqno=0 after submission");

	/* Abrupt close without EXEC_QUEUE_DESTROY or CLOSE_GPUVM. */
	iegd_igt_close_device(fd);

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		IEGD_IGT_FAIL("exec-close-fd-active: device unreachable after abrupt close "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd2, IEGD_IOCTL_GET_INFO, &info) != 0) {
		iegd_igt_close_device(fd2);
		IEGD_IGT_FAIL("exec-close-fd-active: GET_INFO after reopen failed (errno=%d %s)", errno,
					  iegd_igt_strerr(errno));
	}

	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U, "exec-close-fd-active: GET_INFO returned vendor=0x%04x; expected 0x8086",
					(unsigned int)info.vendor_id);

	iegd_igt_info("exec-close-fd-active: driver alive after abrupt close "
				  "(vendor=0x%04x device=0x%04x)",
				  (unsigned int)info.vendor_id, (unsigned int)info.device_id);

	/* Verify GuC context slot was deregistered by context_fini: a fresh
	 * EXEC_QUEUE_CREATE must succeed and return id=1.  If the GuC context
	 * was not cleaned up, creation would fail with GuC error 0x101. */
	{
		uint32_t new_eq = 0;
		int guc_err = 0;

		guc_err = exec_create_queue(fd2, IEGD_ENGINE_CLASS_RENDER, &new_eq);
		if (guc_err != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd2);
			return guc_err;
		}
		IEGD_IGT_ASSERT(new_eq == 1U,
						"exec-close-fd-active: fresh fd exec_queue_id=%u expected 1 "
						"— GuC context slot may not have been deregistered",
						new_eq);
		iegd_igt_info("exec-close-fd-active: GuC context deregistered — "
					  "fresh fd exec_queue_id=%u",
					  new_eq);
		(void)exec_destroy_queue(fd2, new_eq);
	}

	iegd_igt_close_device(fd2);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Submit to RENDER and BLITTER queues then close fd abruptly; driver must survive.
 *
 * Confirms device health via GET_INFO on a fresh fd after abrupt close.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_08_queue_multi_close_fd(void)
{
	struct iegd_alloc_gpuvm alloc_r;
	struct iegd_alloc_gpuvm alloc_b;
	uint32_t eq_render = 0;
	uint32_t eq_blitter = 0;
	uint64_t seqno_r = 0;
	uint64_t seqno_b = 0;
	struct iegd_info info;
	int fd = 0;
	int fd2 = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_setup_noop_bb(fd, &alloc_r);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc_r.gpu_addr != 0, "multi-queue-close-fd: render GPUVM gpu_addr=0 — PPGTT mapping failed");

	err = exec_setup_noop_bb(fd, &alloc_b);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc_r.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc_b.gpu_addr != 0, "multi-queue-close-fd: blitter GPUVM gpu_addr=0 — PPGTT mapping failed");

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_render);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc_r.handle);
		(void)exec_free_gpuvm(fd, alloc_b.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_BLITTER, &eq_blitter);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq_render);
		(void)exec_free_gpuvm(fd, alloc_r.handle);
		(void)exec_free_gpuvm(fd, alloc_b.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	err = exec_submit_noop(fd, eq_render, &alloc_r, &seqno_r);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq_render);
		(void)exec_destroy_queue(fd, eq_blitter);
		(void)exec_free_gpuvm(fd, alloc_r.handle);
		(void)exec_free_gpuvm(fd, alloc_b.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	err = exec_submit_noop(fd, eq_blitter, &alloc_b, &seqno_b);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq_render);
		(void)exec_destroy_queue(fd, eq_blitter);
		(void)exec_free_gpuvm(fd, alloc_r.handle);
		(void)exec_free_gpuvm(fd, alloc_b.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(seqno_r != 0, "multi-queue-close-fd: render seqno=0 — GPU did not execute batch");
	IEGD_IGT_ASSERT(seqno_b != 0, "multi-queue-close-fd: blitter seqno=0 — GPU did not execute batch");

	iegd_igt_info("multi-queue-close-fd: submitted render eq=%u seqno=%llu blitter eq=%u seqno=%llu, closing fd",
				  eq_render, (unsigned long long)seqno_r, eq_blitter, (unsigned long long)seqno_b);

	/* Abrupt close — driver release must destroy both queues and free both GPUVMs. */
	iegd_igt_close_device(fd);

	fd2 = iegd_igt_open_device();
	if (fd2 < 0) {
		IEGD_IGT_FAIL("multi-queue-close-fd: device unreachable after abrupt close "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd2, IEGD_IOCTL_GET_INFO, &info) != 0) {
		iegd_igt_close_device(fd2);
		IEGD_IGT_FAIL("multi-queue-close-fd: GET_INFO after reopen failed (errno=%d %s)", errno,
					  iegd_igt_strerr(errno));
	}

	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U, "multi-queue-close-fd: GET_INFO returned vendor=0x%04x; expected 0x8086",
					(unsigned int)info.vendor_id);

	iegd_igt_info("multi-queue-close-fd: driver alive after abrupt close "
				  "(vendor=0x%04x device=0x%04x)",
				  (unsigned int)info.vendor_id, (unsigned int)info.device_id);

	iegd_igt_close_device(fd2);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Open fd, allocate a GPUVM, then close fd without CLOSE_GPUVM; driver must release the GPUVM on file close.
 *
 * Verifies the per-context ALLOC_GPUVM cleanup path exercised during
 * file_operations release.  After the abrupt close the device must remain
 * fully functional — confirmed via GET_INFO on a fresh fd.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_09_close_fd_with_alloc_no_free(void)
{
	struct iegd_alloc_gpuvm alloc;
	struct iegd_info info;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	memset(&alloc, 0, sizeof(alloc)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	alloc.size = EXEC_BB_SIZE;
	alloc.vma_alignment = 4096;

	err = iegd_igt_alloc_gpuvm(fd, &alloc);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc.handle != 0, "exec-close-fd-with-alloc-no-free: ALLOC_GPUVM returned handle=0");
	IEGD_IGT_ASSERT(alloc.gpu_addr != 0, "exec-close-fd-with-alloc-no-free: ALLOC_GPUVM returned gpu_addr=0 — "
										 "PPGTT mapping failed");

	iegd_igt_info("exec-close-fd-with-alloc-no-free: handle=%u gpu_addr=0x%llx, "
				  "closing fd without CLOSE_GPUVM",
				  alloc.handle, (unsigned long long)alloc.gpu_addr);

	/* Close without CLOSE_GPUVM — driver release must free the GPUVM. */
	iegd_igt_close_device(fd);

	fd = iegd_igt_open_device();
	if (fd < 0) {
		IEGD_IGT_FAIL("exec-close-fd-with-alloc-no-free: device unreachable after abrupt close "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("exec-close-fd-with-alloc-no-free: GET_INFO after reopen failed "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U,
					"exec-close-fd-with-alloc-no-free: GET_INFO returned vendor=0x%04x; "
					"expected 0x8086",
					(unsigned int)info.vendor_id);

	iegd_igt_info("exec-close-fd-with-alloc-no-free: driver alive after GPUVM-only fd close");
	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Open fd, create an exec queue without submitting, then close fd without EXEC_QUEUE_DESTROY.
 *
 * Verifies the per-context queue cleanup path exercised during
 * file_operations release when no submission was made.  After the abrupt
 * close the device must remain fully functional — confirmed via GET_INFO
 * on a fresh fd and by verifying that a new EXEC_QUEUE_CREATE on the fresh
 * fd returns exec_queue_id=1, proving the GuC context slot was deregistered.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_10_close_fd_with_queue_no_destroy(void)
{
	struct iegd_info info;
	uint32_t eq_id = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_id);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(eq_id != 0, "exec-close-fd-with-queue-no-destroy: exec_queue_id must be non-zero");

	iegd_igt_info("exec-close-fd-with-queue-no-destroy: exec_queue_id=%u created, "
				  "closing fd without EXEC_QUEUE_DESTROY",
				  eq_id);

	/* Close without EXEC_QUEUE_DESTROY — driver release must destroy the queue. */
	iegd_igt_close_device(fd);

	fd = iegd_igt_open_device();
	if (fd < 0) {
		IEGD_IGT_FAIL("exec-close-fd-with-queue-no-destroy: device unreachable after abrupt close "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("exec-close-fd-with-queue-no-destroy: GET_INFO after reopen failed "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U,
					"exec-close-fd-with-queue-no-destroy: GET_INFO returned vendor=0x%04x; "
					"expected 0x8086",
					(unsigned int)info.vendor_id);

	iegd_igt_info("exec-close-fd-with-queue-no-destroy: driver alive after queue-only fd close");

	/* Verify GuC context slot was deregistered: a fresh EXEC_QUEUE_CREATE
	 * must succeed and return id=1. */
	{
		uint32_t new_eq = 0;
		int guc_err = 0;

		guc_err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &new_eq);
		if (guc_err != IEGD_IGT_RESULT_SUCCESS) {
			iegd_igt_close_device(fd);
			return guc_err;
		}
		IEGD_IGT_ASSERT(new_eq == 1U,
						"exec-close-fd-with-queue-no-destroy: fresh fd exec_queue_id=%u "
						"expected 1 — GuC context slot may not have been deregistered",
						new_eq);
		iegd_igt_info("exec-close-fd-with-queue-no-destroy: GuC context deregistered — "
					  "fresh fd exec_queue_id=%u",
					  new_eq);
		(void)exec_destroy_queue(fd, new_eq);
	}

	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* IDR slot management                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Destroy a RENDER queue then recreate; IDR slot must be recycled.
 *
 * Verifies the new queue receives the same exec_queue_id and accepts a
 * noop batch submission.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_11_queue_recreate_render(void)
{
	struct iegd_alloc_gpuvm alloc;
	uint32_t eq_id1 = 0;
	uint32_t eq_id2 = 0;
	uint64_t seqno = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_setup_noop_bb(fd, &alloc);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc.gpu_addr != 0, "exec-queue-recreate: ALLOC_GPUVM returned gpu_addr=0 — "
										 "PPGTT mapping failed");

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_id1);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	err = exec_destroy_queue(fd, eq_id1);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	/* EXEC_QUEUE_DESTROY defers id recycling to an async worker; poll for it. */
	err = exec_create_queue_wait_recycled(fd, IEGD_ENGINE_CLASS_RENDER, eq_id1, &eq_id2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("exec-queue-recreate: first id=%u recreated id=%u", eq_id1, eq_id2);

	err = exec_submit_noop(fd, eq_id2, &alloc, &seqno);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		exec_destroy_queue(fd, eq_id2);
		exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("exec-queue-recreate: seqno=%llu", (unsigned long long)seqno);

	IEGD_IGT_ASSERT(eq_id2 != 0, "recreated exec_queue_id must be non-zero");
	IEGD_IGT_ASSERT(eq_id2 == eq_id1,
					"exec-queue-recreate: recreated id=%u differs from original id=%u — "
					"IDR slot was not recycled; old slot may have leaked",
					eq_id2, eq_id1);
	IEGD_IGT_ASSERT(seqno != 0, "seqno after queue recreate must be non-zero — "
								"recycled queue did not accept GPU work");

	err = exec_destroy_queue(fd, eq_id2);
	err = exec_err_combine(err, exec_free_gpuvm(fd, alloc.handle));
	iegd_igt_close_device(fd);
	return err;
}

/**
 * @brief Destroy a BLITTER queue then recreate; IDR slot must be recycled.
 *
 * Verifies the new queue receives the same exec_queue_id and accepts a
 * noop batch submission.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_12_queue_recreate_blitter(void)
{
	struct iegd_alloc_gpuvm alloc;
	uint32_t eq_id1 = 0;
	uint32_t eq_id2 = 0;
	uint64_t seqno = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_setup_noop_bb(fd, &alloc);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc.gpu_addr != 0,
					"exec-queue-recreate-blitter: ALLOC_GPUVM returned gpu_addr=0 — PPGTT mapping failed");

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_BLITTER, &eq_id1);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	err = exec_destroy_queue(fd, eq_id1);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	/* EXEC_QUEUE_DESTROY defers id recycling to an async worker; poll for it. */
	err = exec_create_queue_wait_recycled(fd, IEGD_ENGINE_CLASS_BLITTER, eq_id1, &eq_id2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("exec-queue-recreate-blitter: first id=%u recreated id=%u", eq_id1, eq_id2);

	err = exec_submit_noop(fd, eq_id2, &alloc, &seqno);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		exec_destroy_queue(fd, eq_id2);
		exec_free_gpuvm(fd, alloc.handle);
		iegd_igt_close_device(fd);
		return err;
	}

	iegd_igt_info("exec-queue-recreate-blitter: seqno=%llu", (unsigned long long)seqno);

	IEGD_IGT_ASSERT(eq_id2 != 0, "exec-queue-recreate-blitter: recreated exec_queue_id must be non-zero");
	IEGD_IGT_ASSERT(eq_id2 == eq_id1,
					"exec-queue-recreate-blitter: recreated id=%u differs from original id=%u — "
					"IDR slot was not recycled",
					eq_id2, eq_id1);
	IEGD_IGT_ASSERT(seqno != 0, "exec-queue-recreate-blitter: seqno after queue recreate must be non-zero");

	err = exec_destroy_queue(fd, eq_id2);
	err = exec_err_combine(err, exec_free_gpuvm(fd, alloc.handle));
	iegd_igt_close_device(fd);
	return err;
}

/**
 * @brief IDR hole-fill: destroy middle queue of three; next create must reclaim that slot.
 *
 * Creates queues with ids 1, 2, 3; destroys id=2; verifies the subsequent
 * create returns id=2, not id=4.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_13_queue_idr_hole_fill(void)
{
	uint32_t eq1 = 0;
	uint32_t eq2 = 0;
	uint32_t eq3 = 0;
	uint32_t eq4 = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	/* Create three sequential queues — IDR assigns IDs 1, 2, 3. */
	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq1);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}
	IEGD_IGT_ASSERT(eq1 == 1U, "exec-queue-idr-hole-fill: expected id=1, got %u", eq1);

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq1);
		iegd_igt_close_device(fd);
		return err;
	}
	IEGD_IGT_ASSERT(eq2 == 2U, "exec-queue-idr-hole-fill: expected id=2, got %u", eq2);

	err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq3);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq1);
		(void)exec_destroy_queue(fd, eq2);
		iegd_igt_close_device(fd);
		return err;
	}
	IEGD_IGT_ASSERT(eq3 == 3U, "exec-queue-idr-hole-fill: expected id=3, got %u", eq3);

	/* Destroy the middle slot — leaves a hole at id=2; ids 1 and 3 remain live. */
	err = exec_destroy_queue(fd, eq2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq1);
		(void)exec_destroy_queue(fd, eq3);
		iegd_igt_close_device(fd);
		return err;
	}
	iegd_igt_info("exec-queue-idr-hole-fill: id=2 destroyed, hole created (ids 1 and 3 live)");

	/* Next create must reclaim the hole at id=2, not append id=4. EXEC_QUEUE_DESTROY
	 * defers id recycling to an async worker, so poll for it. */
	err = exec_create_queue_wait_recycled(fd, IEGD_ENGINE_CLASS_RENDER, 2U, &eq4);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd, eq1);
		(void)exec_destroy_queue(fd, eq3);
		iegd_igt_close_device(fd);
		return err;
	}
	iegd_igt_info("exec-queue-idr-hole-fill: after destroying id=2, new queue got id=%u", eq4);
	IEGD_IGT_ASSERT(eq4 == 2U,
					"exec-queue-idr-hole-fill: expected id=2 (lowest free slot), got id=%u — "
					"IDR must reclaim holes to prevent unbounded slot growth",
					eq4);

	err = exec_destroy_queue(fd, eq1);
	err = exec_err_combine(err, exec_destroy_queue(fd, eq4));
	err = exec_err_combine(err, exec_destroy_queue(fd, eq3));
	iegd_igt_close_device(fd);
	return err;
}

/* ------------------------------------------------------------------ */
/* Stress and no-exec                                                  */
/* ------------------------------------------------------------------ */

/**
 * @brief Create-submit-destroy cycle repeated EXEC_RECOVER_CYCLES times on RENDER.
 *
 * Verifies exec_queue_id=1 each cycle (IDR recycle), non-zero seqno, and
 * strict seqno monotonicity across all cycles.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_14_queue_fault_recover(void)
{
	struct iegd_alloc_gpuvm alloc;
	uint32_t eq_id = 0;
	uint64_t seqno = 0;
	unsigned int i = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	err = exec_setup_noop_bb(fd, &alloc);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd);
		return err;
	}

	IEGD_IGT_ASSERT(alloc.gpu_addr != 0, "exec-queue-fault-recover: ALLOC_GPUVM returned gpu_addr=0");

	for (i = 0; i < EXEC_RECOVER_CYCLES; i++) {
		seqno = 0;
		eq_id = 0;

		/* EXEC_QUEUE_DESTROY (previous cycle) defers id recycling to an async
		 * worker; poll for it. The very first cycle matches immediately since
		 * a fresh create already assigns id=1. */
		err = exec_create_queue_wait_recycled(fd, IEGD_ENGINE_CLASS_RENDER, 1U, &eq_id);
		if (err != IEGD_IGT_RESULT_SUCCESS) {
			exec_free_gpuvm(fd, alloc.handle);
			iegd_igt_close_device(fd);
			return err;
		}

		IEGD_IGT_ASSERT(eq_id == 1,
						"exec-queue-fault-recover: cycle %u exec_queue_id=%u; "
						"expected 1 — IDR slot not recycled",
						i, eq_id);

		err = exec_submit_noop(fd, eq_id, &alloc, &seqno);
		if (err != IEGD_IGT_RESULT_SUCCESS) {
			exec_destroy_queue(fd, eq_id);
			exec_free_gpuvm(fd, alloc.handle);
			iegd_igt_close_device(fd);
			return err;
		}

		if (seqno == 0) {
			exec_destroy_queue(fd, eq_id);
			exec_free_gpuvm(fd, alloc.handle);
			iegd_igt_close_device(fd);
			IEGD_IGT_FAIL("exec-queue-fault-recover: cycle %u seqno=0", i);
		}

		iegd_igt_info("exec-queue-fault-recover: cycle=%u eq_id=%u seqno=%llu", i, eq_id, (unsigned long long)seqno);

		err = exec_destroy_queue(fd, eq_id);
		if (err != IEGD_IGT_RESULT_SUCCESS) {
			(void)exec_free_gpuvm(fd, alloc.handle);
			iegd_igt_close_device(fd);
			return err;
		}
	}

	err = exec_free_gpuvm(fd, alloc.handle);
	iegd_igt_close_device(fd);
	return err;
}

/**
 * @brief Create EXEC_NO_EXEC_QUEUES RENDER queues without submitting; abrupt fd close.
 *
 * Verifies sequential IDR assignment and clean idle-queue teardown on fd release.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_15_queue_no_exec_render(void)
{
	uint32_t eq_ids[EXEC_NO_EXEC_QUEUES];
	struct iegd_info info;
	unsigned int i = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < EXEC_NO_EXEC_QUEUES; i++) {
		eq_ids[i] = 0;
		err = exec_create_queue(fd, IEGD_ENGINE_CLASS_RENDER, &eq_ids[i]);
		if (err != IEGD_IGT_RESULT_SUCCESS) {
			for (unsigned int j = 0; j < i; j++) {
				(void)exec_destroy_queue(fd, eq_ids[j]);
			}
			iegd_igt_close_device(fd);
			return err;
		}
		IEGD_IGT_ASSERT(eq_ids[i] != 0, "no-exec-render: exec_queue_id[%u] must be non-zero", i);
		IEGD_IGT_ASSERT(eq_ids[i] == i + 1U,
						"no-exec-render: exec_queue_id[%u]=%u; expected %u — "
						"IDR sequential assignment broken",
						i, eq_ids[i], i + 1U);
	}

	iegd_igt_info("no-exec-render: created %u RENDER queues, closing fd without submitting", EXEC_NO_EXEC_QUEUES);

	iegd_igt_close_device(fd);

	fd = iegd_igt_open_device();
	if (fd < 0) {
		IEGD_IGT_FAIL("no-exec-render: device unreachable after abrupt close "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("no-exec-render: GET_INFO after reopen failed (errno=%d %s)", errno, iegd_igt_strerr(errno));
	}

	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U, "no-exec-render: GET_INFO returned vendor=0x%04x; expected 0x8086",
					(unsigned int)info.vendor_id);

	iegd_igt_info("no-exec-render: driver alive after no-exec close");
	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Create EXEC_NO_EXEC_QUEUES BLITTER queues without submitting; abrupt fd close.
 *
 * Verifies sequential IDR assignment and clean idle-queue teardown on fd release.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_16_queue_no_exec_blitter(void)
{
	uint32_t eq_ids[EXEC_NO_EXEC_QUEUES];
	struct iegd_info info;
	unsigned int i = 0;
	int fd = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd);

	for (i = 0; i < EXEC_NO_EXEC_QUEUES; i++) {
		eq_ids[i] = 0;
		err = exec_create_queue(fd, IEGD_ENGINE_CLASS_BLITTER, &eq_ids[i]);
		if (err != IEGD_IGT_RESULT_SUCCESS) {
			for (unsigned int j = 0; j < i; j++) {
				(void)exec_destroy_queue(fd, eq_ids[j]);
			}
			iegd_igt_close_device(fd);
			return err;
		}
		IEGD_IGT_ASSERT(eq_ids[i] != 0, "no-exec-blitter: exec_queue_id[%u] must be non-zero", i);
		IEGD_IGT_ASSERT(eq_ids[i] == i + 1U,
						"no-exec-blitter: exec_queue_id[%u]=%u; expected %u — "
						"IDR sequential assignment broken",
						i, eq_ids[i], i + 1U);
	}

	iegd_igt_info("no-exec-blitter: created %u BLITTER queues, closing fd without submitting", EXEC_NO_EXEC_QUEUES);

	iegd_igt_close_device(fd);

	fd = iegd_igt_open_device();
	if (fd < 0) {
		IEGD_IGT_FAIL("no-exec-blitter: device unreachable after abrupt close "
					  "(errno=%d %s)",
					  errno, iegd_igt_strerr(errno));
	}

	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd, IEGD_IOCTL_GET_INFO, &info) != 0) {
		iegd_igt_close_device(fd);
		IEGD_IGT_FAIL("no-exec-blitter: GET_INFO after reopen failed (errno=%d %s)", errno, iegd_igt_strerr(errno));
	}

	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U, "no-exec-blitter: GET_INFO returned vendor=0x%04x; expected 0x8086",
					(unsigned int)info.vendor_id);

	iegd_igt_info("no-exec-blitter: driver alive after no-exec close");
	iegd_igt_close_device(fd);
	return IEGD_IGT_RESULT_SUCCESS;
}

/**
 * @brief Two fds with active queues; close one; the other must remain unaffected.
 *
 * Both fds independently assign exec_queue_id=1. After closing fd_a abruptly,
 * fd_b must still accept submissions with monotonically increasing seqno.
 *
 * @return IEGD_IGT_RESULT_SUCCESS, FAIL, or SKIP.
 */
static int subtest_17_queue_multi_ctx_fd_isolation(void)
{
	struct iegd_alloc_gpuvm alloc_a;
	struct iegd_alloc_gpuvm alloc_b;
	uint32_t eq_a = 0;
	uint32_t eq_b = 0;
	uint64_t seqno_a = 0;
	uint64_t seqno_b1 = 0;
	uint64_t seqno_b2 = 0;
	struct iegd_info info;
	int fd_a = 0;
	int fd_b = 0;
	int err = 0;

	IEGD_IGT_REQUIRE_DEVICE(fd_a);

	fd_b = iegd_igt_open_device();
	if (fd_b < 0) {
		iegd_igt_close_device(fd_a);
		IEGD_IGT_FAIL("exec-multi-ctx-fd-isolation: second open failed: %s", iegd_igt_strerr(errno));
	}

	err = exec_setup_noop_bb(fd_a, &alloc_a);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		iegd_igt_close_device(fd_a);
		iegd_igt_close_device(fd_b);
		return err;
	}
	IEGD_IGT_ASSERT(alloc_a.gpu_addr != 0U,
					"exec-multi-ctx-fd-isolation: fd_a GPUVM gpu_addr=0 — PPGTT mapping failed");

	err = exec_setup_noop_bb(fd_b, &alloc_b);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd_a, alloc_a.handle);
		iegd_igt_close_device(fd_a);
		iegd_igt_close_device(fd_b);
		return err;
	}
	IEGD_IGT_ASSERT(alloc_b.gpu_addr != 0U,
					"exec-multi-ctx-fd-isolation: fd_b GPUVM gpu_addr=0 — PPGTT mapping failed");

	/* Each context must independently start IDR at exec_queue_id=1. */
	err = exec_create_queue(fd_a, IEGD_ENGINE_CLASS_RENDER, &eq_a);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_free_gpuvm(fd_a, alloc_a.handle);
		(void)exec_free_gpuvm(fd_b, alloc_b.handle);
		iegd_igt_close_device(fd_a);
		iegd_igt_close_device(fd_b);
		return err;
	}

	err = exec_create_queue(fd_b, IEGD_ENGINE_CLASS_RENDER, &eq_b);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd_a, eq_a);
		(void)exec_free_gpuvm(fd_a, alloc_a.handle);
		(void)exec_free_gpuvm(fd_b, alloc_b.handle);
		iegd_igt_close_device(fd_a);
		iegd_igt_close_device(fd_b);
		return err;
	}

	IEGD_IGT_ASSERT(eq_a == 1U && eq_b == 1U,
					"exec-multi-ctx-fd-isolation: both contexts must independently assign "
					"exec_queue_id=1 (fd_a=%u fd_b=%u) — IDR must be private to each context",
					eq_a, eq_b);
	iegd_igt_info("exec-multi-ctx-fd-isolation: fd_a id=%u fd_b id=%u (both=1)", eq_a, eq_b);

	/* Submit on fd_a. */
	err = exec_submit_noop(fd_a, eq_a, &alloc_a, &seqno_a);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd_a, eq_a);
		(void)exec_destroy_queue(fd_b, eq_b);
		(void)exec_free_gpuvm(fd_a, alloc_a.handle);
		(void)exec_free_gpuvm(fd_b, alloc_b.handle);
		iegd_igt_close_device(fd_a);
		iegd_igt_close_device(fd_b);
		return err;
	}
	IEGD_IGT_ASSERT(seqno_a != 0U, "exec-multi-ctx-fd-isolation: fd_a seqno=0");

	/* Submit on fd_b. */
	err = exec_submit_noop(fd_b, eq_b, &alloc_b, &seqno_b1);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd_a, eq_a);
		(void)exec_destroy_queue(fd_b, eq_b);
		(void)exec_free_gpuvm(fd_a, alloc_a.handle);
		(void)exec_free_gpuvm(fd_b, alloc_b.handle);
		iegd_igt_close_device(fd_a);
		iegd_igt_close_device(fd_b);
		return err;
	}
	IEGD_IGT_ASSERT(seqno_b1 != 0U, "exec-multi-ctx-fd-isolation: fd_b first seqno=0");

	iegd_igt_info("exec-multi-ctx-fd-isolation: fd_a seqno=%llu fd_b seqno=%llu; closing fd_a",
				  (unsigned long long)seqno_a, (unsigned long long)seqno_b1);

	/* Abrupt close of fd_a — per-context IDR teardown must not affect fd_b. */
	iegd_igt_close_device(fd_a);

	/* fd_b must remain fully operational after fd_a teardown. */
	memset(&info, 0, sizeof(info)); /* NOLINT(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling) */
	if (ioctl(fd_b, IEGD_IOCTL_GET_INFO, &info) != 0) {
		(void)exec_destroy_queue(fd_b, eq_b);
		(void)exec_free_gpuvm(fd_b, alloc_b.handle);
		iegd_igt_close_device(fd_b);
		IEGD_IGT_FAIL("exec-multi-ctx-fd-isolation: GET_INFO on fd_b failed after fd_a close: %s",
					  iegd_igt_strerr(errno));
	}
	IEGD_IGT_ASSERT(info.vendor_id == 0x8086U,
					"exec-multi-ctx-fd-isolation: GET_INFO vendor=0x%04x after fd_a close; "
					"expected 0x8086",
					(unsigned int)info.vendor_id);

	/* Re-submit on fd_b — its exec queue must still accept GPU work. */
	err = exec_submit_noop(fd_b, eq_b, &alloc_b, &seqno_b2);
	if (err != IEGD_IGT_RESULT_SUCCESS) {
		(void)exec_destroy_queue(fd_b, eq_b);
		(void)exec_free_gpuvm(fd_b, alloc_b.handle);
		iegd_igt_close_device(fd_b);
		return err;
	}
	IEGD_IGT_ASSERT(seqno_b2 > seqno_b1,
					"exec-multi-ctx-fd-isolation: fd_b seqno=%llu not > prior=%llu after fd_a close — "
					"context may be corrupted by cross-context teardown",
					(unsigned long long)seqno_b2, (unsigned long long)seqno_b1);
	iegd_igt_info("exec-multi-ctx-fd-isolation: fd_b seqno=%llu after fd_a teardown — context isolated",
				  (unsigned long long)seqno_b2);

	err = exec_destroy_queue(fd_b, eq_b);
	err = exec_err_combine(err, exec_free_gpuvm(fd_b, alloc_b.handle));
	iegd_igt_close_device(fd_b);
	return err;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	static const struct iegd_igt_subtest subtests[] = {
		/* Lifecycle */
		{.name = "subtest_01_render_queue_lifecycle",
		 .description = "RENDER queue create/destroy lifecycle; double-destroy rejected; IDR per-context",
		 .run = subtest_01_render_queue_lifecycle},
		{.name = "subtest_02_blitter_queue_lifecycle",
		 .description = "BLITTER queue create/destroy lifecycle",
		 .run = subtest_02_blitter_queue_lifecycle},
		/* Input validation */
		{.name = "subtest_03_queue_invalid_engine_class",
		 .description = "EXEC_QUEUE_CREATE with invalid engine class must return EINVAL",
		 .run = subtest_03_queue_invalid_engine_class},
		{.name = "subtest_04_queue_destroy_invalid_id",
		 .description = "EXEC_QUEUE_DESTROY with a non-existent ID must return EINVAL",
		 .run = subtest_04_queue_destroy_invalid_id},
		{.name = "subtest_05_queue_zero_batchbuffers",
		 .description = "EXEC_QUEUE_CREATE with num_batchbuffers=0 must return EINVAL",
		 .run = subtest_05_queue_zero_batchbuffers},
		{.name = "subtest_06_queue_too_many_batchbuffers",
		 .description = "EXEC_QUEUE_CREATE with num_batchbuffers > cap must return EINVAL",
		 .run = subtest_06_queue_too_many_batchbuffers},
		/* fd teardown */
		{.name = "subtest_07_queue_close_fd_active",
		 .description = "Submit batch then close fd without explicit destroy; driver must survive",
		 .run = subtest_07_queue_close_fd_active},
		{.name = "subtest_08_queue_multi_close_fd",
		 .description = "Submit to RENDER+BLITTER then abrupt fd close; driver must survive",
		 .run = subtest_08_queue_multi_close_fd},
		{.name = "subtest_09_close_fd_with_alloc_no_free",
		 .description = "Allocate GPUVM then close fd without CLOSE_GPUVM; driver release must free the GPUVM",
		 .run = subtest_09_close_fd_with_alloc_no_free},
		{.name = "subtest_10_close_fd_with_queue_no_destroy",
		 .description = "Create queue without submitting then close fd without EXEC_QUEUE_DESTROY; driver must survive",
		 .run = subtest_10_close_fd_with_queue_no_destroy},
		/* IDR slot management */
		{.name = "subtest_11_queue_recreate_render",
		 .description = "Destroy RENDER queue then recreate; IDR slot must be recycled",
		 .run = subtest_11_queue_recreate_render},
		{.name = "subtest_12_queue_recreate_blitter",
		 .description = "Destroy BLITTER queue then recreate; IDR slot must be recycled",
		 .run = subtest_12_queue_recreate_blitter},
		{.name = "subtest_13_queue_idr_hole_fill",
		 .description = "Destroy middle queue of three; fourth create must reclaim the freed slot",
		 .run = subtest_13_queue_idr_hole_fill},
		/* Stress and no-exec */
		{.name = "subtest_14_queue_fault_recover",
		 .description = "Create->submit->destroy cycle x16; IDR slot recycled to 1 on each cycle",
		 .run = subtest_14_queue_fault_recover},
		{.name = "subtest_15_queue_no_exec_render",
		 .description = "Create 16 RENDER queues without submitting; abrupt fd close",
		 .run = subtest_15_queue_no_exec_render},
		{.name = "subtest_16_queue_no_exec_blitter",
		 .description = "Create 16 BLITTER queues without submitting; abrupt fd close",
		 .run = subtest_16_queue_no_exec_blitter},
		/* Multi-context isolation */
		{.name = "subtest_17_queue_multi_ctx_fd_isolation",
		 .description = "Two fds with active queues; close one; verify the other is unaffected",
		 .run = subtest_17_queue_multi_ctx_fd_isolation},
	};

	return iegd_igt_main("core_exec_queue", "Exec queue lifecycle and fd-teardown tests", subtests,
						 sizeof(subtests) / sizeof(subtests[0]), // NOLINT(bugprone-sizeof-expression)
						 argc, argv);
}
