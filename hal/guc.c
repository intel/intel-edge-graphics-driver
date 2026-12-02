// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * GuC firmware loading and boot sequence for iegd driver.
 *
 * Handles CSS header parsing, WOPCM partitioning, ADS setup,
 * RSA signature transfer, DMA upload, and microkernel boot wait.
 *
 * Single-tile, GT0-only, with SLPC for dynamic frequency management.
 */

#include "oal.h"
#include "hal.h"
#include "guc.h"
#include "guc_ads.h"
#include "guc_ct.h"
#include "guc_pc.h"
#include "guc_platform.h"
#include "lrc_platform.h"

#include "wopcm.h"
#include "buffer.h"
#include "ggtt.h"
#include "file_priv.h"
#include "iegd.h"
#include "regs/cmn_guc_regs.h"
#include "regs/cmn_irq_regs.h"
#include "regs/cmn_gt_regs.h"
#include "regs/cmn_display_regs.h"

/*
 * _MASKED_BIT_ENABLE / _MASKED_BIT_DISABLE
 *
 * Some GT registers use a "masked write" scheme: the upper 16 bits are a
 * write-enable mask and the lower 16 bits carry the value. Only bits whose
 * corresponding mask bit is 1 will be updated.  DMA_CTRL uses this scheme.
 */
#ifndef _MASKED_BIT_ENABLE
#define _MASKED_BIT_ENABLE(a) (((a) << 16) | (a))
#endif

#ifndef _MASKED_BIT_DISABLE
#define _MASKED_BIT_DISABLE(a) ((a) << 16)
#endif

#ifndef lower_32_bits
#define lower_32_bits(n) ((u32)(n))
#endif

#ifndef upper_32_bits
#define upper_32_bits(n) ((u32)((u64)(n) >> 32))
#endif

#define PMINTRMSK_OFFSET 0xa168
#define ARAT_EXPIRED_INTRMSK REG_BIT(9)

#define DMA_TIMEOUT_US (100 * USEC_PER_MSEC)
#define GDRST_TIMEOUT_US 5000
#define GUC_BOOT_TIMEOUT_MS 3000
#define GUC_LOAD_TIME_WARN_MS 200
#define GUC_WOPCM_LOAD_OFFSET 0x2000u

/* SLPC shared data and H2G action constants */
#define GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST 0x3003
#define SLPC_SHARED_DATA_SIZE (2 * PAGE_SIZE)
#define SLPC_RESET_TIMEOUT_MS 5				/* roughly 5ms, but no need for precision */
#define SLPC_RESET_EXTENDED_TIMEOUT_MS 1000 /* slow-path fallback at slpc_start */

/* SLPC event encoding: event_id in bits [15:8], argc in bits [7:0] */
#define SLPC_EVENT(id, count) (((id) << 8) | (count))
#define SLPC_EVENT_RESET 0
#define SLPC_GLOBAL_STATE_RUNNING 3

/*
 * GuC RC6 control.  After SLPC is running, RC6 is NOT automatically active:
 * the host must hand RC control to the GuC firmware with a one-shot
 * HOST2GUC_SETUP_PC_GUCRC action (mirrors xe's pc_action_setup_gucrc()).
 * Without this the GT never enters RC6 and stays pinned at its last
 * frequency at idle.
 */
#define GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC 0x3004
#define GUCRC_FIRMWARE_CONTROL 1u

/*
 * RC6 idle hysteresis, programmed into RC_IDLE_HYSTERESIS in units of
 * 1.28us.  0x3B9ACA (3906250) * 1.28us = ~5s, matching xe.
 */
#define RC_IDLE_HYSTERESIS_5S 0x3B9ACA

/* Offset of global_state in slpc_shared_data (header.global_state) */
#define SLPC_GLOBAL_STATE_OFFSET 4

/**
 * struct uc_css_rsa_info - GuC CSS RSA metadata block
 * @key_size_dw: RSA key size in DWORDs
 * @modulus_size_dw: RSA modulus size in DWORDs
 * @exponent_size_dw: RSA exponent size in DWORDs
 */
struct uc_css_rsa_info
{
	u32 key_size_dw;
	u32 modulus_size_dw;
	u32 exponent_size_dw;
} __packed;

/**
 * struct uc_css_guc_info - GuC-specific CSS metadata block
 * @time: Firmware build timestamp
 * @reserved0: Reserved words
 * @sw_version: Software version word
 * @submission_version: Submission ABI version
 * @reserved1: Reserved words
 * @header_info: Pointer to the CSS header info block
 * @private_data_size: GuC private data size
 * @ukernel_info: Ukernel metadata word
 */
struct uc_css_guc_info
{
	u32 time;
	u32 reserved0[5];
	u32 sw_version;
#define CSS_SW_VERSION_MAJOR GENMASK(23, 16)
#define CSS_SW_VERSION_MINOR GENMASK(15, 8)
#define CSS_SW_VERSION_PATCH GENMASK(7, 0)
	u32 submission_version;
	u32 reserved1[11];
	u32 header_info;
	u32 private_data_size;
	u32 ukernel_info;
} __packed;

/**
 * struct uc_css_header - GuC firmware CSS header
 * @module_type: CSS module type
 * @header_size_dw: Header size in DWORDs
 * @header_version: Header format version
 * @reserved0: Reserved word
 * @module_vendor: Vendor identifier
 * @date: Build date
 * @size_dw: Total size in DWORDs
 * @rsa_info: RSA metadata
 * @guc_info: GuC-specific metadata
 */
struct uc_css_header
{
	u32 module_type;
	u32 header_size_dw;
	u32 header_version;
	u32 reserved0;
	u32 module_vendor;
	u32 date;
	u32 size_dw;
	union
	{
		u32 reserved1[3];
		struct uc_css_rsa_info rsa_info;
	};
	union
	{
		u32 reserved2[22];
		struct uc_css_guc_info guc_info;
	};
} __packed;

static_assert(sizeof(struct uc_css_header) == 128, "uc_css_header size must be 128 bytes");

