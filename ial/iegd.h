/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef _IEGD_H_
#define _IEGD_H_

#include "oal.h"
#include "iegd_ioctl.h"
#include "display/fb.h"
#include "guc.h"
#include "ggtt.h"
#include "idr.h"
#include "platform.h"

/* Driver definitions */
#define DRIVER_NAME "iegd"
#define IEGD_VERSION_MAJOR 0
#define IEGD_VERSION_MINOR 9
#define IEGD_VERSION_PATCH 1
#define IEGD_VERSION_SUFFIX "-alpha"
#define IEGD_STRINGIFY_IMPL(x) #x
#define IEGD_STRINGIFY(x) IEGD_STRINGIFY_IMPL(x)
#define DRIVER_VERSION                                                                                                 \
	IEGD_STRINGIFY(IEGD_VERSION_MAJOR)                                                                                 \
	"." IEGD_STRINGIFY(IEGD_VERSION_MINOR) "." IEGD_STRINGIFY(IEGD_VERSION_PATCH) IEGD_VERSION_SUFFIX
#define IEGD_INFO_VERSION                                                                                              \
	((((IEGD_VERSION_MAJOR) & 0xffU) << 16) | (((IEGD_VERSION_MINOR) & 0xffU) << 8) | ((IEGD_VERSION_PATCH) & 0xffU))

#ifndef DEVICE_NAME
#define DEVICE_NAME "iegd"
#endif

#define GTTMMADR_BAR 0 /* MMIO + GTT */
#define MAX_BARS 3
#define MAX_PATH 256
#define MAX_DDI_PORTS ((int)(IEGD_MAX_PORT) + 1)
#define MAX_NUM_PIPES ((int)(IEGD_MAX_PIPE) + 1)
#define MAX_WIDTH 7680
#define MAX_HEIGHT 4320

struct hal_ggtt_node;
struct iegd_buffer_object;
struct iegd_hw_engine;
struct iegd_file_private;
struct iegd_pending_event;

/**
 * struct iegd_wopcm - WOPCM layout, computed once at boot
 * @size: total WOPCM size in bytes
 * @guc.base: GuC WOPCM start offset (written to DMA_GUC_WOPCM_OFFSET)
 * @guc.size: GuC WOPCM region size (written to GUC_WOPCM_SIZE)
 */
struct iegd_wopcm
{
	u32 size;
	struct
	{
		u32 base;
		u32 size;
	} guc;
};

/**
 * struct iegd_guc_fw - GuC firmware state
 * @buf: GGTT-mapped buffer holding the full firmware image
 * @ucode_size: size of the uCode section in bytes (from CSS header)
 * @rsa_size: size of the RSA key in bytes (from CSS header)
 * @total_size: total firmware file size in bytes
 * @css_offset: offset of CSS within binary (0 for GuC)
 * @private_data_size: GuC private data area size (from CSS header)
 * @major: firmware major version from CSS header
 * @minor: firmware minor version
 * @patch: firmware patch version
 */
struct iegd_guc_fw
{
	struct iegd_buffer_object *buf;
	u32 ucode_size;
	u32 rsa_size;
	u32 total_size;
	u32 css_offset;
	u32 private_data_size;
	u8 major;
	u8 minor;
	u8 patch;
};

/**
 * struct iegd_guc - per-device GuC state
 * @fw: GuC firmware buffer and metadata
 * @ads_buf: GGTT-mapped buffer for ADS (Additional Data Struct)
 * @ads_ggtt_addr: GGTT address of the ADS buffer start
 * @slpc_buf: GGTT-mapped buffer for SLPC shared data
 * @slpc_ggtt_addr: GGTT address of the SLPC shared data
 * @params: SOFT_SCRATCH CTL parameter array (GUC_CTL_MAX_DWORDS)
 */
