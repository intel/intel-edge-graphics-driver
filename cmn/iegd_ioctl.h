/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef _IEGD_IOCTL_H_
#define _IEGD_IOCTL_H_

#ifdef __KERNEL__
#include <linux/ioctl.h>
#else
#include <sys/ioctl.h>
#endif

#include "iegd_types.h"

/* IOCTL magic number and device information */
#define IEGD_MAGIC 'i'
#define DEVICE_NAME "iegd"

/* Engine classes supported by IEGD — shared with userspace */
enum iegd_engine_class
{
	IEGD_ENGINE_CLASS_RENDER = 0,
	IEGD_ENGINE_CLASS_BLITTER = 1,
	IEGD_ENGINE_CLASS_MAX,
};

/* Data structures for IOCTL - shared between kernel and user space */
struct iegd_info
{
	u32 vendor_id;
	u32 device_id;
	u32 version;
};

struct iegd_mode
{
	u32 width;
	u32 height;
	u32 bpp;
	u32 refresh_rate;
};

/**
 * Framebuffer tiling mode constants
 * @IEGD_TILING_LINEAR: No tiling — linear pixel layout, stride aligned to 64B
 * @IEGD_TILING_X:      X-Tile (512B wide x 8 rows = 4KB per tile)
 * @IEGD_TILING_4:      Tile-4 (128B wide x 32 rows = 4KB per tile, XE_LPD+)
 */
#define IEGD_TILING_LINEAR 0
#define IEGD_TILING_X 1
#define IEGD_TILING_4 2

/**
 * enum iegd_display_proto - Display output protocol
 * @IEGD_PROTO_HDMI:    HDMI over native DDI (default)
 * @IEGD_PROTO_DP:      DisplayPort over native DDI
 * @IEGD_PROTO_DP_USBC: DP Alt-mode over USB-C (DDI-C/D; requires TCSS firmware)
 *
 * Naming follows i915/GOP Xe3 convention (AUX_CH_USBC1, PORT_BUF_CTL1_USBC1).
 */
enum iegd_display_proto
{
	IEGD_PROTO_HDMI = 0,
	IEGD_PROTO_DP = 1,
	IEGD_PROTO_DP_USBC = 2,
	IEGD_PROTO_MAX = IEGD_PROTO_DP_USBC, /* highest valid value */
};

/*
 * Supported port and pipe limits.
 * This driver provides register mappings/support for PTL ports A (0)
 * through TC2 (3) only; higher port indices are intentionally
 * unsupported here to avoid aliasing/mismatched register use.
 * PTL has 4 pipes (A-D); pipe indices 0-3 are all valid.
 */
#define IEGD_MAX_PORT 3U
#define IEGD_MAX_PIPE 3U

/**
 * Per-context resource caps (DoS prevention).
 * These are enforced by the driver and exposed here so userspace tests can
 * assert the exact threshold rather than just checking that some limit exists.
 *
 * IEGD_MAX_BO_BYTES_PER_CONTEXT: maximum total committed BO memory per context.
 * Capping by committed bytes rather than BO count prevents DoS via many
 * large allocations while still permitting many small ones.
 */
#define IEGD_MAX_BO_BYTES_PER_CONTEXT (1024ULL * 1024ULL * 1024ULL)
#define IEGD_MAX_EXEC_QUEUES_PER_CONTEXT 256U