/**
 * parse_css_header - parse CSS header from firmware binary
 * @fw_data: raw firmware data
 * @fw_size: firmware data size in bytes
 * @gfw: GuC firmware state to populate
 *
 * Extracts ucode size, RSA size, version, and private data size
 * from the CSS header.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int parse_css_header(const void *fw_data, size_t fw_size, struct iegd_guc_fw *gfw, const char *fw_path)
{
	const struct uc_css_header *css = NULL;

	if (fw_size < sizeof(*css)) {
		ERR("GUC: firmware too small for CSS header (%zu < %zu)\n", fw_size, sizeof(*css));
		return -ENODATA;
	}

	css = (const struct uc_css_header *)fw_data;

	gfw->ucode_size = (css->size_dw - css->header_size_dw) * sizeof(u32);
	gfw->rsa_size = css->rsa_info.key_size_dw * sizeof(u32);

	if (fw_size < sizeof(*css) + gfw->ucode_size + gfw->rsa_size) {
		ERR("GUC: firmware size mismatch: file=%zu need=%zu\n", fw_size,
			sizeof(*css) + (size_t)gfw->ucode_size + gfw->rsa_size);
		return -ENOEXEC;
	}

	gfw->major = FIELD_GET(CSS_SW_VERSION_MAJOR, css->guc_info.sw_version);
	gfw->minor = FIELD_GET(CSS_SW_VERSION_MINOR, css->guc_info.sw_version);
	gfw->patch = FIELD_GET(CSS_SW_VERSION_PATCH, css->guc_info.sw_version);

	gfw->private_data_size = css->guc_info.private_data_size;

	INFO("[drm] Using GuC firmware %s version %u.%u.%u (private_data_size=%u)\n", fw_path, gfw->major, gfw->minor,
		 gfw->patch, gfw->private_data_size);

	return 0;
}

/**
 * guc_fw_fetch - fetch GuC firmware, allocate buffer, and bind to GGTT
 * @dev: the iegd device
 *
 * Loads the firmware binary via OAL firmware APIs, parses the CSS header,
 * copies the image into a GGTT-bound buffer, and partitions WOPCM.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int guc_fw_fetch(struct iegd_device *dev)
{
	struct iegd_guc_fw *gfw = &dev->guc.fw;
	const oal_firmware_t *fw = NULL;
	const struct iegd_guc_fw_info *fw_info = dev->platform_desc->guc_fw_info;
	int ret = 0;

	if (!fw_info || !fw_info->path) {
		ERR("GUC: no firmware mapped for platform %d\n", dev->platform);
		return -ENODEV;
	}

	ret = oal_request_firmware(&fw, fw_info->path, oal_pci_dev_to_device(dev->pdev));
	if (ret) {
		ERR("GUC: failed to load firmware %s: %d\n", fw_info->path, ret);
		return ret;
	}

	gfw->total_size = oal_firmware_size(fw);

	ret = parse_css_header(oal_firmware_data(fw), oal_firmware_size(fw), gfw, fw_info->path);
	if (ret) {
		goto out_release;
	}

	gfw->buf = alloc_buffer(dev, oal_firmware_size(fw), PAGE_SIZE, false);
	if (oal_is_err(gfw->buf)) {
		ERR("GUC: failed to alloc firmware buffer\n");
		ret = (int)oal_ptr_err(gfw->buf);
		gfw->buf = NULL;
		goto out_release;
	}

	if (!vmap_buffer(gfw->buf)) {
		ERR("GUC: failed to vmap firmware buffer\n");
		ret = -ENOMEM;
		goto out_free_buf;
	}

	memcpy(BUFFER_VIRT_ADDR(gfw->buf), oal_firmware_data(fw), oal_firmware_size(fw));

	oal_wmb();

	if (!bind_buffer_to_ggtt(&dev->ggtt, gfw->buf)) {
		ERR("GUC: failed to bind firmware buffer to GGTT\n");
		ret = -ENOMEM;
		goto out_free_buf;
	}

	oal_release_firmware(fw);
	fw = NULL;

	ret = iegd_wopcm_init(dev, sizeof(struct uc_css_header) + gfw->ucode_size);
	if (ret) {
		ERR("GUC: WOPCM init failed: %d\n", ret);
		unbind_buffer_from_ggtt(&dev->ggtt, gfw->buf);
		goto out_free_buf;
	}

	return 0;

out_free_buf:
	free_buffer(gfw->buf);
	gfw->buf = NULL;
out_release:
	oal_release_firmware(fw);
	return ret;
}

/**
 * guc_init_params - compute GuC control parameters
 * @dev: the iegd device
 *
 * Fills the SOFT_SCRATCH parameter array with log, feature, debug,
 * ADS address, workaround, and device ID values.
 */
static void guc_init_params(struct iegd_device *dev)
{
	u32 *params = dev->guc.params;
	u32 ads_page = 0;

	memset(params, 0, sizeof(dev->guc.params));

	params[GUC_CTL_LOG_PARAMS] = GUC_LOG_DISABLED;

	/*
	 * GUC_CTL_ENABLE_LITE_RESTORE (bit 4): enabled unconditionally, matching
	 * the upstream Xe driver (xe_guc.c::guc_ctl_feature_flags()).
	 *
	 * With lite restore, GuC re-uses the saved engine state from the last
	 * context-switch submission instead of re-loading the full LRC descriptor,
	 * reducing context-switch overhead.  The GuC G2H interrupt path in
	 * gt_irq_handler() (INTR_GUC, bit 25) must be active so that any lite-
	 * restore G2H responses are drained promptly; without that drain the CT
	 * channel stalls and priority preemption degrades to engine-reset fallback.
	 *
	 * GUC_CTL_ENABLE_SLPC: enables Single Loop Power Conservation for
	 * dynamic GT frequency management.
	 */
	params[GUC_CTL_FEATURE] = GUC_CTL_ENABLE_LITE_RESTORE | GUC_CTL_ENABLE_SLPC;

	params[GUC_CTL_DEBUG] = GUC_LOG_DISABLED;

	ads_page = dev->guc.ads_ggtt_addr >> PAGE_SHIFT;
	params[GUC_CTL_ADS] = FIELD_PREP(GUC_ADS_ADDR, ads_page);

	params[GUC_CTL_WA] = 0;

	params[GUC_CTL_DEVID] = (((u32)dev->pdev->device) << 16) | dev->pdev->revision;
}

