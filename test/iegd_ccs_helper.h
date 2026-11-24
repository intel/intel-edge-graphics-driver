/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * iegd_ccs_helper.h — shared flat-CCS helpers for iegd test binaries.
 *
 * Header-only helpers extracted from iegd_render_test.c so iegd_prism (and
 * future clients) can promote CPU-filled staging GPUVMs to flat-CCS destinations
 * using the same recipe (compressed dst allocated with IEGD_ALLOC_COMPRESSED,
 * both sides MOCS 2 = IG_PAT so caching is driven by the PAT).
 *
 * This header is self-contained: it pulls in every libc/kernel header it
 * references (stdio/string/errno/unistd/sys/ioctl/sys/mman) as well as the
 * iegd ioctl ABI, so callers only need to `#include "iegd_ccs_helper.h"`.
 */
#ifndef IEGD_CCS_HELPER_H
#define IEGD_CCS_HELPER_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include "iegd_ioctl.h"

#include "build_render_bb.h"
#include "iegd_test_err.h"

/**
 * @def IEGD_CCS_BB_SIZE
 * @brief Default batch-buffer size for RCS render-copy promotion.
 *
 * The render engine embeds the full 3D pipeline-state kernel in every
 * batch, so a promotion batch typically needs ~128 KB.  Callers may
 * override by defining this macro before including the header.
 */
#ifndef IEGD_CCS_BB_SIZE
#define IEGD_CCS_BB_SIZE (128 * 1024) /* RCS render-copy embeds the kernel */
#endif

/* Raw-ioctl helpers so this header has no dependency on caller-side
 * alloc_and_map / iegd_submit_multi / iegd_wait signatures. */

/**
 * @brief Allocate a GPUVM via IEGD_IOCTL_ALLOC_GPUVM.
 *
 * Thin wrapper around the raw ioctl that zeroes @p out, fills in the
 * requested size, flags, and a 4 KB VMA alignment, then issues
 * @c IEGD_IOCTL_ALLOC_GPUVM.  On failure prints a stderr diagnostic
 * identifying the requested size and flags.
 *
 * @param fd    Device file descriptor (open on /dev/iegd).
 * @param size  Requested GPUVM size in bytes.
 * @param flags @c IEGD_ALLOC_* flag mask (e.g. @c IEGD_ALLOC_BIND,
 *              @c IEGD_ALLOC_COMPRESSED).
 * @param out   Output: caller-provided struct filled with @c handle and
 *              @c gpu_addr on success.
 * @return 0 on success, -1 on failure (errno preserved from the ioctl).
 */
static inline int iegd_ccs_alloc(int fd, uint32_t size, uint32_t flags, struct iegd_alloc_gpuvm *out)
{
	memset(out, 0, sizeof(*out));
	out->size = size;
	out->vma_alignment = 4096;
	out->flags = flags;
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, out) < 0) {
		fprintf(stderr, "iegd_ccs: ALLOC_GPUVM(%u, flags=0x%x) failed: %s\n", size, flags, IEGD_TEST_STRERR(errno));
		return -1;
	}
	return 0;
}

/**
 * @brief Release a GPUVM handle via IEGD_IOCTL_CLOSE_GPUVM.
 *
 * Best-effort: the ioctl return value is discarded because callers use
 * this on cleanup paths where there is no useful recovery action for a
 * failed free.
 *
 * @param fd     Device file descriptor.
 * @param handle Handle returned by @ref iegd_ccs_alloc; a value of 0 is
 *               treated by the kernel as invalid.
 */
static inline void iegd_ccs_free(int fd, uint32_t handle)
{
	struct iegd_close_gpuvm fh = {.handle = handle};
	(void)ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
}

