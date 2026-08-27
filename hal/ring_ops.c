/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "instructions/xe_mi_commands.h"
#include "instructions/xe_gpu_commands.h"
#include "exec_internal.h"

#define LRC_PPHWSP_SCRATCH_ADDR (0x34 * 4)

/* MAX_JOB_SIZE_DW / MAX_JOB_SIZE_BYTES now live in exec_internal.h */

/*
 * 3D-related flags that can't be set on _engines_ that lack access to the 3D
 * pipeline (i.e., CCS engines).
 */
#define PIPE_CONTROL_3D_ENGINE_FLAGS                                                                                   \
	(PIPE_CONTROL_RENDER_TARGET_CACHE_FLUSH | PIPE_CONTROL_DEPTH_CACHE_FLUSH | PIPE_CONTROL_TILE_CACHE_FLUSH |         \
	 PIPE_CONTROL_DEPTH_STALL | PIPE_CONTROL_STALL_AT_SCOREBOARD | PIPE_CONTROL_PSD_SYNC | PIPE_CONTROL_AMFS_FLUSH |   \
	 PIPE_CONTROL_VF_CACHE_INVALIDATE | PIPE_CONTROL_GLOBAL_SNAPSHOT_RESET)

/* 3D-related flags that can't be set on _platforms_ that lack a 3D pipeline */
#define PIPE_CONTROL_3D_ARCH_FLAGS                                                                                     \
	(PIPE_CONTROL_3D_ENGINE_FLAGS | PIPE_CONTROL_INDIRECT_STATE_DISABLE | PIPE_CONTROL_FLUSH_ENABLE |                  \
	 PIPE_CONTROL_TEXTURE_CACHE_INVALIDATE | PIPE_CONTROL_DC_FLUSH_ENABLE)

/**
 * preparser_disable - Emit a command to disable or enable the pre-parser
 */
static u32 preparser_disable(bool state) { return MI_ARB_CHECK | BIT(8) | state; }

/**
 * Emit a MI_USER_INTERRUPT command to trigger an interrupt after the batch buffer
 * is processed. This is used to signal the completion of a job.
 */
static int emit_user_interrupt(u32 *dw, int i)
{
	dw[i++] = MI_USER_INTERRUPT;
	dw[i++] = MI_ARB_ON_OFF | MI_ARB_ENABLE;
	dw[i++] = MI_ARB_CHECK;

	return i;
}

/**
 * emit_store_imm_ggtt - Emit a MI_STORE_DATA_IMM command to write an immediate
 * value to a GGTT address.
 *
 * @addr: The GGTT address to write to.
 * @value: The immediate value to write.
 * @dw: The command buffer to write into.
 * @i: The current index in the command buffer.
 *
 * Returns the new index after writing the command.
 */
static int emit_store_imm_ggtt(u32 addr, u64 value, u32 *dw, int i)
{
	dw[i++] = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
	dw[i++] = addr;
	dw[i++] = 0;
	dw[i++] = lower_32_bits(value);
	dw[i++] = upper_32_bits(value);

	return i;
}

/**
 * emit_flush_imm_ggtt - Emit a MI_FLUSH_DW command to write an immediate value
 * to a GGTT address, optionally invalidating the TLB.
 */
static int emit_flush_imm_ggtt(u32 addr, u32 value, bool invalidate_tlb, u32 *dw, int i)
{
	dw[i++] = MI_FLUSH_DW | MI_FLUSH_DW_OP_STOREDW | MI_FLUSH_IMM_DW | (invalidate_tlb ? MI_INVALIDATE_TLB : 0);
	dw[i++] = addr | MI_FLUSH_DW_USE_GTT;
	dw[i++] = 0;
	dw[i++] = value;

	return i;
}

/**
 * emit_bb_start - Emit a MI_BATCH_BUFFER_START command to start executing a batch
 * buffer at a given address, with an optional PPGTT flag.
 * @batch_addr: The GPU address of the batch buffer to execute.
 * @ppgtt_flag: The flag to indicate whether the batch buffer address is in the PPGTT.
 * @dw: The command buffer to write into.
 * @i: The current index in the command buffer.
 * Returns the new index after writing the command.
 */
