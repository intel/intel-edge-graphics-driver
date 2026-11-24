// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 *
 * Standalone PTL (Xe2) render copy batch builder.
 *
 * Emits the same batch buffer as xe2_render_copyfunc() / _gen9_render_op()
 * for linear surfaces, but WITHOUT calling any IGT library functions.
 * All dwords are written directly into a caller-provided uint32_t buffer.
 *
 * This is a header-only library — all functions are static. Include it
 * directly from any test program that needs render batch building.
 */
#ifndef BUILD_RENDER_BB_H
#define BUILD_RENDER_BB_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <iegd_ioctl.h>

/* Suppress -Wunused-function for functions not used by every consumer */
#ifdef __GNUC__
#define BB_UNUSED __attribute__((unused))
#else
#define BB_UNUSED
#endif

/* ── Surface descriptor ─────────────────────────────────────────────── */

struct render_surface
{
	uint32_t width;	 /* pixels */
	uint32_t height; /* pixels */
	uint32_t stride; /* bytes  (pitch) */
	uint32_t format; /* HW surface format (SURFACEFORMAT_*) */
	uint32_t tiling; /* 0=linear, 2=X, 3=Y/Yf/Ys, 1=Tile64 */
	uint32_t mocs_index;
	uint64_t gpu_addr;			 /* GPU virtual address of the GPUVM */
	uint32_t compression_format; /* UNIFIED_COMPRESSION_FORMAT for DW12;
									0 if surface is not backed by a COMP_EN PAT entry.
									Ignored by HW unless the underlying PPGTT PAT has
									COMP_EN=1. */
};

struct render_rect
{
	uint32_t x, y;
	uint32_t w, h;
};

struct render_pos
{
	uint32_t x, y;
};

/* ── Render mode ─────────────────────────────────────────────────────── */

enum render_mode
{
	RENDER_MODE_COPY,	 /* 1:1 copy of entire src to dst @ pos (NEAREST) */
	RENDER_MODE_TEXTURE, /* texture-map entire src to dst_rect (BILINEAR)  */
};

/* ── HW constants (PTL / Xe2) ───────────────────────────────────────── */

/* GEN4_3D(pipeline, opcode, subopcode) */
#define GEN4_3D(p, o, s) ((3u << 29) | ((p) << 27) | ((o) << 24) | ((s) << 16))

/* MI instructions */
#define MI_BATCH_BUFFER_END (0x0Au << 23)

/* MI_FLUSH_DW — BCS cache flush command header (add CCS flag as needed).
 * The 4-DW variant of this instruction is defined further below as MI_FLUSH_DW;
 * this bare opcode is used with an explicit length field where needed. */
#define MI_FLUSH_DW_CMD (0x26u << 23)
#define MI_FLUSH_DW_CCS (1u << 16) /* flush CCS L1 alongside DW flush */

/* XY_CTRL_SURF_COPY_BLT — blitter cmd
 * On Xe2/Xe3 (IP >= 20) it copies between flat-ccs compressed and plain surfaces
 *
 * DW0 = cmd | src_direct(bit 21) | dst_direct(bit 20) | ccs_size[18:9]
 * DW1 = src_addr[31:0]
 * DW2 = src_addr[47:32] | src_mocs[31:28]
 * DW3 = dst_addr[31:0]
 * DW4 = dst_addr[47:32] | dst_mocs[31:28]
 *
 * ccs_size = (num_4K_pages_of_surface - 1); XE2_CCS_SIZE_MASK = 10 bits, so
 * each command covers up to 1024 pages = 4 MB of surface. */
#define XY_CTRL_SURF_COPY_BLT ((2u << 29) | (0x48u << 22) | 3u)
#define XY_CTRL_SURF_SRC_DIRECT (1u << 21) /* set: src is linear buffer */
#define XY_CTRL_SURF_DST_DIRECT (1u << 20) /* clear: dst is compressed surface (writes CCS) */
#define XY_CTRL_SURF_SIZE_SHIFT 9		   /* XE2_CCS_SIZE_MASK = GENMASK(18,9) */
#define XY_CTRL_SURF_MOCS_SHIFT 28		   /* XE2_XY_CTRL_SURF_MOCS_INDEX_MASK = GENMASK(31,28) */
#define XY_CTRL_SURF_MAX_PAGES 1024		   /* per-command surface page cap */

/* Pipeline select */
#define G4X_PIPELINE_SELECT GEN4_3D(1, 1, 4)
#define PIPELINE_SELECT_3D 0
#define GEN9_PIPELINE_SELECTION_MASK (3u << 8)

/* State base address */
#define GEN4_STATE_BASE_ADDRESS GEN4_3D(0, 1, 1)
#define BASE_ADDRESS_MODIFY 1u

/* State SIP */
#define GEN4_STATE_SIP GEN4_3D(0, 1, 2)

/* Push constant alloc */
#define GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_VS GEN4_3D(3, 1, 0x12)
#define GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_HS GEN4_3D(3, 1, 0x13)
#define GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_DS GEN4_3D(3, 1, 0x14)
#define GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_GS GEN4_3D(3, 1, 0x15)
#define GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_PS GEN4_3D(3, 1, 0x16)

/* Binding table pool */
#define GEN4_3DSTATE_BINDING_TABLE_POOL_ALLOC GEN4_3D(3, 1, 0x19)

/* Viewport */
#define GEN7_3DSTATE_VIEWPORT_STATE_POINTERS_CC GEN4_3D(3, 0, 0x23)
#define GEN8_3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP GEN4_3D(3, 0, 0x21)

/* URB */
#define GEN7_3DSTATE_URB_VS GEN4_3D(3, 0, 0x30)
#define GEN7_3DSTATE_URB_GS GEN4_3D(3, 0, 0x33)
#define GEN7_3DSTATE_URB_HS GEN4_3D(3, 0, 0x31)
#define GEN7_3DSTATE_URB_DS GEN4_3D(3, 0, 0x32)

/* CC / blend */
#define GEN7_3DSTATE_BLEND_STATE_POINTERS GEN4_3D(3, 0, 0x24)
#define GEN6_3DSTATE_CC_STATE_POINTERS GEN4_3D(3, 0, 0x0E)

/* Multisample */
#define GEN8_3DSTATE_MULTISAMPLE GEN4_3D(3, 0, 0x0D)
#define GEN6_3DSTATE_SAMPLE_MASK GEN4_3D(3, 0, 0x18)

/* Null state group */
#define GEN8_3DSTATE_WM_HZ_OP GEN4_3D(3, 0, 0x52)

/* HS */
#define GEN7_3DSTATE_CONSTANT_HS GEN4_3D(3, 0, 0x19)
#define GEN7_3DSTATE_HS GEN4_3D(3, 0, 0x1B)
#define GEN7_3DSTATE_BINDING_TABLE_POINTERS_HS GEN4_3D(3, 0, 0x27)
#define GEN8_3DSTATE_SAMPLER_STATE_POINTERS_HS GEN4_3D(3, 0, 0x2C)

/* TE */
#define GEN7_3DSTATE_TE GEN4_3D(3, 0, 0x1C)

/* GS */
#define GEN6_3DSTATE_CONSTANT_GS GEN4_3D(3, 0, 0x16)
#define GEN6_3DSTATE_GS GEN4_3D(3, 0, 0x11)
#define GEN7_3DSTATE_BINDING_TABLE_POINTERS_GS GEN4_3D(3, 0, 0x29)
#define GEN7_3DSTATE_SAMPLER_STATE_POINTERS_GS GEN4_3D(3, 0, 0x2E)

/* DS */
#define GEN7_3DSTATE_CONSTANT_DS GEN4_3D(3, 0, 0x1A)
#define GEN7_3DSTATE_DS GEN4_3D(3, 0, 0x1D)
#define GEN7_3DSTATE_BINDING_TABLE_POINTERS_DS GEN4_3D(3, 0, 0x28)
#define GEN8_3DSTATE_SAMPLER_STATE_POINTERS_DS GEN4_3D(3, 0, 0x2D)

/* VS */
#define GEN6_3DSTATE_CONSTANT_VS GEN4_3D(3, 0, 0x15)
#define GEN6_3DSTATE_VS GEN4_3D(3, 0, 0x10)
#define GEN7_3DSTATE_BINDING_TABLE_POINTERS_VS GEN4_3D(3, 0, 0x26)
#define GEN7_3DSTATE_SAMPLER_STATE_POINTERS_VS GEN4_3D(3, 0, 0x2B)

/* Streamout */
#define GEN7_3DSTATE_STREAMOUT GEN4_3D(3, 0, 0x1E)

/* Clip */
#define GEN6_3DSTATE_CLIP GEN4_3D(3, 0, 0x12)

/* SBE / raster / SF */
#define GEN7_3DSTATE_SBE GEN4_3D(3, 0, 0x1F)
#define GEN8_3DSTATE_SBE_SWIZ GEN4_3D(3, 0, 0x51)
#define GEN8_3DSTATE_RASTER GEN4_3D(3, 0, 0x50)
#define GEN6_3DSTATE_SF GEN4_3D(3, 0, 0x13)

/* PS / WM */
#define GEN6_3DSTATE_WM GEN4_3D(3, 0, 0x14)
#define GEN6_3DSTATE_CONSTANT_PS GEN4_3D(3, 0, 0x17)
#define GEN7_3DSTATE_PS GEN4_3D(3, 0, 0x20)
#define GEN8_3DSTATE_PS_BLEND GEN4_3D(3, 0, 0x4D)
#define GEN8_3DSTATE_PS_EXTRA GEN4_3D(3, 0, 0x4F)

/* Depth / stencil */
#define GEN8_3DSTATE_WM_DEPTH_STENCIL GEN4_3D(3, 0, 0x4E)
#define GEN7_3DSTATE_DEPTH_BUFFER GEN4_3D(3, 0, 0x05)
#define GEN8_3DSTATE_HIER_DEPTH_BUFFER GEN4_3D(3, 0, 0x07)
#define GEN8_3DSTATE_STENCIL_BUFFER GEN4_3D(3, 0, 0x06)

/* Drawing rectangle (Xe2 fast variant) */
#define GENXE2_3DSTATE_DRAWING_RECTANGLE_FAST GEN4_3D(3, 0, 0)

/* Vertex buffers / elements */
#define GEN4_3DSTATE_VERTEX_BUFFERS GEN4_3D(3, 0, 8)
#define GEN4_3DSTATE_VERTEX_ELEMENTS GEN4_3D(3, 0, 9)

/* VF */
#define GEN8_3DSTATE_VF_TOPOLOGY GEN4_3D(3, 0, 0x4B)
#define GEN8_3DSTATE_VF GEN4_3D(3, 0, 0x0C)
#define GEN8_3DSTATE_VF_INSTANCING GEN4_3D(3, 0, 0x49)
#define GEN8_3DSTATE_SCISSOR_STATE_POINTERS GEN4_3D(3, 0, 0x0F)

/* Primitive */
#define GEN4_3DPRIMITIVE GEN4_3D(3, 3, 0)

/* Binding table pointer for PS */
#define GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS GEN4_3D(3, 0, 0x2A)
#define GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS GEN4_3D(3, 0, 0x2F)

/* ── Bit-field constants ────────────────────────────────────────────── */

#define GEN8_SBE_FORCE_URB_ENTRY_READ_LENGTH (1u << 29)
#define GEN8_SBE_FORCE_URB_ENTRY_READ_OFFSET (1u << 28)
#define GEN7_SBE_NUM_OUTPUTS_SHIFT 22
#define GEN7_SBE_URB_ENTRY_READ_LENGTH_SHIFT 11
#define GEN8_SBE_URB_ENTRY_READ_OFFSET_SHIFT 5
#define GEN9_SBE_ACTIVE_COMPONENT_XYZW 3

#define GEN8_RASTER_FRONT_WINDING_CCW (1u << 21)
#define GEN8_RASTER_CULL_NONE (1u << 16)

#define GEN8_3DSTATE_PS_PERSPECTIVE_PIXEL_BARYCENTRIC (1u << 11)
#define GEN6_3DSTATE_WM_SAMPLER_COUNT_SHIFT 27
#define GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT 18
#define GEN8_3DSTATE_PS_MAX_THREADS_SHIFT 23
#define GEN6_3DSTATE_WM_16_DISPATCH_ENABLE (1u << 1)
#define GEN6_3DSTATE_WM_DISPATCH_START_GRF_0_SHIFT 16
#define GENXE_KERNEL0_PACKING_POLICY 24
#define GENXE_KERNEL0_POLY_PACK16_FIXED 3

#define GEN8_PS_BLEND_HAS_WRITEABLE_RT (1u << 30)
#define GEN8_PS_BLEND_COLOR_BUFFER_BLEND_ENABLE (1u << 29)
#define GEN8_PSX_PIXEL_SHADER_VALID (1u << 31)
#define GEN8_PSX_ATTRIBUTE_ENABLE (1u << 8)

/* VB/VE defines */
#define VERTEX_SIZE (3 * 4) /* 12 bytes per vertex */
#define GEN8_VB0_BUFFER_ADDR_MOD_EN (1u << 14)
#define VB0_BUFFER_PITCH_SHIFT 0
#define GEN6_VE0_VALID (1u << 25)
#define VE0_FORMAT_SHIFT 16
#define VE0_OFFSET_SHIFT 0
#define VE1_VFCOMPONENT_0_SHIFT 28
#define VE1_VFCOMPONENT_1_SHIFT 24
#define VE1_VFCOMPONENT_2_SHIFT 20
#define VE1_VFCOMPONENT_3_SHIFT 16
#define GEN4_VFCOMPONENT_STORE_0 2
#define GEN4_VFCOMPONENT_STORE_SRC 1
#define GEN4_VFCOMPONENT_STORE_1_FLT 3

/* Surface format enums */
#define SURFACEFORMAT_R32G32B32A32_FLOAT 0x000
#define SURFACEFORMAT_R16G16_SSCALED 0x0F6
#define SURFACEFORMAT_R32G32_FLOAT 0x085
#define SURFACEFORMAT_B8G8R8A8_UNORM 0x0C0
#define SURFACEFORMAT_R8_UNORM 0x140
#define SURFACEFORMAT_R8G8_UNORM 0x0C8
#define SURFACEFORMAT_R16G16B16A16_FLOAT 0x10A
#define SURFACEFORMAT_B10G10R10A2_UNORM 0x0D1

/* UNIFIED_COMPRESSION_FORMAT enum, from RENDER_SURFACE_STATE DW12 bits 3:0.
 * Source of truth:
 * mesa/src/intel/genxml/gen200.xml <enum name="UNIFIED_COMPRESSION_FORMAT">.
 *
 * IEGD tests use these values for flat-CCS surfaces on Xe2+/Xe3 paths.
 * Keep this table consistent with kernel programming and validation data
 * when adding new formats.
 *
 * Only valid when the surface is backed by a PAT entry with COMP_EN=1. */
#define CMF_R8 0x0
#define CMF_R8_G8 0x1
#define CMF_R8_G8_B8_A8 0x2	   /* B8G8R8A8_UNORM, R8G8B8A8_UNORM (+SRGB, UINT, X-variants), YCRCB */
#define CMF_R10_G10_B10_A2 0x3 /* R10G10B10A2 / B10G10R10A2 variants */
#define CMF_R11_G11_B10 0x4	   /* R11G11B10_FLOAT, R9G9B9E5 shared-exp */
#define CMF_R16 0x5			   /* R16 UNORM/SNORM/UINT/SINT/FLOAT */
#define CMF_R16_G16 0x6
#define CMF_R16_G16_B16_A16 0x7 /* R16G16B16A16 all types incl. FLOAT */
#define CMF_R32 0x8
#define CMF_R32_G32 0x9
#define CMF_R32_G32_B32_A32 0xA
#define CMF_Y16_U16_Y16_V16 0xB
#define CMF_ML8 0xF /* BC1-7, ETC, EAC */

/* Surface type */
#define SURFACE_2D 1

/* Tiling modes in RENDER_SURFACE_STATE DW0 bits[13:12] on Xe2/Xe3.
 * Source: mesa/src/intel/genxml/xe2.xml <field name="Tile Mode">.
 *
 * Important naming note for test code:
 * - IEGD_TILING_4 (ioctl ABI) is the legacy userspace name for the layout
 *   this test stack treats as Tile64 super-tile ordering in GPU VA.
 * - Therefore these tests intentionally map IEGD_TILING_4 -> TILEMODE_TILE64
 *   for render surface state programming.
 * - The hardware tile field value 2 (often called TILE4/Yf in BLT docs)
 *   represents flat row-major 4KB tiles and does not match this VA ordering.
 */
#define TILEMODE_LINEAR 0
#define TILEMODE_TILE64 1
#define TILEMODE_XMAJOR 2

