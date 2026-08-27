/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * WOPCM (Write Once Protected Content Memory) initialization for iegd.
 *
 * struct iegd_wopcm is defined in ial/iegd.h (embedded in iegd_device).
 */

#ifndef IEGD_WOPCM_H
#define IEGD_WOPCM_H

struct iegd_device;

/*
 * iegd_wopcm_init - partition WOPCM and lock GT0 registers.
 * @dev:         iegd device
 * @guc_fw_size: GuC firmware upload size in bytes
 */
int iegd_wopcm_init(struct iegd_device *dev, u32 guc_fw_size);

#endif /* IEGD_WOPCM_H */
