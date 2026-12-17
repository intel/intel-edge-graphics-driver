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

#define IEGD_DISPLAY_NAME_LEN 16

/**
 * Framebuffer tiling mode constants
 * @IEGD_TILING_LINEAR: No tiling — linear pixel layout, stride aligned to 64B
 * @IEGD_TILING_X:      X-Tile (512B wide x 8 rows = 4KB per tile)
 * @IEGD_TILING_4:      Tile-4 (128B wide x 32 rows = 4KB per tile, XE_LPD+)
 * @IEGD_TILING_Y:      Tile-Y (128B wide x 32 rows = 4KB per tile, Gen12/TGL)
 */
#define IEGD_TILING_LINEAR 0
#define IEGD_TILING_X 1
#define IEGD_TILING_4 2
#define IEGD_TILING_Y 3

/**
 * IEGD-private DRM format modifier for GPU-direct scanout on Xe2 (PTL).
 *
 * On Xe2 the GPU natively renders in 64KB super-tiles (ISL_TILING_64_XE2:
 * 512B x 128 rows).  The IEGD display engine uses DPT page-table remapping
 * (display_tile4_fill_dpt_entries) to scan out these Tile-64 pages correctly.
 * Pass this modifier to eglCreateIEGDScanoutImageMESA so iris renders in the
 * correct Tile-64 layout instead of the conflicting Tile-4 format.
 *
 * Not a standard Linux DRM modifier — for use only with the IEGD driver.
 */
#define IEGD_FORMAT_MOD_TILE64_XE2 ((u64)0x02 << 56 | 0x80)

/**
 * enum iegd_display_proto - Display output protocol
 * @IEGD_PROTO_HDMI:    HDMI over native DDI (default)
 * @IEGD_PROTO_DP:      DisplayPort over native DDI
 * @IEGD_PROTO_DP_USBC: DP Alt-mode over USB-C (DDI-C/D; requires TCSS firmware).
 *                      The Tiger Lake backend drives only the combo-PHY ports
 *                      (0-2) and has no Type-C/TCSS support.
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
 * This is a global cap; each platform's num_ddi_ports says how many ports it
 * really has, and the platform backends reject the rest.  PTL/WCL support
 * ports A (0) through TC2 (3) only.  The Tiger Lake backend supports ports
 * 0-2 and, with IEGD_ENABLE_TGL_DKL, the Dekel PHY ports 3 and 4.
 * Higher port indices are intentionally unsupported to avoid
 * aliasing/mismatched register use.
 * PTL has 4 pipes (A-D); pipe indices 0-3 are all valid.  WCL implements pipes
 * A-C only, which is not enforced here.
 */
#define IEGD_MAX_PORT 4U
#define IEGD_MAX_PIPE 3U

/**
 * Per-context resource caps (DoS prevention).
 * These are enforced by the driver and exposed here so userspace tests can
 * assert the exact threshold rather than just checking that some limit exists.
 *
 * IEGD_MAX_GPUVM_BYTES_PER_CONTEXT: maximum total committed GPUVM-backed
 * memory per context. Capping by committed bytes rather than allocation
 * count prevents DoS via many
 * large allocations while still permitting many small ones.
 */
#define IEGD_MAX_GPUVM_BYTES_PER_CONTEXT (1024ULL * 1024ULL * 1024ULL)
#define IEGD_MAX_EXEC_QUEUES_PER_CONTEXT 256U

