/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * GuC ADS (Additional Data Structures) ABI definitions and helpers.
 *
 * Defines the structures and constants needed to build the ADS blob
 * that the GuC microkernel reads during initialization.
 */

#ifndef _IEGD_GUC_ADS_H_
#define _IEGD_GUC_ADS_H_

#include "oal.h"

/* Engine class / instance constants (from guc_scheduler_abi.h) */

#define GUC_RENDER_CLASS 0
#define GUC_BLITTER_CLASS 3
#define GUC_MAX_ENGINE_CLASSES 16
#define GUC_MAX_INSTANCES_PER_CLASS 32

/* Capture list index (from guc_capture_abi.h) */

#define GUC_CAPTURE_LIST_INDEX_PF 0
#define GUC_CAPTURE_LIST_INDEX_VF 1
#define GUC_CAPTURE_LIST_INDEX_MAX (GUC_CAPTURE_LIST_INDEX_VF + 1)

/* guc_mmio_reg / guc_mmio_reg_set (from guc_capture_abi.h) */

/**
 * struct guc_mmio_reg - single MMIO register entry in the ADS reg-state list
 * @offset: register offset
 * @value: register value
 * @flags: access flags
 * @mask: register mask
 */
struct guc_mmio_reg
{
	u32 offset;
	u32 value;
	u32 flags;
	u32 mask;
} __packed;

/**
 * struct guc_mmio_reg_set - header for a set of guc_mmio_reg entries
 * @address: GGTT address of the guc_mmio_reg array
 * @count: number of entries
 * @reserved: MBZ
 */
struct guc_mmio_reg_set
{
	u32 address;
	u16 count;
	u16 reserved;
} __packed;

/* Scheduling policy structs */

/* GUC_CTL_* indices (re-declared here for ADS context; canonical in iegd_guc.h) */
#define GUC_GENERIC_GT_SYSINFO_SLICE_ENABLED 0
#define GUC_GENERIC_GT_SYSINFO_VDBOX_SFC_SUPPORT_MASK 1
#define GUC_GENERIC_GT_SYSINFO_DOORBELL_COUNT_PER_SQIDI 2
#define GUC_GENERIC_GT_SYSINFO_MAX 16

/* Scheduling policy defaults */
#define GLOBAL_POLICY_MAX_NUM_WI 15
#define GLOBAL_POLICY_DISABLE_ENGINE_RESET BIT(0)
#define GLOBAL_POLICY_DEFAULT_DPC_PROMOTE_TIME_US 500000

/**
 * struct guc_policies - GuC global scheduling policies
 * @submission_queue_depth: per-class submission queue depths
 * @dpc_promote_time: microseconds between DPC callbacks
 * @is_valid: must be 1 for GuC to accept the struct
 * @max_num_work_items: max workitems per DPC call
 * @global_flags: global policy flags
 * @reserved: MBZ
 *
 * Written to ADS; read by GuC microkernel on startup.
 */
struct guc_policies
{
	u32 submission_queue_depth[GUC_MAX_ENGINE_CLASSES];
	u32 dpc_promote_time;
	u32 is_valid;
	u32 max_num_work_items;
	u32 global_flags;
	u32 reserved[4];
} __packed;

/**
 * struct guc_gt_system_info - per-GT hardware topology for GuC
 * @mapping_table: logical-to-physical engine instance mapping
 * @engine_enabled_masks: per-class engine enabled bitmask
 * @generic_gt_sysinfo: generic GT system info entries
 *
 * Unused mapping_table entries must be filled with GUC_MAX_INSTANCES_PER_CLASS.
 */
struct guc_gt_system_info
{
	u8 mapping_table[GUC_MAX_ENGINE_CLASSES][GUC_MAX_INSTANCES_PER_CLASS];
	u32 engine_enabled_masks[GUC_MAX_ENGINE_CLASSES];
	u32 generic_gt_sysinfo[GUC_GENERIC_GT_SYSINFO_MAX];
} __packed;

/**
 * struct guc_engine_usage_record - per-engine activity stats (opaque to KMD)
 */
struct guc_engine_usage_record
{
	u32 current_context_index;
	u32 last_switch_in_stamp;
	u32 reserved0;
	u32 total_runtime;
	u32 reserved1[4];
} __packed;

/**
 * struct guc_engine_usage - table of engine usage records
 */
struct guc_engine_usage
{
	struct guc_engine_usage_record engines[GUC_MAX_ENGINE_CLASSES][GUC_MAX_INSTANCES_PER_CLASS];
} __packed;

/**
 * struct guc_ads - GuC Additional Data Structure
 * @reg_state_list: per-engine register state lists (empty for minimal)
 * @reserved0: MBZ
 * @scheduler_policies: (*) GGTT addr of struct guc_policies
 * @gt_system_info: (*) GGTT addr of struct guc_gt_system_info
 * @reserved1: MBZ
 * @control_data: GGTT addr of control data
 * @golden_context_lrca: per-class golden LRC addresses
 * @eng_state_size: per-class engine state sizes
 * @private_data: (*) GGTT addr of firmware private data area
 * @um_init_data: user-mode init data
 * @capture_instance: per-class capture instance addresses
 * @capture_class: per-class capture class addresses
 * @capture_global: global capture addresses
 * @wa_klv_addr_lo: workaround KLV low address
 * @wa_klv_addr_hi: workaround KLV high address
 * @wa_klv_size: workaround KLV size
 * @reserved: MBZ
 *
 * Root structure pointed to by GUC_CTL_ADS.
 * Fields marked with (*) must be set for minimal boot.
 */
struct guc_ads
{
	struct guc_mmio_reg_set reg_state_list[GUC_MAX_ENGINE_CLASSES][GUC_MAX_INSTANCES_PER_CLASS];
	u32 reserved0;
	u32 scheduler_policies;
	u32 gt_system_info;
	u32 reserved1;
	u32 control_data;
	u32 golden_context_lrca[GUC_MAX_ENGINE_CLASSES];
	u32 eng_state_size[GUC_MAX_ENGINE_CLASSES];
	u32 private_data;
	u32 um_init_data;
	u32 capture_instance[GUC_CAPTURE_LIST_INDEX_MAX][GUC_MAX_ENGINE_CLASSES];
	u32 capture_class[GUC_CAPTURE_LIST_INDEX_MAX][GUC_MAX_ENGINE_CLASSES];
	u32 capture_global[GUC_CAPTURE_LIST_INDEX_MAX];
	u32 wa_klv_addr_lo;
	u32 wa_klv_addr_hi;
	u32 wa_klv_size;
	u32 reserved[11];
} __packed;

/**
 * struct iegd_ads_blob - combined ADS blob (static portion only)
 * @ads: root ADS structure
 * @policies: scheduling policies
 * @system_info: GT system info
 * @engine_usage: engine usage records
 *
 * Layout: ads + policies + system_info + engine_usage.
 * Private data follows at PAGE_ALIGN(sizeof(iegd_ads_blob)).
 */
struct iegd_ads_blob
{
	struct guc_ads ads;
	struct guc_policies policies;
	struct guc_gt_system_info system_info;
	struct guc_engine_usage engine_usage;
} __packed;

#endif /* _IEGD_GUC_ADS_H_ */