/**
 * Buffer allocation flags (iegd_alloc_bo.flags)
 * @IEGD_ALLOC_WB:     Use write-back caching (default is write-combine)
 * @IEGD_ALLOC_GLOBAL: Register buffer in the device-global IDR for
 *                     cross-process sharing via IEGD_IOCTL_IMPORT_BO
 * @IEGD_ALLOC_BIND:   Bind the BO to the context's PPGTT at allocation
 *                     time.  Keeps it bound until FREE_BO, avoiding per-submit
 *                     page-table programming overhead for long-lived buffers.
 * @IEGD_ALLOC_SCANOUT: Allocate a scanout buffer for IEGD_IOCTL_PAGE_FLIP.
 *                     Mutually exclusive with other flags except
 *                     IEGD_ALLOC_COMPRESSED. Size is
 *                     derived from the active display geometry (stride x
 *                     aligned height); the caller's size parameter is ignored.
 *                     The BO is also pinned in the context PPGTT (equivalent
 *                     to IEGD_ALLOC_BIND), so @gpu_addr is valid for GPU
 *                     access until FREE_BO.
 * @IEGD_ALLOC_COMPRESSED: Map the BO through a PAT entry with COMP_EN=1,
 *                     enabling Xe2 flat-CCS render compression.  Requires
 *                     BIOS to have enabled the flat-CCS metadata region
 *                     (checked at driver load).  Userspace must also emit
 *                     RENDER_SURFACE_STATE with a matching Compression
 *                     Format for the surface to actually be compressed.
 */
#define IEGD_ALLOC_WB (1U << 0)
#define IEGD_ALLOC_GLOBAL (1U << 1)
#define IEGD_ALLOC_BIND (1U << 2)
#define IEGD_ALLOC_SCANOUT (1U << 3)
#define IEGD_ALLOC_COMPRESSED (1U << 4)

/**
 * struct iegd_alloc_bo - Buffer object allocation request/response
 * @size:           Requested buffer size in bytes
 * @vma_alignment:  GPU virtual address alignment hint (0 defaults to 1;
 *                  otherwise must be a power of two). Current allocations
 *                  remain page-granular, so sub-page values do not produce
 *                  finer GPU VA placement.
 * @handle:         [out] Per-context handle for mmap/submit/free
 * @flags:          Allocation flags (IEGD_ALLOC_WB, IEGD_ALLOC_GLOBAL,
 *                  IEGD_ALLOC_BIND, IEGD_ALLOC_SCANOUT,
 *                  IEGD_ALLOC_COMPRESSED)
 * @gpu_addr:       [out] PPGTT-mapped GPU virtual address
 * @global_handle:  [out] Device-global handle (non-zero if IEGD_ALLOC_GLOBAL)
 * @pad:            Reserved, must be zero
 */
struct iegd_alloc_bo
{
	u32 size;
	u32 vma_alignment;
	u32 handle;
	u32 flags;
	u64 gpu_addr;
	u32 global_handle;
	u32 pad;
};

struct iegd_bo_handle
{
	u32 handle;
	u32 reserved;
};

/**
 * struct iegd_import_bo - Import a shared buffer into this context
 * @global_handle:  [in] Device-global handle from exporter's iegd_alloc_bo
 * @handle:         [out] Per-context handle for local mmap/submit/free
 * @gpu_addr:       [out] PPGTT-mapped GPU virtual address in importer's space
 */
struct iegd_import_bo
{
	u32 global_handle;
	u32 handle;
	u64 gpu_addr;
};

#define IEGD_PAGE_FLIP_QUERY (1U << 0)

/**
 * struct iegd_page_flip - Page flip request
 * @handle: BO handle from IEGD_IOCTL_ALLOC_BO with IEGD_ALLOC_SCANOUT
 * @pad:    Reserved, must be zero
 */
struct iegd_page_flip
{
	u32 handle;
	u32 pad;
};

struct iegd_page_flip_wait
{
	u32 pipe;
	u32 flags;
	u64 sequence;
};

/**
 * enum iegd_exec_queue_priority - Scheduling priority for exec queues
 * @IEGD_EXEC_QUEUE_PRIORITY_NORMAL: Default queue priority
 * @IEGD_EXEC_QUEUE_PRIORITY_HIGH:   Elevated queue priority
 */
enum iegd_exec_queue_priority
{
	IEGD_EXEC_QUEUE_PRIORITY_NORMAL = 0,
	IEGD_EXEC_QUEUE_PRIORITY_HIGH = 1,
	IEGD_EXEC_QUEUE_PRIORITY_MAX = IEGD_EXEC_QUEUE_PRIORITY_HIGH,
};

struct iegd_exec_queue_create
{
	u32 engine_class;
	u32 num_batchbuffers;
	u32 priority;
	u32 exec_queue_id;
};