static int emit_bb_start(u64 batch_addr, u32 ppgtt_flag, u32 *dw, int i)
{
	dw[i++] = MI_BATCH_BUFFER_START | ppgtt_flag | XE_INSTR_NUM_DW(3);
	dw[i++] = lower_32_bits(batch_addr);
	dw[i++] = upper_32_bits(batch_addr);

	return i;
}

/**
 * emit_pipe_invalidate - Emit a PIPE_CONTROL command to invalidate various
 * GPU caches and optionally the TLB, while masking out specified flags.
 *
 * @mask_flags: Flags to mask out (i.e., not set) in the PIPE_CONTROL command.
 * @invalidate_tlb: Whether to include the TLB invalidate flag.
 * @dw: The command buffer to write into.
 * @i: The current index in the command buffer.
 *
 * Returns the new index after writing the command.
 */
static int emit_pipe_invalidate(u32 mask_flags, bool invalidate_tlb, u32 *dw, int i)
{
	u32 flags = PIPE_CONTROL_CS_STALL | PIPE_CONTROL_COMMAND_CACHE_INVALIDATE |
				PIPE_CONTROL_INSTRUCTION_CACHE_INVALIDATE | PIPE_CONTROL_TEXTURE_CACHE_INVALIDATE |
				PIPE_CONTROL_VF_CACHE_INVALIDATE | PIPE_CONTROL_CONST_CACHE_INVALIDATE |
				PIPE_CONTROL_STATE_CACHE_INVALIDATE | PIPE_CONTROL_QW_WRITE | PIPE_CONTROL_STORE_DATA_INDEX;

	if (invalidate_tlb) {
		flags |= PIPE_CONTROL_TLB_INVALIDATE;
	}

	flags &= ~mask_flags;

	dw[i++] = GFX_OP_PIPE_CONTROL(6);
	dw[i++] = flags;
	dw[i++] = LRC_PPHWSP_SCRATCH_ADDR;
	dw[i++] = 0;
	dw[i++] = 0;
	dw[i++] = 0;

	return i;
}

/**
 * emit_render_cache_flush - Emit a PIPE_CONTROL command to flush various GPU
 * caches that are relevant for rendering, ensuring that subsequent rendering
 * commands see the most up-to-date data.
 *
 * @dw: The command buffer to write into.
 * @i: The current index in the command buffer.
 *
 * Returns the new index after writing the command.
 */
static int emit_render_cache_flush(u32 *dw, int i)
{
	u32 flags = 0;

	flags = (PIPE_CONTROL_CS_STALL | PIPE_CONTROL_TILE_CACHE_FLUSH | PIPE_CONTROL_RENDER_TARGET_CACHE_FLUSH |
			 PIPE_CONTROL_DEPTH_CACHE_FLUSH | PIPE_CONTROL_DC_FLUSH_ENABLE | PIPE_CONTROL_FLUSH_ENABLE);

	dw[i++] = GFX_OP_PIPE_CONTROL(6) | PIPE_CONTROL0_HDC_PIPELINE_FLUSH;
	dw[i++] = flags;
	dw[i++] = 0;
	dw[i++] = 0;
	dw[i++] = 0;
	dw[i++] = 0;

	return i;
}

/**
 * emit_pipe_control_to_ring_end - Emit a PIPE_CONTROL command to ensure that all
 * previous commands have completed before the ring buffer is considered idle.
 * This is typically used at the end of a batch buffer to ensure proper ordering
 * of commands and visibility of results.
 *
 * @hwe: The hardware engine for which the command is being emitted. This may be
 *       used to determine which flags to set based on the engine class.
 * @dw: The command buffer to write into.
 * @i: The current index in the command buffer.
 *
 * Returns the new index after writing the command.
 */
static int emit_pipe_control_to_ring_end(struct iegd_hw_engine *hwe, int i)
{
	if (hwe->class != IEGD_ENGINE_CLASS_RENDER) {
		return i;
	}

	/*
	 * TODO: Add check for WA 16020292621
	 */

	return i;
}

/**
 * emit_pipe_imm_ggtt - Emit a PIPE_CONTROL command that writes an immediate value
 * to a GGTT address, with flags suitable for ensuring visibility of the written
 * value to the GPU.
 *
 * @addr: The GGTT address to write to.
 * @value: The immediate value to write.
 * @dw: The command buffer to write into.
 * @i: The current index in the command buffer.
 *
 * Returns the new index after writing the command.
 */