/**
 * guc_ads_init - allocate and GGTT-bind the ADS buffer
 * @dev: the iegd device
 *
 * Allocates a buffer large enough for the ADS blob plus private data,
 * maps it into kernel VA, and binds it to GGTT.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int guc_ads_init(struct iegd_device *dev)
{
	const struct iegd_guc_fw *gfw = &dev->guc.fw;
	const struct iegd_lrc_ops *lrc_ops = dev->platform_desc->lrc_ops;
	size_t priv_size = gfw->private_data_size ? gfw->private_data_size : SZ_4K;
	size_t golden_lrc_size = PAGE_ALIGN(lrc_ops->context_size(IEGD_ENGINE_CLASS_RENDER)) +
							 PAGE_ALIGN(lrc_ops->context_size(IEGD_ENGINE_CLASS_BLITTER));
	size_t ads_size = 0;

	ads_size = PAGE_ALIGN(sizeof(struct iegd_ads_blob)) + PAGE_ALIGN(priv_size) + golden_lrc_size;

	dev->guc.ads_buf = alloc_buffer(dev, ads_size, PAGE_SIZE, false);
	if (oal_is_err(dev->guc.ads_buf)) {
		int err = (int)oal_ptr_err(dev->guc.ads_buf);

		ERR("GUC: failed to allocate ADS buffer (%zu bytes)\n", ads_size);
		dev->guc.ads_buf = NULL;
		return err;
	}

	if (!vmap_buffer(dev->guc.ads_buf)) {
		ERR("GUC: failed to vmap ADS buffer\n");
		goto err_free_buf;
	}

	memset(BUFFER_VIRT_ADDR(dev->guc.ads_buf), 0, ads_size);

	if (!bind_buffer_to_ggtt(&dev->ggtt, dev->guc.ads_buf)) {
		ERR("GUC: failed to bind ADS buffer to GGTT\n");
		goto err_free_buf;
	}

	dev->guc.ads_ggtt_addr = (u32)BUFFER_GGTT_ADDR(dev->guc.ads_buf);
	return 0;

err_free_buf:
	free_buffer(dev->guc.ads_buf);
	dev->guc.ads_buf = NULL;
	return -ENOMEM;
}

/**
 * guc_ads_populate_minimal - populate ADS with minimal boot configuration
 * @dev: the iegd device
 *
 * Fills in scheduling policies, engine mapping table, doorbell info,
 * golden LRC configuration for RCS0/BCS0, and sets the ADS pointer
 * fields for GuC to consume.
 */
static void guc_ads_populate_minimal(struct iegd_device *dev)
{
	const struct iegd_guc_fw *gfw = &dev->guc.fw;
	const struct iegd_lrc_ops *lrc_ops = dev->platform_desc->lrc_ops;
	size_t priv_size = gfw->private_data_size ? gfw->private_data_size : SZ_4K;
	size_t rcs_size = lrc_ops->context_size(IEGD_ENGINE_CLASS_RENDER);
	size_t bcs_size = lrc_ops->context_size(IEGD_ENGINE_CLASS_BLITTER);
	u8 *base = NULL;
	u32 ggtt_base = dev->guc.ads_ggtt_addr;

	/* Only reached on the guc_ads_init() success path, so the ADS is bound. */
	if (OAL_WARN_ON(!dev->guc.ads_buf)) {
		return;
	}
	base = (u8 *)BUFFER_VIRT_ADDR(dev->guc.ads_buf);

	struct guc_ads *ads = (struct guc_ads *)(base + offsetof(struct iegd_ads_blob, ads));
	struct guc_policies *policies = (struct guc_policies *)(base + offsetof(struct iegd_ads_blob, policies));
	struct guc_gt_system_info *sysinfo =
		(struct guc_gt_system_info *)(base + offsetof(struct iegd_ads_blob, system_info));

	u32 off_policies = (u32)offsetof(struct iegd_ads_blob, policies);
	u32 off_sysinfo = (u32)offsetof(struct iegd_ads_blob, system_info);
	u32 off_privdata = (u32)PAGE_ALIGN(sizeof(struct iegd_ads_blob));
	u32 off_golden_lrc = off_privdata + (u32)PAGE_ALIGN(priv_size);
	unsigned int i = 0;
	unsigned int j = 0;
	u32 distdbreg = 0;
	u32 golden_ggtt = 0;
	u32 lrc_offset = 0;

	policies->dpc_promote_time = GLOBAL_POLICY_DEFAULT_DPC_PROMOTE_TIME_US;
	policies->max_num_work_items = GLOBAL_POLICY_MAX_NUM_WI;
	policies->is_valid = 1;
	policies->global_flags = 0;

	for (i = 0; i < GUC_MAX_ENGINE_CLASSES; i++) {
		for (j = 0; j < GUC_MAX_INSTANCES_PER_CLASS; j++) {
			sysinfo->mapping_table[i][j] = GUC_MAX_INSTANCES_PER_CLASS;
		}
	}

	distdbreg = mmio_read32(dev->mmio_base, DIST_DBS_POPULATED);
	sysinfo->generic_gt_sysinfo[GUC_GENERIC_GT_SYSINFO_DOORBELL_COUNT_PER_SQIDI] =
		REG_FIELD_GET(DOORBELLS_PER_SQIDI_MASK, distdbreg) + 1;

	INFO("GUC: ADS doorbell/SQIDI=%u (DIST_DBS=0x%08x)\n",
		 sysinfo->generic_gt_sysinfo[GUC_GENERIC_GT_SYSINFO_DOORBELL_COUNT_PER_SQIDI], distdbreg);

	ads->scheduler_policies = ggtt_base + off_policies;
	ads->gt_system_info = ggtt_base + off_sysinfo;
	ads->private_data = ggtt_base + off_privdata;

	/*
	 * Golden LRC init - required for GuC scheduler on supported platforms.
	 *
	 * The GuC microkernel requires valid non-zero eng_state_size values
	 * when golden_context_lrca is set. Setting LRCA to non-zero with
	 * eng_state_size=0 causes divide-by-zero crashes in GuC scheduler
	 * init, leading to ukernel=0x01 panic after MMIO commands.
	 *
	 * We configure only RCS0 (Render) and BCS0 (Blitter) engines with
	 * platform-specific LRC sizes and allocate dedicated golden LRC area at
	 * off_golden_lrc in the ADS buffer.
	 *
	 * Engine classes without engines get LRCA=0 / size=0 (from memset).
	 */
	golden_ggtt = ggtt_base + off_golden_lrc;
	lrc_offset = 0;

	/* RCS0 (GUC_RENDER_CLASS=0) */
	sysinfo->engine_enabled_masks[GUC_RENDER_CLASS] = 0x1;
	sysinfo->mapping_table[GUC_RENDER_CLASS][0] = 0;
	ads->golden_context_lrca[GUC_RENDER_CLASS] = golden_ggtt + lrc_offset;
	ads->eng_state_size[GUC_RENDER_CLASS] = lrc_ops->engine_state_size(IEGD_ENGINE_CLASS_RENDER);
	lrc_offset += PAGE_ALIGN(rcs_size);

	/* BCS0 (GUC_BLITTER_CLASS=3) */
	sysinfo->engine_enabled_masks[GUC_BLITTER_CLASS] = 0x1;
	sysinfo->mapping_table[GUC_BLITTER_CLASS][0] = 0;
	ads->golden_context_lrca[GUC_BLITTER_CLASS] = golden_ggtt + lrc_offset;
	ads->eng_state_size[GUC_BLITTER_CLASS] = lrc_ops->engine_state_size(IEGD_ENGINE_CLASS_BLITTER);
	lrc_offset += PAGE_ALIGN(bcs_size);

	INFO("GUC: ADS golden_lrc: RCS0=0x%08x(0x%x) BCS0=0x%08x(0x%x)\n", ads->golden_context_lrca[GUC_RENDER_CLASS],
		 ads->eng_state_size[GUC_RENDER_CLASS], ads->golden_context_lrca[GUC_BLITTER_CLASS],
		 ads->eng_state_size[GUC_BLITTER_CLASS]);
	INFO("GUC: ADS golden_lrc total: %u bytes (off=0x%x in ADS buffer)\n", lrc_offset, off_golden_lrc);

	oal_wmb();
}

