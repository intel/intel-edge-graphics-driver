/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef HAL_PLATFORM_PLATFORM_H
#define HAL_PLATFORM_PLATFORM_H

#include "pciids.h"
#include "iegd_caps.h"

struct iegd_display_dp_ops;
struct iegd_guc_fw_info;
struct iegd_gt_pm_ops;
struct iegd_lrc_ops;

/**
 * enum iegd_platform - Supported Intel display platform identifiers
 * @IEGD_PLATFORM_PTL: Panther Lake (port A = C10; ports B, TC1, TC2 = C20)
 * @IEGD_PLATFORM_WCL: Wildcat Lake (ports A, B = C10; ports TC1, TC2 = C20)
 * @IEGD_PLATFORM_TGL: Tiger Lake (Gen12, Combo PHY ports A-C)
 */
enum iegd_platform
{
	IEGD_PLATFORM_PTL,
	IEGD_PLATFORM_WCL,
	IEGD_PLATFORM_TGL,
};

/**
 * struct iegd_platform_desc - Per-platform identity and hardware ops
 * @platform: Platform identifier
 * @name: Human-readable platform name
 * @num_ddi_ports: Number of DDI ports (each with a DDI_BUF_CTL register)
 * @dbuf_size_blocks: Number of DBUF blocks in the slices the display power backend enables
 * @gmbus_map_ops: DDC/GMBUS pin mapping for this platform
 * @device_ops: Device-specific platform operations
 * @display_output_ops: Display output operations for this platform
 * @display_power_ops: Display power management operations for this platform
 * @display_phy_ops: Display PHY operations for this platform
 * @display_dp_ops: DisplayPort-specific hardware operations for this platform
 * @interrupt_ops: Interrupt operations for this platform
 * @ggtt_ops: GGTT operations on this platform
 * @guc_fw_info: GuC firmware and operations for this platform (NULL when render is not built)
 * @gt_pm_ops: GT frequency, C-state, and topology operations
 * @ppgtt_ops: PPGTT operations on this platform
 * @mocs_ops: MOCS operations on this platform
 */
struct iegd_platform_desc
{
	enum iegd_platform platform;
	const char *name;
	unsigned int num_ddi_ports;
	unsigned int dbuf_size_blocks;

	u32 caps; /* IEGD_CAP_* architectural capabilities */

	const struct iegd_gmbus_map_ops *gmbus_map_ops;
	const struct iegd_device_platform_ops *device_ops;
	const struct iegd_display_output_ops *display_output_ops;
	const struct iegd_display_power_ops *display_power_ops;
	const struct iegd_display_phy_ops *display_phy_ops;
	const struct iegd_display_dp_ops *display_dp_ops;
	const struct iegd_interrupt_ops *interrupt_ops;
	const struct iegd_ggtt_ops *ggtt_ops;
	const struct iegd_guc_fw_info *guc_fw_info;
	const struct iegd_gt_pm_ops *gt_pm_ops;
	const struct iegd_ppgtt_ops *ppgtt_ops;
	const struct iegd_mocs_ops *mocs_ops;
	const struct iegd_lrc_ops *lrc_ops;

	const struct iegd_display_phy_info *display_phy_info;
};

/*
 * Platform descriptors.
 */
#if IEGD_ENABLE_PTL
extern const struct iegd_platform_desc iegd_platform_desc_ptl;
extern const struct iegd_platform_desc iegd_platform_desc_wcl;
#endif
#if IEGD_ENABLE_TGL
extern const struct iegd_platform_desc iegd_platform_desc_tgl;
#endif

/*
 * Platform PCI device IDs.
 */
#if IEGD_ENABLE_PTL
#define IEGD_PTL_PCI_IDS                                                                                               \
	INTEL_PTL_IDS(INTEL_VGA_DEVICE, &iegd_platform_desc_ptl), INTEL_WCL_IDS(INTEL_VGA_DEVICE, &iegd_platform_desc_wcl),
#else
#define IEGD_PTL_PCI_IDS
#endif

#if IEGD_ENABLE_TGL
#define IEGD_TGL_PCI_IDS INTEL_TGL_IDS(INTEL_VGA_DEVICE, &iegd_platform_desc_tgl),
#else
#define IEGD_TGL_PCI_IDS
#endif

#define IEGD_PLATFORM_PCI_IDS IEGD_PTL_PCI_IDS IEGD_TGL_PCI_IDS

#endif /* HAL_PLATFORM_PLATFORM_H */