static int emit_pipe_imm_ggtt(u32 addr, u64 value, u32 *dw, int i)
{
	dw[i++] = GFX_OP_PIPE_CONTROL(6);
	dw[i++] = PIPE_CONTROL_FLUSH_ENABLE | PIPE_CONTROL_CS_STALL | PIPE_CONTROL_GLOBAL_GTT_IVB | PIPE_CONTROL_QW_WRITE;
	dw[i++] = addr;
	dw[i++] = 0;
	dw[i++] = lower_32_bits(value);
	dw[i++] = upper_32_bits(value);

	return i;
}

/**
 * get_ppgtt_flag - Return the bit to set in the MI_BATCH_BUFFER_START
 * command to indicate that the batch buffer address is in the PPGTT
 * rather than the GGTT.
 */
static u32 get_ppgtt_flag(void) { return BIT(8); }

/**
 * __emit_job_render - Emit the command sequence for a render job, which includes
 * invalidating caches, starting the batch buffer, flushing render caches, and
 * writing the sequence number to GGTT for synchronization.
 *
 * @job: The job being emitted.
 * @lrc: The logical ring context associated with the job.
 * @batch_addr: The GPU address of the batch buffer to execute.
 * @seqno: The sequence number for this job, used for synchronization.
 */
static void __emit_job_render(struct iegd_guc_job *job, struct iegd_lrc *lrc, u64 batch_addr, u32 seqno)
{
	/*
	 * mask_flags=0 for render contexts: keep ALL pipe-invalidate flags,
	 * including VF_CACHE_INVALIDATE.  Xe's __emit_job_gen12_render_compute
	 * also uses mask_flags=0 for render class (only strips 3D_ENGINE_FLAGS
	 * for compute, and 3D_ARCH_FLAGS for platforms without a 3D pipeline).
	 * IEGD previously used PIPE_CONTROL_3D_ENGINE_FLAGS here which
	 * incorrectly removed VF_CACHE_INVALIDATE from the pre-batch invalidate.
	 */
	u32 mask_flags = 0;
	u32 dw[MAX_JOB_SIZE_DW] = {0};
	int i = 0;
	u32 ppgtt_flag = get_ppgtt_flag();
	bool batch_invalidate_tlb = ppgtt_need_tlb_invalidation(lrc->ppgtt);

	dw[i++] = preparser_disable(true);

	i = emit_pipe_invalidate(mask_flags, batch_invalidate_tlb, dw, i);

	dw[i++] = preparser_disable(false);

	i = emit_store_imm_ggtt(iegd_lrc_start_seqno_ggtt_addr(lrc), seqno, dw, i);

	/*
	 * Ensure ARB is enabled before the batch so that GuC can cleanly
	 * preempt at MI_ARB_CHECK points within user batches.  Under normal
	 * job-to-job transitions ARB is already on — the previous job's
	 * emit_user_interrupt() ends with MI_ARB_ENABLE + MI_ARB_CHECK — but
	 * being explicit here is cheap and covers:
	 *   (a) the very first job on a freshly registered context, and
	 *   (b) contexts resumed after force-preemption, where the ARB state
	 *       at the preemption point is indeterminate.
	 */
	dw[i++] = MI_ARB_ON_OFF | MI_ARB_ENABLE;

	i = emit_bb_start(batch_addr, ppgtt_flag, dw, i);

	/*
	 * Explicit preemption point after the batch returns.  On PTL/Xe3,
	 * force-preemption mid-flush (see MI_ARB_DISABLE comment below)
	 * corrupts pipeline state.  By placing MI_ARB_CHECK here — after the
	 * batch has fully retired — GuC can preempt this context cleanly (at
	 * a known-good ring position) instead of either:
	 *   (a) waiting the full preemption-timeout then force-preempting, or
	 *   (b) having IEGD's hangcheck misidentify the pending-preemption
	 *       window (start written, hw not yet written) as a real hang.
	 * Worst-case latency to reach this point = one render frame (~50 ms),
	 * well inside the 2 s hangcheck window.
	 */
	dw[i++] = MI_ARB_CHECK;

	/*
	 * Disable preemption before the post-batch render cache flush so that
	 * GuC cannot preempt the context while the PIPE_CONTROL CS_STALL is
	 * waiting for in-flight EU threads to drain.  On Xe3/PTL, mid-thread
	 * preemption during a pipeline-drain stall results in a broken context
	 * restore and a permanent CS_STALL hang (start_seqno written,
	 * hw_seqno never written).  Match Xe's ring_ops ordering:
	 * MI_ARB_DISABLE → render_cache_flush → seqno write → interrupt.
	 */
	dw[i++] = MI_ARB_ON_OFF | MI_ARB_DISABLE;

	i = emit_render_cache_flush(dw, i);

	i = emit_pipe_imm_ggtt(iegd_lrc_seqno_ggtt_addr(lrc), seqno, dw, i);

	i = emit_user_interrupt(dw, i);

	i = emit_pipe_control_to_ring_end(job->q->hwe, i);

	iegd_lrc_write_ring(lrc, dw, i * sizeof(*dw));
}