/**
 * Buffer allocation flags (iegd_alloc_gpuvm.flags)
 * @IEGD_ALLOC_WB:     Use write-back caching (default is write-combine)
 * @IEGD_ALLOC_GLOBAL: Register buffer in the device-global IDR for
 *                     cross-process sharing via IEGD_IOCTL_IMPORT_GPUVM
 * @IEGD_ALLOC_BIND:   Bind the gpuvm to the context's PPGTT at allocation
 *                     time.  Keeps it bound until CLOSE_GPUVM, avoiding per-submit
 *                     page-table programming overhead for long-lived buffers.
 *                     Returns -EOPNOTSUPP when render is disabled because no
 *                     PPGTT is available.
 * @IEGD_ALLOC_SCANOUT: Allocate a scanout buffer for IEGD_IOCTL_PAGE_FLIP.
 *                     May only be combined with IEGD_ALLOC_GLOBAL (so another
 *                     context can import the scanout pages) and
 *                     IEGD_ALLOC_COMPRESSED; any other flag returns -EINVAL.
 *                     Size is derived from the geometry of the display named
 *                     by @display_name (stride x aligned height); the
 *                     caller's size parameter is ignored.
 *                     On render-enabled devices the gpuvm is also pinned in
 *                     the context PPGTT (equivalent to IEGD_ALLOC_BIND), so
 *                     @gpu_addr is valid for GPU access until CLOSE_GPUVM.
 *                     Without render (display-only builds) there is no PPGTT
 *                     to pin into, so @gpu_addr is always 0; callers must not
 *                     treat it as a usable GPU address.
 * @IEGD_ALLOC_COMPRESSED: Map the gpuvm through a PAT entry with COMP_EN=1,
 *                     enabling Xe2 flat-CCS render compression.  Requires
 *                     BIOS to have enabled the flat-CCS metadata region
 *                     (checked at driver load).  Userspace must also emit
 *                     RENDER_SURFACE_STATE with a matching Compression
 *                     Format for the surface to actually be compressed.
 *                     Compressed allocations, including compressed scanout,
 *                     are rejected with -EOPNOTSUPP when render is disabled
 *                     or flat-CCS is unavailable (including Tiger Lake).
 */
#define IEGD_ALLOC_WB (1U << 0)
#define IEGD_ALLOC_GLOBAL (1U << 1)
#define IEGD_ALLOC_BIND (1U << 2)
#define IEGD_ALLOC_SCANOUT (1U << 3)
#define IEGD_ALLOC_COMPRESSED (1U << 4)
/* @IEGD_ALLOC_NO_VA: allocate GPUVM pages without a PPGTT VAM node or GPU VA. */
#define IEGD_ALLOC_NO_VA (1U << 5)

/* Highest valid GPU PPGTT leaf-PTE PAT index (the table has 16 entries). */
#define IEGD_PAT_INDEX_MAX 15U

/**
 * struct iegd_alloc_gpuvm - GPUVM allocation request/response
 * @size:           Requested buffer size in bytes
 * @vma_alignment:  GPU virtual address alignment hint (0 defaults to 1;
 *                  otherwise must be a power of two). Current allocations
 *                  remain page-granular, so sub-page values do not produce
 *                  finer GPU VA placement.
 * @handle:         [out] Per-context handle for mmap/submit/free
 * @flags:          Allocation flags (IEGD_ALLOC_WB, IEGD_ALLOC_GLOBAL,
 *                  IEGD_ALLOC_BIND, IEGD_ALLOC_SCANOUT,
 *                  IEGD_ALLOC_COMPRESSED, IEGD_ALLOC_NO_VA)
 * @gpu_addr:       [out] PPGTT-mapped GPU virtual address, or zero when
 *                  IEGD_ALLOC_NO_VA is set or render is disabled (display-only
 *                  builds), since there is no PPGTT to map into
 * @global_handle:  [out] Device-global handle (non-zero if IEGD_ALLOC_GLOBAL)
 * @display_name:   [in] User-facing display name, such as HDMI-0 or DP-1
 * @pad:            Reserved, must be zero
 */
struct iegd_alloc_gpuvm
{
	u32 size;
	u32 vma_alignment;
	u32 handle;
	u32 flags;
	u64 gpu_addr;
	u32 global_handle;
	char display_name[IEGD_DISPLAY_NAME_LEN];
	u32 pad;
};

/**
 * struct iegd_close_gpuvm - Close a per-context GPUVM handle
 * @handle: Per-context GPUVM handle to close
 * @reserved: Reserved, must be zero
 */
struct iegd_close_gpuvm
{
	u32 handle;
	u32 reserved;
};

/* Rebind or unbind an allocated GPUVM without freeing its backing pages. */
#define IEGD_BIND_UNBIND (1U << 0)