struct iegd_guc
{
	struct iegd_guc_fw fw;
	struct iegd_buffer_object *ads_buf;
	u32 ads_ggtt_addr;
	struct iegd_buffer_object *slpc_buf;
	u32 slpc_ggtt_addr;
	u32 params[GUC_CTL_MAX_DWORDS];
	/** @power_profile: cached SLPC power profile (0=base, 1=power_saving) */
	u32 power_profile;
	/* GuC submission ID management */
	struct
	{
		oal_mutex guc_id_lock;
		struct oal_idr exec_queue_lookup;
		struct oal_ida ctx_ids;
		unsigned long *ctx_ids_bitmap;
	} submission_state;
	/** @job_cleanup_wq: unbound workqueue for job completion cleanup */
	oal_workqueue_t *job_cleanup_wq;
};

/**
 * struct guc_ct_buffer_desc - Hardware-defined GuC CT buffer descriptor
 * @head: Producer/consumer head index
 * @tail: Producer/consumer tail index
 * @status: Descriptor status bits
 * @reserved: Reserved descriptor words
 */
struct guc_ct_buffer_desc
{
	u32 head;
	u32 tail;
	u32 status;
#define GUC_CTB_STATUS_NO_ERROR 0
#define GUC_CTB_STATUS_OVERFLOW BIT(0)
#define GUC_CTB_STATUS_UNDERFLOW BIT(1)
#define GUC_CTB_STATUS_MISMATCH BIT(2)
#define GUC_CTB_STATUS_DISABLED BIT(3)
	u32 reserved[13];
} __packed;

/**
 * struct iegd_ctb_info - Driver-side tracking for one CT channel
 * @size: Ring capacity in DWORDs
 * @head: Driver-cached head index in DWORDs
 * @tail: Driver-cached tail index in DWORDs
 * @space: Available write space in DWORDs
 * @broken: True if the channel has been marked unusable
 */
struct iegd_ctb_info
{
	u32 size;  /* ring capacity in DWORDs */
	u32 head;  /* driver-cached head (DWORDs) */
	u32 tail;  /* driver-cached tail (DWORDs) */
	u32 space; /* available write space (DWORDs) */
	bool broken;
};

struct iegd_ctb
{
	struct guc_ct_buffer_desc *desc; /* CPU VA of descriptor in shared buffer */
	u32 *cmds;						 /* CPU VA of ring buffer */
	struct iegd_ctb_info info;
};

/**
 * struct g2h_fence - Per-request fence for CT send/recv
 * @response_data: DATA0 from SUCCESS response
 * @error:         error code from FAILURE response
 * @hint:          hint code from FAILURE response
 * @retry:         true if GuC requested RETRY
 * @fail:          true if FAILURE response received
 * @done:          set to true when G2H response arrives
 */
struct g2h_fence
{
	u32 response_data;
	u16 error;
	u16 hint;
	bool retry;
	bool fail;
	bool done;
};

/**
 * struct iegd_ct - GuC Command Transport state
 * @buf:                 backing buffer (single GGTT allocation)
 * @ggtt_addr:          GGTT base address of the buffer
 * @h2g:                Host-to-GuC channel
 * @g2h:                GuC-to-Host channel
 * @ct_lock:            serialises H2G writes and G2H reads
 * @fence_seqno:        rolling counter for tracked REQUEST fences (bit 15 always 0)
 * @fast_seqno:         rolling counter for FAST_REQUEST fences (bit 15 = CT_SEQNO_UNTRACKED always set)
 * @fence_lookup:       IDR mapping fence seqno to g2h_fence pointer
 * @enabled:            true after CONTROL_CTB enable succeeds
 * @g2h_wq:             wait queue; iegd_ct_send_recv() sleeps here awaiting G2H
 * @g2h_worker:         work item queued by the GuC IRQ handler to drain the G2H ring
 * @sched_done_ctx_id:  last ctx_id for which a SCHED_CONTEXT_MODE_DONE G2H
 *                      event for a DISABLE was received; -1 if none pending.
 *                      Written by ct_dispatch_g2h() and read by
 *                      iegd_ct_wait_for_sched_done().  Callers must reset
 *                      this to -1 before sending SCHED_CONTEXT_MODE_SET
 *                      DISABLE to avoid matching a stale event.
 *                      NOTE: only one concurrent DISABLE/wait is supported
 *                      (destroy serialises on sched_done_lock, the hangcheck
 *                      stop path does not); a second waiter can have its
 *                      event overwritten and time out after 2 s, which
 *                      requests a GT reset.
 */