/**
 * __emit_job_blitter - Emit the command sequence for a blitter job, which includes
 * optionally invalidating the TLB, starting the batch buffer, flushing caches,
 * and writing the sequence number to GGTT for synchronization.
 *
 * @job: The job being emitted.
 * @lrc: The logical ring context associated with the job.
 * @batch_addr: The GPU address of the batch buffer to execute.
 * @seqno: The sequence number for this job, used for synchronization.
 */
static void __emit_job_blitter(struct iegd_lrc *lrc, u64 batch_addr, u32 seqno)
{
	u32 ppgtt_flag = get_ppgtt_flag();
	u32 dw[MAX_JOB_SIZE_DW] = {0};
	u32 i = 0;
	bool batch_invalidate_tlb = ppgtt_need_tlb_invalidation(lrc->ppgtt);

	if (batch_invalidate_tlb) {
		dw[i++] = preparser_disable(true);
		i = emit_flush_imm_ggtt(iegd_lrc_start_seqno_ggtt_addr(lrc), seqno, true, dw, i);
		dw[i++] = preparser_disable(false);
	} else {
		i = emit_store_imm_ggtt(iegd_lrc_start_seqno_ggtt_addr(lrc), seqno, dw, i);
	}

	i = emit_bb_start(batch_addr, ppgtt_flag, dw, i);

	/* Don't preempt fence signaling */
	dw[i++] = MI_ARB_ON_OFF | MI_ARB_DISABLE;
	i = emit_flush_imm_ggtt(iegd_lrc_seqno_ggtt_addr(lrc), seqno, false, dw, i);

	i = emit_user_interrupt(dw, i);

	iegd_lrc_write_ring(lrc, dw, i * sizeof(*dw));
}

/**
 * emit_job_blitter - Emit the command sequence for a blitter job across all
 * batch buffers associated with the job's queue, ensuring proper
 * synchronization and cache management.
 *
 * @job: The job being emitted.
 */
static void emit_job_blitter(struct iegd_guc_job *job)
{
	int i = 0;

	for (i = 0; i < job->q->num_batchbuffers; ++i) {
		__emit_job_blitter(job->q->lrc + i, job->batch_addr[i], job->seqno);
	}
}

/**
 * emit_job_render - Emit the command sequence for a render job across all
 * batch buffers associated with the job's queue, ensuring proper
 * synchronization, cache management, and visibility of rendering results.
 */
static void emit_job_render(struct iegd_guc_job *job)
{
	int i = 0;

	for (i = 0; i < job->q->num_batchbuffers; ++i) {
		__emit_job_render(job, job->q->lrc + i, job->batch_addr[i], job->seqno);
	}
}

static const struct iegd_ring_ops ring_ops_render = {
	.emit_job = emit_job_render,
};

static const struct iegd_ring_ops ring_ops_blitter = {
	.emit_job = emit_job_blitter,
};

/**
 * iegd_ring_ops_get - Return the ring operations structure for a given engine
 * class,which contains function pointers for emitting jobs on that class of
 * engine.
 */
const struct iegd_ring_ops *iegd_ring_ops_get(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return &ring_ops_render;
	case IEGD_ENGINE_CLASS_BLITTER:
		return &ring_ops_blitter;
	default:
		return NULL;
	}
}