struct iegd_exec_queue_destroy
{
	u32 exec_queue_id;
};

struct iegd_exec_batchbuffer
{
	/*
	 * Userspace pointer to an array of u32 BO handles — one per
	 * batchbuffer (num_batchbuffers entries).  Each handle must have been
	 * previously allocated via IEGD_IOCTL_ALLOC_BO and must also appear in
	 * bo_handles so the driver binds it before execution.
	 *
	 * Replaces the former `address` field (raw GPU virtual address).
	 * Using a handle eliminates the need for the driver to validate that
	 * the address falls within the PPGTT range of any submitted BO;
	 * the submission-list membership check is the sole security gate.
	 */
	u64 batch_handles;
	u32 num_batchbuffers;
	u32 exec_queue_id;
	u64 bo_handles;
	u32 bo_handle_count;
	u32 seqno;
};

/**
 * struct iegd_wait_seqno - arguments for IEGD_IOCTL_WAIT_SEQNO
 * @exec_queue_id: exec queue whose LRC seqno is being waited on
 * @seqno:         completion seqno to wait for (from iegd_exec_batchbuffer.seqno)
 * @timeout_ns:    relative timeout in nanoseconds; 0 = poll, <0 = wait forever.
 *                 On return, updated to the remaining timeout (or 0 on timeout).
 */
struct iegd_wait_seqno
{
	u32 exec_queue_id;
	u32 seqno;
	s64 timeout_ns;
};

/**
 * struct iegd_display_info - Display geometry query (no allocation side-effect)
 * @width:  Active display width in pixels
 * @height: Scanout height in pixels (may be aligned up for tiling/allocation)
 * @stride: Scanout stride in bytes (width x bytes-per-pixel, aligned)
 * @format: Pixel format identifier (0 = XRGB8888)
 * @tiling: Scanout tiling mode (IEGD_TILING_LINEAR / _X / _4)
 *
 * Returned by IEGD_IOCTL_GET_DISPLAY_INFO. Use this to size a scanout BO
 * before calling IEGD_IOCTL_ALLOC_BO with IEGD_ALLOC_SCANOUT.
 */
struct iegd_display_info
{
	u32 width;
	u32 height;
	u32 stride;
	u32 format;
	u32 tiling;
};

/* Indices into the engines[] array of struct iegd_telemetry_snapshot_user. */
enum iegd_engine_id
{
	IEGD_ENGINE_RENDER = 0,
	IEGD_ENGINE_COPY,
	IEGD_ENGINE_MAX
};

struct iegd_engine_util_user
{
	u64 active_ns;
	u64 total_ns;
	u32 utilization_pct;
	u32 pad;
	u64 timestamp_ns;
};

/*
 * Unified telemetry snapshot - every kernel-provided metric in one call:
 * device identity, GT frequency (+range), throttle reasons, overall GPU busy %,
 * per-engine utilization, GPU memory usage, and reset count.  Retrieved via
 * IEGD_IOCTL_GET_TELEMETRY.
 *
 * Only metrics with a reliable hardware source on Xe2 iGPU are included.
 * Power and temperature have no GPU-die source; userspace reads them from:
 *   - power/energy : RAPL via /sys/class/powercap (kernel-calibrated, package)
 *   - power limit  : /sys/class/powercap constraint_*_power_limit_uw
 *   - temperature  : x86_pkg_temp via /sys/class/thermal
 */
struct iegd_telemetry_snapshot_user
{
	/* Identity / config */
	char platform_name[32];
	char driver_version[16];
	u16 vendor_id;
	u16 device_id;
	u8 revision; /* PCI revision / stepping */
	u8 num_gts;
	u8 guc_fw_major;
	u8 guc_fw_minor;
	u8 guc_fw_patch;
	u8 gt_cstate; /* current GT C-state (0 = C0/active, 3 = C6/idle) */
	u8 pad0[2];

