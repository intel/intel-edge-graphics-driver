/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * DisplayPort Functions
 * Functions needed for DP initialization and link training
 */

#ifndef _DISPLAY_DP_H_
#define _DISPLAY_DP_H_

#include "iegd_display_caps.h"

/* DP Link Rates */
#define DP_LINK_RATE_1620 162000 /* 1.62 Gbps (RBR)  */
#define DP_LINK_RATE_2700 270000 /* 2.7 Gbps  (HBR)  */
#define DP_LINK_RATE_5400 540000 /* 5.4 Gbps (HBR2) */

/* DP Lane Counts */
#define DP_LANE_COUNT_1 1
#define DP_LANE_COUNT_2 2
#define DP_LANE_COUNT_4 4

/* AUX Protocol Type */
enum dp_aux_protocol
{
	DP_AUX_PROTOCOL_NATIVE = 0, /* Native AUX for DPCD access */
	DP_AUX_PROTOCOL_I2C = 1		/* I2C-over-AUX for EDID reads */
};

/* DP Training Status */
enum dp_training_status
{
	DP_TRAINING_SUCCESS = 0,
	DP_TRAINING_FAILED_CR, /* Clock recovery failed */
	DP_TRAINING_FAILED_EQ, /* Channel equalization failed */
	DP_TRAINING_FAILED_TIMEOUT,
	DP_TRAINING_FAILED_AUX,
};

/* DPCD SET_POWER (0x600) - sink power state control */
#define DPCD_SET_POWER 0x600
#define DPCD_SET_POWER_D0 0x01 /* Normal operation */
#define DPCD_SET_POWER_D3 0x02 /* Standby */

/**
 * struct dp_link_config - DP link training and programming state
 * @platform: Platform identifier associated with the active device
 * @port: DDI port number
 * @pipe: Transcoder/pipe index used when programming DP_TP_CTL
 * @link_rate: Current link rate in kHz, updated from DPCD as training runs
 * @phy_link_rate: Link rate currently programmed into the PHY
 * @lane_count: Number of active lanes (1, 2, or 4)
 * @voltage_swing: Voltage swing level requested by the sink
 * @pre_emphasis: Pre-emphasis level requested by the sink
 * @enhanced_frame: True if the sink supports enhanced framing
 * @dpcd_done: True once DPCD capabilities have been cached in this config
 */
struct dp_link_config
{
	enum iegd_platform platform; /* Platform identifier (from iegd_device) */
	u8 port;					 /* DDI port */
	u8 pipe;					 /* Transcoder/pipe index (for DP_TP_CTL) */
	u32 link_rate;				 /* Link rate in kHz (updated from DPCD after each call) */
	u32 phy_link_rate;			 /* Rate the PHY is currently programmed at (0 = unknown) */
	u8 lane_count;				 /* Number of lanes (1, 2, or 4) */
	u8 voltage_swing;			 /* Voltage swing level (0-3) */
	u8 pre_emphasis;			 /* Pre-emphasis level (0-3) */
	bool enhanced_frame;		 /* DPCD 0x002 bit7: sink supports enhanced framing */
	bool dpcd_done;				 /* Skip D3->D0 and DPCD re-read on next call (caps already in config) */
};

/**
 * dp_aux_init - Initialize AUX channel for a port
 * @port: DDI port number
 *
 * Sets up the AUX channel hardware for DP communication.
 *
 * Return: 0 on success, negative on failure
 */
int dp_aux_init(struct iegd_device *iegd_dev, u8 port);

/**
 * dp_aux_fini - Release AUX channel power for a port
 * @iegd_dev: Device context owning the AUX channel.
 * @port: DDI port number
 */
void dp_aux_fini(struct iegd_device *iegd_dev, u8 port);

/**
 * dp_aux_xfer - Execute one AUX channel transaction
 * @port:       DDI port number
 * @protocol:   Protocol type (DP_AUX_PROTOCOL_NATIVE or DP_AUX_PROTOCOL_I2C)
 * @send:       Request header + payload bytes to send
 * @send_bytes: Number of bytes in @send
 * @recv:       Receive buffer for reply bytes (may be NULL for writes)
 * @recv_size:  Maximum bytes to store in @recv
 *
 * Executes a low-level AUX transaction. The protocol parameter determines
 * how reply codes are interpreted:
 *
 * Returns:
 *   Native: Number of payload bytes on ACK, negative errno on NACK/error
 *   I2C:    Number of bytes copied to recv buffer (including reply code) on success,
 *           negative errno on hardware error
 */