/**
 * @brief Convert IEGD_TILING_* (ioctl ABI) to TILEMODE_* (HW surface state).
 * @param iegd_tiling Value from iegd_fb_info.tiling (IEGD_TILING_LINEAR/X/4)
 * @return HW tiling mode for render_surface.tiling.
 *
 * IEGD_TILING_4 is mapped to TILEMODE_TILE64 intentionally for this test
 * stack's Tile64 super-tile VA ordering (see note above).
 */
static inline uint32_t iegd_tiling_to_tilemode(uint32_t iegd_tiling)
{
	switch (iegd_tiling) {
	case IEGD_TILING_X:
		return TILEMODE_XMAJOR;
	case IEGD_TILING_4:
		return TILEMODE_TILE64;
	default:
		return TILEMODE_LINEAR;
	}
}

/* Rect topology */
#define _3DPRIM_RECTLIST 0x0F

/* Sampler wrap */
#define TEXCOORDMODE_CLAMP 2

/* Sampler filter (min/mag_filter field values) */
#define MAPFILTER_NEAREST 0
#define MAPFILTER_LINEAR 1
#define SAMPLER_SS0_MIN_FILTER_SHIFT 14
#define SAMPLER_SS0_MAG_FILTER_SHIFT 17

/* Blend factors (HW enum values used in gen8_blend_state bitfields) */
#define BLENDFACTOR_ONE 0x01
#define BLENDFACTOR_CONST_ALPHA 0x08
#define BLENDFACTOR_ZERO 0x11
#define BLENDFACTOR_INV_CONST_ALPHA 0x18

/* ── State area layout ──────────────────────────────────────────────── */
#define BATCH_STATE_SPLIT 2048 /* byte offset where state data starts */

/* ── Xe2 pixel shader kernel ────────────────────────────────────────── */
static const uint32_t xe2_render_copy_kernel[] = {
	0x8010005b, 0x200002a0, 0x020a0604, 0x06640104, 0x8010005b, 0x710402a8, 0x020a2000, 0x06140104,
	0x8010005b, 0x200002a0, 0x020a0634, 0x06440104, 0x8010005b, 0x720402a8, 0x020a2000, 0x06540204,
	0x80122031, 0x0c240000, 0x20027114, 0x00800000, 0x8010c031, 0x00000004, 0x58000c24, 0x00c40000,
};

/* ── Helper: convert float to uint32_t (bit-exact) ─────────────────── */
/**
 * @brief Reinterpret a float as a uint32_t (type-punning helper).
 * @param f Float value.
 * @return Bit-identical uint32_t representation.
 */
static inline uint32_t f2u(float f)
{
	union
	{
		float f;
		uint32_t u;
	} v;
	v.f = f;
	return v.u;
}

/* ── Helper: align up ───────────────────────────────────────────────── */
/**
 * @brief Align a value up to the next multiple of a power-of-two alignment.
 * @param v Value to align.
 * @param a Alignment (must be a power of 2).
 * @return Aligned value.
 */
static inline uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

/**
 * @brief Build a complete batch buffer for a PTL (Xe2) render operation
 *
 * Supports two modes:
 *   - RENDER_MODE_COPY: 1:1 copy of src_rect to dst at dst_rect.(x,y).
 *     dst_rect.(w,h) are ignored (derived from src_rect). Uses NEAREST sampling.
 *   - RENDER_MODE_TEXTURE: Texture-map src_rect onto dst_rect, which may be
 *     larger or smaller than src_rect (scaling). Uses BILINEAR sampling.
 *
 * @param batch      Caller-provided buffer, must be zeroed,
 *                   at least BATCH_STATE_SPLIT + state area bytes
 * @param batch_addr GPU virtual address of this batch buffer
 * @param mode       RENDER_MODE_COPY or RENDER_MODE_TEXTURE
 * @param src        Source surface descriptor
 * @param src_rect   Region of src to sample (normalized tex coords derived)
 * @param dst        Destination surface descriptor
 * @param dst_rect   Destination rectangle to render into
 * @return Total number of command dwords (before BATCH_STATE_SPLIT)
 */