struct iegd_ct
{
	struct iegd_buffer_object *buf;
	u32 ggtt_addr;
	struct iegd_ctb h2g;
	struct iegd_ctb g2h;
	oal_mutex_t ct_lock;
	u32 fence_seqno;
	u32 fast_seqno;
	struct oal_idr fence_lookup;
	bool enabled;
	atomic_t sched_done_ctx_id;
	/*
	 * Serialises the single-slot SCHED_CONTEXT_MODE_DONE claim
	 * (arm + DISABLE + wait) so concurrent exec-queue teardowns (e.g. the
	 * render and blitter queues of a context destroyed together, now torn
	 * down on independent workqueue workers) cannot race on sched_done_ctx_id.
	 */
	oal_mutex_t sched_done_lock;
	oal_waitqueue_head_t g2h_wq;
	oal_work_t g2h_worker;
};

/**
 * struct iegd_display_config - Current display mode and scanout configuration
 * @initialized: True once the port/pipe has been set up
 * @width: Active width in pixels
 * @height: Active height in pixels
 * @refresh_rate: Refresh rate in Hz
 * @pipe: Active pipe index
 * @fbinfo: Cached scanout framebuffer geometry
 * @connector_type: Display output protocol
 */
struct iegd_display_config
{
	bool initialized;
	u32 width;
	u32 height;
	u32 refresh_rate;
	u32 pipe;
	struct display_scanout_conf fbinfo;
	enum iegd_display_proto connector_type;
};

struct iegd_tgl_dpll_state
{
	u32 cfgcr0;
	u32 cfgcr1;
	u8 port_mask;
	bool driver_owned;
};

/**
 * struct iegd_flip_state - Per-pipe page-flip tracking
 * @lock: Protects flip state updates from ISR and process context
 * @pending: True if a flip is queued but not yet latched
 * @scanout_fb: Current scanout framebuffer
 * @prev_fb: Displaced framebuffer awaiting release
 * @completed_seq: Number of completed flips
 * @wq: Wait queue for page-flip completion
 * @put_work: Work item used to release the displaced framebuffer
 */
struct iegd_flip_state
{
	oal_spinlock_t lock;			/* ISR-safe; protects pending, scanout_fb, prev_fb, completed_seq */
	bool pending;					/* a flip is queued (PLANE_SURF programmed, not yet latched) */
	struct iegd_buffer_object *scanout_fb; /* latest programmed scanout buffer; latches at next vblank or is being scanned */
	struct iegd_buffer_object *prev_fb;	/* buffer displaced by the latest flip; freed after next vblank latch */
	u64 completed_seq;				/* incremented each time a flip completes */
	oal_waitqueue_head_t wq;		/* waiters for flip completion */
	oal_work_t put_work;			/* process-context worker that releases prev_fb */
};

/**
 * enum iegd_wedged_mode - Policy for when to declare the device wedged
 * @IEGD_WEDGE_MODE_NEVER: never declare the device wedged (debugging)
 * @IEGD_WEDGE_MODE_UPON_CRITICAL_ERROR: wedge only on a critical error such
 *	as GT reset failure or firmware reload failure (default)
 * @IEGD_WEDGE_MODE_UPON_ANY_HANG_NO_RESET: wedge on any hang without
 *	attempting a reset; preserves HW state for debugging
 *
 * Mirrors xe's enum xe_wedged_mode (NEVER / UPON_CRITICAL_ERROR /
 * UPON_ANY_HANG_NO_RESET) so behaviour and tooling match the xe driver.
 */