int dp_aux_xfer(struct iegd_device *iegd_dev, u8 port, enum dp_aux_protocol protocol, const u8 *send, int send_bytes,
				u8 *recv, int recv_size);

/**
 * dp_aux_read - Read from DP AUX channel
 * @port: DDI port number
 * @addr: DPCD address to read from
 * @buffer: Buffer to store read data
 * @size: Number of bytes to read
 *
 * Return: Number of bytes read on success, negative on failure
 */
int dp_aux_read(struct iegd_device *iegd_dev, u8 port, u32 addr, u8 *buffer, size_t size);

/**
 * dp_aux_write - Write to DP AUX channel
 * @port: DDI port number
 * @addr: DPCD address to write to
 * @buffer: Data to write
 * @size: Number of bytes to write
 *
 * Return: Number of bytes written on success, negative on failure
 */
int dp_aux_write(struct iegd_device *iegd_dev, u8 port, u32 addr, const u8 *buffer, size_t size);

/**
 * dp_read_dpcd - Read DisplayPort Configuration Data
 * @port: DDI port number
 * @dpcd: Buffer to store DPCD data (at least 16 bytes)
 *
 * Reads the sink's DPCD to determine capabilities.
 *
 * Return: 0 on success, negative on failure
 */
int dp_read_dpcd(struct iegd_device *iegd_dev, u8 port, u8 *dpcd);

/**
 * dp_log_sink_diag - Dump sink-side panel/link readiness DPCD bytes
 * @port: DDI port number
 * @tag:  Short label included in the log line to distinguish call sites
 *
 * Reads DPCD 0x200-0x205 (SINK_COUNT, DEVICE_SERVICE_IRQ, LANE0_1_STATUS,
 * LANE2_3_STATUS, LANE_ALIGN_STATUS, SINK_STATUS) and prints them via DBG.
 * Read-only; safe to call from any context that may issue AUX traffic.
 */
void dp_log_sink_diag(struct iegd_device *iegd_dev, u8 port, const char *tag);

/**
 * dp_wait_sink_port0_in_sync - Poll SINK_STATUS until sink main-stream receiver locks
 * @port:       DDI port number
 * @timeout_ms: Max time to poll in milliseconds.
 *              0 = one-shot read with no polling delay (useful as a diagnostic;
 *              returns 0 immediately if bit 0 is already set, -ETIMEDOUT if not).
 *
 * Polls DPCD 0x205 bit 0 until set (PORT_0_IN_SYNC, sink in sync) or timeout.
 * Returns 0 if bit 0 is set; -ETIMEDOUT if bit 0 stays clear.
 *
 * Call with timeout_ms=3000 after TRANS_CONF is enabled to give the sink's
 * CDR time to lock — required for the ACER B286HK to activate its backlight
 * after a cold D3 recovery.  Add a 500 ms quiet delay before calling to avoid
 * flooding AUX during the monitor's init window.
 */
int dp_wait_sink_port0_in_sync(struct iegd_device *iegd_dev, u8 port, unsigned int timeout_ms);

/**
 * dp_get_max_link_rate_cached - Derive max link rate from a cached DPCD byte
 * @rate_byte: DPCD 0x001 byte value
 * @max_rate:  Output — max link rate in kHz, capped at HBR2 (5.4 Gbps)
 *
 * Pure helper - no AUX traffic.
 */
void dp_get_max_link_rate_cached(u8 rate_byte, u32 *max_rate);

/**
 * dp_get_max_lane_count_cached - Derive lane count from a cached DPCD byte
 * @lane_byte:          DPCD 0x002 byte value
 * @max_lanes:          Output - 1, 2, or 4
 * @enhanced_frame_cap: Output - true if bit 7 set
 *
 * Pure helper - no AUX traffic.
 */
void dp_get_max_lane_count_cached(u8 lane_byte, u8 *max_lanes, bool *enhanced_frame_cap);

/**
 * dp_configure_link - Configure DP link parameters
 * @config: Link configuration parameters
 *
 * Sets up voltage swing, pre-emphasis, and other link parameters.
 *
 * Return: 0 on success, negative on failure
 */
int dp_configure_link(struct iegd_device *iegd_dev, const struct dp_link_config *config);