/**
 * @brief Allocate a GPUVM and map it into user space in a single step.
 *
 * Calls @ref iegd_ccs_alloc followed by @c mmap with
 * @c PROT_READ|PROT_WRITE and @c MAP_SHARED.  On mmap failure the
 * newly-allocated GPUVM is freed before returning, so callers never leak
 * on the error path.
 *
 * @param fd      Device file descriptor.
 * @param size    Requested GPUVM size in bytes; also used as the mmap length.
 * @param flags   @c IEGD_ALLOC_* flag mask passed through to
 *                @ref iegd_ccs_alloc.
 * @param out     Output: filled @c iegd_alloc_gpuvm on success.
 * @param map_out Output: user-space pointer to the mapping on success.
 * @return 0 on success, -1 on failure.
 */
static inline int iegd_ccs_alloc_and_map(int fd, uint32_t size, uint32_t flags, struct iegd_alloc_gpuvm *out,
										 void **map_out)
{
	if (iegd_ccs_alloc(fd, size, flags, out) < 0) {
		return -1;
	}
	*map_out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)out->handle);
	if (*map_out == MAP_FAILED) {
		fprintf(stderr, "iegd_ccs: mmap(handle=0x%x) failed: %s\n", out->handle, IEGD_TEST_STRERR(errno));
		iegd_ccs_free(fd, out->handle);
		return -1;
	}
	return 0;
}

/**
 * @brief Create a single-batchbuffer exec queue for the given engine class.
 *
 * @param fd           Device file descriptor.
 * @param engine_class One of @c IEGD_ENGINE_CLASS_* (e.g.
 *                     @c IEGD_ENGINE_CLASS_RENDER,
 *                     @c IEGD_ENGINE_CLASS_BLITTER).
 * @return Non-negative exec queue ID on success, -1 on failure.
 */
static inline int iegd_ccs_exec_queue_create(int fd, uint32_t engine_class)
{
	struct iegd_exec_queue_create create = {
		.engine_class = engine_class,
		.num_batchbuffers = 1,
	};
	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &create) < 0) {
		fprintf(stderr, "iegd_ccs: EXEC_QUEUE_CREATE(class=%u) failed: %s\n", engine_class, IEGD_TEST_STRERR(errno));
		return -1;
	}
	return (int)create.exec_queue_id;
}

/**
 * @brief Destroy an exec queue previously created by
 *        @ref iegd_ccs_exec_queue_create.
 *
 * Discards any ioctl error so cleanup paths can call this
 * unconditionally.  Passing an invalid @p eq_id (e.g. -1 when the
 * create step failed) is harmless — the kernel simply rejects the
 * request.
 *
 * @param fd    Device file descriptor.
 * @param eq_id Exec queue ID.
 */
static inline void iegd_ccs_exec_queue_destroy(int fd, int eq_id)
{
	struct iegd_exec_queue_destroy destroy = {.exec_queue_id = (uint32_t)eq_id};
	(void)ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
}

/**
 * @brief Submit a batch buffer for GPU execution.
 *
 * Wraps @c IEGD_IOCTL_EXEC_BATCHBUFFER with a single-batchbuffer
 * submission that references the caller-supplied GPUVM residency list.
 *
 * @param fd         Device file descriptor.
 * @param eq_id      Exec queue ID from @ref iegd_ccs_exec_queue_create.
 * @param bb_handle  Batch buffer GPUVM handle to execute.
 * @param gpuvm_handles Residency list — every GPUVM the batch reads or writes,
 *                   including @p bb_handle itself.
 * @param nhandles   Number of entries in @p gpuvm_handles.
 * @param seqno_out  Optional output: sequence number to pass to
 *                   @ref iegd_ccs_wait; may be @c NULL.
 * @return 0 on success, -1 on failure.
 */
static inline int iegd_ccs_submit(int fd, int eq_id, uint32_t bb_handle, const uint32_t *gpuvm_handles,
								  uint32_t nhandles, uint32_t *seqno_out)
{
	struct iegd_exec_batchbuffer exec = {
		.batch_handles = (uintptr_t)&bb_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = (uint32_t)eq_id,
		.gpuvm_handles = (uintptr_t)gpuvm_handles,
		.gpuvm_handle_count = nhandles,
	};
	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec) < 0) {
		fprintf(stderr, "iegd_ccs: EXEC_BATCHBUFFER failed: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	if (seqno_out) {
		*seqno_out = (uint32_t)exec.seqno;
	}
	return 0;
}