enum iegd_wedged_mode
{
	IEGD_WEDGE_MODE_NEVER = 0,
	IEGD_WEDGE_MODE_UPON_CRITICAL_ERROR = 1,
	IEGD_WEDGE_MODE_UPON_ANY_HANG_NO_RESET = 2,
};

#define IEGD_WEDGE_MODE_DEFAULT IEGD_WEDGE_MODE_UPON_CRITICAL_ERROR

/**
 * struct iegd_device - Top-level device state for one IEGD instance
 * @pdev: PCI device
 * @cdev: Character device
 * @device: Kernel device object
 * @mmio_base: MMIO register mapping
 * @mmio_size: MMIO region size
 * @minor: Allocated minor number
 * @bar: Enabled BAR flags
 * @platform: Detected platform identifier
 * @platform_desc: Pointer to the platform descriptor for the detected platform
 * @ggtt: Global graphics translation table state
 * @port_configs: Per-port display state
 * @hw_engines: Cached hardware engine objects
 * @wopcm: GuC WOPCM layout
 * @guc: GuC firmware and boot state
 * @ct: GuC command-transport state
 * @gt_reset_worker: Process-context GT reset worker
 * @wedge_recovery_worker: Process-context wedge recovery worker
 * @fw_lock: Serializes force-wake reference counting
 * @fw_refcount: Force-wake reference counts per GT domain
 * @wedged: Device-wide wedged state and wait queue
 * @irq: Display interrupt state
 * @display_lock: Serializes page-flip and display ioctls
 * @scanout_owner_lock: Serializes scanout ownership transitions
 * @scanout_owner: File currently owning scanout permissions
 * @global_idr: Device-global handle table for shared buffers
 */
struct iegd_device
{
	oal_pci_dev_t *pdev;
	oal_cdev_t cdev;
	oal_device_t *device;
	oal_iomem_t *mmio_base;
	oal_resource_size_t mmio_size;
	s32 minor;
	bool bar[MAX_BARS];
	enum iegd_platform platform;
	const struct iegd_platform_desc *platform_desc;
	bool render_enabled; /**< Render stack is enabled for this platform and build. */
	/*
	 * Flat-CCS availability.  False at probe time.  The platform's
	 * flat_ccs_probe() sets it to true on Xe2 platforms if BIOS carved out
	 * the metadata region (XE2_FLAT_CCS_BASE_RANGE_LOWER enable bit set); it
	 * stays false on platforms without flat-CCS support (including TGL) and in
	 * display-only builds.
	 * Compressed-GPUVM allocation should reject when this is false.
	 */
	bool has_flat_ccs;
	struct iegd_ggtt ggtt;
	struct iegd_tgl_dpll_state tgl_dpll[2];
	struct iegd_display_config port_configs[MAX_DDI_PORTS];
	/* Cached HW engine instances, one per engine class */
	struct iegd_hw_engine *hw_engines[IEGD_ENGINE_CLASS_MAX];
	/* WOPCM layout - programmed once at boot, read by GuC init */
	struct iegd_wopcm wopcm;
	/* GuC firmware and boot state */
	struct iegd_guc guc;
	/* GuC Command Transport (CT) ring buffer communication */
	struct iegd_ct ct;

	/* GT reset worker — queued by hangcheck, runs in process context */
	oal_work_t gt_reset_worker;
	/* Serializes exec-queue destroy-work scheduling against device removal. */
	oal_mutex_t exec_queue_destroy_lock;
	bool exec_queue_destroy_stopping;
	oal_atomic_t exec_queue_destroy_count;
	oal_waitqueue_head_t exec_queue_destroy_wq;