/**
 * guc_ads_fini - release the ADS buffer
 * @dev: the iegd device
 *
 * Unbinds from GGTT and frees the ADS buffer.
 */
static void guc_ads_fini(struct iegd_device *dev)
{
	if (dev->guc.ads_buf) {
		unbind_buffer_from_ggtt(&dev->ggtt, dev->guc.ads_buf);
		free_buffer(dev->guc.ads_buf);
		dev->guc.ads_buf = NULL;
		dev->guc.ads_ggtt_addr = 0;
	}
}

/**
 * slpc_init - allocate and GGTT-bind the SLPC shared data buffer
 * @dev: the iegd device
 *
 * Return: 0 on success, negative error code on failure.
 */
static int slpc_init(struct iegd_device *dev)
{
	dev->guc.slpc_buf = alloc_buffer(dev, SLPC_SHARED_DATA_SIZE, PAGE_SIZE, false);
	if (oal_is_err(dev->guc.slpc_buf)) {
		int err = (int)oal_ptr_err(dev->guc.slpc_buf);

		ERR("SLPC: failed to allocate shared data (%lu bytes)\n", (unsigned long)SLPC_SHARED_DATA_SIZE);
		dev->guc.slpc_buf = NULL;
		return err;
	}

	if (!vmap_buffer(dev->guc.slpc_buf)) {
		ERR("SLPC: failed to vmap shared data\n");
		goto err_free;
	}

	memset(BUFFER_VIRT_ADDR(dev->guc.slpc_buf), 0, SLPC_SHARED_DATA_SIZE);

	if (!bind_buffer_to_ggtt(&dev->ggtt, dev->guc.slpc_buf)) {
		ERR("SLPC: failed to bind shared data to GGTT\n");
		goto err_free;
	}

	dev->guc.slpc_ggtt_addr = (u32)BUFFER_GGTT_ADDR(dev->guc.slpc_buf);

	/* Write size into header.size (offset 0) */
	*(u32 *)BUFFER_VIRT_ADDR(dev->guc.slpc_buf) = SLPC_SHARED_DATA_SIZE;

	INFO("SLPC: shared data at GGTT 0x%08x\n", dev->guc.slpc_ggtt_addr);
	return 0;

err_free:
	free_buffer(dev->guc.slpc_buf);
	dev->guc.slpc_buf = NULL;
	return -ENOMEM;
}

/**
 * slpc_fini - release the SLPC shared data buffer
 * @dev: the iegd device
 */
static void slpc_fini(struct iegd_device *dev)
{
	if (dev->guc.slpc_buf) {
		unbind_buffer_from_ggtt(&dev->ggtt, dev->guc.slpc_buf);
		free_buffer(dev->guc.slpc_buf);
		dev->guc.slpc_buf = NULL;
		dev->guc.slpc_ggtt_addr = 0;
	}
}

/**
 * guc_enable_rc6 - enable RC6 (deep GT idle) and hand RC control to GuC
 * @dev: the iegd device
 *
 * Two steps, mirroring xe's pc_start:
 *   1. Program RC_CONTROL so the hardware may power-gate the GT at idle.
 *      Force-wake is held by the caller (iegd_guc_init), as required.
 *   2. Hand RC control to GuC firmware via HOST2GUC_SETUP_PC_GUCRC.
 * Without these the GT never enters RC6 and stays pinned at its last
 * frequency at idle.  Both are non-fatal: the device still works without
 * GT power-gating, so failures are logged and swallowed.
 */
static void guc_enable_rc6(struct iegd_device *dev)
{
	u32 gucrc[] = {GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC, GUCRC_FIRMWARE_CONTROL};
	u32 rc_ctl = mmio_read32(dev->mmio_base, RC_CONTROL);
	int ret = 0;

	mmio_write32(dev->mmio_base, RC_IDLE_HYSTERESIS, RC_IDLE_HYSTERESIS_5S);
	mmio_write32(dev->mmio_base, RC_CONTROL, rc_ctl | RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE);

	ret = iegd_ct_send_recv(dev, gucrc, ARRAY_SIZE(gucrc));
	if (ret < 0) {
		IEGD_WARN("SLPC: GuC RC6 handoff failed: %d (continuing without RC6)\n", ret);
	} else {
		INFO("SLPC: RC6 enabled (firmware control)\n");
	}
}

/**
 * slpc_start - send SLPC_RESET and wait for RUNNING state
 * @dev: the iegd device
 *
 * Return: 0 on success, negative error code on failure.
 */
