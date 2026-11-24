/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef HAL_H
#define HAL_H

#include <oal.h>
#include <iegd.h>
#include <cmn_reg_defs.h>
#include "display/ops.h"
#include "interrupt_platform.h"

enum xe_force_wake_domain_id
{
	XE_FW_DOMAIN_ID_GT = 0,
	XE_FW_DOMAIN_ID_RENDER,
	XE_FW_DOMAIN_ID_MEDIA,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX0,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX1,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX2,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX3,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX4,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX5,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX6,
	XE_FW_DOMAIN_ID_MEDIA_VDBOX7,
	XE_FW_DOMAIN_ID_MEDIA_VEBOX0,
	XE_FW_DOMAIN_ID_MEDIA_VEBOX1,
	XE_FW_DOMAIN_ID_MEDIA_VEBOX2,
	XE_FW_DOMAIN_ID_MEDIA_VEBOX3,
	XE_FW_DOMAIN_ID_GSC,
	XE_FW_DOMAIN_ID_COUNT
};

enum xe_force_wake_domains
{
	XE_FW_GT = BIT(XE_FW_DOMAIN_ID_GT),
	XE_FW_RENDER = BIT(XE_FW_DOMAIN_ID_RENDER),
	XE_FW_MEDIA = BIT(XE_FW_DOMAIN_ID_MEDIA),
	XE_FW_MEDIA_VDBOX0 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX0),
	XE_FW_MEDIA_VDBOX1 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX1),
	XE_FW_MEDIA_VDBOX2 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX2),
	XE_FW_MEDIA_VDBOX3 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX3),
	XE_FW_MEDIA_VDBOX4 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX4),
	XE_FW_MEDIA_VDBOX5 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX5),
	XE_FW_MEDIA_VDBOX6 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX6),
	XE_FW_MEDIA_VDBOX7 = BIT(XE_FW_DOMAIN_ID_MEDIA_VDBOX7),
	XE_FW_MEDIA_VEBOX0 = BIT(XE_FW_DOMAIN_ID_MEDIA_VEBOX0),
	XE_FW_MEDIA_VEBOX1 = BIT(XE_FW_DOMAIN_ID_MEDIA_VEBOX1),
	XE_FW_MEDIA_VEBOX2 = BIT(XE_FW_DOMAIN_ID_MEDIA_VEBOX2),
	XE_FW_MEDIA_VEBOX3 = BIT(XE_FW_DOMAIN_ID_MEDIA_VEBOX3),
	XE_FW_GSC = BIT(XE_FW_DOMAIN_ID_GSC),
	XE_FORCEWAKE_ALL = BIT(XE_FW_DOMAIN_ID_COUNT)
};

/* Masked-write enable bits for FORCEWAKE register (upper 16 bits) */
#define XE_FW_GT_MASK BIT(XE_FW_DOMAIN_ID_GT + 16)
#define XE_FW_RENDER_MASK BIT(XE_FW_DOMAIN_ID_RENDER + 16)
#define XE_FW_MEDIA_MASK BIT(XE_FW_DOMAIN_ID_MEDIA + 16)
#define XE_FW_GSC_MASK BIT(XE_FW_DOMAIN_ID_GSC + 16)

#ifndef IS_POWER_OF_2
#define IS_POWER_OF_2(__x) ((__x) && (((__x) & ((__x) - 1)) == 0))
#endif

#define PAT_INDEX_0_GAMWALK_3D 0x4800
#define _PAT_ATS 0x47fc
#define _PAT_INDEX(index) _PICK_EVEN_2RANGES(index, 8, 0x4800, 0x4804, 0x4848, 0x484c)
#define _PAT_PTA 0x4820
#define XE2_NO_PROMOTE REG_BIT(10)
#define XE2_COMP_EN REG_BIT(9)
#define XE2_L3_CLOS REG_GENMASK(7, 6)
#define XE2_L3_POLICY REG_GENMASK(5, 4)
#define XE2_L4_POLICY REG_GENMASK(3, 2)
#define XE2_COH_MODE REG_GENMASK(1, 0)
#define PAT_INDEX_0_GAMWALK_3D 0x4800
#define MEDIA_GT_GSI_OFFSET 0x380000

enum xe_gt_type
{
	XE_GT_TYPE_UNINITIALIZED,
	XE_GT_TYPE_MAIN,
	XE_GT_TYPE_MEDIA,
};

/**
 * @brief Adjust an MMIO offset for the media GT's GSI copy.
 *
 * Registers in [0x0, 0x40000) are mirrored at MEDIA_GT_GSI_OFFSET for the
 * media GT. Passing XE_GT_TYPE_MAIN returns the address unchanged.
 */
static inline u32 xe_mmio_adjusted_addr(u32 mmio_addr, enum xe_gt_type gt_type)
{
	if (gt_type == XE_GT_TYPE_MEDIA) {
		mmio_addr += MEDIA_GT_GSI_OFFSET;
	}
	return mmio_addr;
}

#define ADJUSTED_REG(gt_type, reg) (XE_REG(xe_mmio_adjusted_addr(reg.addr, gt_type)))

/**
 * struct xe_pat_table_entry - PAT encoding for one cache mode combination
 * @value: Platform-specific PAT value encoding cache attributes
 * @coh_mode: GPU coherency mode encoded by @value
 */