static BB_UNUSED uint32_t render_build_batch(uint32_t *batch, uint64_t batch_addr, enum render_mode mode,
											 const struct render_surface *src, const struct render_rect *src_rect,
											 const struct render_surface *dst, const struct render_rect *dst_rect)
{
	/* ── cmd = command pointer, st = state pointer ───────────── */
	uint32_t ci = 0;									/* command index (dwords) */
	uint32_t si = BATCH_STATE_SPLIT / sizeof(uint32_t); /* state index        */

	/* Destination rectangle */
	uint32_t dst_x = dst_rect->x;
	uint32_t dst_y = dst_rect->y;
	/* Copy mode: w/h come from src_rect; texture mode: w/h from dst_rect */
	uint32_t dst_w = (mode == RENDER_MODE_COPY) ? src_rect->w : dst_rect->w;
	uint32_t dst_h = (mode == RENDER_MODE_COPY) ? src_rect->h : dst_rect->h;

	/* Normalized texture coordinates from src_rect */
	float u_min = (float)src_rect->x / (float)src->width;
	float u_max = (float)(src_rect->x + src_rect->w) / (float)src->width;
	float v_min = (float)src_rect->y / (float)src->height;
	float v_max = (float)(src_rect->y + src_rect->h) / (float)src->height;

	/* ────────────────────────────────────────────────────────────
	 *  STATE AREA  (bytes 2048 .. 8191)
	 * ──────────────────────────────────────────────────────────── */

	/* ---- Binding table (32-byte aligned, 32 bytes) ---- */
	si = align_up(si, 32 / 4);
	uint32_t binding_table_off = si * 4; /* byte offset */
	uint32_t bt_idx = si;
	si += 32 / 4; /* reserve 8 dwords (32 bytes) */

	/* ---- DST surface state (64-byte aligned, 64 bytes = 16 dwords) ---- */
	si = align_up(si, 64 / 4);
	uint32_t dst_ss_off = si * 4;
	{
		uint32_t fmt = dst->format;
		/* ss0: surface_type=SURFACE_2D, format, halign=1, valign=1, tiling */
		batch[si + 0] = ((uint32_t)SURFACE_2D << 29) | (fmt << 18) | (1u << 16) | /* vertical_alignment = 1 */
						(1u << 14) |											  /* horizontal_alignment = 1 */
						((uint32_t)dst->tiling << 12);
		/* ss1: mocs — Xe2 RSS DW1[28:24] */
		batch[si + 1] = ((uint32_t)dst->mocs_index & 0x1fu) << 24;
		/* ss2: width-1, height-1 */
		batch[si + 2] = ((dst->height - 1) << 16) | (dst->width - 1);
		/* ss3: pitch-1 (bytes) */
		batch[si + 3] = dst->stride - 1;
		/* ss5: mip_tail_start_lod = 0xf for Tile64 */
		if (dst->tiling == TILEMODE_TILE64) {
			batch[si + 5] = 0xfu << 8;
		}
		/* ss7: channel select R=4 G=5 B=6 A=7 */
		batch[si + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		/* ss8/ss9: base address */
		batch[si + 8] = (uint32_t)(dst->gpu_addr);
		batch[si + 9] = (uint32_t)(dst->gpu_addr >> 32);
		/* ss12: Xe3 UNIFIED_COMPRESSION_FORMAT (bits 3:0); ignored unless PAT COMP_EN=1.
		 * Xe2 encodings differ — see the WARNING on the CMF_* defines. */
		batch[si + 12] = dst->compression_format & 0xfu;
	}
	batch[bt_idx + 0] = dst_ss_off; /* binding_table[0] = dst */
	si += 16;

	/* ---- SRC surface state (64-byte aligned, 64 bytes = 16 dwords) ---- */
	si = align_up(si, 64 / 4);
	uint32_t src_ss_off = si * 4;
	{
		uint32_t fmt = src->format;
		batch[si + 0] =
			((uint32_t)SURFACE_2D << 29) | (fmt << 18) | (1u << 16) | (1u << 14) | ((uint32_t)src->tiling << 12);
		batch[si + 1] = ((uint32_t)src->mocs_index & 0x1fu) << 24;
		batch[si + 2] = ((src->height - 1) << 16) | (src->width - 1);
		batch[si + 3] = src->stride - 1;
		/* ss5: mip_tail_start_lod = 0xf for Tile64 */
		if (src->tiling == TILEMODE_TILE64) {
			batch[si + 5] = 0xfu << 8;
		}
		batch[si + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		batch[si + 8] = (uint32_t)(src->gpu_addr);
		batch[si + 9] = (uint32_t)(src->gpu_addr >> 32);
		batch[si + 12] = src->compression_format & 0xfu;
	}
	batch[bt_idx + 1] = src_ss_off; /* binding_table[1] = src */
	si += 16;

	/* ---- Sampler state (64-byte aligned, 16 bytes = 4 dwords) ---- */
	si = align_up(si, 64 / 4);
	uint32_t sampler_off = si * 4;
	{
		/* ss0: filter mode depends on render mode */
		uint32_t filter = (mode == RENDER_MODE_TEXTURE) ? MAPFILTER_LINEAR : MAPFILTER_NEAREST;
		batch[si + 0] = (filter << SAMPLER_SS0_MIN_FILTER_SHIFT) | (filter << SAMPLER_SS0_MAG_FILTER_SHIFT);
		/* ss3: r/t/s wrap = CLAMP(2) */
		batch[si + 3] = (TEXCOORDMODE_CLAMP << 0) | (TEXCOORDMODE_CLAMP << 3) | (TEXCOORDMODE_CLAMP << 6);
	}
	si += 4;

	/* ---- PS kernel (64-byte aligned) ---- */
	si = align_up(si, 64 / 4);
	uint32_t kernel_off = si * 4;
	memcpy(&batch[si], xe2_render_copy_kernel, sizeof(xe2_render_copy_kernel));
	si += sizeof(xe2_render_copy_kernel) / 4;

	/* ---- Vertex buffer data (8-byte aligned, 9 dwords) ---- */
	si = align_up(si, 8 / 4);
	uint32_t vb_off = si * 4;
	{
		/*
		 * Tex coords map src_rect region, normalized by src dimensions.
		 * Dst coords: from dst_rect.
		 */

		/* Vertex 0: bottom-right of dest rect, tex=(u_max, v_max) */
		batch[si++] = (uint32_t)(int16_t)(dst_y + dst_h) << 16 | (uint32_t)(int16_t)(dst_x + dst_w);
		batch[si++] = f2u(u_max);
		batch[si++] = f2u(v_max);

		/* Vertex 1: bottom-left of dest rect, tex=(u_min, v_max) */
		batch[si++] = (uint32_t)(int16_t)(dst_y + dst_h) << 16 | (uint32_t)(int16_t)(dst_x);
		batch[si++] = f2u(u_min);
		batch[si++] = f2u(v_max);

		/* Vertex 2: top-left of dest rect, tex=(u_min, v_min) */
		batch[si++] = (uint32_t)(int16_t)(dst_y) << 16 | (uint32_t)(int16_t)(dst_x);
		batch[si++] = f2u(u_min);
		batch[si++] = f2u(v_min);
	}

	/* ---- CC state (64-byte aligned, 6 dwords = 24 bytes) ---- */
	si = align_up(si, 64 / 4);
	uint32_t cc_state_off = si * 4;
	si += 6; /* gen6_color_calc_state: all zeros */

	/* ---- Blend state (64-byte aligned, 33 dwords = 132 bytes) ---- */
	si = align_up(si, 64 / 4);
	uint32_t blend_state_off = si * 4;
	{
		/* bs0 = 0 (already zeroed) */
		/* bs[0..15]: 2 dwords each */
		for (int i = 0; i < 16; i++) {
			uint32_t bs_dw0 = 0;
			/* source_blend_factor[26:30] = BLENDFACTOR_ONE */
			bs_dw0 |= (uint32_t)BLENDFACTOR_ONE << 26;
			/* dest_blend_factor[21:25] = BLENDFACTOR_ZERO */
			bs_dw0 |= (uint32_t)BLENDFACTOR_ZERO << 21;
			/* color_blend_func[18:20] = ADD = 0 */
			/* color_buffer_blend[31] = 0 */
			batch[si + 1 + i * 2 + 0] = bs_dw0;

			uint32_t bs_dw1 = 0;
			/* pre_blend_color_clamp[1] = 1 */
			bs_dw1 |= (1u << 1);
			batch[si + 1 + i * 2 + 1] = bs_dw1;
		}
	}
	si += 33;

	/* ---- CC viewport (32-byte aligned, 2 dwords = 8 bytes) ---- */
	si = align_up(si, 32 / 4);
	uint32_t cc_viewport_off = si * 4;
	batch[si + 0] = f2u(-1.0e35f); /* min_depth */
	batch[si + 1] = f2u(1.0e35f);  /* max_depth */
	si += 2;

	/* ---- SF/clip viewport (64-byte aligned, 16 dwords = 64 bytes) ---- */
	si = align_up(si, 64 / 4);
	uint32_t sf_clip_viewport_off = si * 4;
	{
		/* viewport m00..m32 = 0, pad0 = 0 (8 dwords) */
		/* guardband: xmin=0, xmax=1.0, ymin=0, ymax=1.0 */
		batch[si + 8 + 0] = f2u(0.0f); /* xmin */
		batch[si + 8 + 1] = f2u(1.0f); /* xmax */
		batch[si + 8 + 2] = f2u(0.0f); /* ymin */
		batch[si + 8 + 3] = f2u(1.0f); /* ymax */
									   /* pad1: 4 floats = 0 */
	}
	si += 16;

	/* ---- Scissor rect (64-byte aligned, 2 dwords = 8 bytes) ---- */
	si = align_up(si, 64 / 4);
	uint32_t scissor_off = si * 4;
	/* All zeros = no scissor */
	si += 2;

	/* ────────────────────────────────────────────────────────────
	 *  COMMAND AREA  (bytes 0 .. 2047)
	 * ──────────────────────────────────────────────────────────── */

	/* 1. Pipeline select ---------------------------------------- */
	batch[ci++] = G4X_PIPELINE_SELECT | PIPELINE_SELECT_3D | GEN9_PIPELINE_SELECTION_MASK;

	/* 2. State SIP ---------------------------------------------- */
	batch[ci++] = GEN4_STATE_SIP | (3 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* 3. Push constants ----------------------------------------- */
	batch[ci++] = GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_VS;
	batch[ci++] = 0;
	batch[ci++] = GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_HS;
	batch[ci++] = 0;
	batch[ci++] = GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_DS;
	batch[ci++] = 0;
	batch[ci++] = GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_GS;
	batch[ci++] = 0;
	batch[ci++] = GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_PS;
	batch[ci++] = 0;

	/* 4. STATE_BASE_ADDRESS (gen>=20 path: DWL=20, total 22) --- */
	batch[ci++] = GEN4_STATE_BASE_ADDRESS | 20;
	/* general base */
	batch[ci++] = BASE_ADDRESS_MODIFY;
	batch[ci++] = 0;
	/* stateless data port */
	batch[ci++] = BASE_ADDRESS_MODIFY;
	/* surface state base = batch address */
	batch[ci++] = (uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY;
	batch[ci++] = (uint32_t)(batch_addr >> 32);
	/* dynamic state base = batch address */
	batch[ci++] = (uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY;
	batch[ci++] = (uint32_t)(batch_addr >> 32);
	/* indirect object */
	batch[ci++] = 0;
	batch[ci++] = 0;
	/* instruction base = batch address */
	batch[ci++] = (uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY;
	batch[ci++] = (uint32_t)(batch_addr >> 32);
	/* general state buffer size */
	batch[ci++] = 0xfffff000 | 1;
	/* dynamic state buffer size */
	batch[ci++] = (1u << 12) | 1;
	/* indirect object buffer size */
	batch[ci++] = 0xfffff000 | 1;
	/* instruction buffer size */
	batch[ci++] = (1u << 12) | 1;
	/* bindless surface state base (3 dwords) */
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	/* bindless sampler base (3 dwords, gen>=20 only) */
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* 5. Binding table pool alloc ------------------------------- */
	batch[ci++] = GEN4_3DSTATE_BINDING_TABLE_POOL_ALLOC | 2;
	batch[ci++] = (uint32_t)(batch_addr);
	batch[ci++] = (uint32_t)(batch_addr >> 32);
	batch[ci++] = 1u << 12;

	/* 6. Viewport state pointers -------------------------------- */
	batch[ci++] = GEN7_3DSTATE_VIEWPORT_STATE_POINTERS_CC;
	batch[ci++] = cc_viewport_off;
	batch[ci++] = GEN8_3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP;
	batch[ci++] = sf_clip_viewport_off;

	/* 7. URB ----------------------------------------------------- */
	{
		uint32_t vs_entries = 64;
		uint32_t vs_size = 2;
		uint32_t vs_start = 4;

		batch[ci++] = GEN7_3DSTATE_URB_VS;
		batch[ci++] = vs_entries | ((vs_size - 1) << 16) | (vs_start << 25);
		batch[ci++] = GEN7_3DSTATE_URB_GS;
		batch[ci++] = vs_start << 25;
		batch[ci++] = GEN7_3DSTATE_URB_HS;
		batch[ci++] = vs_start << 25;
		batch[ci++] = GEN7_3DSTATE_URB_DS;
		batch[ci++] = vs_start << 25;
	}

	/* 8. CC (blend + cc state pointers) ------------------------- */
	batch[ci++] = GEN7_3DSTATE_BLEND_STATE_POINTERS;
	batch[ci++] = blend_state_off | 1;
	batch[ci++] = GEN6_3DSTATE_CC_STATE_POINTERS;
	batch[ci++] = cc_state_off | 1;

	/* 9. Multisample -------------------------------------------- */
	batch[ci++] = GEN8_3DSTATE_MULTISAMPLE;
	batch[ci++] = 0;
	batch[ci++] = GEN6_3DSTATE_SAMPLE_MASK;
	batch[ci++] = 1;

	/* 10. Null state -------------------------------------------- */
	/* WM_HZ_OP (gen>=20: 6 dwords) */
	batch[ci++] = GEN8_3DSTATE_WM_HZ_OP | (6 - 2);
	batch[ci++] = 0; /* extra dword for gen>=20 */
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* HS (constant + state + binding + sampler) */
	batch[ci++] = GEN7_3DSTATE_CONSTANT_HS | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN7_3DSTATE_HS | (9 - 2);
	for (int i = 0; i < 8; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN7_3DSTATE_BINDING_TABLE_POINTERS_HS;
	batch[ci++] = 0;
	batch[ci++] = GEN8_3DSTATE_SAMPLER_STATE_POINTERS_HS;
	batch[ci++] = 0;

	/* TE */
	batch[ci++] = GEN7_3DSTATE_TE | (4 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* GS (constant + state + binding + sampler) */
	batch[ci++] = GEN6_3DSTATE_CONSTANT_GS | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN6_3DSTATE_GS | (10 - 2);
	for (int i = 0; i < 9; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN7_3DSTATE_BINDING_TABLE_POINTERS_GS;
	batch[ci++] = 0;
	batch[ci++] = GEN7_3DSTATE_SAMPLER_STATE_POINTERS_GS;
	batch[ci++] = 0;

	/* DS (constant + state + binding + sampler) */
	batch[ci++] = GEN7_3DSTATE_CONSTANT_DS | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN7_3DSTATE_DS | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN7_3DSTATE_BINDING_TABLE_POINTERS_DS;
	batch[ci++] = 0;
	batch[ci++] = GEN8_3DSTATE_SAMPLER_STATE_POINTERS_DS;
	batch[ci++] = 0;

	/* VS (constant + binding + sampler + state) */
	batch[ci++] = GEN6_3DSTATE_CONSTANT_VS | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN7_3DSTATE_BINDING_TABLE_POINTERS_VS;
	batch[ci++] = 0;
	batch[ci++] = GEN7_3DSTATE_SAMPLER_STATE_POINTERS_VS;
	batch[ci++] = 0;

	batch[ci++] = GEN6_3DSTATE_VS | (9 - 2);
	for (int i = 0; i < 8; i++) {
		batch[ci++] = 0;
	}

	/* 11. Streamout ---------------------------------------------- */
	batch[ci++] = GEN7_3DSTATE_STREAMOUT | (5 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* 12. Clip --------------------------------------------------- */
	batch[ci++] = GEN6_3DSTATE_CLIP | (4 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* 13. SF (SBE + SBE_SWIZ + RASTER + SF) --------------------- */
	batch[ci++] = GEN7_3DSTATE_SBE | (6 - 2);
	batch[ci++] = (1u << GEN7_SBE_NUM_OUTPUTS_SHIFT) | GEN8_SBE_FORCE_URB_ENTRY_READ_LENGTH |
				  GEN8_SBE_FORCE_URB_ENTRY_READ_OFFSET | (1u << GEN7_SBE_URB_ENTRY_READ_LENGTH_SHIFT) |
				  (1u << GEN8_SBE_URB_ENTRY_READ_OFFSET_SHIFT);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = GEN9_SBE_ACTIVE_COMPONENT_XYZW;
	batch[ci++] = 0;

	batch[ci++] = GEN8_3DSTATE_SBE_SWIZ | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	batch[ci++] = GEN8_3DSTATE_RASTER | (5 - 2);
	batch[ci++] = GEN8_RASTER_FRONT_WINDING_CCW | GEN8_RASTER_CULL_NONE;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	batch[ci++] = GEN6_3DSTATE_SF | (4 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* 14. PS state ---------------------------------------------- */
	/* WM */
	batch[ci++] = GEN6_3DSTATE_WM | (2 - 2);
	batch[ci++] = GEN8_3DSTATE_PS_PERSPECTIVE_PIXEL_BARYCENTRIC;

	/* CONSTANT_PS */
	batch[ci++] = GEN6_3DSTATE_CONSTANT_PS | (11 - 2);
	for (int i = 0; i < 10; i++) {
		batch[ci++] = 0;
	}

	/* PS (12 dwords) */
	batch[ci++] = GEN7_3DSTATE_PS | (12 - 2);
	batch[ci++] = kernel_off | 1; /* kernel offset | Xe2 flag */
	batch[ci++] = 0;			  /* kernel hi */
	batch[ci++] = (1u << GEN6_3DSTATE_WM_SAMPLER_COUNT_SHIFT) | (2u << GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT);
	batch[ci++] = 0; /* scratch */
	batch[ci++] = 0; /* scratch hi */
	batch[ci++] = (62u << GEN8_3DSTATE_PS_MAX_THREADS_SHIFT) | GEN6_3DSTATE_WM_16_DISPATCH_ENABLE;
	batch[ci++] = (6u << GEN6_3DSTATE_WM_DISPATCH_START_GRF_0_SHIFT) |
				  ((uint32_t)GENXE_KERNEL0_POLY_PACK16_FIXED << GENXE_KERNEL0_PACKING_POLICY);
	batch[ci++] = 0; /* kernel 1 */
	batch[ci++] = 0; /* kernel 1 hi */
	batch[ci++] = 0; /* kernel 2 */
	batch[ci++] = 0; /* kernel 2 hi */

	/* PS_BLEND */
	batch[ci++] = GEN8_3DSTATE_PS_BLEND | (2 - 2);
	batch[ci++] = GEN8_PS_BLEND_HAS_WRITEABLE_RT;

	/* PS_EXTRA */
	batch[ci++] = GEN8_3DSTATE_PS_EXTRA | (2 - 2);
	batch[ci++] = GEN8_PSX_PIXEL_SHADER_VALID | GEN8_PSX_ATTRIBUTE_ENABLE;

	/* 15. Binding table / sampler pointers for PS --------------- */
	batch[ci++] = GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS;
	batch[ci++] = binding_table_off;

	batch[ci++] = GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS;
	batch[ci++] = sampler_off;

	/* 16. Scissor ------------------------------------------------ */
	batch[ci++] = GEN8_3DSTATE_SCISSOR_STATE_POINTERS;
	batch[ci++] = scissor_off;

	/* 17. Depth / stencil ---------------------------------------- */
	/* WM_DEPTH_STENCIL */
	batch[ci++] = GEN8_3DSTATE_WM_DEPTH_STENCIL | (4 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* DEPTH_BUFFER (HAS_4TILE: 10 dwords) */
	batch[ci++] = GEN7_3DSTATE_DEPTH_BUFFER | (10 - 2);
	for (int i = 0; i < 9; i++) {
		batch[ci++] = 0;
	}

	/* HIER_DEPTH_BUFFER (5 dwords) */
	batch[ci++] = GEN8_3DSTATE_HIER_DEPTH_BUFFER | (5 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* STENCIL_BUFFER (5 dwords) */
	batch[ci++] = GEN8_3DSTATE_STENCIL_BUFFER | (5 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* gen>=20: no CLEAR_PARAMS */

	/* 18. Drawing rectangle (Xe2 fast) -------------------------- */
	batch[ci++] = GENXE2_3DSTATE_DRAWING_RECTANGLE_FAST | (4 - 2);
	batch[ci++] = 0;
	batch[ci++] = ((dst->height - 1) << 16) | (dst->width - 1);
	batch[ci++] = 0;

	/* 19. Vertex buffer ----------------------------------------- */
	batch[ci++] = GEN4_3DSTATE_VERTEX_BUFFERS | (1 + 4 * 1 - 2);
	batch[ci++] = GEN8_VB0_BUFFER_ADDR_MOD_EN | (VERTEX_SIZE << VB0_BUFFER_PITCH_SHIFT);
	/* VB address = batch_addr + vb_off */
	batch[ci++] = (uint32_t)(batch_addr + vb_off);
	batch[ci++] = (uint32_t)((batch_addr + vb_off) >> 32);
	batch[ci++] = 3 * VERTEX_SIZE; /* buffer size */

	/* 20. Vertex elements --------------------------------------- */
	batch[ci++] = GEN4_3DSTATE_VERTEX_ELEMENTS | (3 * 2 + 1 - 2);
	/* Element 0: VUE header (store 0,0,0,0) */
	batch[ci++] = GEN6_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << VE0_FORMAT_SHIFT);
	batch[ci++] =
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_0_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_1_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_3_SHIFT);
	/* Element 1: destination (R16G16_SSCALED at offset 0) */
	batch[ci++] = GEN6_VE0_VALID | (SURFACEFORMAT_R16G16_SSCALED << VE0_FORMAT_SHIFT) | (0 << VE0_OFFSET_SHIFT);
	batch[ci++] = (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
				  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) |
				  (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
				  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT);
	/* Element 2: tex coord (R32G32_FLOAT at offset 4) */
	batch[ci++] = GEN6_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << VE0_FORMAT_SHIFT) | (4 << VE0_OFFSET_SHIFT);
	batch[ci++] = (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
				  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) |
				  (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
				  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT);

	/* 21. VF topology ------------------------------------------- */
	batch[ci++] = GEN8_3DSTATE_VF_TOPOLOGY;
	batch[ci++] = _3DPRIM_RECTLIST;

	/* 22. Primitive --------------------------------------------- */
	batch[ci++] = GEN8_3DSTATE_VF | (2 - 2);
	batch[ci++] = 0;

	batch[ci++] = GEN8_3DSTATE_VF_INSTANCING | (3 - 2);
	batch[ci++] = 0;
	batch[ci++] = 0;

	batch[ci++] = GEN4_3DPRIMITIVE | (7 - 2);
	batch[ci++] = 0;
	batch[ci++] = 3; /* vertex count */
	batch[ci++] = 0;
	batch[ci++] = 1; /* instance count */
	batch[ci++] = 0;
	batch[ci++] = 0;

	/* 23. Batch buffer end -------------------------------------- */
	batch[ci++] = MI_BATCH_BUFFER_END;

	return ci;
}

/* ══════════════════════════════════════════════════════════════════════
 *  3D PRIMITIVE BUILDER — build_primitive_start / build_primitive /
 *                         build_primitive_end
 *
 *  Supports: GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_LINE_LOOP,
 *            GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN
 *
 *  Batch layout:
 *    commands  → grow from offset 0 upward   (ctx->ci)
 *    state     → grow from batch top downward (ctx->si)
 *    Fail if the two regions overlap.
 *
 *  Vertex coordinates are NDC floats (−1…+1), stored as R32G32_FLOAT.
 *  The viewport transform (VPT) converts NDC → screen-space.
 * ══════════════════════════════════════════════════════════════════════ */

/* ── Primitive topology constants ─────────────────────────────────── */
#define _3DPRIM_POINTLIST 1
#define _3DPRIM_LINELIST 2
#define _3DPRIM_LINESTRIP 3
#define _3DPRIM_TRILIST 4
#define _3DPRIM_TRISTRIP 5
#define _3DPRIM_TRIFAN 6
#define _3DPRIM_LINELOOP 16

#define PRIM_VERTEX_SIZE 8 /* 8 bytes per vertex (R32G32_FLOAT) */

/* PIPE_CONTROL */
#define GFX3_PIPE_CONTROL ((3u << 29) | (3u << 27) | (2u << 24) | (0u << 16))
#define PIPE_CONTROL_CS_STALL (1u << 20)
#define PIPE_CONTROL_RT_FLUSH (1u << 12)
#define PIPE_CONTROL_ISA_CACHE_INV (1u << 11)
#define PIPE_CONTROL_DC_FLUSH (1u << 5)
#define PIPE_CONTROL_STATE_CACHE_INV (1u << 2)

/* ── Xe2 solid-color pixel shader template kernel (hand-assembled) ─
 *
 *  Template that writes a solid color to render target 0.  The RGBA
 *  immediates default to red (1.0, 0.0, 0.0, 1.0) but are patched
 *  per draw by build_primitive_color(), which copies this template
 *  into a new allocation and overwrites dwords 3, 7, 11, and 15
 *  with the caller-supplied IEEE-754 RGBA values.
 *
 *    (W) mov (16|M0)  r12.0<1>:ud  <imm>:ud   // R  [dword 3]
 *    (W) mov (16|M0)  r13.0<1>:ud  <imm>:ud   // G  [dword 7]
 *    (W) mov (16|M0)  r14.0<1>:ud  <imm>:ud   // B  [dword 11]
 *    (W) mov (16|M0)  r15.0<1>:ud  <imm>:ud   // A  [dword 15]
 *    (W) send.rc (16|M0) null r12 null:0 {EOT} // RT write
 *
 *  MOV encoding from IGT gpgpu_fill gen2000 binary.
 *  send.rc encoding from proven xe2_render_copy_kernel.
 * ─────────────────────────────────────────────────────────────────── */
static const uint32_t ps_solid_color_kernel[] = {
	0x80100061, 0x0c054220, 0x00000000, 0x3F800000, /* mov r12 = 1.0 (R) */
	0x80100061, 0x0d054220, 0x00000000, 0x00000000, /* mov r13 = 0.0 (G) */
	0x80100061, 0x0e054220, 0x00000000, 0x00000000, /* mov r14 = 0.0 (B) */
	0x80100061, 0x0f054220, 0x00000000, 0x3F800000, /* mov r15 = 1.0 (A) */
	0x8010c031, 0x00000004, 0x58000c24, 0x00c40000, /* send.rc r12 EOT   */
};

/* ── Fill mode constants ──────────────────────────────────────────── */
#define PRIM_FILL_SOLID 0
#define PRIM_FILL_WIREFRAME 1

/* ── Primitive builder context ────────────────────────────────────── */
struct primitive_ctx
{
	uint32_t *batch;
	uint64_t batch_addr;
	uint32_t batch_dwords; /* total size in dwords */
	uint32_t ci;		   /* command index (grows up) */
	uint32_t si;		   /* state index   (grows down) */
	uint64_t fb_gpu;
	uint32_t fb_w, fb_h, fb_stride;
	uint32_t fb_tiling;
	uint32_t kernel_si;	   /* dword index of PS kernel (for color patching) */
	uint32_t cur_fill;	   /* current fill mode (PRIM_FILL_*) */
	float cur_point_w;	   /* current point width (pixels) */
	float cur_line_w;	   /* current line width (pixels)  */
	uint32_t cur_color[4]; /* current RGBA as IEEE-754 bits */
	int color_valid;	   /* non-zero once first color has been set */
};

/* ── Primitive draw descriptor ────────────────────────────────────── */
struct primitive_draw
{
	uint32_t topology;	/* _3DPRIM_* constant                  */
	const float *verts; /* flat NDC float pairs: x0,y0,x1,y1… */
	uint32_t nverts;	/* number of vertices                  */
	float color[4];		/* RGBA (0.0–1.0)                      */
	uint32_t fill;		/* PRIM_FILL_SOLID or PRIM_FILL_WIREFRAME */
	float size;			/* point/line size in pixels (0 = keep current) */
	int has_color;		/* non-zero: apply color[]; 0: keep current */
};

/**
 * @brief Allocate dwords from the top of a batch buffer (growing down)
 *
 * Generic allocator shared by both primitive and blit builders.
 *
 * @param ci          Current command index (low watermark, grows up)
 * @param si          Pointer to state index (high watermark, grows down)
 * @param batch_dwords Total batch buffer size in dwords
 * @param ndwords     Number of dwords to allocate
 * @param align_bytes Alignment in bytes (must be power of two)
 * @return Byte offset of allocated region, or (uint32_t)-1 on overflow
 */
static uint32_t batch_alloc_top(uint32_t ci, uint32_t *si, uint32_t batch_dwords, uint32_t ndwords,
								uint32_t align_bytes)
{
	if (*si > batch_dwords) {
		*si = batch_dwords;
	}
	uint32_t adw = align_bytes / 4;
	if (adw == 0) {
		adw = 1;
	}
	uint32_t s = *si;
	if (s < ndwords) {
		return (uint32_t)-1;
	}
	s -= ndwords;
	s &= ~(adw - 1);
	if (ci >= s) {
		return (uint32_t)-1;
	}
	*si = s;
	return s * 4;
}

static uint32_t prim_alloc_top(struct primitive_ctx *ctx, uint32_t ndwords, uint32_t align_bytes)
{
	return batch_alloc_top(ctx->ci, &ctx->si, ctx->batch_dwords, ndwords, align_bytes);
}

/**
 * @brief Initialize the primitive batch buffer context and emit shared pipeline state
 *
 * Sets up binding tables, surface states, viewport, clip, and render
 * pipeline commands shared by all subsequent draw calls.
 *
 * @param ctx        Primitive context to initialize
 * @param batch      Caller-provided zeroed batch buffer
 * @param batch_addr GPU virtual address of the batch buffer
 * @param batch_size Total batch buffer size in bytes
 * @param fb_gpu     GPU address of the framebuffer surface
 * @param fb_w       Framebuffer width in pixels
 * @param fb_h       Framebuffer height in pixels
 * @param fb_stride  Framebuffer stride in bytes
 * @param fb_tiling  HW tiling mode (TILEMODE_LINEAR / TILEMODE_XMAJOR / TILEMODE_TILE64)
 * @return 0 on success, -1 on failure
 */
static BB_UNUSED int build_primitive_start(struct primitive_ctx *ctx, uint32_t *batch, uint64_t batch_addr,
										   uint32_t batch_size, uint64_t fb_gpu, uint32_t fb_w, uint32_t fb_h,
										   uint32_t fb_stride, uint32_t fb_tiling)
{
	int i;

	memset(ctx, 0, sizeof(*ctx));
	ctx->batch = batch;
	ctx->batch_addr = batch_addr;
	ctx->batch_dwords = batch_size / 4;
	ctx->ci = 0;
	ctx->si = ctx->batch_dwords;
	ctx->fb_gpu = fb_gpu;
	ctx->fb_w = fb_w;
	ctx->fb_h = fb_h;
	ctx->fb_stride = fb_stride;
	ctx->fb_tiling = fb_tiling;

	memset(batch, 0, batch_size);

	/* ── allocate shared state (top → down) ─────────────────── */

	/* Binding table (32-byte aligned, 8 dwords) */
	uint32_t binding_table_off = prim_alloc_top(ctx, 8, 32);
	if (binding_table_off == (uint32_t)-1) {
		return -1;
	}
	uint32_t bt_si = ctx->si;

	/* DST surface state (64-byte aligned, 16 dwords) */
	uint32_t dst_ss_off = prim_alloc_top(ctx, 16, 64);
	if (dst_ss_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		uint32_t fmt = SURFACEFORMAT_B8G8R8A8_UNORM;
		batch[s + 0] = ((uint32_t)SURFACE_2D << 29) | (fmt << 18) | (1u << 16) | (1u << 14) | (fb_tiling << 12);
		batch[s + 2] = ((fb_h - 1) << 16) | (fb_w - 1);
		batch[s + 3] = fb_stride - 1;
		if (fb_tiling == TILEMODE_TILE64) {
			batch[s + 5] = 0xfu << 8;
		}
		batch[s + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		batch[s + 8] = (uint32_t)(fb_gpu);
		batch[s + 9] = (uint32_t)(fb_gpu >> 32);
	}
	batch[bt_si + 0] = dst_ss_off;

	/* PS kernel (64-byte aligned) */
	uint32_t kernel_off = prim_alloc_top(ctx, sizeof(ps_solid_color_kernel) / 4, 64);
	if (kernel_off == (uint32_t)-1) {
		return -1;
	}
	memcpy(&batch[ctx->si], ps_solid_color_kernel, sizeof(ps_solid_color_kernel));
	ctx->kernel_si = ctx->si; /* save for color patching */

	/* CC state (64-byte aligned, 6 dwords) */
	uint32_t cc_state_off = prim_alloc_top(ctx, 6, 64);
	if (cc_state_off == (uint32_t)-1) {
		return -1;
	}

	/* Blend state (64-byte aligned, 33 dwords) */
	uint32_t blend_state_off = prim_alloc_top(ctx, 33, 64);
	if (blend_state_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		for (i = 0; i < 16; i++) {
			batch[s + 1 + i * 2 + 0] = (uint32_t)BLENDFACTOR_ONE << 26 | (uint32_t)BLENDFACTOR_ZERO << 21;
			batch[s + 1 + i * 2 + 1] = 1u << 1;
		}
	}

	/* CC viewport (32-byte aligned, 2 dwords) */
	uint32_t cc_vp_off = prim_alloc_top(ctx, 2, 32);
	if (cc_vp_off == (uint32_t)-1) {
		return -1;
	}
	batch[ctx->si + 0] = f2u(-1.0e35f);
	batch[ctx->si + 1] = f2u(1.0e35f);

	/* SF/clip viewport (64-byte aligned, 16 dwords) */
	uint32_t sf_clip_vp_off = prim_alloc_top(ctx, 16, 64);
	if (sf_clip_vp_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		float hw = (float)fb_w * 0.5f;
		float hh = (float)fb_h * 0.5f;
		/* Viewport transform: NDC (-1..+1) → screen pixels */
		batch[s + 0] = f2u(hw);	  /* m00: ScaleX  */
		batch[s + 1] = f2u(-hh);  /* m11: ScaleY (flip Y) */
		batch[s + 2] = f2u(0.5f); /* m22: ScaleZ  */
		batch[s + 3] = f2u(hw);	  /* m30: TranslateX */
		batch[s + 4] = f2u(hh);	  /* m31: TranslateY */
		batch[s + 5] = f2u(0.5f); /* m32: TranslateZ */
		/* Wide guardband in NDC-relative units (like Iris: ~±17x, ±30x) */
		batch[s + 8] = f2u(-17.0f);
		batch[s + 9] = f2u(17.0f);
		batch[s + 10] = f2u(-30.0f);
		batch[s + 11] = f2u(30.0f);
		/* Viewport extents */
		batch[s + 12] = f2u(0.0f);
		batch[s + 13] = f2u((float)(fb_w - 1));
		batch[s + 14] = f2u(0.0f);
		batch[s + 15] = f2u((float)(fb_h - 1));
	}

	/* Scissor rect (64-byte aligned, 2 dwords) */
	uint32_t scissor_off = prim_alloc_top(ctx, 2, 64);
	if (scissor_off == (uint32_t)-1) {
		return -1;
	}

	/* Sampler state (64-byte aligned, 4 dwords — empty) */
	uint32_t sampler_off = prim_alloc_top(ctx, 4, 64);
	if (sampler_off == (uint32_t)-1) {
		return -1;
	}

	/* ── emit pipeline commands (bottom → up) ───────────────── */
	uint32_t ci = 0;
#define OUT(v)                                                                                                         \
	do {                                                                                                               \
		batch[ci++] = (v);                                                                                             \
	} while (0)

	/* 1. Pipeline select */
	OUT(G4X_PIPELINE_SELECT | PIPELINE_SELECT_3D | GEN9_PIPELINE_SELECTION_MASK);

	/* 2. State SIP */
	OUT(GEN4_STATE_SIP | (3 - 2));
	OUT(0);
	OUT(0);

	/* 3. Push constants */
	OUT(GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_VS);
	OUT(0);
	OUT(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_HS);
	OUT(0);
	OUT(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_DS);
	OUT(0);
	OUT(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_GS);
	OUT(0);
	OUT(GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_PS);
	OUT(0);

	/* 4. STATE_BASE_ADDRESS (gen>=20: 22 dwords) */
	OUT(GEN4_STATE_BASE_ADDRESS | 20);
	OUT(BASE_ADDRESS_MODIFY);
	OUT(0);
	OUT(BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr >> 32));
	OUT((uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr >> 32));
	OUT(0);
	OUT(0);
	OUT((uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr >> 32));
	OUT(0xfffff000 | 1);				/* general state buf size: unlimited */
	OUT((batch_size & 0xfffff000) | 1); /* dynamic state buf size: batch_size */
	OUT(0xfffff000 | 1);				/* indirect obj buf size: unlimited  */
	OUT((batch_size & 0xfffff000) | 1); /* instruction buf size: batch_size  */
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);

	/* 5. Binding table pool */
	OUT(GEN4_3DSTATE_BINDING_TABLE_POOL_ALLOC | 2);
	OUT((uint32_t)(batch_addr));
	OUT((uint32_t)(batch_addr >> 32));
	OUT(batch_size & 0xfffff000); /* pool size: batch_size */

	/* 6. Viewport pointers */
	OUT(GEN7_3DSTATE_VIEWPORT_STATE_POINTERS_CC);
	OUT(cc_vp_off);
	OUT(GEN8_3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP);
	OUT(sf_clip_vp_off);

	/* 7. URB */
	{
		uint32_t vs_entries = 64, vs_size = 2, vs_start = 4;
		OUT(GEN7_3DSTATE_URB_VS);
		OUT(vs_entries | ((vs_size - 1) << 16) | (vs_start << 25));
		OUT(GEN7_3DSTATE_URB_GS);
		OUT(vs_start << 25);
		OUT(GEN7_3DSTATE_URB_HS);
		OUT(vs_start << 25);
		OUT(GEN7_3DSTATE_URB_DS);
		OUT(vs_start << 25);
	}

	/* 8. CC / blend */
	OUT(GEN7_3DSTATE_BLEND_STATE_POINTERS);
	OUT(blend_state_off | 1);
	OUT(GEN6_3DSTATE_CC_STATE_POINTERS);
	OUT(cc_state_off | 1);

	/* 9. Multisample */
	OUT(GEN8_3DSTATE_MULTISAMPLE);
	OUT(0);
	OUT(GEN6_3DSTATE_SAMPLE_MASK);
	OUT(1);

	/* 10. WM_HZ_OP (6 dw) */
	OUT(GEN8_3DSTATE_WM_HZ_OP | (6 - 2));
	for (i = 0; i < 5; i++) {
		OUT(0);
	}

	/* Null stages: HS */
	OUT(GEN7_3DSTATE_CONSTANT_HS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_HS | (9 - 2));
	for (i = 0; i < 8; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_HS);
	OUT(0);
	OUT(GEN8_3DSTATE_SAMPLER_STATE_POINTERS_HS);
	OUT(0);

	/* TE */
	OUT(GEN7_3DSTATE_TE | (4 - 2));
	for (i = 0; i < 3; i++) {
		OUT(0);
	}

	/* GS */
	OUT(GEN6_3DSTATE_CONSTANT_GS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN6_3DSTATE_GS | (10 - 2));
	for (i = 0; i < 9; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_GS);
	OUT(0);
	OUT(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_GS);
	OUT(0);

	/* DS */
	OUT(GEN7_3DSTATE_CONSTANT_DS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_DS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_DS);
	OUT(0);
	OUT(GEN8_3DSTATE_SAMPLER_STATE_POINTERS_DS);
	OUT(0);

	/* VS */
	OUT(GEN6_3DSTATE_CONSTANT_VS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_VS);
	OUT(0);
	OUT(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_VS);
	OUT(0);
	OUT(GEN6_3DSTATE_VS | (9 - 2));
	for (i = 0; i < 8; i++) {
		OUT(0);
	}

	/* 11. Streamout */
	OUT(GEN7_3DSTATE_STREAMOUT | (5 - 2));
	for (i = 0; i < 4; i++) {
		OUT(0);
	}

	/* 12. Clip — Perspective Divide Disable, Guardband Test Enable */
	OUT(GEN6_3DSTATE_CLIP | (4 - 2));
	OUT(0);
	OUT(0x84000200); /* DW2: GB test enable, clip enable, PerspDivDisable */
	OUT(0);

	/* 13. SBE + SBE_SWIZ + RASTER + SF */
	OUT(GEN7_3DSTATE_SBE | (6 - 2));
	OUT(GEN8_SBE_FORCE_URB_ENTRY_READ_LENGTH | GEN8_SBE_FORCE_URB_ENTRY_READ_OFFSET |
		(1u << GEN7_SBE_URB_ENTRY_READ_LENGTH_SHIFT) | (0u << GEN8_SBE_URB_ENTRY_READ_OFFSET_SHIFT));
	OUT(0);
	OUT(0);
	OUT(GEN9_SBE_ACTIVE_COMPONENT_XYZW);
	OUT(0);

	OUT(GEN8_3DSTATE_SBE_SWIZ | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}

	OUT(GEN8_3DSTATE_RASTER | (5 - 2));
	OUT(GEN8_RASTER_FRONT_WINDING_CCW | GEN8_RASTER_CULL_NONE);
	OUT(0);
	OUT(0);
	OUT(0);

	/* SF: line width 1.0 (U3.7 = 128 at bits[21:12]),
	 *     point width 8.0 (U8.3 = 64 at bits[10:0]),
	 *     point width source = State (bit 11) */
	OUT(GEN6_3DSTATE_SF | (4 - 2));
	OUT((128u << 12) | (1u << 1)); /* DW1: line width 1.0, VPT ENABLE */
	OUT(0);						   /* DW2 */
	OUT((1u << 11) | 64);		   /* DW3: point from state, 8.0 */
	ctx->cur_line_w = 1.0f;
	ctx->cur_point_w = 8.0f;

	/* 14. PS state */
	OUT(GEN6_3DSTATE_WM | (2 - 2));
	OUT(GEN8_3DSTATE_PS_PERSPECTIVE_PIXEL_BARYCENTRIC);

	OUT(GEN6_3DSTATE_CONSTANT_PS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}

	/* PS (12 dwords) — solid color: 0 samplers, 1 BT entry */
	OUT(GEN7_3DSTATE_PS | (12 - 2));
	OUT(kernel_off | 1);
	OUT(0);
	OUT(1u << GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT);
	OUT(0);
	OUT(0);
	OUT((62u << GEN8_3DSTATE_PS_MAX_THREADS_SHIFT) | GEN6_3DSTATE_WM_16_DISPATCH_ENABLE);
	OUT((6u << GEN6_3DSTATE_WM_DISPATCH_START_GRF_0_SHIFT) |
		((uint32_t)GENXE_KERNEL0_POLY_PACK16_FIXED << GENXE_KERNEL0_PACKING_POLICY));
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);

	OUT(GEN8_3DSTATE_PS_BLEND | (2 - 2));
	OUT(GEN8_PS_BLEND_HAS_WRITEABLE_RT);

	OUT(GEN8_3DSTATE_PS_EXTRA | (2 - 2));
	OUT(GEN8_PSX_PIXEL_SHADER_VALID);

	/* 15. Binding / sampler pointers */
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS);
	OUT(binding_table_off);
	OUT(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS);
	OUT(sampler_off);

	/* 16. Scissor */
	OUT(GEN8_3DSTATE_SCISSOR_STATE_POINTERS);
	OUT(scissor_off);

	/* 17. Depth / stencil */
	OUT(GEN8_3DSTATE_WM_DEPTH_STENCIL | (4 - 2));
	OUT(0);
	OUT(0);
	OUT(0);

	OUT(GEN7_3DSTATE_DEPTH_BUFFER | (10 - 2));
	for (i = 0; i < 9; i++) {
		OUT(0);
	}
	OUT(GEN8_3DSTATE_HIER_DEPTH_BUFFER | (5 - 2));
	for (i = 0; i < 4; i++) {
		OUT(0);
	}
	OUT(GEN8_3DSTATE_STENCIL_BUFFER | (5 - 2));
	for (i = 0; i < 4; i++) {
		OUT(0);
	}

	/* 18. Drawing rectangle */
	OUT(GENXE2_3DSTATE_DRAWING_RECTANGLE_FAST | (4 - 2));
	OUT(0);
	OUT(((fb_h - 1) << 16) | (fb_w - 1));
	OUT(0);

	/* 19. Vertex elements (2 VEs: VUE header + position).
	 *     The clip/SF units read position from VUE slot 1.
	 *     VE0 → VUE[0] = header (0,0,0,0)
	 *     VE1 → VUE[1] = position (x,y,0,1) */
	OUT(GEN4_3DSTATE_VERTEX_ELEMENTS | (2 * 2 + 1 - 2));
	/* VE0: VUE header — all zeros */
	OUT(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << VE0_FORMAT_SHIFT));
	OUT((GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_0_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_1_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_3_SHIFT));
	/* VE1: Position — R32G32_FLOAT → (x, y, 0, 1.0) */
	OUT(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << VE0_FORMAT_SHIFT));
	OUT((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));

	/* 20. VF + VF_INSTANCING (one per VE) */
	OUT(GEN8_3DSTATE_VF | (2 - 2));
	OUT(0);
	OUT(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	OUT(0);
	OUT(0);
	OUT(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	OUT(1 << 0);
	OUT(0);

#undef OUT
	ctx->ci = ci;
	return 0;
}

/**
 * @brief Set or change the solid fill color for subsequent primitives
 *
 * On first call, patches the pixel shader kernel allocated by
 * build_primitive_start(). On subsequent calls, allocates a fresh kernel
 * copy so already-referenced draws keep their original color.
 *
 * @param ctx Primitive context
 * @param r   Red   component (0.0–1.0)
 * @param g   Green component (0.0–1.0)
 * @param b   Blue  component (0.0–1.0)
 * @param a   Alpha component (0.0–1.0)
 * @return 0 on success, -1 if batch buffer space is exhausted
 */
static BB_UNUSED int build_primitive_color(struct primitive_ctx *ctx, float r, float g, float b, float a)
{
	uint32_t cr = f2u(r), cg = f2u(g), cb = f2u(b), ca = f2u(a);

	/* Skip if the requested color matches the current one */
	if (ctx->color_valid && ctx->cur_color[0] == cr && ctx->cur_color[1] == cg && ctx->cur_color[2] == cb &&
		ctx->cur_color[3] == ca) {
		return 0;
	}

	uint32_t *batch = ctx->batch;
	uint32_t ci = ctx->ci;
	uint32_t saved_si = ctx->si;
	uint32_t saved_kernel_si = ctx->kernel_si;
	uint32_t kernel_off;

	if (!ctx->color_valid) {
		/* First color set: patch the kernel allocated by build_primitive_start()
		 * in place — no draw has referenced it yet, so no copy is needed. */
		kernel_off = ctx->kernel_si * 4;
	} else {
		/* Subsequent color change: the previous kernel is already referenced
		 * by a 3DPRIMITIVE, so allocate a fresh copy. */
		kernel_off = prim_alloc_top(ctx, sizeof(ps_solid_color_kernel) / 4, 64);
		if (kernel_off == (uint32_t)-1) {
			return -1;
		}

		memcpy(&batch[ctx->si], ps_solid_color_kernel, sizeof(ps_solid_color_kernel));
		ctx->kernel_si = ctx->si;
	}

	/* Check command space before committing any state changes */
	if (ci + 12 >= ctx->si) {
		ctx->si = saved_si;
		ctx->kernel_si = saved_kernel_si;
		return -1;
	}

	/* Patch RGBA immediates */
	batch[ctx->kernel_si + 3] = cr;
	batch[ctx->kernel_si + 7] = cg;
	batch[ctx->kernel_si + 11] = cb;
	batch[ctx->kernel_si + 15] = ca;

	ctx->cur_color[0] = cr;
	ctx->cur_color[1] = cg;
	ctx->cur_color[2] = cb;
	ctx->cur_color[3] = ca;
	ctx->color_valid = 1;

#define OUT(v)                                                                                                         \
	do {                                                                                                               \
		batch[ci++] = (v);                                                                                             \
	} while (0)
	OUT(GEN7_3DSTATE_PS | (12 - 2));
	OUT(kernel_off | 1); /* kernel offset | Xe2 flag */
	OUT(0);
	OUT(1u << GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT);
	OUT(0);
	OUT(0);
	OUT((62u << GEN8_3DSTATE_PS_MAX_THREADS_SHIFT) | GEN6_3DSTATE_WM_16_DISPATCH_ENABLE);
	OUT((6u << GEN6_3DSTATE_WM_DISPATCH_START_GRF_0_SHIFT) |
		((uint32_t)GENXE_KERNEL0_POLY_PACK16_FIXED << GENXE_KERNEL0_PACKING_POLICY));
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);
#undef OUT

	ctx->ci = ci;
	return 0;
}

/**
 * @brief Emit a 3D primitive draw into the batch buffer
 *
 * Handles per-draw color changes, fill mode, point/line width, vertex
 * data upload, and the 3DPRIMITIVE command. Rolls back all state
 * atomically if the batch buffer runs out of space.
 *
 * @param ctx  Primitive context (must be initialized via build_primitive_start)
 * @param draw Draw descriptor with topology, vertices, color, fill, and size
 * @return 0 on success, -1 if batch buffer space is exhausted
 */
static BB_UNUSED int build_primitive(struct primitive_ctx *ctx, const struct primitive_draw *draw)
{
	uint32_t *batch = ctx->batch;
	uint64_t batch_addr = ctx->batch_addr;
	uint32_t ci = ctx->ci;
	uint32_t i;
	uint32_t topology = draw->topology;
	const float *verts_ndc = draw->verts;
	uint32_t nverts = draw->nverts;

	/* Save all mutable state so we can roll back atomically on failure */
	uint32_t saved_ci = ctx->ci;
	uint32_t saved_si = ctx->si;
	uint32_t saved_kernel_si = ctx->kernel_si;
	uint32_t saved_cur_fill = ctx->cur_fill;
	float saved_point_w = ctx->cur_point_w;
	float saved_line_w = ctx->cur_line_w;
	uint32_t saved_color[4];
	int saved_color_valid = ctx->color_valid;
	memcpy(saved_color, ctx->cur_color, sizeof(saved_color));

	/* Apply color if specified */
	if (draw->has_color) {
		int rc = build_primitive_color(ctx, draw->color[0], draw->color[1], draw->color[2], draw->color[3]);
		if (rc < 0) {
			goto rollback;
		}
		ci = ctx->ci;
	}

	/* Re-emit 3DSTATE_RASTER if fill mode changed */
	if (draw->fill != ctx->cur_fill) {
		if (ci + 5 >= ctx->si) {
			goto rollback;
		}
		uint32_t fm = draw->fill & 1;
		batch[ci++] = GEN8_3DSTATE_RASTER | (5 - 2);
		batch[ci++] = GEN8_RASTER_FRONT_WINDING_CCW | GEN8_RASTER_CULL_NONE | (fm << 5) |
					  (fm << 3); /* front [6:5] + back [4:3] fill mode */
		batch[ci++] = 0;
		batch[ci++] = 0;
		batch[ci++] = 0;
		ctx->cur_fill = draw->fill;
	}

	/* Re-emit 3DSTATE_SF if point/line size changed */
	if (draw->size > 0.0f) {
		float new_pw = ctx->cur_point_w;
		float new_lw = ctx->cur_line_w;
		int is_point = (topology == _3DPRIM_POINTLIST);
		int is_line = (topology == _3DPRIM_LINELIST || topology == _3DPRIM_LINESTRIP || topology == _3DPRIM_LINELOOP);
		int is_wireframe = (draw->fill == PRIM_FILL_WIREFRAME);

		if (is_point) {
			new_pw = draw->size;
		}
		if (is_line || is_wireframe) {
			new_lw = draw->size;
		}

		if (new_pw != ctx->cur_point_w || new_lw != ctx->cur_line_w) {
			if (ci + 4 >= ctx->si) {
				goto rollback;
			}
			/* Line Width: U3.7 at DW1 bits[21:12], max 0x3FF (~7.99px) */
			uint32_t lw_u3_7 = (new_lw > 0.0f) ? (uint32_t)(new_lw * 128.0f + 0.5f) : 0;
			if (lw_u3_7 > 0x3FF) {
				fprintf(stderr, "warning: line width %.1fpx exceeds hardware max ~7.99px, clamped\n", new_lw);
				lw_u3_7 = 0x3FF;
			}
			/* Point Width: U8.3 at DW3 bits[10:0], max 0x7FF (~255.875px) */
			uint32_t pw_u8_3 = (new_pw > 0.0f) ? (uint32_t)(new_pw * 8.0f + 0.5f) : 0;
			if (pw_u8_3 > 0x7FF) {
				fprintf(stderr, "warning: point width %.1fpx exceeds hardware max ~255.875px, clamped\n", new_pw);
				pw_u8_3 = 0x7FF;
			}

			batch[ci++] = GEN6_3DSTATE_SF | (4 - 2);
			batch[ci++] = (lw_u3_7 << 12) | (1u << 1); /* VPT Enable */
			batch[ci++] = 0;
			batch[ci++] = (1u << 11) | pw_u8_3; /* point from state */
			ctx->cur_point_w = new_pw;
			ctx->cur_line_w = new_lw;
		}
	}

	/* Allocate vertex data from top of batch:
	 * R32G32_FLOAT = 2 dwords (8 bytes) per vertex */
	uint32_t vb_off = prim_alloc_top(ctx, nverts * 2, 8);
	if (vb_off == (uint32_t)-1) {
		goto rollback;
	}

	/* Store NDC floats directly — VPT transforms to screen-space */
	{
		uint32_t s = ctx->si;
		for (i = 0; i < nverts; i++) {
			batch[s + i * 2 + 0] = f2u(verts_ndc[i * 2 + 0]);
			batch[s + i * 2 + 1] = f2u(verts_ndc[i * 2 + 1]);
		}
	}

	/* Check space */
	if (ci + 20 >= ctx->si) {
		goto rollback;
	}

#define OUT(v)                                                                                                         \
	do {                                                                                                               \
		batch[ci++] = (v);                                                                                             \
	} while (0)

	/* Vertex buffer */
	OUT(GEN4_3DSTATE_VERTEX_BUFFERS | (1 + 4 * 1 - 2));
	OUT(GEN8_VB0_BUFFER_ADDR_MOD_EN | (PRIM_VERTEX_SIZE << VB0_BUFFER_PITCH_SHIFT));
	OUT((uint32_t)(batch_addr + vb_off));
	OUT((uint32_t)((batch_addr + vb_off) >> 32));
	OUT(nverts * PRIM_VERTEX_SIZE);

	/* Topology */
	OUT(GEN8_3DSTATE_VF_TOPOLOGY);
	OUT(topology);

	/* Draw */
	OUT(GEN4_3DPRIMITIVE | (7 - 2));
	OUT(0);		 /* not indirect */
	OUT(nverts); /* vertex count */
	OUT(0);		 /* start vertex */
	OUT(1);		 /* instance count */
	OUT(0);		 /* start instance */
	OUT(0);		 /* base vertex */

#undef OUT
	ctx->ci = ci;
	return 0;

rollback:
	ctx->ci = saved_ci;
	ctx->si = saved_si;
	ctx->kernel_si = saved_kernel_si;
	ctx->cur_fill = saved_cur_fill;
	ctx->cur_point_w = saved_point_w;
	ctx->cur_line_w = saved_line_w;
	ctx->color_valid = saved_color_valid;
	memcpy(ctx->cur_color, saved_color, sizeof(ctx->cur_color));
	return -1;
}

/**
 * @brief Finalize the primitive batch buffer
 *
 * Emits a PIPE_CONTROL (CS stall + RT flush + DC flush) to ensure all
 * render target writes are visible to the CPU, followed by
 * MI_BATCH_BUFFER_END.
 *
 * @param ctx Primitive context
 * @return 0 on success, -1 if batch buffer space is exhausted
 */
static BB_UNUSED int build_primitive_end(struct primitive_ctx *ctx)
{
	uint32_t *batch = ctx->batch;
	uint32_t ci = ctx->ci;

	if (ci + 8 >= ctx->si) {
		return -1;
	}

	/* PIPE_CONTROL: flush render target writes so CPU can read.
	 * RT flush pushes pixel data out of the render cache, DC flush
	 * ensures it reaches memory/LLC, and CS stall guarantees both
	 * complete before the batch buffer ends. */
	batch[ci++] = GFX3_PIPE_CONTROL | (6 - 2);
	batch[ci++] = PIPE_CONTROL_CS_STALL | PIPE_CONTROL_RT_FLUSH | PIPE_CONTROL_DC_FLUSH;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	batch[ci++] = MI_BATCH_BUFFER_END;
	ctx->ci = ci;
	return 0;
}

/* ══════════════════════════════════════════════════════════════════════
 *  MULTI-BLIT BUILDER — build_blit_start / build_blit / build_blit_end
 *
 *  Blits multiple source surfaces onto a single destination surface
 *  in one batch buffer / one GPU submission.
 *
 *  Batch layout:
 *    commands  → grow from offset 0 upward   (ctx->ci)
 *    state     → grow from batch top downward (ctx->si)
 *    Fail if the two regions overlap.
 *
 *  Uses the xe2_render_copy_kernel (sampler-based PS).  Each blit
 *  selects NEAREST (copy) or LINEAR (texture) sampling via its mode
 *  field, and constant-alpha blending via its alpha field.
 *  Destination surface state, samplers, blend state, kernel, and full
 *  pipeline state are emitted once in build_blit_start().  Each
 *  build_blit() call allocates per-blit src surface state, binding
 *  table, and vertex data from the top, and appends draw commands.
 *  Sampler and blend-alpha switches are lazy (only emitted on change).
 * ══════════════════════════════════════════════════════════════════════ */

/* ── Blit builder context ─────────────────────────────────────────── */
struct blit_ctx
{
	uint32_t *batch;
	uint64_t batch_addr;
	uint32_t batch_dwords;		   /* total size in dwords */
	uint32_t ci;				   /* command index (grows up)   */
	uint32_t si;				   /* state index   (grows down) */
	uint32_t dst_ss_off;		   /* byte offset of shared DST surface state */
	uint32_t nearest_sampler_off;  /* byte offset of NEAREST sampler */
	uint32_t linear_sampler_off;   /* byte offset of LINEAR sampler  */
	enum render_mode current_mode; /* last emitted sampler mode     */
	uint32_t cc_state_off;		   /* byte offset of current CC state */
	float current_alpha;		   /* last emitted blend alpha value  */
};

/* ── Per-blit operation descriptor ────────────────────────────────── */
struct blit_op
{
	const struct render_surface *src;	/* source surface              */
	const struct render_rect *src_rect; /* region of src to sample     */
	const struct render_rect *dst_rect; /* destination rectangle       */
	enum render_mode mode;				/* RENDER_MODE_COPY or RENDER_MODE_TEXTURE */
	float alpha;						/* blend opacity: 0.0=transparent, 1.0=opaque */
};

static uint32_t blit_alloc_top(struct blit_ctx *ctx, uint32_t ndwords, uint32_t align_bytes)
{
	return batch_alloc_top(ctx->ci, &ctx->si, ctx->batch_dwords, ndwords, align_bytes);
}

/**
 * @brief Initialize the blit batch buffer and emit shared pipeline state.
 *
 * Sets up the full 3D pipeline for blitting: destination surface state,
 * NEAREST and LINEAR samplers, xe2_render_copy_kernel, blend state with
 * constant-alpha blending (BLENDFACTOR_CONST_ALPHA / INV_CONST_ALPHA),
 * and an initial COLOR_CALC_STATE with alpha = 1.0 (opaque).
 *
 * After this call, use build_blit() to append individual blit operations,
 * then build_blit_end() to finalize.
 *
 * @param ctx        Blit context to initialize
 * @param batch      Caller-provided buffer (will be zeroed)
 * @param batch_addr GPU virtual address of this batch buffer
 * @param batch_size Total batch buffer size in bytes
 * @param dst        Destination surface (shared by all blits)
 * @return 0 on success, -1 on failure
 */
static BB_UNUSED int build_blit_start(struct blit_ctx *ctx, uint32_t *batch, uint64_t batch_addr, uint32_t batch_size,
									  const struct render_surface *dst)
{
	int i;

	memset(ctx, 0, sizeof(*ctx));
	ctx->batch = batch;
	ctx->batch_addr = batch_addr;
	ctx->batch_dwords = batch_size / 4;
	ctx->ci = 0;
	ctx->si = ctx->batch_dwords;

	memset(batch, 0, batch_size);

	/* ── allocate shared state (top → down) ─────────────────── */

	/* DST surface state (64-byte aligned, 16 dwords) */
	uint32_t dst_ss_off = blit_alloc_top(ctx, 16, 64);
	if (dst_ss_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		uint32_t fmt = dst->format;
		batch[s + 0] =
			((uint32_t)SURFACE_2D << 29) | (fmt << 18) | (1u << 16) | (1u << 14) | ((uint32_t)dst->tiling << 12);
		batch[s + 1] = ((uint32_t)dst->mocs_index & 0x1fu) << 24;
		batch[s + 2] = ((dst->height - 1) << 16) | (dst->width - 1);
		batch[s + 3] = dst->stride - 1;
		if (dst->tiling == TILEMODE_TILE64) {
			batch[s + 5] = 0xfu << 8;
		}
		batch[s + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		batch[s + 8] = (uint32_t)(dst->gpu_addr);
		batch[s + 9] = (uint32_t)(dst->gpu_addr >> 32);
		batch[s + 12] = dst->compression_format & 0xfu;
	}
	ctx->dst_ss_off = dst_ss_off;

	/* PS kernel (64-byte aligned) */
	uint32_t kernel_off = blit_alloc_top(ctx, sizeof(xe2_render_copy_kernel) / 4, 64);
	if (kernel_off == (uint32_t)-1) {
		return -1;
	}
	memcpy(&batch[ctx->si], xe2_render_copy_kernel, sizeof(xe2_render_copy_kernel));

	/* Sampler state — LINEAR (64-byte aligned, 4 dwords) */
	uint32_t linear_sampler_off = blit_alloc_top(ctx, 4, 64);
	if (linear_sampler_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		batch[s + 0] =
			(MAPFILTER_LINEAR << SAMPLER_SS0_MIN_FILTER_SHIFT) | (MAPFILTER_LINEAR << SAMPLER_SS0_MAG_FILTER_SHIFT);
		batch[s + 3] = (TEXCOORDMODE_CLAMP << 0) | (TEXCOORDMODE_CLAMP << 3) | (TEXCOORDMODE_CLAMP << 6);
	}
	ctx->linear_sampler_off = linear_sampler_off;

	/* Sampler state — NEAREST (64-byte aligned, 4 dwords) */
	uint32_t nearest_sampler_off = blit_alloc_top(ctx, 4, 64);
	if (nearest_sampler_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		batch[s + 0] =
			(MAPFILTER_NEAREST << SAMPLER_SS0_MIN_FILTER_SHIFT) | (MAPFILTER_NEAREST << SAMPLER_SS0_MAG_FILTER_SHIFT);
		batch[s + 3] = (TEXCOORDMODE_CLAMP << 0) | (TEXCOORDMODE_CLAMP << 3) | (TEXCOORDMODE_CLAMP << 6);
	}
	ctx->nearest_sampler_off = nearest_sampler_off;

	/* CC state (64-byte aligned, 6 dwords) — initial alpha = 1.0 (opaque) */
	uint32_t cc_state_off = blit_alloc_top(ctx, 6, 64);
	if (cc_state_off == (uint32_t)-1) {
		return -1;
	}
	batch[ctx->si + 5] = f2u(1.0f); /* blend constant alpha (CC_STATE DW5) */
	ctx->cc_state_off = cc_state_off;
	ctx->current_alpha = 1.0f;

	/* Blend state (64-byte aligned, 33 dwords) */
	uint32_t blend_state_off = blit_alloc_top(ctx, 33, 64);
	if (blend_state_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		for (i = 0; i < 16; i++) {
			batch[s + 1 + i * 2 + 0] = (1u << 31) | /* color_buffer_blend enable */
									   ((uint32_t)BLENDFACTOR_CONST_ALPHA << 26) |
									   ((uint32_t)BLENDFACTOR_INV_CONST_ALPHA << 21);
			/* color_blend_func = ADD (0) — default */
			batch[s + 1 + i * 2 + 1] = 1u << 1; /* pre_blend_color_clamp */
		}
	}

	/* CC viewport (32-byte aligned, 2 dwords) */
	uint32_t cc_vp_off = blit_alloc_top(ctx, 2, 32);
	if (cc_vp_off == (uint32_t)-1) {
		return -1;
	}
	batch[ctx->si + 0] = f2u(-1.0e35f);
	batch[ctx->si + 1] = f2u(1.0e35f);

	/* SF/clip viewport (64-byte aligned, 16 dwords) */
	uint32_t sf_clip_vp_off = blit_alloc_top(ctx, 16, 64);
	if (sf_clip_vp_off == (uint32_t)-1) {
		return -1;
	}
	{
		uint32_t s = ctx->si;
		/* Viewport m00..m32 = 0 (RECTLIST bypasses viewport transform) */
		/* Guardband */
		batch[s + 8] = f2u(0.0f);
		batch[s + 9] = f2u(1.0f);
		batch[s + 10] = f2u(0.0f);
		batch[s + 11] = f2u(1.0f);
	}

	/* Scissor rect (64-byte aligned, 2 dwords) */
	uint32_t scissor_off = blit_alloc_top(ctx, 2, 64);
	if (scissor_off == (uint32_t)-1) {
		return -1;
	}

	/* ── emit pipeline commands (bottom → up) ───────────────── */
	uint32_t ci = 0;
#define OUT(v)                                                                                                         \
	do {                                                                                                               \
		if (ci >= ctx->si)                                                                                             \
			return -1;                                                                                                 \
		batch[ci++] = (v);                                                                                             \
	} while (0)

	/* 1. Pipeline select */
	OUT(G4X_PIPELINE_SELECT | PIPELINE_SELECT_3D | GEN9_PIPELINE_SELECTION_MASK);

	/* 2. State SIP */
	OUT(GEN4_STATE_SIP | (3 - 2));
	OUT(0);
	OUT(0);

	/* 3. Push constants */
	OUT(GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_VS);
	OUT(0);
	OUT(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_HS);
	OUT(0);
	OUT(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_DS);
	OUT(0);
	OUT(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_GS);
	OUT(0);
	OUT(GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_PS);
	OUT(0);

	/* 4. STATE_BASE_ADDRESS (gen>=20: 22 dwords) */
	OUT(GEN4_STATE_BASE_ADDRESS | 20);
	OUT(BASE_ADDRESS_MODIFY);
	OUT(0);
	OUT(BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr >> 32));
	OUT((uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr >> 32));
	OUT(0);
	OUT(0);
	OUT((uint32_t)(batch_addr) | BASE_ADDRESS_MODIFY);
	OUT((uint32_t)(batch_addr >> 32));
	OUT(0xfffff000 | 1);
	OUT((batch_size & 0xfffff000) | 1);
	OUT(0xfffff000 | 1);
	OUT((batch_size & 0xfffff000) | 1);
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);

	/* 5. Binding table pool */
	OUT(GEN4_3DSTATE_BINDING_TABLE_POOL_ALLOC | 2);
	OUT((uint32_t)(batch_addr));
	OUT((uint32_t)(batch_addr >> 32));
	OUT(batch_size & 0xfffff000);

	/* 6. Viewport pointers */
	OUT(GEN7_3DSTATE_VIEWPORT_STATE_POINTERS_CC);
	OUT(cc_vp_off);
	OUT(GEN8_3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP);
	OUT(sf_clip_vp_off);

	/* 7. URB */
	{
		uint32_t vs_entries = 64, vs_size = 2, vs_start = 4;
		OUT(GEN7_3DSTATE_URB_VS);
		OUT(vs_entries | ((vs_size - 1) << 16) | (vs_start << 25));
		OUT(GEN7_3DSTATE_URB_GS);
		OUT(vs_start << 25);
		OUT(GEN7_3DSTATE_URB_HS);
		OUT(vs_start << 25);
		OUT(GEN7_3DSTATE_URB_DS);
		OUT(vs_start << 25);
	}

	/* 8. CC / blend */
	OUT(GEN7_3DSTATE_BLEND_STATE_POINTERS);
	OUT(blend_state_off | 1);
	OUT(GEN6_3DSTATE_CC_STATE_POINTERS);
	OUT(cc_state_off | 1);

	/* 9. Multisample */
	OUT(GEN8_3DSTATE_MULTISAMPLE);
	OUT(0);
	OUT(GEN6_3DSTATE_SAMPLE_MASK);
	OUT(1);

	/* 10. WM_HZ_OP (6 dw) */
	OUT(GEN8_3DSTATE_WM_HZ_OP | (6 - 2));
	for (i = 0; i < 5; i++) {
		OUT(0);
	}

	/* Null stages: HS */
	OUT(GEN7_3DSTATE_CONSTANT_HS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_HS | (9 - 2));
	for (i = 0; i < 8; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_HS);
	OUT(0);
	OUT(GEN8_3DSTATE_SAMPLER_STATE_POINTERS_HS);
	OUT(0);

	/* TE */
	OUT(GEN7_3DSTATE_TE | (4 - 2));
	for (i = 0; i < 3; i++) {
		OUT(0);
	}

	/* GS */
	OUT(GEN6_3DSTATE_CONSTANT_GS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN6_3DSTATE_GS | (10 - 2));
	for (i = 0; i < 9; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_GS);
	OUT(0);
	OUT(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_GS);
	OUT(0);

	/* DS */
	OUT(GEN7_3DSTATE_CONSTANT_DS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_DS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_DS);
	OUT(0);
	OUT(GEN8_3DSTATE_SAMPLER_STATE_POINTERS_DS);
	OUT(0);

	/* VS */
	OUT(GEN6_3DSTATE_CONSTANT_VS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}
	OUT(GEN7_3DSTATE_BINDING_TABLE_POINTERS_VS);
	OUT(0);
	OUT(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_VS);
	OUT(0);
	OUT(GEN6_3DSTATE_VS | (9 - 2));
	for (i = 0; i < 8; i++) {
		OUT(0);
	}

	/* 11. Streamout */
	OUT(GEN7_3DSTATE_STREAMOUT | (5 - 2));
	for (i = 0; i < 4; i++) {
		OUT(0);
	}

	/* 12. Clip */
	OUT(GEN6_3DSTATE_CLIP | (4 - 2));
	OUT(0);
	OUT(0);
	OUT(0);

	/* 13. SBE + SBE_SWIZ + RASTER + SF */
	OUT(GEN7_3DSTATE_SBE | (6 - 2));
	OUT((1u << GEN7_SBE_NUM_OUTPUTS_SHIFT) | GEN8_SBE_FORCE_URB_ENTRY_READ_LENGTH |
		GEN8_SBE_FORCE_URB_ENTRY_READ_OFFSET | (1u << GEN7_SBE_URB_ENTRY_READ_LENGTH_SHIFT) |
		(1u << GEN8_SBE_URB_ENTRY_READ_OFFSET_SHIFT));
	OUT(0);
	OUT(0);
	OUT(GEN9_SBE_ACTIVE_COMPONENT_XYZW);
	OUT(0);

	OUT(GEN8_3DSTATE_SBE_SWIZ | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}

	OUT(GEN8_3DSTATE_RASTER | (5 - 2));
	OUT(GEN8_RASTER_FRONT_WINDING_CCW | GEN8_RASTER_CULL_NONE);
	OUT(0);
	OUT(0);
	OUT(0);

	OUT(GEN6_3DSTATE_SF | (4 - 2));
	OUT(0);
	OUT(0);
	OUT(0);

	/* 14. PS state */
	OUT(GEN6_3DSTATE_WM | (2 - 2));
	OUT(GEN8_3DSTATE_PS_PERSPECTIVE_PIXEL_BARYCENTRIC);

	OUT(GEN6_3DSTATE_CONSTANT_PS | (11 - 2));
	for (i = 0; i < 10; i++) {
		OUT(0);
	}

	/* PS (12 dwords) — sampler kernel: 1 sampler, 2 BT entries */
	OUT(GEN7_3DSTATE_PS | (12 - 2));
	OUT(kernel_off | 1);
	OUT(0);
	OUT((1u << GEN6_3DSTATE_WM_SAMPLER_COUNT_SHIFT) | (2u << GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT));
	OUT(0);
	OUT(0);
	OUT((62u << GEN8_3DSTATE_PS_MAX_THREADS_SHIFT) | GEN6_3DSTATE_WM_16_DISPATCH_ENABLE);
	OUT((6u << GEN6_3DSTATE_WM_DISPATCH_START_GRF_0_SHIFT) |
		((uint32_t)GENXE_KERNEL0_POLY_PACK16_FIXED << GENXE_KERNEL0_PACKING_POLICY));
	OUT(0);
	OUT(0);
	OUT(0);
	OUT(0);

	OUT(GEN8_3DSTATE_PS_BLEND | (2 - 2));
	OUT(GEN8_PS_BLEND_HAS_WRITEABLE_RT | GEN8_PS_BLEND_COLOR_BUFFER_BLEND_ENABLE |
		((uint32_t)BLENDFACTOR_CONST_ALPHA << 24) |		/* src alpha blend factor */
		((uint32_t)BLENDFACTOR_INV_CONST_ALPHA << 19) | /* dst alpha blend factor */
		((uint32_t)BLENDFACTOR_CONST_ALPHA << 14) |		/* src color blend factor */
		((uint32_t)BLENDFACTOR_INV_CONST_ALPHA << 9));	/* dst color blend factor */

	OUT(GEN8_3DSTATE_PS_EXTRA | (2 - 2));
	OUT(GEN8_PSX_PIXEL_SHADER_VALID | GEN8_PSX_ATTRIBUTE_ENABLE);

	/* 15. Sampler pointer (start with TEXTURE / LINEAR) */
	OUT(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS);
	OUT(linear_sampler_off);
	ctx->current_mode = RENDER_MODE_TEXTURE;

	/* 16. Scissor */
	OUT(GEN8_3DSTATE_SCISSOR_STATE_POINTERS);
	OUT(scissor_off);

	/* 17. Depth / stencil (null) */
	OUT(GEN8_3DSTATE_WM_DEPTH_STENCIL | (4 - 2));
	OUT(0);
	OUT(0);
	OUT(0);

	OUT(GEN7_3DSTATE_DEPTH_BUFFER | (10 - 2));
	for (i = 0; i < 9; i++) {
		OUT(0);
	}
	OUT(GEN8_3DSTATE_HIER_DEPTH_BUFFER | (5 - 2));
	for (i = 0; i < 4; i++) {
		OUT(0);
	}
	OUT(GEN8_3DSTATE_STENCIL_BUFFER | (5 - 2));
	for (i = 0; i < 4; i++) {
		OUT(0);
	}

	/* 18. Drawing rectangle */
	OUT(GENXE2_3DSTATE_DRAWING_RECTANGLE_FAST | (4 - 2));
	OUT(0);
	OUT(((dst->height - 1) << 16) | (dst->width - 1));
	OUT(0);

	/* 19. Vertex elements (3 VEs: header + position + texcoord) */
	OUT(GEN4_3DSTATE_VERTEX_ELEMENTS | (3 * 2 + 1 - 2));
	/* VE0: VUE header — all zeros */
	OUT(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << VE0_FORMAT_SHIFT));
	OUT((GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_0_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_1_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_3_SHIFT));
	/* VE1: position (R16G16_SSCALED at offset 0) */
	OUT(GEN6_VE0_VALID | (SURFACEFORMAT_R16G16_SSCALED << VE0_FORMAT_SHIFT) | (0 << VE0_OFFSET_SHIFT));
	OUT((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));
	/* VE2: texcoord (R32G32_FLOAT at offset 4) */
	OUT(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << VE0_FORMAT_SHIFT) | (4 << VE0_OFFSET_SHIFT));
	OUT((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
		(GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));

	/* 20. VF topology — RECTLIST for all blits */
	OUT(GEN8_3DSTATE_VF_TOPOLOGY);
	OUT(_3DPRIM_RECTLIST);

	/* 21. VF + VF_INSTANCING */
	OUT(GEN8_3DSTATE_VF | (2 - 2));
	OUT(0);
	OUT(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	OUT(0);
	OUT(0);

#undef OUT
	ctx->ci = ci;
	return 0;
}

/**
 * @brief Append a single blit operation to the batch.
 *
 * Allocates per-blit state (src surface state, binding table, vertex data)
 * from the top of the batch and emits draw commands.  All blits share the
 * destination surface set up by build_blit_start().
 *
 * Lazy state switching (only emitted when value changes):
 *   - Sampler:  3DSTATE_SAMPLER_STATE_POINTERS_PS (2 dwords)
 *   - Alpha:    COLOR_CALC_STATE allocation + 3DSTATE_CC_STATE_POINTERS
 *
 * RENDER_MODE_COPY:    1:1 pixel copy (NEAREST), dst size = src_rect size
 * RENDER_MODE_TEXTURE: scaled blit (LINEAR), dst size = dst_rect size
 *
 * @param ctx Blit context (from build_blit_start)
 * @param op  Blit operation descriptor (src, rects, mode, alpha)
 * @return 0 on success, -1 if batch buffer space is exhausted
 */
static BB_UNUSED int build_blit(struct blit_ctx *ctx, const struct blit_op *op)
{
	uint32_t *batch = ctx->batch;
	uint64_t batch_addr = ctx->batch_addr;
	uint32_t ci = ctx->ci;

	const struct render_surface *src = op->src;
	const struct render_rect *src_rect = op->src_rect;
	const struct render_rect *dst_rect = op->dst_rect;
	enum render_mode mode = op->mode;

	/* Save state for atomic rollback */
	uint32_t saved_ci = ctx->ci;
	uint32_t saved_si = ctx->si;
	enum render_mode saved_mode = ctx->current_mode;
	float saved_alpha = ctx->current_alpha;
	uint32_t saved_cc_state_off = ctx->cc_state_off;

	/* ── per-blit state (top → down) ─────────────────────────── */

	/* Binding table (32-byte aligned, 8 dwords) */
	uint32_t bt_off = blit_alloc_top(ctx, 8, 32);
	if (bt_off == (uint32_t)-1) {
		goto rollback;
	}
	uint32_t bt_si = ctx->si;

	/* SRC surface state (64-byte aligned, 16 dwords) */
	uint32_t src_ss_off = blit_alloc_top(ctx, 16, 64);
	if (src_ss_off == (uint32_t)-1) {
		goto rollback;
	}
	{
		uint32_t s = ctx->si;
		uint32_t fmt = src->format;
		batch[s + 0] =
			((uint32_t)SURFACE_2D << 29) | (fmt << 18) | (1u << 16) | (1u << 14) | ((uint32_t)src->tiling << 12);
		batch[s + 1] = ((uint32_t)src->mocs_index & 0x1fu) << 24;
		batch[s + 2] = ((src->height - 1) << 16) | (src->width - 1);
		batch[s + 3] = src->stride - 1;
		if (src->tiling == TILEMODE_TILE64) {
			batch[s + 5] = 0xfu << 8;
		}
		batch[s + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		batch[s + 8] = (uint32_t)(src->gpu_addr);
		batch[s + 9] = (uint32_t)(src->gpu_addr >> 32);
		batch[s + 12] = src->compression_format & 0xfu;
	}

	/* Wire up binding table: bt[0]=dst (shared), bt[1]=src (new) */
	batch[bt_si + 0] = ctx->dst_ss_off;
	batch[bt_si + 1] = src_ss_off;

	/* Vertex data (8-byte aligned, 9 dwords = 3 RECTLIST vertices) */
	uint32_t vb_off = blit_alloc_top(ctx, 9, 8);
	if (vb_off == (uint32_t)-1) {
		goto rollback;
	}
	{
		uint32_t s = ctx->si;
		uint32_t dx = dst_rect->x, dy = dst_rect->y;
		uint32_t dw = (mode == RENDER_MODE_COPY) ? src_rect->w : dst_rect->w;
		uint32_t dh = (mode == RENDER_MODE_COPY) ? src_rect->h : dst_rect->h;

		float u_min = (float)src_rect->x / (float)src->width;
		float u_max = (float)(src_rect->x + src_rect->w) / (float)src->width;
		float v_min = (float)src_rect->y / (float)src->height;
		float v_max = (float)(src_rect->y + src_rect->h) / (float)src->height;

		/* V0: bottom-right */
		batch[s + 0] = (uint32_t)(int16_t)(dy + dh) << 16 | (uint32_t)(int16_t)(dx + dw);
		batch[s + 1] = f2u(u_max);
		batch[s + 2] = f2u(v_max);
		/* V1: bottom-left */
		batch[s + 3] = (uint32_t)(int16_t)(dy + dh) << 16 | (uint32_t)(int16_t)(dx);
		batch[s + 4] = f2u(u_min);
		batch[s + 5] = f2u(v_max);
		/* V2: top-left */
		batch[s + 6] = (uint32_t)(int16_t)(dy) << 16 | (uint32_t)(int16_t)(dx);
		batch[s + 7] = f2u(u_min);
		batch[s + 8] = f2u(v_min);
	}

	/* ── per-blit commands ───────────────────────────────────── */

	/* Check command space: 2(BT) + 5(VB) + 7(PRIM) + 2(sampler) + 2(CC) = 18 dwords max */
	if (ci + 18 >= ctx->si) {
		goto rollback;
	}

	/* Switch sampler only when mode changes */
	if (mode != ctx->current_mode) {
		uint32_t soff = (mode == RENDER_MODE_COPY) ? ctx->nearest_sampler_off : ctx->linear_sampler_off;
		batch[ci++] = GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS;
		batch[ci++] = soff;
		ctx->current_mode = mode;
	}

	/* Switch blend alpha only when it changes */
	if (op->alpha != ctx->current_alpha) {
		uint32_t cc_off = blit_alloc_top(ctx, 6, 64);
		if (cc_off == (uint32_t)-1) {
			goto rollback;
		}
		/* Re-check command space after CC allocation moved ctx->si down */
		if (ci + 16 >= ctx->si) {
			goto rollback;
		}
		batch[ctx->si + 5] = f2u(op->alpha); /* blend constant alpha (CC_STATE DW5) */
		batch[ci++] = GEN6_3DSTATE_CC_STATE_POINTERS;
		batch[ci++] = cc_off | 1;
		ctx->cc_state_off = cc_off;
		ctx->current_alpha = op->alpha;
	}

	/* Binding table pointer */
	batch[ci++] = GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS;
	batch[ci++] = bt_off;

	/* Vertex buffer */
	batch[ci++] = GEN4_3DSTATE_VERTEX_BUFFERS | (1 + 4 * 1 - 2);
	batch[ci++] = GEN8_VB0_BUFFER_ADDR_MOD_EN | (VERTEX_SIZE << VB0_BUFFER_PITCH_SHIFT);
	batch[ci++] = (uint32_t)(batch_addr + vb_off);
	batch[ci++] = (uint32_t)((batch_addr + vb_off) >> 32);
	batch[ci++] = 3 * VERTEX_SIZE;

	/* 3DPRIMITIVE */
	batch[ci++] = GEN4_3DPRIMITIVE | (7 - 2);
	batch[ci++] = 0;
	batch[ci++] = 3; /* vertex count */
	batch[ci++] = 0;
	batch[ci++] = 1; /* instance count */
	batch[ci++] = 0;
	batch[ci++] = 0;

	ctx->ci = ci;
	return 0;

rollback:
	ctx->ci = saved_ci;
	ctx->si = saved_si;
	ctx->current_mode = saved_mode;
	ctx->current_alpha = saved_alpha;
	ctx->cc_state_off = saved_cc_state_off;
	return -1;
}

/**
 * @brief Finalize the blit batch buffer
 *
 * Emits PIPE_CONTROL (CS stall + RT flush + DC flush) followed by
 * MI_BATCH_BUFFER_END.
 *
 * @param ctx Blit context
 * @return 0 on success, -1 if batch buffer space is exhausted
 */
static BB_UNUSED int build_blit_end(struct blit_ctx *ctx)
{
	uint32_t *batch = ctx->batch;
	uint32_t ci = ctx->ci;

	if (ci + 8 >= ctx->si) {
		return -1;
	}

	batch[ci++] = GFX3_PIPE_CONTROL | (6 - 2);
	batch[ci++] = PIPE_CONTROL_CS_STALL | PIPE_CONTROL_RT_FLUSH | PIPE_CONTROL_DC_FLUSH;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	batch[ci++] = MI_BATCH_BUFFER_END;
	ctx->ci = ci;
	return 0;
}

/* ══════════════════════════════════════════════════════════════════════
 *  BCS MULTI-COPY BUILDER — build_copy_start / build_copy / build_copy_end
 *
 *  Emits batched XY_FAST_COPY_BLT commands for the BCS (Blitter) engine.
 *  Supports LINEAR and TILE64 surfaces on Xe2.  No shared pipeline state
 *  is needed — each copy command is self-contained.
 *
 *  Batch layout:
 *    commands → grow from offset 0 upward (ctx->ci)
 *    No state area (BCS commands carry inline addresses/tiling).
 *
 *  Caller must create a BCS exec queue (IEGD_ENGINE_CLASS_BLITTER)
 *  and submit the batch to it.
 * ══════════════════════════════════════════════════════════════════════ */

/* ── BCS command defines ──────────────────────────────────────────── */

/*
 * XY_FAST_COPY_BLT encoding for Xe2 (IP_VER >= 20):
 *
 *   DW0: client[31:29]=2, opcode[28:22]=0x42,
 *        src_tiling[21:20], dst_tiling[14:13], length[7:0]=8
 *        Tiling values: 0=LINEAR, 1=XMAJOR, 2=TILE4, 3=TILE64
 *
 *   DW1: src_type_y[31]=1, dst_type_y[30]=1   (mandatory on Xe2)
 *        color_depth[26:24], dst_mocs_index[23:20], dst_pitch[15:0]
 *
 *   DW7: src_mocs_index[23:20], src_pitch[15:0]
 *
 * Pitch is in dwords for tiled surfaces, bytes for linear.
 * MOCS index typically 2.
 * src_type_y and dst_type_y MUST be set to 1 on Xe2 (undefined behavior if 0).
 *
 * Reference: IGT intel_blt.c emit_blt_fast_copy() / gen12_fast_copy_data
 */
#define XY_FAST_COPY_BLT_CMD_BASE ((2u << 29) | (0x42u << 22) | 0x8u)
#define XY_FAST_COPY_BLT_D0_SRC_TILING(t) ((uint32_t)(t) << 20)
#define XY_FAST_COPY_BLT_D0_DST_TILING(t) ((uint32_t)(t) << 13)
#define XY_FAST_COPY_BLT_D1_SRC_TYPE_Y (1u << 31)
#define XY_FAST_COPY_BLT_D1_DST_TYPE_Y (1u << 30)
#define XY_FAST_COPY_BLT_DEPTH_32 (3u << 24)
#define XY_FAST_COPY_BLT_MOCS(idx) ((uint32_t)(idx) << 20)

/* Tiling type values for DW0 src_tiling/dst_tiling fields */
#define FAST_COPY_TILING_LINEAR 0
#define FAST_COPY_TILING_TILE4 2
#define FAST_COPY_TILING_TILE64 3

/* MI_FLUSH_DW — BCS cache flush (4 dwords) */
#define MI_FLUSH_DW ((0u << 29) | (0x26u << 23) | (4u - 2u))

/* ── Copy builder context ─────────────────────────────────────────── */
struct copy_ctx
{
	uint32_t *batch;
	uint64_t batch_addr;
	uint32_t batch_dwords; /* total size in dwords */
	uint32_t ci;		   /* command index (grows up) */
};

/* ── Per-copy operation descriptor ────────────────────────────────── */
struct copy_op
{
	const struct render_surface *src;	/* source surface      */
	const struct render_rect *src_rect; /* source region    */
	const struct render_surface *dst;	/* destination surface */
	const struct render_rect *dst_rect; /* destination region */
};

/**
 * @brief Convert a TILEMODE_* value to the XY_FAST_COPY_BLT DW0 tiling value.
 *
 * Returns the 2-bit tiling type for DW0 src_tiling/dst_tiling fields.
 * TILEMODE_TILE64 → 3 (TILE64), everything else → 0 (LINEAR).
 *
 * TILEMODE_TILE64 (surface state value 1) corresponds to the GPU's
 * 64KB super-tile format: 4×4 grid of 4KB sub-tiles = 64KB.
 * In GPU VA space, pages are in super-tile order (confirmed by the
 * DPT remap code in hal/display_fb.c).  BCS value 3 (TILE64) tells
 * the blitter to use 64KB super-tile addressing, matching the GPU
 * VA page layout.  Value 2 (TILE4/Yf) is flat row-major 4KB tiles
 * and does NOT match the super-tile ordering.
 *
 * @param tilemode TILEMODE_LINEAR, TILEMODE_TILE64, etc.
 * @return 2-bit tiling value (0=LINEAR, 3=TILE64).
 */
static BB_UNUSED uint32_t fast_copy_tiling_val(uint32_t tilemode)
{
	switch (tilemode) {
	case TILEMODE_TILE64:
		return FAST_COPY_TILING_TILE64;
	case TILEMODE_XMAJOR:
		/* X-tiled surfaces are not supported by XY_FAST_COPY_BLT */
		fprintf(stderr, "ERROR: TILEMODE_XMAJOR not supported by fast copy\n");
		return (uint32_t)-1;
	default:
		return FAST_COPY_TILING_LINEAR;
	}
}

/**
 * @brief Initialize a BCS copy batch buffer.
 *
 * Zeroes the batch and initializes the context.  No pipeline state
 * commands are emitted (BCS commands are self-contained).
 *
 * @param ctx        Copy context to initialize.
 * @param batch      Caller-provided buffer (will be zeroed).
 * @param batch_addr GPU virtual address of this batch buffer.
 * @param batch_size Total batch buffer size in bytes.
 * @return 0 on success.
 */
static BB_UNUSED int build_copy_start(struct copy_ctx *ctx, uint32_t *batch, uint64_t batch_addr, uint32_t batch_size)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->batch = batch;
	ctx->batch_addr = batch_addr;
	ctx->batch_dwords = batch_size / 4;
	ctx->ci = 0;

	memset(batch, 0, batch_size);
	return 0;
}

/**
 * @brief Append a single XY_FAST_COPY_BLT to the batch.
 *
 * Emits a 10-dword copy command.  Supports LINEAR and TILE64 surfaces.
 * For tiled surfaces, pitch is encoded in dwords (stride / 4).
 *
 * @param ctx Copy context (from build_copy_start).
 * @param op  Copy operation descriptor.
 * @return 0 on success, -1 if batch buffer space is exhausted.
 */
static BB_UNUSED int build_copy(struct copy_ctx *ctx, const struct copy_op *op)
{
	uint32_t *batch = ctx->batch;
	uint32_t ci = ctx->ci;

	/* XY_FAST_COPY_BLT is 10 dwords */
	if (ci + 10 > ctx->batch_dwords) {
		return -1;
	}

	const struct render_surface *src = op->src;
	const struct render_surface *dst = op->dst;
	const struct render_rect *sr = op->src_rect;
	const struct render_rect *dr = op->dst_rect;

	/* XY_FAST_COPY_BLT does not support scaling — dimensions must match */
	if (sr->w != dr->w || sr->h != dr->h) {
		return -1;
	}

	/* Validate rects lie within their respective surfaces */
	if (sr->x + sr->w > src->width || sr->y + sr->h > src->height) {
		return -1;
	}
	if (dr->x + dr->w > dst->width || dr->y + dr->h > dst->height) {
		return -1;
	}

	/* DW0: opcode + tiling fields (Xe2: src_tiling[21:20], dst_tiling[14:13]) */
	uint32_t src_tl = fast_copy_tiling_val(src->tiling);
	uint32_t dst_tl = fast_copy_tiling_val(dst->tiling);

	if (src_tl == (uint32_t)-1 || dst_tl == (uint32_t)-1) {
		return -1;
	}

	batch[ci++] =
		XY_FAST_COPY_BLT_CMD_BASE | XY_FAST_COPY_BLT_D0_SRC_TILING(src_tl) | XY_FAST_COPY_BLT_D0_DST_TILING(dst_tl);

	/*
	 * Pitch: IGT blt_create_object divides stride by 4 for tiled surfaces
	 * before passing to emit_blt_fast_copy.  Tiled pitch is in dwords,
	 * linear pitch is in bytes.
	 */
	uint32_t dst_pitch = dst_tl ? (dst->stride / 4) : dst->stride;
	uint32_t src_pitch = src_tl ? (src->stride / 4) : src->stride;

	/* DW1: type_y flags (mandatory on Xe2) + color depth + MOCS + dst pitch */
	uint32_t dw1 = 0;
	dw1 |= XY_FAST_COPY_BLT_D1_SRC_TYPE_Y; /* must be 1 on Xe2 */
	dw1 |= XY_FAST_COPY_BLT_D1_DST_TYPE_Y; /* must be 1 on Xe2 */
	dw1 |= XY_FAST_COPY_BLT_DEPTH_32;	   /* 32 bpp */
	dw1 |= XY_FAST_COPY_BLT_MOCS(dst->mocs_index);
	dw1 |= dst_pitch; /* dst pitch (dwords for tiled) */
	batch[ci++] = dw1;

	/* DW2: dst x1, y1 */
	batch[ci++] = (dr->y << 16) | dr->x;

	/* DW3: dst x2, y2 */
	batch[ci++] = ((dr->y + dr->h) << 16) | (dr->x + dr->w);

	/* DW4-5: dst GPU address (lo/hi) */
	batch[ci++] = (uint32_t)(dst->gpu_addr & 0xFFFFFFFFu);
	batch[ci++] = (uint32_t)(dst->gpu_addr >> 32);

	/* DW6: src x1, y1 */
	batch[ci++] = (sr->y << 16) | sr->x;

	/* DW7: src pitch (dwords for tiled) + MOCS */
	batch[ci++] = XY_FAST_COPY_BLT_MOCS(src->mocs_index) | src_pitch;

	/* DW8-9: src GPU address (lo/hi) */
	batch[ci++] = (uint32_t)(src->gpu_addr & 0xFFFFFFFFu);
	batch[ci++] = (uint32_t)(src->gpu_addr >> 32);

	ctx->ci = ci;
	return 0;
}

/**
 * @brief Finalize the BCS copy batch buffer.
 *
 * Emits MI_FLUSH_DW followed by MI_BATCH_BUFFER_END.
 *
 * @param ctx Copy context.
 * @return 0 on success, -1 if batch buffer space is exhausted.
 */
static BB_UNUSED int build_copy_end(struct copy_ctx *ctx)
{
	uint32_t *batch = ctx->batch;
	uint32_t ci = ctx->ci;

	/* MI_FLUSH_DW (4 dwords) + MI_BATCH_BUFFER_END (1 dword) = 5 */
	if (ci + 5 > ctx->batch_dwords) {
		return -1;
	}

	batch[ci++] = MI_FLUSH_DW;
	batch[ci++] = 0;
	batch[ci++] = 0;
	batch[ci++] = 0;

	batch[ci++] = MI_BATCH_BUFFER_END;
	ctx->ci = ci;
	return 0;
}

/* ══════════════════════════════════════════════════════════════════════
 *  BCS BLOCK-COPY BUILDER — build_block_copy
 *
 *  Emits an XY_BLOCK_COPY_BLT command on the BCS (Blitter) engine.
 *  Unlike XY_FAST_COPY_BLT, this command supports the flat-CCS
 *  compression pipe on Xe2/Xe3 — either or both sides may live in
 *  a compressed PAT (COMP_EN=1) allocation.
 *
 *  Always emits the 22-DW extended variant so the destination
 *  compression_format is programmable.  Compression enable itself
 *  is discovered from the PAT index on Xe2+ (there is no per-command
 *  compression bit on Xe2+ — the DG2 dw01.dst_compression field is
 *  reserved on Xe2/Xe3 per IGT's fill_data()).
 *
 *  Reference: IGT lib/intel_blt.c emit_blt_block_copy() and
 *             gen12_block_copy_data{,_ext}.
 * ══════════════════════════════════════════════════════════════════════ */

/*
 * XY_BLOCK_COPY_BLT encoding (Xe2+, extended variant, 22 dwords):
 *
 *   DW0  client[31:29]=2, opcode[28:22]=0x41, color_depth[21:19],
 *        length[7:0] = (22 - 2) = 20
 *   DW1  dst_tiling[31:30], dst_mocs_index[27:22], dst_pitch[17:0]=stride-1
 *   DW2  dst_y1[31:16], dst_x1[15:0]
 *   DW3  dst_y2[31:16], dst_x2[15:0]
 *   DW4  dst_addr_lo
 *   DW5  dst_addr_hi
 *   DW6  dst_target_memory[31] (0=system,1=local), dst_y_off[29:16], dst_x_off[13:0]
 *   DW7  src_y1[31:16], src_x1[15:0]
 *   DW8  src_tiling[31:30], src_mocs_index[27:24], src_pitch[17:0]=stride-1
 *   DW9  src_addr_lo
 *   DW10 src_addr_hi
 *   DW11 src_target_memory[31], src_y_off[29:16], src_x_off[13:0]
 *   DW12 src_compression_format[4:0]
 *   DW13 src_clear_addr_hi (0)
 *   DW14 dst_compression_format[4:0]
 *   DW15 dst_clear_addr_hi (0)
 *   DW16 dst_surface_type[31:29], dst_surface_width[27:14]=w-1, dst_surface_height[13:0]=h-1
 *   DW17 dst_surface_depth[31:21], dst_surface_qpitch[18:4], dst_lod[3:0]
 *   DW18 dst_mip_tail_start_lod[11:8]=0xf, dst_vertical_align[4:3], dst_horizontal_align[1:0]
 *   DW19 src_surface_type[31:29], src_surface_width[27:14]=w-1, src_surface_height[13:0]=h-1
 *   DW20 src_surface_depth[31:21], src_surface_qpitch[18:4], src_lod[3:0]
 *   DW21 src_mip_tail_start_lod[11:8]=0xf, src_vertical_align[4:3], src_horizontal_align[1:0]
 *
 * Tiling values (2 bits): 0=LINEAR, 1=X, 2=TILE4, 3=TILE64
 * color_depth (3 bits):   0=8bpp, 1=16bpp, 2=32bpp, 3=64bpp
 * Surface type (3 bits):  0=1D, 1=2D, 2=3D, 3=CUBE (we use 2D = 1)
 */
#define XY_BLOCK_COPY_BLT_CMD_BASE ((2u << 29) | (0x41u << 22))
#define XY_BLOCK_COPY_BLT_LEN_EXT ((22u) - 2u) /* DW00.length = total - 2 */
#define XY_BLOCK_COPY_BLT_DEPTH_32 (2u << 19)  /* CD_32bit */
#define BLOCK_COPY_TILING_LINEAR 0
#define BLOCK_COPY_TILING_XMAJOR 1
#define BLOCK_COPY_TILING_TILE4 2
#define BLOCK_COPY_TILING_TILE64 3
#define BLOCK_COPY_SURFACE_TYPE_2D 1
#define BLOCK_COPY_TARGET_SYSTEM 0
#define BLOCK_COPY_TARGET_LOCAL 1

/**
 * @brief Convert a TILEMODE_* value to the XY_BLOCK_COPY_BLT tiling value.
 */
static BB_UNUSED uint32_t block_copy_tiling_val(uint32_t tilemode)
{
	switch (tilemode) {
	case TILEMODE_TILE64:
		return BLOCK_COPY_TILING_TILE64;
	case TILEMODE_XMAJOR:
		fprintf(stderr, "ERROR: TILEMODE_XMAJOR not supported by block copy\n");
		return (uint32_t)-1;
	case TILEMODE_LINEAR:
		return BLOCK_COPY_TILING_LINEAR;
	default:
		fprintf(stderr, "ERROR: unsupported tilemode=%u for block copy\n", tilemode);
		return (uint32_t)-1;
	}
}

/* ── Per-block-copy operation descriptor ──────────────────────────── */
struct block_copy_op
{
	const struct render_surface *src;
	const struct render_rect *src_rect;
	const struct render_surface *dst;
	const struct render_rect *dst_rect;
	/* Compression format for compressed side(s). 0 = uncompressed.
	 * For BGRA/RGBA 8888 render targets use CMF_R8_G8_B8_A8 (0x2). */
	uint8_t src_compression_format;
	uint8_t dst_compression_format;
};

/**
 * @brief Append a single XY_BLOCK_COPY_BLT (extended) to the batch.
 *
 * Always emits the 22-DW extended form so a destination
 * compression_format can be programmed for the CCS pipe.
 *
 * @param ctx Copy context (from build_copy_start).
 * @param op  Block-copy operation descriptor.
 * @return 0 on success, -1 if the batch has no room or params invalid.
 */
static BB_UNUSED int build_block_copy(struct copy_ctx *ctx, const struct block_copy_op *op)
{
	uint32_t *batch = ctx->batch;
	uint32_t ci = ctx->ci;

	if (ci + 22 > ctx->batch_dwords) {
		return -1;
	}

	const struct render_surface *src = op->src;
	const struct render_surface *dst = op->dst;
	const struct render_rect *sr = op->src_rect;
	const struct render_rect *dr = op->dst_rect;

	/* XY_BLOCK_COPY_BLT does not scale — src and dst rect sizes must match. */
	if (sr->w != dr->w || sr->h != dr->h) {
		return -1;
	}
	if (sr->x + sr->w > src->width || sr->y + sr->h > src->height) {
		return -1;
	}
	if (dr->x + dr->w > dst->width || dr->y + dr->h > dst->height) {
		return -1;
	}

	uint32_t src_tl = block_copy_tiling_val(src->tiling);
	uint32_t dst_tl = block_copy_tiling_val(dst->tiling);

	if (src_tl == (uint32_t)-1 || dst_tl == (uint32_t)-1) {
		return -1;
	}

	/* Pitch: bytes-1 for linear, dwords-1 for tiled (IGT convention). */
	uint32_t dst_pitch = (dst_tl ? (dst->stride / 4) : dst->stride) - 1;
	uint32_t src_pitch = (src_tl ? (src->stride / 4) : src->stride) - 1;

	/* DW0: opcode + color depth + length */
	batch[ci++] = XY_BLOCK_COPY_BLT_CMD_BASE | XY_BLOCK_COPY_BLT_DEPTH_32 | XY_BLOCK_COPY_BLT_LEN_EXT;

	/* DW1: dst tiling [31:30] + dst MOCS [27:22] + dst pitch [17:0] */
	batch[ci++] = (dst_tl << 30) | ((uint32_t)(dst->mocs_index & 0x3f) << 22) | (dst_pitch & 0x3ffff);

	/* DW2: dst_y1 << 16 | dst_x1 */
	batch[ci++] = ((uint32_t)dr->y << 16) | (dr->x & 0xffff);
	/* DW3: dst_y2 << 16 | dst_x2 */
	batch[ci++] = ((uint32_t)(dr->y + dr->h) << 16) | ((dr->x + dr->w) & 0xffff);

	/* DW4-5: dst GPU address */
	batch[ci++] = (uint32_t)(dst->gpu_addr & 0xffffffffu);
	batch[ci++] = (uint32_t)(dst->gpu_addr >> 32);

	/* DW6: dst_target_memory[31] + dst_y_off + dst_x_off (all zero here) */
	batch[ci++] = (BLOCK_COPY_TARGET_SYSTEM << 31);

	/* DW7: src_y1 << 16 | src_x1 */
	batch[ci++] = ((uint32_t)sr->y << 16) | (sr->x & 0xffff);

	/* DW8: src tiling [31:30] + src MOCS [27:24] (Xe2 4-bit field) + src pitch [17:0] */
	batch[ci++] = (src_tl << 30) | ((uint32_t)(src->mocs_index & 0xf) << 24) | (src_pitch & 0x3ffff);

	/* DW9-10: src GPU address */
	batch[ci++] = (uint32_t)(src->gpu_addr & 0xffffffffu);
	batch[ci++] = (uint32_t)(src->gpu_addr >> 32);

	/* DW11: src_target_memory + offsets */
	batch[ci++] = (BLOCK_COPY_TARGET_SYSTEM << 31);

	/* ── Extended block (DW12–DW21) ── */

	/* DW12: src_compression_format */
	batch[ci++] = op->src_compression_format & 0x1f;
	/* DW13: src_clear_address_hi */
	batch[ci++] = 0;
	/* DW14: dst_compression_format */
	batch[ci++] = op->dst_compression_format & 0x1f;
	/* DW15: dst_clear_address_hi */
	batch[ci++] = 0;

	/* DW16: dst_surface_type[31:29] | dst_surface_width[27:14] | dst_surface_height[13:0] */
	batch[ci++] = (BLOCK_COPY_SURFACE_TYPE_2D << 29) | (((uint32_t)(dst->width - 1) & 0x3fff) << 14) |
				  ((uint32_t)(dst->height - 1) & 0x3fff);

	/* DW17: dst_surface_depth/qpitch/lod all zero */
	batch[ci++] = 0;
	/* DW18: dst_mip_tail_start_lod = 0xf (disable mip tail) */
	batch[ci++] = (0xfu << 8);

	/* DW19: src_surface_type[31:29] | src_surface_width | src_surface_height */
	batch[ci++] = (BLOCK_COPY_SURFACE_TYPE_2D << 29) | (((uint32_t)(src->width - 1) & 0x3fff) << 14) |
				  ((uint32_t)(src->height - 1) & 0x3fff);

	/* DW20: src_surface_depth/qpitch/lod all zero */
	batch[ci++] = 0;
	/* DW21: src_mip_tail_start_lod = 0xf */
	batch[ci++] = (0xfu << 8);

	ctx->ci = ci;
	return 0;
}

/* ══════════════════════════════════════════════════════════════════════
 *  FPS OVERLAY — fps_overlay_blit / fps_overlay_copy
 *
 *  Renders an integer FPS value at the top-right of the destination
 *  using digit glyphs from a 160×16 sprite sheet (digits 0–9, each
 *  16×16 pixels, left to right).
 *
 *  fps_overlay_blit() emits build_blit() calls (RCS render engine).
 *  fps_overlay_copy() emits build_copy() calls (BCS blitter engine).
 *
 *  Both expect that build_*_start() has already been called on the
 *  context and build_*_end() will be called afterward by the caller.
 * ══════════════════════════════════════════════════════════════════════ */

#define FPS_DIGIT_W 16	 /* source glyph width (pixels)  */
#define FPS_DIGIT_H 16	 /* source glyph height (pixels) */
#define FPS_SCALE 2		 /* display scale factor          */
#define FPS_MARGIN 8	 /* right/top margin (pixels)     */
#define FPS_MAX_DIGITS 5 /* max digits (99999 fps)        */

/**
 * @brief Render FPS digits via the RCS multi-blit builder.
 *
 * Each digit is texture-mapped from the sprite sheet at the given alpha.
 * Digits are placed at the top-right corner of the destination surface,
 * scaled by FPS_SCALE.
 *
 * @param ctx        Active blit context (after build_blit_start).
 * @param digits_surf Digit sprite sheet surface (160×16, BGRA, Tile4).
 * @param fps        FPS value to display (0–99999).
 * @param dst_w      Destination surface width in pixels.
 * @param dst_h      Destination surface height in pixels.
 * @param alpha      Blend alpha (0.0–1.0).
 * @return 0 on success, -1 on batch overflow.
 */
static BB_UNUSED int fps_overlay_blit(struct blit_ctx *ctx, const struct render_surface *digits_surf, uint32_t fps,
									  uint32_t dst_w, uint32_t dst_h, float alpha)
{
	/* Validate digits sprite sheet dimensions */
	if (digits_surf->width < 10 * FPS_DIGIT_W || digits_surf->height < FPS_DIGIT_H) {
		return 0;
	}

	uint32_t display_w = FPS_DIGIT_W * FPS_SCALE;
	uint32_t display_h = FPS_DIGIT_H * FPS_SCALE;

	/* Guard against destination too small for overlay */
	if (dst_w < FPS_MARGIN + display_w) {
		return 0;
	}
	if (dst_h < FPS_MARGIN + display_h) {
		return 0;
	}

	/* Decompose FPS into digits (reversed) */
	uint32_t digs[FPS_MAX_DIGITS];
	int ndigits = 0;
	if (fps == 0) {
		digs[ndigits++] = 0;
	} else {
		uint32_t v = fps;
		while (v && ndigits < FPS_MAX_DIGITS) {
			digs[ndigits++] = v % 10;
			v /= 10;
		}
	}

	/* Place from right to left at top-right corner */
	uint32_t x = dst_w - FPS_MARGIN - display_w;
	uint32_t y = FPS_MARGIN;

	for (int i = 0; i < ndigits; i++) {
		uint32_t d = digs[i];
		struct render_rect src_rect = {
			.x = d * FPS_DIGIT_W,
			.y = 0,
			.w = FPS_DIGIT_W,
			.h = FPS_DIGIT_H,
		};
		struct render_rect dst_rect = {
			.x = x,
			.y = y,
			.w = display_w,
			.h = display_h,
		};
		struct blit_op op = {
			.src = digits_surf,
			.src_rect = &src_rect,
			.dst_rect = &dst_rect,
			.mode = RENDER_MODE_TEXTURE,
			.alpha = alpha,
		};
		if (build_blit(ctx, &op) < 0) {
			return -1;
		}
		if (x < display_w + FPS_MARGIN) {
			break; /* no room for more digits */
		}
		x -= display_w;
	}
	return 0;
}

/**
 * @brief Render FPS digits via the BCS copy builder.
 *
 * Each digit is a 1:1 pixel copy from the sprite sheet (no scaling).
 * Digits are placed at the top-right corner of the destination surface.
 *
 * @param ctx        Active copy context (after build_copy_start).
 * @param digits_surf Digit sprite sheet surface (160×16, BGRA, Tile4).
 * @param fps        FPS value to display (0–99999).
 * @param dst        Destination surface descriptor.
 * @param dst_w      Destination surface width in pixels.
 * @return 0 on success, -1 on batch overflow.
 */
static BB_UNUSED int fps_overlay_copy(struct copy_ctx *ctx, const struct render_surface *digits_surf, uint32_t fps,
									  const struct render_surface *dst, uint32_t dst_w)
{
	/* Validate digits sprite sheet dimensions */
	if (digits_surf->width < 10 * FPS_DIGIT_W || digits_surf->height < FPS_DIGIT_H) {
		return 0;
	}

	/* Guard against destination too small for overlay */
	if (dst_w < FPS_MARGIN + FPS_DIGIT_W) {
		return 0;
	}
	if (dst->height < FPS_MARGIN + FPS_DIGIT_H) {
		return 0;
	}

	/* Decompose FPS into digits (reversed) */
	uint32_t digs[FPS_MAX_DIGITS];
	int ndigits = 0;
	if (fps == 0) {
		digs[ndigits++] = 0;
	} else {
		uint32_t v = fps;
		while (v && ndigits < FPS_MAX_DIGITS) {
			digs[ndigits++] = v % 10;
			v /= 10;
		}
	}

	/* Place from right to left at top-right corner (1:1 size) */
	uint32_t x = dst_w - FPS_MARGIN - FPS_DIGIT_W;
	uint32_t y = FPS_MARGIN;

	for (int i = 0; i < ndigits; i++) {
		uint32_t d = digs[i];
		struct render_rect src_rect = {
			.x = d * FPS_DIGIT_W,
			.y = 0,
			.w = FPS_DIGIT_W,
			.h = FPS_DIGIT_H,
		};
		struct render_rect dst_rect = {
			.x = x,
			.y = y,
			.w = FPS_DIGIT_W,
			.h = FPS_DIGIT_H,
		};
		struct copy_op cop = {
			.src = digits_surf,
			.src_rect = &src_rect,
			.dst = dst,
			.dst_rect = &dst_rect,
		};
		if (build_copy(ctx, &cop) < 0) {
			return -1;
		}
		if (x < FPS_DIGIT_W + FPS_MARGIN) {
			break;
		}
		x -= FPS_DIGIT_W;
	}
	return 0;
}

#endif /* BUILD_RENDER_BB_H */