/**
 * struct iegd_bind_gpuvm - (Re)bind or unbind a GPUVM at a caller-selected GPU VA
 * @handle:        GPUVM handle from IEGD_IOCTL_ALLOC_GPUVM
 * @flags:         IEGD_BIND_UNBIND to release the explicit BIND_GPUVM mapping and
 *                 keep the GPUVM's pages allocated; otherwise bind at @gpu_addr.
 *                 Repeating the same VA/PAT bind is idempotent; use UNBIND
 *                 before changing the VA or PAT of an existing binding.
 * @gpu_addr:      [in] Exact GPU virtual address to bind at (must be
 *                 page-aligned); ignored when IEGD_BIND_UNBIND is set. There is
 *                 no allocation step for BIND_GPUVM to align, so unlike
 *                 iegd_alloc_gpuvm there is no alignment hint here.
 * @pat_index:     [in] GPU PAT index to program for this binding; ignored when
 *                 IEGD_BIND_UNBIND is set
 * @reserved:      Reserved, must be zero
 *
 * Display-only builds have no PPGTT; both bind and unbind requests return
 * -EOPNOTSUPP through the retained fallback implementation.
 */
struct iegd_bind_gpuvm
{
	u32 handle;
	u32 flags;
	u64 gpu_addr;
	u32 pat_index;
	u32 reserved;
};

/**
 * struct iegd_import_gpuvm - Import a shared gpuvm into this context
 * @global_handle:  [in] Device-global handle from exporter's iegd_alloc_gpuvm
 * @handle:         [out] Per-context handle for local mmap/submit/free
 * @flags:          [in]  IEGD_BIND_NO_VA to import pages without allocating
 *                        a PPGTT VAM node; otherwise bind automatically.
 * @gpu_addr:       [out] PPGTT-mapped GPU virtual address in importer's space,
 *                  or zero when IEGD_BIND_NO_VA is set or render is disabled
 *                  (display-only builds)
 */
struct iegd_import_gpuvm
{
	u32 global_handle;
	u32 handle;
	u32 flags;
	u32 reserved;
	u64 gpu_addr;
};

#define IEGD_BIND_NO_VA (1U << 0)

#define IEGD_PAGE_FLIP_QUERY (1U << 0)

/* Flags for struct iegd_page_flip.flags */
#define IEGD_PAGE_FLIP_ASYNC                                                                                           \
	(1U << 0) /* queue the flip and return immediately;                                                                \
			   * a completion event is delivered via                                                                   \
			   * read()/poll() on the IEGD fd instead of                                                               \
			   * a blocking IEGD_IOCTL_WAIT_PAGE_FLIP. */

/**
 * struct iegd_page_flip - Page flip request
 * @handle:    gpuvm handle from IEGD_IOCTL_ALLOC_GPUVM with IEGD_ALLOC_SCANOUT
 * @display_name: [in] Display selector, e.g. HDMI-0 or DP-1; empty = default
 * @flags:     IEGD_PAGE_FLIP_ASYNC, or 0 for a synchronous flip
 * @user_data: Opaque value echoed back in the completion event (async only)
 */
struct iegd_page_flip
{
	u32 handle;
	char display_name[IEGD_DISPLAY_NAME_LEN];
	u32 flags;
	u64 user_data;
};

struct iegd_page_flip_wait
{
	u32 pipe;
	char display_name[IEGD_DISPLAY_NAME_LEN];
	u32 flags;
	u64 sequence;
};

/* Event record types delivered via read() on the IEGD fd. */
#define IEGD_EVENT_FLIP_COMPLETE 1U

/**
 * struct iegd_event - Common header for every event read from the IEGD fd
 * @type:   IEGD_EVENT_* identifier
 * @length: Total size in bytes of this event record (header + payload)
 */
struct iegd_event
{
	u32 type;
	u32 length;
};

/* @IEGD_FLIP_EVENT_INCOMPLETE: The flip did not actually latch (a flip was
 * already pending on this pipe, or the vblank wait timed out); @sequence does
 * not reflect this request. Delivered anyway so the caller's PAGE_FLIP_ASYNC
 * event loop always gets exactly one event per request and never stalls. */
#define IEGD_FLIP_EVENT_INCOMPLETE (1U << 0)

/**
 * struct iegd_flip_complete_event - Delivered once per queued async page flip
 * @base:      Common event header (type = IEGD_EVENT_FLIP_COMPLETE)
 * @pipe:      Pipe index the flip targeted
 * @flags:     0, or IEGD_FLIP_EVENT_INCOMPLETE if the flip did not latch
 * @sequence:  Monotonic completed-flip counter for @pipe; only meaningful
 *             when @flags does not have IEGD_FLIP_EVENT_INCOMPLETE set
 * @user_data: Echoed from the originating iegd_page_flip.user_data
 */
