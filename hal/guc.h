/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * GuC firmware loading and boot interface for iegd driver.
 * Single tile, GT0 only, with SLPC for dynamic frequency management.
 */

#ifndef _IEGD_GUC_H_
#define _IEGD_GUC_H_

struct iegd_device;

/*
 * GuC control parameter SOFT_SCRATCH indices.
 * SOFT_SCRATCH(0)        = 0  (always)
 * SOFT_SCRATCH(1 + i)    = params[i]
 */
#define GUC_CTL_LOG_PARAMS 0
/* GUC_CTL_LOG_PARAMS bits */
#define GUC_LOG_VALID BIT(0)
#define GUC_LOG_NOTIFY_ON_HALF_FULL BIT(1)
#define GUC_LOG_BUF_ADDR REG_GENMASK(31, 12)

#define GUC_CTL_WA 1
#define GUC_CTL_FEATURE 2
#define GUC_CTL_ENABLE_SLPC BIT(2)
#define GUC_CTL_ENABLE_LITE_RESTORE BIT(4)

#define GUC_CTL_DEBUG 3
#define GUC_LOG_VERBOSITY REG_GENMASK(1, 0)
#define GUC_LOG_VERBOSITY_MAX 3
#define GUC_LOG_DISABLED BIT(6) /* disable GuC logging */

#define GUC_CTL_ADS 4
#define GUC_ADS_ADDR REG_GENMASK(21, 1)

#define GUC_CTL_DEVID 5
#define GUC_CTL_MAX_DWORDS 14 /* SOFT_SCRATCH_COUNT - 2 */

/*
 * GuC ukernel load status codes, from GS_UKERNEL_MASK field of GUC_STATUS.
 * From abi/guc_errors_abi.h.
 */
#define GUC_LOAD_STATUS_DEFAULT 0x00
#define GUC_LOAD_STATUS_READY 0xF0
#define GUC_LOAD_STATUS_ERROR_DEVID_BUILD_MISMATCH 0x02
#define GUC_LOAD_STATUS_EXCEPTION 0x70
#define GUC_LOAD_STATUS_INIT_DATA_INVALID 0x71
#define GUC_LOAD_STATUS_INIT_MMIO_SAVE_RESTORE_INVALID 0x74
#define GUC_LOAD_STATUS_KLV_WORKAROUND_INIT_ERROR 0x75

/*
 * GuC bootrom status codes, from GS_BOOTROM_MASK field of GUC_STATUS.
 * From abi/guc_errors_abi.h.
 */
#define BOOTROM_STATUS_NO_KEY_FOUND 0x13
#define BOOTROM_STATUS_RSA_FAILED 0x50
#define BOOTROM_STATUS_PAVPC_FAILED 0x73
#define BOOTROM_STATUS_WOPCM_FAILED 0x74
#define BOOTROM_STATUS_JUMP_PASSED 0x76
#define BOOTROM_STATUS_JUMP_FAILED 0x77
#define BOOTROM_STATUS_EXCEPTION 0x7E
#define BOOTROM_STATUS_PROD_KEY_CHECK_FAILURE 0x2b /* production key check fail */

int iegd_guc_init(struct iegd_device *dev);
void iegd_guc_fini(struct iegd_device *dev);
int iegd_guc_reload(struct iegd_device *dev);
int iegd_guc_wopcm_reinit(struct iegd_device *dev);

#endif /* _IEGD_GUC_H_ */
