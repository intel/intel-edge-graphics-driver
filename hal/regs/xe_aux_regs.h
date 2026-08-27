
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Display port AUX Register Definitions
 *
 */

#ifndef _XE_AUX_REGS_H_
#define _XE_AUX_REGS_H_

/* AUX Transaction Types (used in AUX message header byte 0) */
#define DP_AUX_I2C_WRITE 0x0
#define DP_AUX_I2C_READ 0x1
#define DP_AUX_I2C_WRITE_MOT 0x4 /* Middle-of-Transaction */
#define DP_AUX_I2C_READ_MOT 0x5	 /* Middle-of-Transaction */

#define DP_AUX_HEADER_SIZE 4	 /* AUX message header size */
#define AUX_MAX_PAYLOAD_BYTES 20 /* Maximum data per AUX transaction(4-byte header + up to 16 data bytes) */
#define AUX_I2C_MAX_CHUNK_SIZE 16

/*
 * AUX I2C-over-AUX Reply Codes from DP Spec.
 *
 * Reply field is bits [7:4] of the first reply byte.
 *
 * ACK (0x0):   Transaction completed successfully
 * NACK (0x1):  Transaction failed (address not acknowledged)
 * DEFER (0x2): Sink is not ready, retry with delay
 *
 */
#define DP_AUX_I2C_REPLY_ACK 0x0
#define DP_AUX_I2C_REPLY_NACK 0x1
#define DP_AUX_I2C_REPLY_DEFER 0x2

/* Retry parameters for AUX I2C DEFER */
#define DP_AUX_I2C_DEFER_MAX_RETRIES 7
#define DP_AUX_I2C_DEFER_DELAY_US 500

#endif /* _XE_AUX_REGS_H_ */