/**
 * @brief Block until a previously-submitted batch completes.
 *
 * Wraps @c IEGD_IOCTL_WAIT_SEQNO.  @p timeout_ms is converted to
 * nanoseconds internally; use a suitably large value (typical helpers
 * pass 5000) for GPU work.
 *
 * @param fd         Device file descriptor.
 * @param eq_id      Exec queue the batch was submitted to.
 * @param seqno      Sequence number returned by @ref iegd_ccs_submit.
 * @param timeout_ms Wait timeout in milliseconds.
 * @return 0 on success, -1 on failure or timeout.
 */
static inline int iegd_ccs_wait(int fd, int eq_id, uint32_t seqno, int timeout_ms)
{
	struct iegd_wait_seqno wait = {
		.exec_queue_id = (uint32_t)eq_id,
		.seqno = seqno,
		.timeout_ns = (int64_t)timeout_ms * 1000000LL,
	};
	if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
		fprintf(stderr, "iegd_ccs: WAIT_SEQNO(seqno=%u) failed: %s\n", seqno, IEGD_TEST_STRERR(errno));
		return -1;
	}
	return 0;
}

/**
 * @brief Promote an uncompressed GPUVM to flat-CCS via RCS render-copy.
 *
 * Allocates a compressed destination GPUVM (WC + COMP_EN, PAT 12) equal
 * in size to @p inout_alloc, RCS-copies the source into it.  On
 * success, frees the source and replaces
 * @p inout_alloc with the compressed GPUVM.  On failure, leaves
 * @p inout_alloc untouched.
 *
 * @param fd            Device file descriptor.
 * @param width         Visible width in pixels.
 * @param height        Visible height in pixels.
 * @param stride        Row stride in bytes (must match src+dst).
 * @param size          GPUVM byte size (must match src alloc.size).
 * @param inout_alloc   Uncompressed staging GPUVM to promote in place.
 * @return 0 on success (inout_alloc now points at the compressed GPUVM),
 *         -1 on failure (inout_alloc unchanged).
 */