/**
 * dp_link_training_clock_recovery - Perform clock recovery phase
 * @iegd_dev: Device context owning the PHY
 * @config: Link configuration
 *
 * First phase of link training - achieves clock recovery.
 *
 * Return: DP_TRAINING_SUCCESS or error code
 */
enum dp_training_status dp_link_training_clock_recovery(struct iegd_device *iegd_dev, struct dp_link_config *config);

/**
 * dp_link_training_channel_eq - Perform channel equalization phase
 * @iegd_dev: Device context owning the PHY
 * @config: Link configuration
 *
 * Second phase of link training - achieves channel equalization.
 *
 * Return: DP_TRAINING_SUCCESS or error code
 */
enum dp_training_status dp_link_training_channel_eq(struct iegd_device *iegd_dev, struct dp_link_config *config);

/**
 * dp_link_training - Perform full DP link training
 * @iegd_dev: Device context owning the PHY.
 * @config: Link configuration (updated with actual trained values)
 *
 * Performs complete link training sequence:
 * 1. Read DPCD and determine link capabilities, unless @config->dpcd_done
 *    is already set (re-entry after a PHY reprogram or rate fallback)
 * 2. Program LINK_BW_SET / LANE_COUNT_SET on the sink
 * 3. Clock recovery training
 * 4. Channel equalization training
 *
 * If the sink reports a link rate other than @config->phy_link_rate, sets
 * @config->dpcd_done and returns DP_TRAINING_FAILED_CR so the caller can
 * reprogram the PHY before retrying.
 *
 * Return: DP_TRAINING_SUCCESS or error code
 */
enum dp_training_status dp_link_training(struct iegd_device *iegd_dev, struct dp_link_config *config);

/**
 * dp_set_training_pattern - Set DP training pattern
 * @port: DDI port number
 * @pattern: Training pattern (0=none, 1=TPS1, 2=TPS2, 3=TPS3, 4=TPS4)
 *
 * Return: 0 on success, negative on failure
 */
int dp_set_training_pattern(struct iegd_device *iegd_dev, u8 port, u8 pattern);

/**
 * dp_get_link_status - Read link status from sink
 * @port: DDI port number
 * @link_status: Buffer for link status (at least 6 bytes)
 *
 * Reads DPCD 0x202-0x207 for link/lane status.
 *
 * Return: 0 on success, negative on failure
 */
int dp_get_link_status(struct iegd_device *iegd_dev, u8 port, u8 *link_status);

/**
 * dp_check_clock_recovery - Check if clock recovery is achieved
 * @link_status: Link status data from dp_get_link_status
 * @lane_count: Number of active lanes
 *
 * Return: true if clock recovery OK on all lanes, false otherwise
 */
bool dp_check_clock_recovery(const u8 *link_status, u8 lane_count);

/**
 * dp_check_channel_eq - Check if channel equalization is achieved
 * @link_status: Link status data from dp_get_link_status
 * @lane_count: Number of active lanes
 *
 * Return: true if channel EQ OK on all lanes, false otherwise
 */
bool dp_check_channel_eq(const u8 *link_status, u8 lane_count);

/**
 * dp_adjust_link_config - Adjust link config based on training feedback
 * @config: Link configuration to adjust
 * @link_status: Link status from sink
 *
 * Updates voltage swing and pre-emphasis based on sink requests.
 *
 * Return: 0 on success, negative on failure
 */
int dp_adjust_link_config(struct dp_link_config *config, const u8 *link_status);

/**
 * dp_disable - Disable DP link and signal the sink to stand by
 * @port: DDI port number
 * @pipe: Transcoder/pipe number (for DP_TP_CTL/STATUS access)
 *
 * Performs the full source-side DP link teardown: transitions DP_TP_CTL
 * to IDLE, polls MIN_IDLES_SENT, clears the sink's training pattern via
 * DPCD, puts the sink into D3 standby, clears DP_TP_CTL ENABLE, and
 * zeros the DP-specific transcoder registers (TRANS_MSA_MISC, M/N/TU).
 *
 * The caller is responsible for disabling the pipe/transcoder and DDI buffer
 * first, then the transcoder clock, DDI IO power, and PHY/PLL.
 */
void dp_disable(struct iegd_device *iegd_dev, u8 port, u8 pipe);

#endif /* _DISPLAY_DP_H_ */