struct iegd_flip_complete_event
{
	struct iegd_event base;
	u32 pipe;
	u32 flags;
	u64 sequence;
	u64 user_data;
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
	/**
	 * @seqno_bo_handle: handle of a 1-page WB BO whose first u32 word is
	 * updated (via kernel callback) with the last completed seqno for this
	 * exec queue.  mmap() this BO read-only and compare
	 * `(s32)(*seqno_page - expected_seqno) >= 0` for zero-syscall busy
	 * checking (equivalent to Xe DRM_XE_SYNC_TYPE_USER_FENCE).
	 */
	u32 seqno_bo_handle;
	/**
	 * @seqno_global_handle: device-global handle for the seqno page BO,
	 * usable cross-process via IEGD_IOCTL_IMPORT_GPUVM.  A compositor can
	 * import this BO once, mmap it read-only, and poll the seqno word
	 * at zero syscall cost per frame to detect GPU completion.
	 * Zero if the kernel failed to allocate a device-global handle for this BO.
	 */
	u32 seqno_global_handle;
};

struct iegd_exec_queue_destroy
{
	u32 exec_queue_id;
};

/*
 * Upper bound on the number of in-fence waits a single
 * IEGD_IOCTL_EXEC_BATCHBUFFER may carry.
 */
#define IEGD_EXEC_MAX_FENCES 64U

/**
 * struct iegd_exec_fence - one in-fence for IEGD_IOCTL_EXEC_BATCHBUFFER
 * @seqno_global_handle: device-global handle of the producer's seqno page
 *                       (from iegd_exec_queue_create.seqno_global_handle).
 * @seqno_value:         completion value to wait for.
 *
 * Before the batch is submitted, the kernel blocks the submitting thread on
 * the CPU until the named producer's seqno page reaches @seqno_value, then
 * submits with no GPU stall.  Equivalent to a single drm_xe_sync in-fence,
 * realised as a CPU wait (the GPU does not run contexts in parallel, so a
 * GPU-side semaphore wait would only waste the consumer's timeslice).
 *
 * Each fence is waited on for at most 200 ms.  If the producer has not
 * reached @seqno_value by then, IEGD_IOCTL_EXEC_BATCHBUFFER fails with -ETIME
 * and nothing is submitted, unless the caller set
 * IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT.  A fence whose producer seqno page no
 * longer exists (for example the producer exited and nothing else holds the
 * page) is skipped; a page that is still held, by an open handle or an import,
 * is waited on even if its producer queue was destroyed.
 */
struct iegd_exec_fence
{
	u32 seqno_global_handle;
	u32 seqno_value;
};

/**
 * Flags for struct iegd_exec_batchbuffer.flags
 * @IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT: Do not fail the ioctl when an in-fence
 *                     times out; submit the batch anyway.  The batch may then
 *                     read a surface the producer is still writing.  Lets a
 *                     compositor keep presenting other clients' buffers when
 *                     one client's rendering is late.  Without this flag a
 *                     timed-out in-fence makes the ioctl fail with -ETIME
 *                     before anything is submitted.  Rejected with -EINVAL on
 *                     builds without IEGD_ENABLE_OPENGL_FEATURES.
 */
#define IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT (1U << 0)

