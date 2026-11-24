/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "vam.h"
#include "regs/cmn_engine_regs.h"
#include "regs/cmn_lrc_layout.h"
#include "instructions/xe_mi_commands.h"
#include "exec_internal.h"
#include "file_priv.h"
#include "hw_fence.h"
#include "buffer.h"

#define LRC_VALID (1 << 0)
#define LRC_PRIVILEGE (1 << 8)
#define LRC_ADDRESSING_MODE_SHIFT 3
#define LRC_LEGACY_64B_CONTEXT 3

#define NOP(x) (BIT(7) | (x))
#define LRI(count, flags) ((flags) << 6 | (count) | OAL_BUILD_BUG_ON_ZERO((count) >= BIT(6)))

#define _MASKED_FIELD(mask, value) ((mask) << 16 | (value))
#define MASKED_BIT_ENABLE(a)                                                                                           \
	({                                                                                                                 \
		typeof(a) _a = (a);                                                                                            \
		_MASKED_FIELD(_a, _a);                                                                                         \
	})
#define MASKED_BIT_DISABLE(a) (_MASKED_FIELD((a), 0))

#define POSTED BIT(0)
#define REG(x) (((x) >> 2) | OAL_BUILD_BUG_ON_ZERO((x) >= 0x200))
#define REG16(x) (((x) >> 9) | BIT(7) | OAL_BUILD_BUG_ON_ZERO((x) >= 0x10000)), (((x) >> 2) & 0x7f)
#define END 0

#define __iegd_lrc_pphwsp_offset iegd_lrc_pphwsp_offset

#define LRC_SEQNO_PPHWSP_OFFSET 512
#define LRC_START_SEQNO_PPHWSP_OFFSET (LRC_SEQNO_PPHWSP_OFFSET + 8)
#define LRC_PARALLEL_PPHWSP_OFFSET 2048
#define LRC_PPHWSP_SIZE SZ_4K

#define XE2_CTX_COMMON                                                                                                 \
	NOP(1),				 /* [0x00] */                                                                                  \
		LRI(15, POSTED), /* [0x01] */                                                                                  \
		REG16(0x244),	 /* [0x02] CTXT_SR_CTL */                                                                      \
		REG(0x034),		 /* [0x04] RING_BUFFER_HEAD */                                                                 \
		REG(0x030),		 /* [0x06] RING_BUFFER_TAIL */                                                                 \
		REG(0x038),		 /* [0x08] RING_BUFFER_START */                                                                \
		REG(0x03c),		 /* [0x0a] RING_BUFFER_CONTROL */                                                              \
		REG(0x168),		 /* [0x0c] BB_ADDR_UDW */                                                                      \
		REG(0x140),		 /* [0x0e] BB_ADDR */                                                                          \
		REG(0x110),		 /* [0x10] BB_STATE */                                                                         \
		REG(0x1c0),		 /* [0x12] BB_PER_CTX_PTR */                                                                   \
		REG(0x1c4),		 /* [0x14] RCS_INDIRECT_CTX */                                                                 \
		REG(0x1c8),		 /* [0x16] RCS_INDIRECT_CTX_OFFSET */                                                          \
		REG(0x180),		 /* [0x18] CCID */                                                                             \
		REG16(0x2b4),	 /* [0x1a] SEMAPHORE_TOKEN */                                                                  \
		REG(0x120),		 /* [0x1c] PRT_BB_STATE */                                                                     \
		REG(0x124),		 /* [0x1e] PRT_BB_STATE_UDW */                                                                 \
                                                                                                                       \
		NOP(1),			/* [0x20] */                                                                                   \
		LRI(9, POSTED), /* [0x21] */                                                                                   \
		REG16(0x3a8),	/* [0x22] CTX_TIMESTAMP */                                                                     \
		REG16(0x3ac),	/* [0x24] CTX_TIMESTAMP_UDW */                                                                 \
		REG(0x108),		/* [0x26] INDIRECT_RING_STATE */                                                               \
		REG16(0x284),	/* [0x28] dummy reg */                                                                         \
		REG16(0x280),	/* [0x2a] CS_ACC_CTR_THOLD */                                                                  \
		REG16(0x27c),	/* [0x2c] CS_CTX_SYS_PASID */                                                                  \
		REG16(0x278),	/* [0x2e] CS_CTX_ASID */                                                                       \
		REG16(0x274),	/* [0x30] PTBP_UDW */                                                                          \
		REG16(0x270)	/* [0x32] PTBP_LDW */