static int slpc_start(struct iegd_device *dev)
{
	u32 action[] = {
		GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST,
		SLPC_EVENT(SLPC_EVENT_RESET, 2),
		dev->guc.slpc_ggtt_addr,
		0,
	};
	u32 *state_ptr = NULL;
	u32 state = 0;
	int ret = 0;

	/* Clear shared data before reset (keep header.size) */
	state_ptr = (u32 *)((u8 *)BUFFER_VIRT_ADDR(dev->guc.slpc_buf) + SLPC_GLOBAL_STATE_OFFSET);
	WRITE_ONCE(*state_ptr, 0);
	oal_wmb();

	ret = iegd_ct_send_recv(dev, action, 4);
	if (ret < 0) {
		ERR("SLPC: reset H2G failed: %d\n", ret);
		return ret;
	}

	/* Poll for SLPC_GLOBAL_STATE_RUNNING: fast path, then extended fallback. */
	ret = oal_read_poll_timeout(READ_ONCE, state, state == SLPC_GLOBAL_STATE_RUNNING, 20,
								SLPC_RESET_TIMEOUT_MS * 1000UL, false, *state_ptr);
	if (ret) {
		IEGD_WARN("SLPC: start taking longer than normal (got %u), retrying\n", state);
		ret = oal_read_poll_timeout(READ_ONCE, state, state == SLPC_GLOBAL_STATE_RUNNING, 20,
									SLPC_RESET_EXTENDED_TIMEOUT_MS * 1000UL, false, *state_ptr);
		if (ret) {
			ERR("SLPC: timeout waiting for RUNNING state (got %u)\n", state);
			return -ETIMEDOUT;
		}
	}

	INFO("SLPC: running\n");

	guc_enable_rc6(dev);

	return 0;
}

/**
 * guc_prevent_fw_dma_failure_on_reset - Wa_14025883347
 * @dev: the iegd device
 *
 * On PTL (media ver 30.00, within the 13.01..35.03 WA range) a GuC-only
 * reset (GDRST/GRDOM_GUC) issued while the microkernel is mid-flight can
 * corrupt the firmware DMA because SRAM save/restore is still in progress.
 * The freshly re-uploaded GuC then comes up unstable and intermittently
 * NACKs CONTROL_CTB(ENABLE) with CTB_INVALID_DESC (error 0x306).
 *
 * Mirror xe's guc_prevent_fw_dma_failure_on_reset(): disable the idle flow
 * and wait for the microkernel to be READY and SRAM handling to complete
 * before poking GDRST.  The GuC re-enables the idle flow automatically as
 * part of the reset.
 */