	/*
	 * Wedge recovery worker — queued by iegd_device_declare_wedged().
	 * Performs an in-kernel GT reset + full re-init so a single wedged
	 * device can come back without a module reload (xe recovers one device
	 * in place via a userspace-driven rebind; we do the equivalent in the
	 * kernel since this is a kernel-only deliverable).
	 */
	oal_work_t wedge_recovery_worker;

	/*
	 * Force-wake refcount per GT domain.  Nested force_wake_get/put are
	 * safe: the hardware is woken only on the first get and released only
	 * on the last put, so a helper that grabs its own grip cannot drop a
	 * grip already held by its caller.  fw_lock serialises the counters.
	 */
	oal_mutex_t fw_lock;
	u32 fw_refcount[3]; /* indexed by enum xe_gt_type (UNINIT/MAIN/MEDIA) */

	/**
	 * @wedged: Device-level wedged state
	 * @wedged.flag: 0 = healthy, 1 = wedged (all submissions blocked)
	 * @wedged.mode: reserved; always IEGD_WEDGE_MODE_UPON_CRITICAL_ERROR
	 * @wedged.reset_in_progress: 1 while gt_reset_work_fn is executing
	 * @wedged.recovering: 1 while wedge_recovery_work_fn is executing
	 * @wedged.submit_wq: waitqueue for submission ioctls to block on while
	 *                    a transient GT reset or wedge recovery is in
	 *                    progress; woken by both workers on completion
	 */
	struct
	{
		oal_atomic_t flag;
		oal_atomic_t reset_in_progress;
		oal_atomic_t recovering;
		enum iegd_wedged_mode mode;
		oal_waitqueue_head_t submit_wq;
	} wedged;

	/* Count of GT resets performed since driver load (telemetry). */
	oal_atomic_t gt_reset_count;

	/* Device-wide committed GPUVM memory in bytes, summed across contexts (telemetry). */
	atomic64_t mem_committed_bytes;

	/*
	 * RC6 (GT deep-idle) residency accounting (telemetry).  GT_GFX_RC6 is a
	 * free-running 32-bit counter (1.28us/tick) that wraps every ~91 min, so
	 * deltas are accumulated into a monotonic 64-bit tick total.  rc6_lock
	 * serialises the read-modify-write against concurrent GET_TELEMETRY calls.
	 */
	oal_spinlock_t rc6_lock;
	u32 rc6_prev_raw;	 /* last raw counter sample */
	u64 rc6_ticks_total; /* accumulated residency ticks */
	bool rc6_seeded;	 /* rc6_prev_raw primed on first read */

	/*
	 * Cached frequency-clamp state (telemetry, per device).
	 * @freq_last_act_mhz is the last valid actual frequency, used to mask
	 * transient all-ones CAGF reads (rejected when above the RP0 cap).
	 * freq_lock serialises updates against concurrent GET_TELEMETRY calls.
	 */
	oal_spinlock_t freq_lock;
	u32 freq_last_act_mhz;

	/*
	 * Cached fuse-static telemetry values, read once at iegd_telemetry_init()
	 * under a single force-wake.  These never change after boot; the
	 * per-snapshot path serves them from this cache, so GET_TELEMETRY issues no
	 * force-wake MMIO.  @tel_statics_valid is set once the one-time read
	 * succeeds; frequencies are in MHz.
	 */
	bool tel_statics_valid;
	u32 tel_freq_max_mhz; /* RP0 cap */
	u32 tel_freq_min_mhz; /* RPn cap */
	u32 tel_freq_rpe_mhz; /* RPe efficient point */
	u32 tel_freq_rpa_mhz; /* RPa pcode-approved achievable max */
	u32 tel_num_dss;	  /* enabled Dual-Sub-Slices (Xe-cores) */
	u32 tel_eus_per_dss;  /* EUs enabled per DSS */
	u32 tel_total_eus;	  /* num_dss * eus_per_dss */

	/* Display interrupt state */
	struct
	{
		/* shadow of GEN8_DE_PIPE_IMR per pipe */
		u32 de_pipe_imr[MAX_NUM_PIPES];