struct xe_pat_table_entry
{
	/**
	 * @value: The platform specific value encoding the various memory
	 * attributes (this maps to some fixed pat_index). So things like
	 * caching, coherency, compression etc can be encoded here.
	 */
	u32 value;

	/**
	 * @coh_mode: The GPU coherency mode that @value maps to.
	 */
#define XE_COH_NONE 1
#define XE_COH_AT_LEAST_1WAY 2
	u16 coh_mode;
};

#define XE2_PAT(no_promote, comp_en, l3clos, l3_policy, l4_policy, __coh_mode)                                         \
	{                                                                                                                  \
		.value = (no_promote ? 0x400 : 0) | (comp_en ? 0x200 : 0) | ((l3clos) << 6) | ((l3_policy) << 4) |             \
				 ((l4_policy) << 2) | (__coh_mode),                                                                    \
		.coh_mode = (__coh_mode) ? XE_COH_AT_LEAST_1WAY : XE_COH_NONE                                                  \
	}

/* Device management */
struct iegd_device;
int force_wake_get(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
void force_wake_put(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
void pat_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
void flat_ccs_probe(struct iegd_device *iegd_dev);
s32 device_init(struct iegd_device *iegd_dev);
s32 device_deinit(struct iegd_device *iegd_dev);

/* Display output management */
int configure_pipe_misc(struct iegd_device *iegd_dev, u8 pipe);
int configure_pipe_runtime_controls(struct iegd_device *iegd_dev, u8 pipe, u32 width, u32 height, u32 pxl_clk_khz,
									u32 refresh_rate, bool is_dp);
enum display_tiling normalize_tiling(struct iegd_device *iegd_dev, enum display_tiling tiling);
int configure_cdclk(struct iegd_device *iegd_dev, u32 pixel_clock_khz);
int enable_trans_ddi_func(struct iegd_device *iegd_dev, u8 pipe, u8 port, u8 lane_count,
						  const struct display_proto_ops *proto_ops, bool hsync_positive, bool vsync_positive);
int enable_ddi_buf(struct iegd_device *iegd_dev, u8 port, u8 lane_count, const struct display_proto_ops *proto_ops);
void disable_ddi_buf(struct iegd_device *iegd_dev, u8 port);
void reset_shared_display_state(struct iegd_device *iegd_dev);

/* Display Power Well Management */
int display_power_wait_for_clear(u32 reg, u32 mask, u32 timeout_us);
int display_power_wait_for_state(u32 reg, u32 mask, u32 timeout_us);
int display_power_init(struct iegd_device *iegd_dev);
void display_power_fini(struct iegd_device *iegd_dev);
int power_enable_dbuf(struct iegd_device *iegd_dev);
void power_disable_dbuf(struct iegd_device *iegd_dev);
int power_prepare_ddi(struct iegd_device *iegd_dev, u8 port, u8 pipe);
bool power_ddi_io_after_phy(struct iegd_device *iegd_dev);
int power_enable_ddi(struct iegd_device *iegd_dev, u8 port, u8 pipe);
void power_disable_ddi(struct iegd_device *iegd_dev, u8 port, u8 pipe, bool release_shared_wells);
void power_disable_all_ddi(struct iegd_device *iegd_dev);
bool power_is_pipe_enabled(struct iegd_device *iegd_dev, u8 pipe);

/* Display PHY */
int phy_init(const struct phy_config *config);
int phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 vs, u8 pe, u8 lane_count, u32 link_rate_khz);
void phy_disable(struct iegd_device *iegd_dev, u8 port);

/* Interrupt handling */
void interrupt_init(struct iegd_device *iegd_dev);
int interrupt_install(struct iegd_device *iegd_dev);
void interrupt_uninstall(struct iegd_device *iegd_dev);
void interrupt_display_postinstall(struct iegd_device *iegd_dev);
void irq_enable_pipe_vblank(struct iegd_device *iegd_dev, u8 pipe);
void irq_disable_pipe_vblank(struct iegd_device *iegd_dev, u8 pipe);
void irq_postinstall(struct iegd_device *iegd_dev);
void irq_reset(struct iegd_device *iegd_dev);

/* Register management */
void hal_set_mmio_base(oal_iomem_t *mmio_base);
void hal_read_reg(u32 offset, u32 *value);
void hal_write_reg(u32 offset, u32 value);
void hal_rmw_reg(u32 offset, u32 clear_mask, u32 set_mask);
int hal_wait_for_register(u32 offset, u32 mask, u32 value, unsigned int fast_timeout_us, unsigned int slow_timeout_ms,
						  u32 *out_value);
int hal_wait_us(u32 offset, u32 mask, u32 value, unsigned int timeout_us, u32 *out_value);
int hal_wait_ms(u32 offset, u32 mask, u32 value, unsigned int timeout_ms, u32 *out_value);
/*
 * hal_wait_for_reg - combined poll primitive.
 * Prefer this for new code.  The two wrappers below exist for callers that
 * pre-date this interface and will migrate in a later cleanup pass.
 */
int hal_wait_for_reg(u32 offset, u32 mask, u32 expected, u32 timeout_us);
int hal_wait_for_set_reg(u32 offset, u32 mask, u32 timeout_us);	  /* == hal_wait_for_reg(... mask,  timeout_us) */
int hal_wait_for_clear_reg(u32 offset, u32 mask, u32 timeout_us); /* == hal_wait_for_reg(... 0,     timeout_us) */
void registers_init(void);

#endif /* HAL_H */