static const u8 xe2_rcs_offsets[] = {XE2_CTX_COMMON,

									 NOP(2),		 /* [0x34] */
									 LRI(2, POSTED), /* [0x36] */
									 REG16(0x5a8),	 /* [0x37] CONTEXT_SCHEDULING_ATTRIBUTES */
									 REG16(0x5ac),	 /* [0x39] PREEMPTION_STATUS */

									 NOP(6),	 /* [0x41] */
									 LRI(1, 0),	 /* [0x47] */
									 REG(0x0c8), /* [0x48] R_PWR_CLK_STATE */

									 END};

static const u8 xe2_bcs_offsets[] = {XE2_CTX_COMMON,

									 NOP(4 + 8 + 1), /* [0x34] */
									 LRI(2, POSTED), /* [0x41] */
									 REG16(0x200),	 /* [0x42] BCS_SWCTRL */
									 REG16(0x204),	 /* [0x44] BLIT_CCTL */

									 END};

/**
 * The per-platform tables are u8-encoded in @data. Decode @data and set the
 * addresses' offset and commands in @regs. The following encoding is used
 * for each byte. There are 2 steps: decoding commands and decoding addresses.
 *
 * Commands:
 * [7]: create NOPs - number of NOPs are set in lower bits
 * [6]: When creating MI_LOAD_REGISTER_IMM command, allow to set
 *      MI_LRI_FORCE_POSTED
 * [5:0]: Number of NOPs or registers to set values to in case of
 *        MI_LOAD_REGISTER_IMM
 *
 * Addresses: these are decoded after a MI_LOAD_REGISTER_IMM command by "count"
 * number of registers. They are set by using the REG/REG16 macros: the former
 * is used for offsets smaller than 0x200 while the latter is for values bigger
 * than that. Those macros already set all the bits documented below correctly:
 *
 * [7]: When a register offset needs more than 6 bits, use additional bytes, to
 *      follow, for the lower bits
 * [6:0]: Register offset, without considering the engine base.
 *
 * This function only tweaks the commands and register offsets. Values are not
 * filled out.
 */
static void set_offsets(u32 *regs, const u8 *data, const struct iegd_hw_engine *hwe)
{
	const u32 base = hwe->mmio_base;

	while (*data) {
		u8 count = 0;
		u8 flags = 0;

		if (*data & BIT(7)) { /* skip */
			count = *data++ & ~BIT(7);
			regs += count;
			continue;
		}

		count = *data & 0x3f;
		flags = *data >> 6;
		data++;

		*regs = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(count);
		if (flags & POSTED) {
			*regs |= MI_LRI_FORCE_POSTED;
		}
		*regs |= MI_LRI_LRM_CS_MMIO;
		regs++;

		do {
			u32 offset = 0;
			u8 v = 0;

			do {
				v = *data++;
				offset <<= 7;
				offset |= v & ~BIT(7);
			} while (v & BIT(7));

			regs[0] = base + (offset << 2);
			regs += 2;
		} while (--count);
	}

	*regs = MI_BATCH_BUFFER_END | BIT(0);
}

/**
 * Get the per-engine register offsets for the given engine class.
 * @param class The engine class for which to get the register offsets.
 * @return Pointer to the register offsets table, or NULL if the engine class
 *         is not supported.
 */