static void guc_prevent_fw_dma_failure_on_reset(struct iegd_device *dev)
{
	oal_ktime_t deadline = 0;
	u32 status = 0;
	u32 sram = 0;

	status = mmio_read32(dev->mmio_base, GUC_STATUS);
	if (status & GS_MIA_IN_RESET) {
		return;
	}

	if (!(mmio_read32(dev->mmio_base, BOOT_HASH_CHK) & GUC_BOOT_UKERNEL_VALID)) {
		return;
	}

	/* Disable idle flow during reset (GuC re-enables it automatically). */
	mmio_write32(dev->mmio_base, GUC_MAX_IDLE_COUNT,
				 mmio_read32(dev->mmio_base, GUC_MAX_IDLE_COUNT) | GUC_IDLE_FLOW_DISABLE);

	deadline = oal_ktime_add_ms(oal_ktime_get(), 100);
	do {
		status = mmio_read32(dev->mmio_base, GUC_STATUS);
		if (REG_FIELD_GET(GS_UKERNEL_MASK, status) == GUC_LOAD_STATUS_READY) {
			break;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	if (REG_FIELD_GET(GS_UKERNEL_MASK, status) != GUC_LOAD_STATUS_READY) {
		INFO("GUC: not ready before reset (GUC_STATUS=0x%08x)\n", status);
	}

	deadline = oal_ktime_add_ms(oal_ktime_get(), 5);
	do {
		sram = mmio_read32(dev->mmio_base, GUC_SRAM_STATUS);
		if (!(sram & GUC_SRAM_HANDLING_MASK)) {
			break;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	if (sram & GUC_SRAM_HANDLING_MASK) {
		INFO("GUC: SRAM handling not complete before reset "
			 "(GUC_SRAM_STATUS=0x%08x)\n",
			 sram);
	}
}

/**
 * guc_reset - issue a GuC domain reset via GDRST
 * @dev: the iegd device
 *
 * Triggers GDRST and waits for the reset bit to self-clear,
 * then verifies MIA core is in reset state.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int guc_reset(struct iegd_device *dev)
{
	oal_ktime_t deadline = 0;
	u32 gdrst = 0;
	u32 status = 0;

	/* Wa_14025883347: stabilise GuC SRAM/DMA before the GuC-only reset. */
	guc_prevent_fw_dma_failure_on_reset(dev);

	mmio_write32(dev->mmio_base, GDRST, GRDOM_GUC);

	deadline = oal_ktime_add_us(oal_ktime_get(), GDRST_TIMEOUT_US);
	do {
		gdrst = mmio_read32(dev->mmio_base, GDRST);
		if (!(gdrst & GRDOM_GUC)) {
			break;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	if (gdrst & GRDOM_GUC) {
		ERR("GUC: domain reset timed out (GDRST=0x%08x)\n", gdrst);
		return -EIO;
	}

	status = mmio_read32(dev->mmio_base, GUC_STATUS);
	/*
	 * GS_MIA_IN_RESET is the expected state when GuC was previously
	 * running and we just poked GDRST(GRDOM_GUC).  But on the
	 * post-full-GT-reset reload path, GDRST(GRDOM_FULL) has already
	 * powered the MIA core down completely and GUC_STATUS reads back
	 * as 0 -- a perfectly valid "GuC is not running, ready to be
	 * loaded" state.  Accept either; only fail if MIA looks running.
	 */
	if (status != 0 && !(status & GS_MIA_IN_RESET)) {
		ERR("GUC: MIA core not in reset after GDRST "
			"(GUC_STATUS=0x%08x)\n",
			status);
		return -EIO;
	}

	return 0;
}

/**
 * guc_write_params - write CTL parameters to SOFT_SCRATCH registers
 * @dev: the iegd device
 *
 * Writes SOFT_SCRATCH(0) = 0, then params[0..13] into SOFT_SCRATCH(1..14).
 */
static void guc_write_params(struct iegd_device *dev)
{
	const u32 *params = dev->guc.params;
	int i = 0;

	mmio_write32(dev->mmio_base, SOFT_SCRATCH(0), 0);

	for (i = 0; i < GUC_CTL_MAX_DWORDS; i++) {
		mmio_write32(dev->mmio_base, SOFT_SCRATCH(1 + i), params[i]);
	}
}

/**
 * guc_prepare_xfer - configure shim, PM, and interrupt registers for DMA
 * @dev: the iegd device
 *
 * Programs GUC_SHIM_CONTROL, GT_PM_CONFIG, and PMINTRMSK to prepare
 * for firmware DMA transfer.
 */
static void guc_prepare_xfer(struct iegd_device *dev)
{
	const struct iegd_guc_ops *ops = dev->platform_desc->guc_fw_info->ops;
	u32 shim = GUC_ENABLE_READ_CACHE_LOGIC | GUC_ENABLE_READ_CACHE_FOR_SRAM_DATA |
			   GUC_ENABLE_READ_CACHE_FOR_WOPCM_DATA | GUC_ENABLE_MIA_CLOCK_GATING;
	u32 mocs_index = ops->mocs_index();

	shim |= REG_FIELD_PREP(GUC_MOCS_INDEX_MASK, mocs_index);

	mmio_write32(dev->mmio_base, GUC_SHIM_CONTROL, shim);

	mmio_write32(dev->mmio_base, GT_PM_CONFIG, GT_DOORBELL_ENABLE);

	u32 v = mmio_read32(dev->mmio_base, XE_REG(PMINTRMSK_OFFSET));

	mmio_write32(dev->mmio_base, XE_REG(PMINTRMSK_OFFSET), v & ~ARAT_EXPIRED_INTRMSK);
}

/**
 * guc_xfer_rsa - transfer RSA signature to bootrom
 * @dev: the iegd device
 *
 * For large RSA keys, writes the GGTT address to UOS_RSA_SCRATCH(0).
 * For small keys, copies each dword directly into scratch registers.
 */
static void guc_xfer_rsa(struct iegd_device *dev)
{
	const struct iegd_guc_fw *gfw = &dev->guc.fw;

	u32 rsa_offset = sizeof(struct uc_css_header) + gfw->ucode_size + gfw->css_offset;

	if (gfw->rsa_size > UOS_RSA_SCRATCH_COUNT * sizeof(u32)) {
		u32 rsa_ggtt = (u32)(BUFFER_GGTT_ADDR(gfw->buf) + rsa_offset);

		mmio_write32(dev->mmio_base, UOS_RSA_SCRATCH(0), rsa_ggtt);
	} else {
		const u8 *rsa_ptr = (const u8 *)BUFFER_VIRT_ADDR(gfw->buf) + rsa_offset;
		int i = 0;

		for (i = 0; i < UOS_RSA_SCRATCH_COUNT; i++) {
			u32 dw = 0;

			if ((i * sizeof(u32)) < gfw->rsa_size) {
				memcpy(&dw, rsa_ptr + (i * sizeof(u32)), sizeof(u32));
			}
			mmio_write32(dev->mmio_base, UOS_RSA_SCRATCH(i), dw);
		}
	}
}

/**
 * guc_upload - DMA copy firmware into WOPCM
 * @dev: the iegd device
 *
 * Sets up DMA source (GGTT) and destination (WOPCM), kicks the transfer,
 * and waits for completion.
 *
 * Return: 0 on success, -ETIMEDOUT if DMA does not complete.
 */
static int guc_upload(struct iegd_device *dev)
{
	const struct iegd_guc_fw *gfw = &dev->guc.fw;
	u64 ggtt_addr = BUFFER_GGTT_ADDR(gfw->buf) + gfw->css_offset;
	u32 copy_size = sizeof(struct uc_css_header) + gfw->ucode_size;
	oal_ktime_t deadline = 0;
	u32 ctrl = 0;

	mmio_write32(dev->mmio_base, DMA_ADDR_0_LOW, lower_32_bits(ggtt_addr));
	mmio_write32(dev->mmio_base, DMA_ADDR_0_HIGH, upper_32_bits(ggtt_addr) | DMA_ADDRESS_SPACE_GGTT);

	mmio_write32(dev->mmio_base, DMA_ADDR_1_LOW, GUC_WOPCM_LOAD_OFFSET);
	mmio_write32(dev->mmio_base, DMA_ADDR_1_HIGH, DMA_ADDRESS_SPACE_WOPCM);

	mmio_write32(dev->mmio_base, DMA_COPY_SIZE, copy_size);

	mmio_write32(dev->mmio_base, DMA_CTRL, _MASKED_BIT_ENABLE(UOS_MOVE | START_DMA));

	deadline = oal_ktime_add_us(oal_ktime_get(), DMA_TIMEOUT_US);
	do {
		ctrl = mmio_read32(dev->mmio_base, DMA_CTRL);
		if (!(ctrl & START_DMA)) {
			break;
		}
		oal_usleep_range(10, 50);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	if (ctrl & START_DMA) {
		ERR("GUC: DMA timeout (DMA_CTRL=0x%08x)\n", ctrl);
		return -ETIMEDOUT;
	}

	mmio_write32(dev->mmio_base, DMA_CTRL, _MASKED_BIT_DISABLE(UOS_MOVE));

	return 0;
}

/**
 * guc_wait_ucode - wait for microkernel to reach READY state
 * @dev: the iegd device
 *
 * Polls GUC_STATUS until the microkernel reports READY or a terminal
 * error is detected. Reports specific bootrom and ukernel errors.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int guc_wait_ucode(struct iegd_device *dev)
{
	oal_ktime_t deadline = oal_ktime_add_ms(oal_ktime_get(), GUC_BOOT_TIMEOUT_MS);
	oal_ktime_t warn_at = oal_ktime_add_ms(oal_ktime_get(), GUC_LOAD_TIME_WARN_MS);
	u32 status = 0;
	u32 ukernel = 0;
	u32 bootrom = 0;

	do {
		status = mmio_read32(dev->mmio_base, GUC_STATUS);
		ukernel = REG_FIELD_GET(GS_UKERNEL_MASK, status);
		bootrom = REG_FIELD_GET(GS_BOOTROM_MASK, status);

		if (ukernel == GUC_LOAD_STATUS_READY) {
			if (oal_ktime_after(oal_ktime_get(), warn_at)) {
				INFO("GUC: slow boot, took >%ums\n", GUC_LOAD_TIME_WARN_MS);
			}

			INFO("GUC: microkernel READY (status=0x%08x, "
				 "ukernel=0x%02x, bootrom=0x%02x)\n",
				 status, ukernel, bootrom);
			return 0;
		}

		switch (ukernel) {
		case GUC_LOAD_STATUS_ERROR_DEVID_BUILD_MISMATCH:
			ERR("GUC: error – device ID / build mismatch\n");
			goto err;
		case GUC_LOAD_STATUS_EXCEPTION:
			ERR("GUC: ukernel exception (EIP=0x%08x)\n", mmio_read32(dev->mmio_base, SOFT_SCRATCH(13)));
			goto err;
		case GUC_LOAD_STATUS_INIT_DATA_INVALID:
			ERR("GUC: illegal init/ADS data (ADS needed?)\n");
			goto err;
		case GUC_LOAD_STATUS_INIT_MMIO_SAVE_RESTORE_INVALID:
			ERR("GUC: illegal register in save/restore list\n");
			goto err;
		case GUC_LOAD_STATUS_KLV_WORKAROUND_INIT_ERROR:
			ERR("GUC: illegal workaround KLV data\n");
			goto err;
		default:
			break;
		}

		switch (bootrom) {
		case BOOTROM_STATUS_NO_KEY_FOUND:
			ERR("GUC: bootrom – no key found\n");
			goto err;
		case BOOTROM_STATUS_RSA_FAILED:
			ERR("GUC: bootrom – RSA signature verification failed\n");
			goto err;
		case BOOTROM_STATUS_PAVPC_FAILED:
			ERR("GUC: bootrom – PAVPC check failed\n");
			goto err;
		case BOOTROM_STATUS_WOPCM_FAILED:
			ERR("GUC: bootrom – WOPCM check failed\n");
			goto err;
		case BOOTROM_STATUS_JUMP_FAILED:
			ERR("GUC: bootrom – jump to ukernel failed\n");
			goto err;
		case BOOTROM_STATUS_EXCEPTION:
			ERR("GUC: bootrom exception\n");
			goto err;
		case BOOTROM_STATUS_PROD_KEY_CHECK_FAILURE:
			ERR("GUC: bootrom production key check failure "
				"(firmware signed for different HW or stale WOPCM)\n");
			goto err;
		default:
			break;
		}

		oal_usleep_range(10000, 11000);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	status = mmio_read32(dev->mmio_base, GUC_STATUS);
	ukernel = REG_FIELD_GET(GS_UKERNEL_MASK, status);
	bootrom = REG_FIELD_GET(GS_BOOTROM_MASK, status);
	ERR("GUC: boot timeout after %u ms (status=0x%08x ukernel=0x%02x "
		"bootrom=0x%02x)\n",
		GUC_BOOT_TIMEOUT_MS, status, ukernel, bootrom);
	return -ETIMEDOUT;

err:
	ERR("GUC: load failed: status=0x%08x Reset=%d Bootrom=0x%02x "
		"UKernel=0x%02x MIA=0x%02x Auth=0x%02x\n",
		status, (int)REG_FIELD_GET(GS_MIA_IN_RESET, status), bootrom, ukernel, (u32)REG_FIELD_GET(GS_MIA_MASK, status),
		(u32)REG_FIELD_GET(GS_AUTH_STATUS_MASK, status));
	ERR("GUC: failure regs HEADER_INFO=0x%08x DMA_CTRL=0x%08x "
		"DMA_A0L=0x%08x DMA_A0H=0x%08x DMA_A1L=0x%08x DMA_A1H=0x%08x SIZE=0x%08x\n",
		mmio_read32(dev->mmio_base, GUC_HEADER_INFO), mmio_read32(dev->mmio_base, DMA_CTRL),
		mmio_read32(dev->mmio_base, DMA_ADDR_0_LOW), mmio_read32(dev->mmio_base, DMA_ADDR_0_HIGH),
		mmio_read32(dev->mmio_base, DMA_ADDR_1_LOW), mmio_read32(dev->mmio_base, DMA_ADDR_1_HIGH),
		mmio_read32(dev->mmio_base, DMA_COPY_SIZE));
	return -EPROTO;
}

/**
 * guc_enable_irq - Enable GuC-to-host G2H interrupt
 * @dev: the iegd device
 *
 * Uses read-modify-write on both registers so any other GuC interrupt bits
 * that may be enabled in future are left untouched.
 * GUC_SG_INTR_ENABLE 0x190038: set ENGINE1_MASK=GUC_INTR_GUC2HOST via RMW.
 * GUC_SG_INTR_MASK   0x1900e8: clear the bit (active-low) via RMW.
 */
static void guc_enable_irq(struct iegd_device *dev)
{
	u32 bit = FIELD_PREP(ENGINE1_MASK, GUC_INTR_GUC2HOST);
	u32 enable = 0, mask = 0;

	/* RMW ENABLE: set the G2H bit, leave other GuC interrupt bits intact */
	enable = mmio_read32(dev->mmio_base, GUC_SG_INTR_ENABLE);
	enable |= bit;
	mmio_write32(dev->mmio_base, GUC_SG_INTR_ENABLE, enable);

	/* RMW MASK: clear (unmask) the G2H bit — active-low; preserve other bits */
	mask = mmio_read32(dev->mmio_base, GUC_SG_INTR_MASK);
	mask &= ~bit;
	mmio_write32(dev->mmio_base, GUC_SG_INTR_MASK, mask);

	INFO("GUC: G2H IRQ enabled (INTR_ENABLE=0x%08x INTR_MASK=0x%08x)\n",
		 mmio_read32(dev->mmio_base, GUC_SG_INTR_ENABLE), mmio_read32(dev->mmio_base, GUC_SG_INTR_MASK));
}

/**
 * iegd_guc_init - load GuC firmware and boot microkernel
 * @dev: the iegd device
 *
 * Fetches the GuC firmware image, partitions WOPCM, populates the ADS,
 * DMA-uploads the firmware, and waits for the microkernel to reach READY.
 *
 * Acquires and releases force-wake on GT0 internally.
 *
 * Return: 0 on success, negative error code on failure.
 */
int iegd_guc_init(struct iegd_device *dev)
{
	int ret = 0;

	INFO("GUC: init start\n");

	memset(&dev->guc, 0, sizeof(dev->guc));

	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		ERR("GUC: failed to acquire forcewake: %d\n", ret);
		return ret;
	}

	ret = guc_fw_fetch(dev);
	if (ret) {
		goto err;
	}

	ret = guc_ads_init(dev);
	if (ret) {
		goto err;
	}
	guc_ads_populate_minimal(dev);

	/* Step 3: allocate CT buffer and bind to GGTT.
	 * Only allocates/maps the buffer — actual enable happens after GuC upload.
	 */
	ret = iegd_ct_init(dev);
	if (ret) {
		goto err;
	}

	/* Step 3b: allocate SLPC shared data buffer */
	ret = slpc_init(dev);
	if (ret) {
		goto err;
	}

	/* Step 4: compute all CTL params. */
	guc_init_params(dev);

	ret = guc_reset(dev);
	if (ret) {
		goto err;
	}

	guc_write_params(dev);

	guc_prepare_xfer(dev);

	guc_xfer_rsa(dev);

	ret = guc_upload(dev);
	if (ret) {
		goto err;
	}

	ret = guc_wait_ucode(dev);
	if (ret) {
		goto err;
	}

	INFO("GUC: init complete -- microkernel running\n");

	/* Step 11: enable GuC-to-host interrupt (prerequisite before CT enable). */
	guc_enable_irq(dev);

	/* Step 12: Enable CT: register buffers with GuC, then CONTROL_CTB(enable). */
	ret = iegd_ct_enable(dev);
	if (ret) {
		goto err;
	}

	/* Step 13: Start SLPC — dynamic GT frequency management. */
	ret = slpc_start(dev);
	if (ret) {
		ERR("SLPC: start failed, continuing without dynamic freq\n");
		/* Non-fatal: GPU will run at default frequency */
	} else {
		/* SLPC's default policy max is the saturated 8-bit 0xFF (4250 MHz)
		 * — clamp it to the fused RP0 so sysfs and pcode agree. */
		int aret = iegd_guc_pc_adjust_freq_bounds(dev);

		if (aret) {
			IEGD_WARN("SLPC: bounds adjust failed: %d\n", aret);
		}
	}

	force_wake_put(dev, XE_GT_TYPE_MAIN);
	return 0;

err:
	force_wake_put(dev, XE_GT_TYPE_MAIN);
	iegd_guc_fini(dev);
	return ret;
}

/**
 * iegd_guc_reload - reset + re-upload + wait for READY
 * @dev: the iegd device
 *
 * The ARAT watchdog crashes GuC ~12 µs after every MMIO command.
 * This helper brings GuC back to READY so the next command can be sent.
 * Reuses the already-GGTT-bound firmware and ADS from the first boot.
 *
 * Return: 0 on success, negative error code on failure.
 */
int iegd_guc_reload(struct iegd_device *dev)
{
	int ret = 0;

	/*
	 * The reload sequence pokes a lot of forcewake-gated state
	 * (SOFT_SCRATCH params, DMA controller, GUC_SHIM_CONTROL).  Without
	 * an explicit forcewake the writes are silently dropped after a
	 * full GT reset because the hardware is asleep, and guc_wait_ucode()
	 * then times out with bootrom=0x00.
	 */
	ret = force_wake_get(dev, XE_GT_TYPE_MAIN);
	if (ret) {
		ERR("GUC: failed to acquire forcewake for reload: %d\n", ret);
		return ret;
	}

	ret = guc_reset(dev);
	if (ret) {
		goto out;
	}

	guc_write_params(dev);
	guc_prepare_xfer(dev);
	guc_xfer_rsa(dev);

	ret = guc_upload(dev);
	if (ret) {
		goto out;
	}

	ret = guc_wait_ucode(dev);
	if (ret) {
		goto out;
	}

	/*
	 * Re-enable the GuC-to-host interrupt.  A GT reset wipes
	 * GUC_SG_INTR_ENABLE/MASK, so without this the reloaded GuC has no
	 * way to signal G2H and the CT channel is dead even if CONTROL_CTB
	 * succeeds.  iegd_guc_init() does this on the first-boot path right
	 * before iegd_ct_enable(); mirror it here for the reset path.
	 */
	guc_enable_irq(dev);

	INFO("GUC: reload complete -- microkernel READY\n");
out:
	force_wake_put(dev, XE_GT_TYPE_MAIN);
	return ret;
}

/**
 * iegd_guc_wopcm_reinit - re-partition WOPCM after a GT reset
 * @dev: the iegd device
 *
 * Thin wrapper around iegd_wopcm_init() that knows the firmware
 * layout (CSS header + ucode payload).  Used by the GT reset path
 * before iegd_guc_reload(), since GT reset clears WOPCM partition
 * registers (or leaves them in an inconsistent state).
 *
 * iegd_wopcm_init() handles the "registers already locked" case so
 * this is safe to call repeatedly.
 *
 * Return: 0 on success, negative error code on failure.
 */
int iegd_guc_wopcm_reinit(struct iegd_device *dev)
{
	struct iegd_guc_fw *gfw = &dev->guc.fw;

	return iegd_wopcm_init(dev, sizeof(struct uc_css_header) + gfw->ucode_size);
}

/**
 * iegd_guc_fini - release GuC firmware, SLPC, and ADS resources
 * @dev: the iegd device
 */
void iegd_guc_fini(struct iegd_device *dev)
{
	struct iegd_guc_fw *gfw = &dev->guc.fw;

	/* Release SLPC shared data */
	slpc_fini(dev);

	/* Release CT buffer */
	iegd_ct_fini(dev);

	/* Release ADS buffer */
	guc_ads_fini(dev);

	if (gfw->buf) {
		unbind_buffer_from_ggtt(&dev->ggtt, gfw->buf);
		free_buffer(gfw->buf);
		gfw->buf = NULL;
	}
}