static inline int iegd_ccs_promote_gpuvm_to_compressed_rcs(int fd, uint32_t width, uint32_t height, uint32_t stride,
														   uint32_t size, struct iegd_alloc_gpuvm *inout_alloc)
{
	if (width < 64 || height < 32) {
		return -1;
	}
	if (!inout_alloc || inout_alloc->handle == 0) {
		return -1;
	}

	struct iegd_alloc_gpuvm dst_alloc = {0};
	struct iegd_alloc_gpuvm bb_alloc = {0};
	void *bb_map = NULL;
	int rcs_eq = -1;
	int ret = -1;

	if (iegd_ccs_alloc(fd, size, IEGD_ALLOC_BIND | IEGD_ALLOC_COMPRESSED, &dst_alloc) < 0) {
		return -1;
	}

	rcs_eq = iegd_ccs_exec_queue_create(fd, IEGD_ENGINE_CLASS_RENDER);
	if (rcs_eq < 0) {
		goto out_free_dst;
	}

	if (iegd_ccs_alloc_and_map(fd, IEGD_CCS_BB_SIZE, 0, &bb_alloc, &bb_map) < 0) {
		goto out_destroy_eq;
	}

	{
		/* Cover the full Tile-64 storage extent — every CCS block must
		 * be written to establish a valid compressed state. */
		uint32_t storage_w = stride / 4;
		uint32_t storage_h = size / stride;

		struct render_surface src_surf = {
			.width = storage_w,
			.height = storage_h,
			.stride = stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = TILEMODE_TILE64,
			.mocs_index = 2, /* IG_PAT: defer to PAT */
			.gpu_addr = inout_alloc->gpu_addr,
			.compression_format = 0,
		};
		struct render_surface dst_surf = {
			.width = storage_w,
			.height = storage_h,
			.stride = stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = TILEMODE_TILE64,
			.mocs_index = 2, /* IG_PAT: defer to PAT */
			.gpu_addr = dst_alloc.gpu_addr,
			.compression_format = CMF_R8_G8_B8_A8,
		};
		struct render_rect src_rect = {.x = 0, .y = 0, .w = storage_w, .h = storage_h};
		struct render_rect dst_rect = {.x = 0, .y = 0, .w = storage_w, .h = storage_h};

		struct blit_ctx bctx;
		if (build_blit_start(&bctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, IEGD_CCS_BB_SIZE, &dst_surf) < 0) {
			goto out_free_bb;
		}
		if (build_blit(&bctx, &(struct blit_op){
								  .src = &src_surf,
								  .src_rect = &src_rect,
								  .dst_rect = &dst_rect,
								  .mode = RENDER_MODE_COPY,
								  .alpha = 1.0f,
							  }) < 0) {
			goto out_free_bb;
		}
		if (build_blit_end(&bctx) < 0) {
			goto out_free_bb;
		}
	}

	munmap(bb_map, IEGD_CCS_BB_SIZE);
	bb_map = NULL;

	{
		uint32_t gpuvm_handles[3] = {bb_alloc.handle, inout_alloc->handle, dst_alloc.handle};
		uint32_t seqno = 0;
		if (iegd_ccs_submit(fd, rcs_eq, bb_alloc.handle, gpuvm_handles, 3, &seqno) < 0) {
			goto out_free_bb;
		}
		if (iegd_ccs_wait(fd, rcs_eq, seqno, 5000) < 0) {
			goto out_free_bb;
		}
	}

	/* Success — swap staging out, keep compressed dst. */
	iegd_ccs_free(fd, inout_alloc->handle);
	*inout_alloc = dst_alloc;
	dst_alloc.handle = 0; /* don't double-free below */
	ret = 0;

out_free_bb:
	if (bb_map) {
		munmap(bb_map, IEGD_CCS_BB_SIZE);
	}
	iegd_ccs_free(fd, bb_alloc.handle);
out_destroy_eq:
	iegd_ccs_exec_queue_destroy(fd, rcs_eq);
out_free_dst:
	if (dst_alloc.handle) {
		iegd_ccs_free(fd, dst_alloc.handle);
	}
	return ret;
}

/**
 * @brief Promote an uncompressed GPUVM to flat-CCS via BCS block-copy.
 *
 * Allocates a compressed destination GPUVM (WC + COMP_EN, PAT 12) equal
 * in size to @p inout_alloc, then submits a BLITTER
 * @c XY_BLOCK_COPY_BLT that covers the full Tile-64 storage extent.
 *
 * On success, frees the source and replaces @p inout_alloc with the
 * compressed GPUVM. On failure, leaves @p inout_alloc untouched.
 *
 * @param fd            Device file descriptor.
 * @param width         Visible width in pixels.
 * @param height        Visible height in pixels.
 * @param stride        Row stride in bytes (must match src+dst).
 * @param size          GPUVM byte size (must match src alloc.size).
 * @param inout_alloc   Uncompressed staging GPUVM to promote in place.
 * @return 0 on success (inout_alloc now points at the compressed GPUVM),
 *         -1 on failure (inout_alloc unchanged).
 */