static const u8 *reg_offsets(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return xe2_rcs_offsets;
	case IEGD_ENGINE_CLASS_BLITTER:
		return xe2_bcs_offsets;
	default:
		return NULL;
	}
}

/**
 * Get the size of the LRC context for the given engine class.
 * @param class The engine class for which to get the LRC context size.
 * @return The size of the LRC context in bytes.
 */
u32 iegd_lrc_size(enum iegd_engine_class class)
{
	switch (class) {
	case IEGD_ENGINE_CLASS_RENDER:
		return 4 * SZ_4K; /* RCS */
	case IEGD_ENGINE_CLASS_BLITTER:
	default:
		return 2 * SZ_4K; /* BCS */
	}
}

/**
 * Set the context control register in @regs for the given engine.
 * @regs: The register array to set the context control register in
 * hwe: The engine for which to set the context control register
 */
static void set_context_control(u32 *regs)
{
	regs[CTX_CONTEXT_CONTROL] = MASKED_BIT_ENABLE(CTX_CTRL_INHIBIT_SYN_CTX_SWITCH) |
								MASKED_BIT_DISABLE(CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT) |
								CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT;
}

/**
 * Reset the STOP_RING bit in @regs for the given engine.
 * @regs: The register array to reset the STOP_RING bit in
 * hwe: The engine for which to reset the STOP_RING bit
 */
static void reset_stop_ring(u32 *regs)
{
	int x = 0;

	x = 0x70;
	regs[x + 1] &= ~STOP_RING;
	regs[x + 1] |= STOP_RING << 16;
}

/**
 * Get the offset of the ring buffer in the LRC context for the given LRC.
 * lrc: The LRC to get the ring buffer offset for
 * Returns the offset of the ring buffer in bytes
 */
static inline u32 __iegd_lrc_ring_offset(struct iegd_lrc *lrc) { return 0; }

/**
 * Get the offset of the PPHWSP in the LRC context for the given LRC.
 * lrc: The LRC to get the PPHWSP offset for
 * Returns the offset of the PPHWSP in bytes
 */
u32 iegd_lrc_pphwsp_offset(struct iegd_lrc *lrc) { return lrc->ring.size; }

/**
 * Get the offset of the sequence number in the LRC context for the given LRC.
 * lrc: The LRC to get the sequence number offset for
 * Returns the offset of the sequence number in bytes
 */
static inline u32 __iegd_lrc_seqno_offset(struct iegd_lrc *lrc)
{
	/* The seqno is stored in the driver-defined portion of PPHWSP */
	return iegd_lrc_pphwsp_offset(lrc) + LRC_SEQNO_PPHWSP_OFFSET;
}

/**
 * Get the offset of the start sequence number in the LRC context for the given LRC.
 * lrc: The LRC to get the start sequence number offset for
 * Returns the offset of the start sequence number in bytes
 */
static inline u32 __iegd_lrc_start_seqno_offset(struct iegd_lrc *lrc)
{
	/* The start seqno is stored in the driver-defined portion of PPHWSP */
	return iegd_lrc_pphwsp_offset(lrc) + LRC_START_SEQNO_PPHWSP_OFFSET;
}

/**
 * Get the offset of the parallel field in the LRC context for the given LRC.
 * lrc: The LRC to get the parallel field offset for
 * Returns the offset of the parallel field in bytes
 */
static inline u32 __iegd_lrc_parallel_offset(struct iegd_lrc *lrc)
{
	/* The parallel is stored in the driver-defined portion of PPHWSP */
	return iegd_lrc_pphwsp_offset(lrc) + LRC_PARALLEL_PPHWSP_OFFSET;
}

/**
 * Get the offset of the context registers in the LRC context for the given LRC.
 * lrc: The LRC to get the context registers offset for
 * Returns the offset of the context registers in bytes
 */
static inline u32 __iegd_lrc_regs_offset(struct iegd_lrc *lrc) { return iegd_lrc_pphwsp_offset(lrc) + LRC_PPHWSP_SIZE; }