struct iegd_exec_batchbuffer
{
	/*
	 * Userspace pointer to an array of u32 gpuvm handles — one per
	 * batchbuffer (num_batchbuffers entries).  Each handle must have been
	 * previously allocated via IEGD_IOCTL_ALLOC_GPUVM and must also appear in
	 * gpuvm_handles so the driver binds it before execution.
	 *
	 * Replaces the former `address` field (raw GPU virtual address).
	 * Using a handle eliminates the need for the driver to validate that
	 * the address falls within the PPGTT range of any submitted gpuvm;
	 * the submission-list membership check is the sole security gate.
	 */
	u64 batch_handles;
	u32 num_batchbuffers;
	u32 exec_queue_id;
	u64 gpuvm_handles;
	u32 gpuvm_handle_count;
	u32 seqno;
	/*
	 * Optional in-fence waits.  @fences is a userspace pointer to an array
	 * of @num_fences struct iegd_exec_fence entries (max IEGD_EXEC_MAX_FENCES);
	 * the submitting thread blocks on the CPU until every referenced producer
	 * seqno is reached before the batch is submitted.  @num_fences == 0
	 * disables waiting.  A fence that times out fails the ioctl with -ETIME
	 * unless IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT is set in @flags.
	 */
	u64 fences;
	u32 num_fences;
	/* IEGD_EXEC_* flags; unknown bits are rejected with -EINVAL. */
	u32 flags;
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
 * @width:       Active display width in pixels (physical panel width)
 * @height:      Scanout buffer height in pixels, aligned up to the tile
 *               super-row boundary (e.g. ALIGN(actual_height, 128) for Tile-4).
 *               Use this value for VkImage extent and BO size computations.
 * @stride:      Scanout stride in bytes (aligned to tile width)
 * @format:      Pixel format identifier (0 = XRGB8888)
 * @tiling:      Scanout tiling mode (IEGD_TILING_LINEAR / _X / _4)
 * @actual_height: Physical display height in pixels. This is the unaligned
 *                 panel height; use it for render viewport / projection ratio.
 *
 * Returned by IEGD_IOCTL_GET_DISPLAY_LIST. Use this to size a scanout GPUVM
 * before calling IEGD_IOCTL_ALLOC_GPUVM with IEGD_ALLOC_SCANOUT.
 */
struct iegd_display_info
{
	u32 width;
	u32 height;
	u32 stride;
	u32 format;
	u32 tiling;
	u32 actual_height;
	u32 display_index;
	char display_name[IEGD_DISPLAY_NAME_LEN];
};

#define IEGD_MAX_DISPLAYS 4

/**
 * struct iegd_display_list - All initialized display configurations
 * @count: Number of valid entries in @displays
 * @displays: Canonical display information, ordered by port index
 */
struct iegd_display_list
{
	u32 count;
	struct iegd_display_info displays[IEGD_MAX_DISPLAYS];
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
	 * currently committed GPUVM bytes.  They bound different things, so
	 * used/total is an aperture-occupancy ratio, not a VRAM-usage ratio.
	 */
	u64 mem_total_bytes; /* GGTT-addressable aperture span */
	u64 mem_used_bytes;	 /* committed GPUVM bytes */

	u32 reset_count; /* GT resets since driver load */
	u32 pad1;

	u64 timestamp_ns;
};

/* IOCTL command definitions */
#define IEGD_IOCTL_GET_INFO _IOR(IEGD_MAGIC, 1, struct iegd_info)
#define IEGD_IOCTL_PAGE_FLIP _IOW(IEGD_MAGIC, 3, struct iegd_page_flip)
#define IEGD_IOCTL_ALLOC_GPUVM _IOWR(IEGD_MAGIC, 4, struct iegd_alloc_gpuvm)
#define IEGD_IOCTL_CLOSE_GPUVM _IOW(IEGD_MAGIC, 5, struct iegd_close_gpuvm)
#define IEGD_IOCTL_EXEC_QUEUE_CREATE _IOWR(IEGD_MAGIC, 6, struct iegd_exec_queue_create)
#define IEGD_IOCTL_EXEC_QUEUE_DESTROY _IOW(IEGD_MAGIC, 7, struct iegd_exec_queue_destroy)
#define IEGD_IOCTL_EXEC_BATCHBUFFER _IOWR(IEGD_MAGIC, 8, struct iegd_exec_batchbuffer)
#define IEGD_IOCTL_WAIT_PAGE_FLIP _IOWR(IEGD_MAGIC, 9, struct iegd_page_flip_wait)
#define IEGD_IOCTL_IMPORT_GPUVM _IOWR(IEGD_MAGIC, 10, struct iegd_import_gpuvm)
#define IEGD_IOCTL_WAIT_SEQNO _IOWR(IEGD_MAGIC, 11, struct iegd_wait_seqno)
#define IEGD_IOCTL_GET_DISPLAY_LIST _IOR(IEGD_MAGIC, 13, struct iegd_display_list)

/* Telemetry: single call returns the full snapshot (identity + metrics). */
#define IEGD_IOCTL_GET_TELEMETRY _IOR(IEGD_MAGIC, 20, struct iegd_telemetry_snapshot_user)

/*
 * Debug-only: force the device into the wedged state to exercise the
 * wedge notification + in-kernel recovery path from the test harness.
 * No payload.
 */
#define IEGD_IOCTL_DEBUG_WEDGE _IO(IEGD_MAGIC, 14)

#define IEGD_IOCTL_BIND_GPUVM _IOWR(IEGD_MAGIC, 15, struct iegd_bind_gpuvm)

#endif /* _IEGD_IOCTL_H_ */