static inline int iegd_ccs_promote_gpuvm_to_compressed_bcs(int fd, uint32_t width, uint32_t height, uint32_t stride,
														   uint32_t size, struct iegd_alloc_gpuvm *inout_alloc)
{
	if (width < 64 || height < 32) {
		return -1;
	}
	if (!inout_alloc || inout_alloc->handle == 0) {
		return -1;
	}

	struct iegd_alloc_gpuvm dst_alloc = {0};
	struct iegd_alloc_gpuvm bb_alloc = {0};
	void *bb_map = NULL;
	int blit_eq = -1;
	int ret = -1;

	if (iegd_ccs_alloc(fd, size, IEGD_ALLOC_BIND | IEGD_ALLOC_COMPRESSED, &dst_alloc) < 0) {
		return -1;
	}

	blit_eq = iegd_ccs_exec_queue_create(fd, IEGD_ENGINE_CLASS_BLITTER);
	if (blit_eq < 0) {
		goto out_free_dst;
	}

	if (iegd_ccs_alloc_and_map(fd, IEGD_CCS_BB_SIZE, 0, &bb_alloc, &bb_map) < 0) {
		goto out_destroy_eq;
	}

	{
		uint32_t storage_w = stride / 4;
		uint32_t storage_h = size / stride;
		struct render_surface src_surf = {
			.width = storage_w,
			.height = storage_h,
			.stride = stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = TILEMODE_TILE64,
			.mocs_index = 2, /* IG_PAT: defer to PAT */
			.gpu_addr = inout_alloc->gpu_addr,
			.compression_format = 0,
		};
		struct render_surface dst_surf = {
			.width = storage_w,
			.height = storage_h,
			.stride = stride,
			.format = SURFACEFORMAT_B8G8R8A8_UNORM,
			.tiling = TILEMODE_TILE64,
			.mocs_index = 2, /* IG_PAT: defer to PAT */
			.gpu_addr = dst_alloc.gpu_addr,
			.compression_format = CMF_R8_G8_B8_A8,
		};
		struct render_rect rect = {.x = 0, .y = 0, .w = storage_w, .h = storage_h};

		struct copy_ctx cctx;
		if (build_copy_start(&cctx, (uint32_t *)bb_map, bb_alloc.gpu_addr, IEGD_CCS_BB_SIZE) < 0) {
			goto out_free_bb;
		}
		if (build_block_copy(&cctx, &(struct block_copy_op){
										.src = &src_surf,
										.src_rect = &rect,
										.dst = &dst_surf,
										.dst_rect = &rect,
										.src_compression_format = 0,
										.dst_compression_format = CMF_R8_G8_B8_A8,
									}) < 0) {
			goto out_free_bb;
		}

		/* build_copy_end() emits plain MI_FLUSH_DW only; compressed writes
		 * also need MI_FLUSH_DW_CCS so later sampling sees updated CCS. */
		uint32_t *cs = cctx.batch + cctx.ci;
		if (cctx.ci + 5 > cctx.batch_dwords) {
			goto out_free_bb;
		}
		*cs++ = MI_FLUSH_DW | MI_FLUSH_DW_CCS;
		*cs++ = 0;
		*cs++ = 0;
		*cs++ = 0;
		*cs++ = MI_BATCH_BUFFER_END;
		cctx.ci += 5;
	}

	munmap(bb_map, IEGD_CCS_BB_SIZE);
	bb_map = NULL;

	{
		uint32_t gpuvm_handles[3] = {bb_alloc.handle, inout_alloc->handle, dst_alloc.handle};
		uint32_t seqno = 0;
		if (iegd_ccs_submit(fd, blit_eq, bb_alloc.handle, gpuvm_handles, 3, &seqno) < 0) {
			goto out_free_bb;
		}
		if (iegd_ccs_wait(fd, blit_eq, seqno, 5000) < 0) {
			goto out_free_bb;
		}
	}

	/* Success — swap staging out, keep compressed dst. */
	iegd_ccs_free(fd, inout_alloc->handle);
	*inout_alloc = dst_alloc;
	dst_alloc.handle = 0;
	ret = 0;

out_free_bb:
	if (bb_map) {
		munmap(bb_map, IEGD_CCS_BB_SIZE);
	}
	iegd_ccs_free(fd, bb_alloc.handle);
out_destroy_eq:
	iegd_ccs_exec_queue_destroy(fd, blit_eq);
out_free_dst:
	if (dst_alloc.handle) {
		iegd_ccs_free(fd, dst_alloc.handle);
	}
	return ret;
}

#endif /* IEGD_CCS_HELPER_H */