#define DECL_MAP_ADDR_HELPERS(elem)                                                                                    \
	static inline void *__iegd_lrc_##elem##_map(struct iegd_lrc *lrc)                                                  \
	{                                                                                                                  \
		void *map = BUFFER_VIRT_ADDR(lrc->buf);                                                                        \
                                                                                                                       \
		map += __iegd_lrc_##elem##_offset(lrc);                                                                        \
		return map;                                                                                                    \
	}                                                                                                                  \
	static inline u32 __iegd_lrc_##elem##_ggtt_addr(struct iegd_lrc *lrc)                                              \
	{                                                                                                                  \
		return (u32)BUFFER_GGTT_ADDR(lrc->buf) + __iegd_lrc_##elem##_offset(lrc);                                      \
	}

DECL_MAP_ADDR_HELPERS(ring)
DECL_MAP_ADDR_HELPERS(pphwsp)
DECL_MAP_ADDR_HELPERS(seqno)
DECL_MAP_ADDR_HELPERS(regs)
DECL_MAP_ADDR_HELPERS(start_seqno)
DECL_MAP_ADDR_HELPERS(parallel)

#undef DECL_MAP_ADDR_HELPERS
/**
 * Get the GGTT address of the LRC context for the given LRC.
 * @lrc: The LRC to get the context address for
 * Returns the GGTT address of the LRC context
 */
u32 iegd_lrc_ggtt_addr(struct iegd_lrc *lrc) { return __iegd_lrc_pphwsp_ggtt_addr(lrc); }

/**
 * Write a value to a context register in the LRC context area.
 * @lrc: The LRC to write the context register to
 * reg_nr: The register number to write
 * val: The value to write to the context register
 */
void iegd_lrc_write_ctx_reg(struct iegd_lrc *lrc, int reg_nr, u32 val)
{
	void *map = __iegd_lrc_regs_map(lrc);

	map += reg_nr * sizeof(u32);
	*(u32 *)map = val;
}

/**
 * Initialize an empty LRC context for the given engine. This includes setting up
 * the context control register and resetting the STOP_RING bit.
 * @hwe: The engine for which to initialize the LRC context
 * Returns a pointer to the initialized LRC context data, or NULL on failure.
 */
static void *empty_lrc_data(struct iegd_hw_engine *hwe)
{
	void *data = NULL;
	u32 *regs = NULL;

	data = oal_zalloc(iegd_lrc_size(hwe->class));
	if (!data) {
		return NULL;
	}

	/* 1st page: Per-Process of HW status Page */
	regs = data + LRC_PPHWSP_SIZE;
	set_offsets(regs, reg_offsets(hwe->class), hwe);
	set_context_control(regs);
	reset_stop_ring(regs);

	return data;
}

/**
 * Set up the PPGTT for the given LRC by writing the PPGTT PDP4 descriptor to the
 * appropriate context registers.
 * @lrc: The LRC for which to set up the PPGTT
 */
static void iegd_lrc_set_ppgtt(struct iegd_lrc *lrc)
{
	u64 desc = ppgtt_get_descriptor(lrc->ppgtt);

	iegd_lrc_write_ctx_reg(lrc, CTX_PDP0_UDW, upper_32_bits(desc));
	iegd_lrc_write_ctx_reg(lrc, CTX_PDP0_LDW, lower_32_bits(desc));
}

/**
 * Write data to the ring buffer in the LRC, handling wraparound if necessary.
 * @lrc: The LRC to write the ring buffer for
 * ring: A pointer to the start of the ring buffer
 * data: A pointer to the data to write to the ring buffer
 * size: The size of the data to write, in bytes
 */
static void __iegd_lrc_write_ring(struct iegd_lrc *lrc, void *ring, const void *data, size_t size)
{
	ring += lrc->ring.tail;
	oal_memcpy(ring, data, size);
	lrc->ring.tail = (lrc->ring.tail + size) & (lrc->ring.size - 1);
}