		/* Per-pipe page-flip completion tracking (driven from vblank ISR) */
		struct iegd_flip_state flip[MAX_NUM_PIPES];
	} irq;

	/*
	 * Asynchronous page-flip offload.  When IEGD_IOCTL_PAGE_FLIP is called
	 * with IEGD_PAGE_FLIP_ASYNC, display_get_display_info() + display_page_flip()
	 * and the vblank completion wait run in @async_flip[pipe].work so the ioctl
	 * returns immediately; a completion event is then delivered to @file.
	 * One in-flight slot per pipe lets different displays flip concurrently —
	 * their vblank waits run in parallel work items and only the brief register
	 * arm serializes on display_lock.  A second caller targeting a pipe whose
	 * slot is still busy receives -EBUSY until that flip completes.  Slot state
	 * and stopping are protected by display_lock.
	 */
	struct iegd_async_flip
	{
		oal_work_t work;
		struct iegd_device *dev;
		struct iegd_buffer_object *buffer;		 /* flip target; ref held until latched */
		struct iegd_file_private *file;			 /* event recipient; ref held */
		struct iegd_display_config *target_port; /* display resolved by the ioctl */
		/* Completion event, allocated up front by display_page_flip_async() so
		 * the worker can never fail to deliver it under memory pressure. */
		struct iegd_pending_event *ev;
		u64 user_data;
		bool pending;  /* protected by display_lock */
		bool stopping; /* protected by display_lock */
	} async_flip[MAX_NUM_PIPES];

	/* serializes page-flip and display-image ioctls */
	oal_mutex_t display_lock;
	/* first-opener owner for scanout alloc/page-flip permission */
	oal_mutex_t scanout_owner_lock;
	struct iegd_file_private *scanout_owner;

	/* Global handle table for cross-process buffer sharing */
	struct iegd_idr_root global_idr;
};

/* Module parameters */
#define IEGD_MAX_DISPLAY_PARAMS 4

struct iegd_display_param
{
	u32 port;
	u32 pipe;
	u32 width;
	u32 height;
	u32 refresh;
	uint proto;
};

extern u32 iegd_width;
extern u32 iegd_height;
extern u32 iegd_port;
extern u32 iegd_pipe;
extern uint iegd_proto;
/* fb_tiling module param: IEGD_FB_TILING_AUTO = pick the platform default. */
#define IEGD_FB_TILING_AUTO 0xFFFFFFFFu
extern uint iegd_fb_tiling;
extern u32 iegd_refresh;
extern char *iegd_display0;
extern char *iegd_display1;
extern char *iegd_display2;
extern char *iegd_display3;

int iegd_parse_display_param(const char *spec, struct iegd_display_param *param);

/* Function prototypes */

s32 iegd_open(oal_inode_t *inode, oal_file_t *file);
s32 iegd_release(oal_inode_t *inode, oal_file_t *file);
/* IEGD_PAGE_FLIP_ASYNC completion events (strong definitions in
 * iegd_page_flip_async.c, __weak fallbacks in iegd.c/iegd_ioctl.c when
 * IEGD_ENABLE_OPENGL_FEATURES=0). */
ssize_t iegd_read(oal_file_t *file, char __user *buf, size_t count, oal_loff_t *ppos);
oal_poll_t iegd_poll(oal_file_t *file, struct poll_table_struct *wait);
void iegd_async_flip_work_fn(oal_work_t *work);
void iegd_async_flip_shutdown(struct iegd_device *dev);
int display_page_flip_async(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
							struct iegd_display_config *target_port, struct iegd_buffer_object *buffer, u64 user_data);
s32 iegd_mmap(oal_file_t *filp, oal_vm_area_t *vma);
long iegd_ioctl(oal_file_t *file, u32 cmd, unsigned long arg);

#endif /* _IEGD_H_ */