	/* Frequency: live actual + requested + static range + policy (MHz) */
	u32 freq_actual_mhz;
	u32 freq_requested_mhz; /* SLPC-requested (RPNSWREQ) */
	u32 freq_max_mhz;		/* RP0 cap */
	u32 freq_min_mhz;		/* RPn cap */
	u32 freq_rpe_mhz;		/* RPe efficient point */
	u32 freq_rpa_mhz;		/* RPa pcode-approved achievable max */
	u32 freq_min_op_mhz;	/* current SLPC policy minimum */
	u32 freq_max_op_mhz;	/* current SLPC policy maximum */

	u64 rc6_residency_ms; /* accumulated RC6 deep-idle residency since load */

	/* GT geometry topology (fuse-derived, static) */
	u32 num_dss;	 /* enabled Dual-Sub-Slices (Xe-cores) */
	u32 eus_per_dss; /* EUs enabled per DSS */
	u32 total_eus;	 /* num_dss * eus_per_dss */

	u32 throttle_reasons;
	u32 gpu_busy_pct; /* Overall GPU busy = max(engine util) */
	struct iegd_engine_util_user engines[IEGD_ENGINE_MAX];

	/*
	 * GPU memory (device-wide, bytes).  The iGPU has no dedicated VRAM; buffers
	 * are committed from system RAM and mapped through the GGTT aperture.
	 * @mem_total_bytes is the GGTT-addressable aperture span (the addressing
	 * limit, not a physical-memory pool); @mem_used_bytes is the sum of
	 * currently committed buffer-object bytes.  They bound different things, so
	 * used/total is an aperture-occupancy ratio, not a VRAM-usage ratio.
	 */
	u64 mem_total_bytes; /* GGTT-addressable aperture span */
	u64 mem_used_bytes;	 /* committed buffer-object bytes */

	u32 reset_count; /* GT resets since driver load */
	u32 pad1;

	u64 timestamp_ns;
};

/* IOCTL command definitions */
#define IEGD_IOCTL_GET_INFO _IOR(IEGD_MAGIC, 1, struct iegd_info)
#define IEGD_IOCTL_SET_MODE _IOW(IEGD_MAGIC, 2, struct iegd_mode)
#define IEGD_IOCTL_PAGE_FLIP _IOW(IEGD_MAGIC, 3, struct iegd_page_flip)
#define IEGD_IOCTL_ALLOC_BO _IOWR(IEGD_MAGIC, 4, struct iegd_alloc_bo)
#define IEGD_IOCTL_FREE_BO _IOW(IEGD_MAGIC, 5, struct iegd_bo_handle)
#define IEGD_IOCTL_EXEC_QUEUE_CREATE _IOWR(IEGD_MAGIC, 6, struct iegd_exec_queue_create)
#define IEGD_IOCTL_EXEC_QUEUE_DESTROY _IOW(IEGD_MAGIC, 7, struct iegd_exec_queue_destroy)
#define IEGD_IOCTL_EXEC_BATCHBUFFER _IOWR(IEGD_MAGIC, 8, struct iegd_exec_batchbuffer)
#define IEGD_IOCTL_WAIT_PAGE_FLIP _IOWR(IEGD_MAGIC, 9, struct iegd_page_flip_wait)
#define IEGD_IOCTL_IMPORT_BO _IOWR(IEGD_MAGIC, 10, struct iegd_import_bo)
#define IEGD_IOCTL_WAIT_SEQNO _IOWR(IEGD_MAGIC, 11, struct iegd_wait_seqno)
#define IEGD_IOCTL_GET_DISPLAY_INFO _IOR(IEGD_MAGIC, 12, struct iegd_display_info)

/* Telemetry: single call returns the full snapshot (identity + metrics). */
#define IEGD_IOCTL_GET_TELEMETRY _IOR(IEGD_MAGIC, 20, struct iegd_telemetry_snapshot_user)

/*
 * Debug-only: force the device into the wedged state to exercise the
 * wedge notification + in-kernel recovery path from the test harness.
 * No payload.
 */
#define IEGD_IOCTL_DEBUG_WEDGE _IO(IEGD_MAGIC, 14)

#endif /* _IEGD_IOCTL_H_ */