/**
 * Write data to the ring buffer in the LRC, handling wraparound and alignment
 * if necessary.
 * @lrc: The LRC to write the ring buffer for
 * data: A pointer to the data to write to the ring buffer
 * size: The size of the data to write, in bytes
 */
void iegd_lrc_write_ring(struct iegd_lrc *lrc, const void *data, u32 size)
{
	size_t aligned_size = size;
	void *ring = NULL;
	u32 rhs = 0;

	aligned_size = ALIGN(size, 8);
	ring = __iegd_lrc_ring_map(lrc);

	rhs = lrc->ring.size - lrc->ring.tail;
	if (size > rhs) {
		__iegd_lrc_write_ring(lrc, ring, data, rhs);
		__iegd_lrc_write_ring(lrc, ring, data + rhs, size - rhs);
	} else {
		__iegd_lrc_write_ring(lrc, ring, data, size);
	}

	if (aligned_size > size) {
		u32 noop = MI_NOOP;

		__iegd_lrc_write_ring(lrc, ring, &noop, sizeof(noop));
	}
}

/**
 * Get the GGTT address of the LRC context descriptor for the given LRC.
 * @lrc: The LRC to get the descriptor address for
 * Returns the GGTT address of the LRC context descriptor
 */
u64 iegd_lrc_descriptor(struct iegd_lrc *lrc) { return lrc->desc | iegd_lrc_ggtt_addr(lrc); }

/** Get the GGTT address of the ring buffer for the given LRC.
 * @lrc: The LRC to get the ring buffer address for
 * Returns the GGTT address of the ring buffer
 */
u32 iegd_lrc_seqno_ggtt_addr(struct iegd_lrc *lrc) { return __iegd_lrc_seqno_ggtt_addr(lrc); }

/** Get the current value of the sequence number from the LRC context.
 * @lrc: The LRC to get the sequence number from
 * Returns the current value of the sequence number
 */
u32 iegd_lrc_seqno(struct iegd_lrc *lrc)
{
	void *map = __iegd_lrc_seqno_map(lrc);

	return oal_read_once(*(u32 *)map);
}

/** Get the current value of the start sequence number from the LRC context.
 * @lrc: The LRC to get the start sequence number from
 * Returns the current value of the start sequence number
 */
u32 iegd_lrc_start_seqno(struct iegd_lrc *lrc)
{
	void *map = __iegd_lrc_start_seqno_map(lrc);

	return oal_read_once(*(u32 *)map);
}

/**
 * Get the GGTT address of the parallel field in the LRC context.
 * @lrc: The LRC to get the parallel field address for
 * Returns the GGTT address of the parallel field
 */
u32 iegd_lrc_start_seqno_ggtt_addr(struct iegd_lrc *lrc) { return __iegd_lrc_start_seqno_ggtt_addr(lrc); }

/**
 * Get the GGTT address of the parallel field in the LRC context.
 * @lrc: The LRC to get the parallel field address for
 * Returns the GGTT address of the parallel field
 */
u32 iegd_lrc_parallel_ggtt_addr(struct iegd_lrc *lrc) { return __iegd_lrc_parallel_ggtt_addr(lrc); }

/**
 * Get a pointer to the parallel field in the LRC context.
 * @lrc: The LRC to get the parallel field pointer for
 * Returns a pointer to the parallel field
 */
void *iegd_lrc_parallel_map(struct iegd_lrc *lrc) { return __iegd_lrc_parallel_map(lrc); }

/**
 * Initialize an LRC for the given engine by allocating a buffer for the LRC
 * context and ring buffer, setting up the PPGTT, and writing the initial
 * context data.
 * @lrc: The LRC to initialize
 * hwe: The engine for which to initialize the LRC
 * ppgtt: The PPGTT to use for the LRC (must not be NULL)
 * ring_size: The size of the ring buffer to allocate for the LRC, in bytes
 * Returns 0 on success, or a negative error code on failure
 */
int iegd_lrc_init(struct iegd_lrc *lrc, struct iegd_hw_engine *hwe, struct iegd_ppgtt *ppgtt, size_t ring_size)
{
	void *init_data = NULL, *map = NULL;
	struct iegd_ggtt *ggtt = &hwe->dev->ggtt;
	u32 arb_enable = 0;

	lrc->ggtt = ggtt;
	lrc->ppgtt = ppgtt;

	lrc->buf = alloc_buffer(hwe->dev, ring_size + iegd_lrc_size(hwe->class), PAGE_SIZE, false);
	if (oal_is_err(lrc->buf)) {
		return (int)oal_ptr_err(lrc->buf);
	}

	/* Allocate pages and create CPU mapping */
	if (!vmap_buffer(lrc->buf)) {
		free_buffer(lrc->buf);
		lrc->buf = NULL;
		return -ENOMEM;
	}

	/* Bind to GGTT for GPU-visible access */
	if (!bind_buffer_to_ggtt(ggtt, lrc->buf)) {
		ERR("iegd_lrc_init: Failed to bind LRC to GGTT\n");
		free_buffer(lrc->buf);
		lrc->buf = NULL;
		return -ENOMEM;
	}

	lrc->ring.size = ring_size;
	lrc->ring.tail = 0;

	init_data = empty_lrc_data(hwe);
	if (!init_data) {
		unbind_buffer_from_ggtt(ggtt, lrc->buf);
		free_buffer(lrc->buf);
		lrc->buf = NULL;
		return -ENOMEM;
	}

	map = __iegd_lrc_pphwsp_map(lrc);
	oal_memcpy(map, init_data, iegd_lrc_size(hwe->class));
	oal_free(init_data);

	/* Set up PPGTT */
	iegd_lrc_set_ppgtt(lrc);

	iegd_lrc_write_ctx_reg(lrc, CTX_RING_START, __iegd_lrc_ring_ggtt_addr(lrc));
	iegd_lrc_write_ctx_reg(lrc, CTX_RING_HEAD, 0);
	iegd_lrc_write_ctx_reg(lrc, CTX_RING_TAIL, lrc->ring.tail);
	iegd_lrc_write_ctx_reg(lrc, CTX_RING_CTL, RING_CTL_SIZE(lrc->ring.size) | RING_VALID);

	lrc->desc = LRC_VALID;
	lrc->desc |= LRC_LEGACY_64B_CONTEXT << LRC_ADDRESSING_MODE_SHIFT;
	if (ppgtt) {
		lrc->desc |= LRC_PRIVILEGE;
	}

	/* Enable arbitration */
	arb_enable = MI_ARB_ON_OFF | MI_ARB_ENABLE;
	iegd_lrc_write_ring(lrc, &arb_enable, sizeof(arb_enable));

	map = __iegd_lrc_seqno_map(lrc);
	*(u64 *)map = 0ULL;

	map = __iegd_lrc_start_seqno_map(lrc);
	*(u64 *)map = 0ULL;

	iegd_hw_fence_ctx_init(&lrc->fence_ctx, hwe->dev, &hwe->fence_irq, __iegd_lrc_seqno_map(lrc),
						   hwe->class == IEGD_ENGINE_CLASS_RENDER ? "RCS0" : "BCS0");

	return 0;
}

/**
 * Clean up an LRC by unbinding it from the GGTT and freeing the buffer.
 * @lrc: The LRC to clean up
 */
void iegd_lrc_fini(struct iegd_lrc *lrc)
{
	if (lrc->buf) {
		if (lrc->ggtt) {
			unbind_buffer_from_ggtt(lrc->ggtt, lrc->buf);
		}
		free_buffer(lrc->buf);
		lrc->buf = NULL;
	}
}
