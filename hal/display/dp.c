// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * DisplayPort Link Training and AUX Communication
 */
#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "cmn_display_regs.h"
#include "display/dp.h"
#include "display/dp_platform.h"
#include "display/phy.h"
#include "display/init.h"
#include "display/ops.h"
#include "output_platform.h"

/*
 * AUX native read/write command nibbles (DP spec §2.7.7.1)
 * The 4-byte header is: [CMD|ADDR[19:16], ADDR[15:8], ADDR[7:0], LEN-1]
 */
#define AUX_CMD_NATIVE_WRITE 0x8
#define AUX_CMD_NATIVE_READ 0x9

/* Number of AUX sync pulses (preamble).  Intel uses 31 (matches GOP value in PORT_AUX_CTL). */
#define AUX_SYNC_PULSES 31

/*
 * Fallback software timeout for the SEND_BUSY poll when the platform ops do
 * not set aux_transaction_timeout_us.  The hardware reply timer (1600 us on
 * PTL, 4000 us on TGL) starts only after the request has gone out, so a
 * no-reply transaction holds SEND_BUSY for a little longer than the timer
 * value.  Poll well past that, like i915 (10 ms), so a silent sink always
 * ends in the hardware TIMEOUT_ERROR path rather than being caught
 * mid-flight here; the poll returns as soon as SEND_BUSY clears, so this
 * costs nothing normally.
 */
#define AUX_TIMEOUT_US 10000

/* Timeout for AUX PHY power-up (should be <1 ms) */
#define AUX_POWER_TIMEOUT_US 2000

/* Number of DATA registers (each holds 4 bytes → 20 bytes max payload) */
#define AUX_DATA_REGS 5

/* Retry limits and sleep intervals for AUX sink-ready polling.
 * DP_SINK_AUX_RETRIES: number of attempts before giving up.
 * DP_D0_WAKE_SLEEP_MS: sleep between D0-wake DPCD_REV polls (1s total).
 * DP_LINK_READY_SLEEP_MS: sleep between full DPCD read retries (2s total).
 * DP_D3_HOLD_MS: fixed wait after writing D3 before writing D0.  300 ms
 *   gives the CDR/EQ circuitry sufficient time to complete its reset sequence
 *   from any initial state.  Do NOT poll AUX during this hold: sending AUX
 *   transactions while the monitor is resetting can interfere with its
 *   internal CDR state and cause per-lane lock failures on the next attempt.
 * DP_D0_MAIN_LINK_MS: hold-off after AUX confirms D0 before starting TPS1.
 *   The AUX transceiver comes up before the main-link CDR/EQ circuitry; if
 *   TPS1 is sent while the receiver is still initialising, only a subset of
 *   lanes lock and the sink soon goes completely silent (all 0x00 status).
 *   500 ms is necessary for monitors that report adj:cc cc (max VS+PE
 *   request) across all EQ tries after a fast rmmod/insmod cycle — a
 *   symptom that the inter-lane equalizer block has not finished its
 *   power-on sequence before TPS2 was first sent. */
#define DP_SINK_AUX_RETRIES 20
#define DP_D0_WAKE_SLEEP_MS 50
#define DP_LINK_READY_SLEEP_MS 100
#define DP_D3_HOLD_MS 300
#define DP_D0_MAIN_LINK_MS 500

/*
 * DP_SINK_SYNC_TIMEOUT_MS / DP_SINK_SYNC_POLL_MS
 *
 * After training succeeds (CR_DONE, CH_EQ_DONE, SYMBOL_LOCKED and
 * INTERLANE_ALIGN_DONE all asserted in DPCD 0x202-0x204) the code does a
 * one-shot read of SINK_STATUS (DPCD 0x205) for diagnostic logging only.
 * The meaningful timed wait happens in display_init.c after TRANS_CONF is
 * enabled, where the transcoder is actively driving DP video timing and the
 * monitor's main-stream receiver can actually lock.  Polling before pipe
 * enable is pointless — the monitor has no sync to lock to.
 */
#define DP_SINK_SYNC_TIMEOUT_MS 0
#define DP_SINK_SYNC_POLL_MS 5

/**
 * aux_pack - Pack up to 4 bytes from buf into a 32-bit DATA register word
 * Bytes are packed big-endian in the register: buf[0] → bits[31:24].
 */
static u32 aux_pack(const u8 *buf, int remaining)
{
	u32 v = 0;
	int i = 0;

	for (i = 0; i < 4 && i < remaining; i++) {
		v |= (u32)buf[i] << (24 - i * 8);
	}
	return v;
}

/**
 * dp_aux_xfer - Execute one AUX channel transaction
 * @port:       DDI port number
 * @protocol:   Protocol type (DP_AUX_PROTOCOL_NATIVE or DP_AUX_PROTOCOL_I2C)
 * @send:       Request header + payload bytes to send
 * @send_bytes: Number of bytes in @send (header + write-data for writes;
 *              header only (4 bytes) for reads)
 * @recv:       Buffer for reply bytes (may be NULL for writes)
 * @recv_size:  Maximum bytes to store in @recv
 *
 * Executes the four-step hardware sequence:
 *   1. Pack @send into DATA registers (big-endian, word-aligned)
 *   2. Write CTL with MSG_SIZE, platform timeout, and SEND_BUSY
 *   3. Poll DONE bit (timeout AUX_TIMEOUT_US)
 *   4. Clear sticky bits; read reply from DATA registers
 *
 * Returns number of bytes copied into @recv on success (native: payload bytes only;
 * I2C: reply-code byte + payload), negative errno on error.
 */
int dp_aux_xfer(struct iegd_device *iegd_dev, u8 port, enum dp_aux_protocol protocol, const u8 *send, int send_bytes,
				u8 *recv, int recv_size)
{
	const struct iegd_display_dp_ops *dp_ops =
		iegd_dev && iegd_dev->platform_desc ? iegd_dev->platform_desc->display_dp_ops : NULL;
	u32 ctl_reg = 0;
	u32 data0_reg = 0;
	u32 ctl = 0;
	u32 status = 0;
	int i = 0;
	int recv_bytes = 0;
	int ret = 0;

	if (!dp_ops || !dp_ops->aux_get_regs || !dp_ops->aux_transaction_control || !dp_ops->aux_data_stride) {
		return -EOPNOTSUPP;
	}
	ret = dp_ops->aux_get_regs(iegd_dev, port, &ctl_reg, &data0_reg);
	if (ret) {
		return ret;
	}
	if (send_bytes > 20 || recv_size > 20) {
		return -E2BIG;
	}

	/* Wait for any ongoing transaction to finish (3 × 1 ms) */
	for (i = 0; i < 3; i++) {
		hal_read_reg(ctl_reg, &ctl);
		if (!(ctl & PORT_AUX_CTL_SEND_BUSY)) {
			break;
		}
		oal_udelay(1000);
	}
	if (ctl & PORT_AUX_CTL_SEND_BUSY) {
		ERR("iegd: AUX DDI-%c busy before transaction\n", 'A' + port);
		return -EBUSY;
	}

	/* Pack send buffer into DATA registers */
	for (i = 0; i < send_bytes; i += 4) {
		hal_write_reg(data0_reg + ((i >> 2) * dp_ops->aux_data_stride), aux_pack(send + i, send_bytes - i));
	}

	/* Issue the transaction */
	ctl = PORT_AUX_CTL_SEND_BUSY | PORT_AUX_CTL_DONE | PORT_AUX_CTL_TIMEOUT_ERROR | PORT_AUX_CTL_RECEIVE_ERROR |
		  PORT_AUX_CTL_MSG_SIZE(send_bytes) | dp_ops->aux_transaction_control(port);
	hal_write_reg(ctl_reg, ctl);

	/* Poll for DONE (SEND_BUSY clears when hardware finishes) */
	ret =
		hal_wait_us(ctl_reg, PORT_AUX_CTL_SEND_BUSY, 0,
					dp_ops->aux_transaction_timeout_us ? dp_ops->aux_transaction_timeout_us : AUX_TIMEOUT_US, &status);
	if (ret) {
		ERR("iegd: AUX DDI-%c transaction timeout (CTL=0x%x)\n", 'A' + port, status);
		return -ETIMEDOUT;
	}

	/* Clear sticky status bits */
	hal_write_reg(ctl_reg, PORT_AUX_CTL_DONE | PORT_AUX_CTL_TIMEOUT_ERROR | PORT_AUX_CTL_RECEIVE_ERROR |
							   dp_ops->aux_transaction_control(port));

	if (status & PORT_AUX_CTL_TIMEOUT_ERROR) {
		/* Normal when sink is not connected, avoid log spam */
		return -ETIMEDOUT;
	}
	if (status & PORT_AUX_CTL_RECEIVE_ERROR) {
		ERR("iegd: AUX DDI-%c receive error (CTL=0x%x)\n", 'A' + port, status);
		return -EIO;
	}
	if (!(status & PORT_AUX_CTL_DONE)) {
		ERR("iegd: AUX DDI-%c not done (CTL=0x%x)\n", 'A' + port, status);
		return -EIO;
	}

	/* How many reply bytes did the sink send back? */
	recv_bytes = (int)REG_FIELD_GET(PORT_AUX_CTL_MSG_SIZE_MASK, status);
	if (recv_bytes == 0 || recv_bytes > 20) {
		return -EIO;
	}

	/*
	 * Read the first DATA word — it holds the AUX reply code in bits[31:24]
	 * and up to three payload bytes in bits[23:0].
	 * Reply code (DP spec §2.7.7.1): high nibble:
	 *   0x0_ = native ACK   0x1_ = native NACK   0x2_ = DEFER
	 */
	u32 words[5];
	u8 reply_code = 0;
	int needed_words = 0;

	hal_read_reg(data0_reg, &words[0]);
	reply_code = (u8)(words[0] >> 24);

	/* Read remaining DATA words as needed */
	needed_words = (recv_bytes + 3) / 4;
	for (i = 1; i < needed_words && i < AUX_DATA_REGS; i++) {
		hal_read_reg(data0_reg + (i * dp_ops->aux_data_stride), &words[i]);
	}

	if (protocol == DP_AUX_PROTOCOL_NATIVE) {
		/* Native AUX: Check reply code, return payload only */
		int payload_bytes = 0;

		if ((reply_code & 0xf0) == 0x20) {
			return -EAGAIN; /* DEFER — transient, caller should retry */
		}
		if ((reply_code & 0xf0) != 0x00) {
			ERR("iegd: AUX DDI-%c native NACK (reply=0x%02x)\n", 'A' + port, reply_code);
			return -EIO;
		}

		/* ACK — extract payload (skip reply code byte) */
		payload_bytes = recv_bytes - 1;
		if (payload_bytes <= 0 || !recv) {
			return 0;
		}
		if (payload_bytes > recv_size) {
			payload_bytes = recv_size;
		}

		/* Unpack: skip byte 0 (reply code), copy bytes 1..recv_bytes-1 → recv[0..n-1] */
		for (i = 0; i < payload_bytes; i++) {
			int byte_pos = i + 1; /* index in received stream */
			int word_idx = byte_pos >> 2;
			int byte_off = byte_pos & 3;

			recv[i] = (words[word_idx] >> (24 - byte_off * 8)) & 0xff;
		}
		return payload_bytes;
	} else {
		/* I2C-over-AUX: Return full reply including reply code byte */
		int bytes_to_copy = (recv_bytes < recv_size) ? recv_bytes : recv_size;

		if (!recv || bytes_to_copy <= 0) {
			return bytes_to_copy;
		}

		/* Unpack all bytes including reply code (byte 0) */
		for (i = 0; i < bytes_to_copy; i++) {
			int word_idx = i >> 2;
			int byte_off = i & 3;

			recv[i] = (words[word_idx] >> (24 - byte_off * 8)) & 0xff;
		}
		return bytes_to_copy;
	}
}

/**
 * dp_aux_init - Initialize AUX channel for a port
 * @port: DDI port number
 *
 * Return: 0 on success, negative on failure
 */
int dp_aux_init(struct iegd_device *iegd_dev, u8 port)
{
	const struct iegd_display_dp_ops *dp_ops =
		iegd_dev && iegd_dev->platform_desc ? iegd_dev->platform_desc->display_dp_ops : NULL;
	u32 ctl_reg = 0;
	u32 data0_reg = 0;
	u32 ctl = 0;
	int ret = 0;

	if (!dp_ops || !dp_ops->aux_get_regs || !dp_ops->aux_init) {
		return -EOPNOTSUPP;
	}
	ret = dp_ops->aux_get_regs(iegd_dev, port, &ctl_reg, &data0_reg);
	if (ret) {
		return ret;
	}
	ret = dp_ops->aux_init(iegd_dev, port);
	if (ret) {
		return ret;
	}
	hal_read_reg(ctl_reg, &ctl);
	INFO("iegd: AUX channel initialised for DDI-%c (CTL=0x%08x)\n", 'A' + port, ctl);
	return 0;
}

void dp_aux_fini(struct iegd_device *iegd_dev, u8 port)
{
	const struct iegd_display_dp_ops *dp_ops =
		iegd_dev && iegd_dev->platform_desc ? iegd_dev->platform_desc->display_dp_ops : NULL;

	if (dp_ops && dp_ops->aux_fini) {
		dp_ops->aux_fini(iegd_dev, port);
	}
}

/**
 * dp_aux_read - Read bytes from a DPCD address via native AUX
 * @port:   DDI port number
 * @addr:   20-bit DPCD address
 * @buffer: Destination buffer
 * @size:   Number of bytes to read (max 16 per DP spec §2.7.7.1.2)
 *
 * Return: Number of bytes read on success, negative errno on failure.
 */
int dp_aux_read(struct iegd_device *iegd_dev, u8 port, u32 addr, u8 *buffer, size_t size)
{
	u8 hdr[4];
	int ret = 0;

	if (!buffer || size == 0 || size > 16) {
		return -EINVAL;
	}

	hdr[0] = (AUX_CMD_NATIVE_READ << 4) | ((addr >> 16) & 0x0f);
	hdr[1] = (addr >> 8) & 0xff;
	hdr[2] = addr & 0xff;
	hdr[3] = (u8)(size - 1); /* LEN-1 per DP spec */

	for (ret = 0; ret < 7; ret++) {
		int n = dp_aux_xfer(iegd_dev, port, DP_AUX_PROTOCOL_NATIVE, hdr, 4, buffer, (int)size);
		if (n >= 0) {
			return n;
		}
		if (n == -ETIMEDOUT) {
			return n; /* sink not present, no point retrying */
		}
		/* -EAGAIN = DEFER, -EIO = NACK or hw error: both retry with back-off */
		oal_udelay(400);
	}
	return -EIO;
}

/**
 * dp_aux_write - Write bytes to a DPCD address via native AUX
 * @port:   DDI port number
 * @addr:   20-bit DPCD address
 * @buffer: Source data
 * @size:   Number of bytes to write (max 16)
 *
 * Return: Number of bytes written on success, negative errno on failure.
 */
int dp_aux_write(struct iegd_device *iegd_dev, u8 port, u32 addr, const u8 *buffer, size_t size)
{
	u8 pkt[20]; /* 4-byte header + up to 16 data bytes */
	int n = 0;

	if (!buffer || size == 0 || size > 16) {
		return -EINVAL;
	}

	pkt[0] = (AUX_CMD_NATIVE_WRITE << 4) | ((addr >> 16) & 0x0f);
	pkt[1] = (addr >> 8) & 0xff;
	pkt[2] = addr & 0xff;
	pkt[3] = (u8)(size - 1);
	memcpy(pkt + 4, buffer, size);

	for (n = 0; n < 7; n++) {
		int r = dp_aux_xfer(iegd_dev, port, DP_AUX_PROTOCOL_NATIVE, pkt, (int)(4 + size), NULL, 0);
		if (r >= 0) {
			return (int)size;
		}
		if (r == -ETIMEDOUT) {
			return r;
		}
		/* -EAGAIN = DEFER, -EIO = error: retry with back-off */
		oal_udelay(400);
	}
	return -EIO;
}

/**
 * dp_read_dpcd - Read DPCD capability bytes 0x000–0x00D
 * @port: DDI port number
 * @dpcd: Buffer (at least 14 bytes) for the result
 *
 * Reads the mandatory DPCD receiver capability field:
 *   0x000: DPCD revision
 *   0x001: max link rate
 *   0x002: max lane count + enhanced-framing flag
 *   0x003: max downspread
 *   0x004–0x00D: optional / reserved on DP 1.1
 *
 * Return: 0 on success, negative errno on failure.
 */
int dp_read_dpcd(struct iegd_device *iegd_dev, u8 port, u8 *dpcd)
{
	int ret = 0;

	ret = dp_aux_read(iegd_dev, port, 0x000, dpcd, 14);
	if (ret != 14) {
		ERR("iegd: DPCD read failed on DDI-%c: got %d bytes (expected 14)\n", 'A' + port, ret);
		return ret < 0 ? ret : -EIO;
	}

	INFO("iegd: DPCD DDI-%c: rev=0x%02x max_rate=0x%02x max_lanes=0x%02x\n", 'A' + port, dpcd[0], dpcd[1], dpcd[2]);
	return 0;
}

/**
 * dp_log_sink_diag - One-shot DPCD diagnostic snapshot
 * @port: DDI port number
 * @tag:  Short label included in the log line so multiple call sites can
 *        be distinguished in dmesg (e.g. "post-train", "pre-D3").
 *
 * Reads the DPCD bytes that report sink-side panel/link readiness:
 *   0x200 SINK_COUNT          - panel count; ticks as sink comes online
 *   0x201 DEVICE_SERVICE_IRQ  - sink-asserted IRQ vector
 *   0x202 LANE0_1_STATUS      - per-lane CR/EQ/SYM-locked
 *   0x203 LANE2_3_STATUS
 *   0x204 LANE_ALIGN_STATUS   - bit 0 = INTERLANE_ALIGN_DONE
 *   0x205 SINK_STATUS         - bit 0 = RX_PORT0_STATUS (receive port active)
 *
 * Read-only.  Best-effort: any individual AUX read failure is rendered as
 * "??" so the snapshot still prints whatever bytes did read.
 */
void dp_log_sink_diag(struct iegd_device *iegd_dev, u8 port, const char *tag)
{
	u8 buf[6] = {0};
	int nread = 0;
	u8 b200 = 0, b201 = 0, b202 = 0, b203 = 0, b204 = 0, b205 = 0;
	char s200[4], s201[4], s202[4], s203[4], s204[4], s205[4];

	/* Read 0x200–0x205 in a single 6-byte AUX transaction */
	nread = dp_aux_read(iegd_dev, port, 0x200, buf, 6);

	b200 = buf[0];
	b201 = buf[1];
	b202 = buf[2];
	b203 = buf[3];
	b204 = buf[4];
	b205 = buf[5];

#define _FMT(buf, ok, val)                                                                                             \
	do {                                                                                                               \
		if ((ok) >= 1)                                                                                                 \
			snprintf((buf), sizeof(buf), "%02x", (val));                                                               \
		else                                                                                                           \
			snprintf((buf), sizeof(buf), "??");                                                                        \
	} while (0)

/* nread == 6 means all bytes arrived; any short read marks remaining as ?? */
#define _OK(idx) (nread > (idx) ? 1 : 0)
	_FMT(s200, _OK(0), b200);
	_FMT(s201, _OK(1), b201);
	_FMT(s202, _OK(2), b202);
	_FMT(s203, _OK(3), b203);
	_FMT(s204, _OK(4), b204);
	_FMT(s205, _OK(5), b205);
#undef _FMT
#undef _OK

	DBG("iegd: DDI-%c sink diag [%s]: SINK_COUNT=%s IRQ=%s LANE01=%s LANE23=%s ALIGN=%s SINK_STATUS=%s\n", 'A' + port,
		tag, s200, s201, s202, s203, s204, s205);
}

/*
 * DPCD address constants (DP spec Table 2-68)
 */
#define DPCD_REV 0x000
#define DPCD_MAX_LINK_RATE 0x001
#define DPCD_MAX_LANE_COUNT 0x002	   /* bits[4:0]=lanes; bit7=ENHANCED_FRAME_CAP */
#define DPCD_ENHANCED_FRAME_CAP BIT(7) /* DPCD 0x002 bit 7: sink supports enhanced framing */
/**
 * dp_wait_sink_port0_in_sync - Poll DPCD 0x205 bit 0 until sink main-stream receiver locks
 * @port:       DDI port number
 * @timeout_ms: Max time to poll before giving up
 *
 * Waits for SINK_STATUS (DPCD 0x205) bit 0 (PORT_0_IN_SYNC, VESA DP spec
 * Table 2-68) to be SET, indicating the sink's main-stream receiver has locked
 * to the recovered symbol clock.  Polls every DP_SINK_SYNC_POLL_MS ms.
 *
 * Return: 0 if bit 0 is set (in sync); -ETIMEDOUT if bit 0 stays clear or
 *         AUX is unresponsive for timeout_ms.
 */
int dp_wait_sink_port0_in_sync(struct iegd_device *iegd_dev, u8 port, unsigned int timeout_ms)
{
	unsigned int elapsed = 0;
	u8 status = 0;

	/*
	 * DPCD 0x205 bit 0 = PORT_0_IN_SYNC (VESA DP spec Table 2-68):
	 *   1 = sink port 0 is synchronised to the recovered symbol clock (good)
	 *   0 = not synchronised
	 *
	 * We wait for bit 0 to be SET (1) — that is the in-sync / ready state.
	 * timeout_ms = 0 gives a single one-shot read for diagnostic logging.
	 */
	for (;;) {
		if (dp_aux_read(iegd_dev, port, 0x205, &status, 1) == 1) {
			if (status & BIT(0)) {
				return 0;
			}
		}
		if (elapsed >= timeout_ms) {
			break;
		}
		oal_msleep(DP_SINK_SYNC_POLL_MS);
		elapsed += DP_SINK_SYNC_POLL_MS;
	}
	DBG("iegd: DDI-%c SINK_STATUS bit 0 never observed set after %u ms (0x%02x) — sink not in sync\n", 'A' + port,
		timeout_ms, status);
	return -ETIMEDOUT;
}

#define DPCD_LINK_BW_SET 0x100	  /* link bandwidth set: BW code byte */
#define DPCD_LANE_COUNT_SET 0x101 /* bits[4:0]=lanes; bit7=ENHANCED_FRAME_EN */
#define DPCD_LANE0_1_STATUS 0x202 /* per-lane CR_DONE/CH_EQ/SYMBOL_LOCKED bits */
#define DPCD_LANE2_3_STATUS 0x203
#define DPCD_LANE_ALIGN_STATUS 0x204	/* INTERLANE_ALIGN_DONE in bit 0 */
#define DPCD_TRAINING_PATTERN_SET 0x102 /* bits[1:0]: 0=off,1=TPS1,2=TPS2,3=TPS3 */
#define DPCD_TRAINING_LANE0_SET 0x103	/* VS[1:0] | PE[1:0]<<3 per lane */
#define DPCD_SCRAMBLING_DISABLE BIT(5)	/* set alongside TPS1/TPS2 per DP spec */

/* Lane status bitmasks (bits repeat per-lane in 0x202/0x203) */
#define DP_LANE_CR_DONE BIT(0)
#define DP_LANE_CHANNEL_EQ_DONE BIT(1)
#define DP_LANE_SYMBOL_LOCKED BIT(2)
#define DP_LANE_STATUS_BITS 0x07
#define DP_ALIGN_STATUS_INTERLANE_ALIGN_DONE BIT(0)

/* DPCD link rate encoding → kHz */
static u32 dpcd_rate_to_khz(u8 rate_byte)
{
	switch (rate_byte) {
	case 0x06:
		return 162000; /* 1.62 Gbps RBR */
	case 0x0a:
		return 270000; /* 2.7 Gbps HBR */
	case 0x14:
		return 540000; /* 5.4 Gbps HBR2 */
	case 0x1e:
		return 810000; /* 8.1 Gbps HBR3 */
	default:
		return 270000; /* safe fallback */
	}
}

/**
 * dp_get_max_link_rate_cached - Derive max link rate from an already-read DPCD byte
 * @rate_byte: DPCD 0x001 byte value
 * @max_rate:  Output — max link rate in kHz, capped at HBR2 (5.4 Gbps)
 *
 * Pure helper — no AUX traffic.  Use when the DPCD has already been read
 * (e.g. from dp_read_dpcd into a 14-byte buffer) to avoid duplicating the
 * AUX transaction and risking a different result.
 */
void dp_get_max_link_rate_cached(u8 rate_byte, u32 *max_rate)
{
	*max_rate = dpcd_rate_to_khz(rate_byte);
	/* The PHYs support RBR, HBR and HBR2 (C20: HBR only, clamped by the
	 * caller); HBR3 is not supported, so cap at HBR2. */
	if (*max_rate > DP_LINK_RATE_5400) {
		*max_rate = DP_LINK_RATE_5400;
	}
}

/**
 * dp_min_link_rate_khz - Minimum per-lane link rate that can carry a mode
 * @pxl_clk_khz: Pixel clock in kHz
 * @lane_count: Number of active lanes (1, 2 or 4)
 *
 * Assumes 24 bpp and 8b/10b encoding (one 8-bit byte per symbol per lane):
 * ceil(pxl_clk * 24 / (8 * lane_count)).
 *
 * Return: Minimum link rate in kHz, or U32_MAX if lane_count is 0 (no rate
 * can carry the mode).
 */
static u32 dp_min_link_rate_khz(u32 pxl_clk_khz, u8 lane_count)
{
	if (lane_count == 0) {
		return U32_MAX;
	}
	return DIV_ROUND_UP(pxl_clk_khz * 24u, 8u * lane_count);
}

/**
 * dp_get_max_lane_count_cached - Derive lane count from an already-read DPCD byte
 * @lane_byte:          DPCD 0x002 byte value
 * @max_lanes:          Output — 1, 2, or 4
 * @enhanced_frame_cap: Output — true if bit 7 set
 *
 * Pure helper — no AUX traffic.  See dp_get_max_link_rate_cached().
 */
void dp_get_max_lane_count_cached(u8 lane_byte, u8 *max_lanes, bool *enhanced_frame_cap)
{
	*max_lanes = lane_byte & 0x1f; /* bits[4:0] */
	/* Clamp to legal values */
	if (*max_lanes >= 4) {
		*max_lanes = DP_LANE_COUNT_4;
	} else if (*max_lanes >= 2) {
		*max_lanes = DP_LANE_COUNT_2;
	} else {
		*max_lanes = DP_LANE_COUNT_1;
	}

	*enhanced_frame_cap = !!(lane_byte & DPCD_ENHANCED_FRAME_CAP);
}

/**
 * dp_configure_link - Write VS/PE levels to the DP sink via DPCD
 * @config: Current link configuration
 *
 * Writes TRAINING_LANE0_SET..3 but does NOT call phy_dp_set_signal_levels.
 * PHY drive-strength is managed separately: the caller is responsible for
 * programming VDROVRD when needed (EQ phase only — CR uses the PHY default).
 */
static u8 dp_get_lane_set(const struct dp_link_config *config)
{
	u8 lane_set = 0;

	lane_set = (config->voltage_swing & 0x3) | ((config->pre_emphasis & 0x3) << 3);
	if (config->voltage_swing >= 3) {
		lane_set |= BIT(2); /* MAX_SWING_REACHED */
	}
	if (config->pre_emphasis >= 3) {
		lane_set |= BIT(5); /* MAX_PRE_EMPH_REACHED */
	}
	return lane_set;
}

int dp_configure_link(struct iegd_device *iegd_dev, const struct dp_link_config *config)
{
	/*
	 * Write the same VS/PE level to all active lanes via DPCD 0x103...
	 * Each byte: bits[1:0]=VS_level, bit 2=MAX_SWING_REACHED,
	 *            bits[4:3]=PE_level, bit 5=MAX_PRE_EMPH_REACHED.
	 */
	u8 buf[4];
	u8 lane_set = dp_get_lane_set(config);
	int i = 0;
	int ret = 0;

	for (i = 0; i < config->lane_count; i++) {
		buf[i] = lane_set;
	}

	INFO("iegd: Configuring DP link: port=%u, rate=%u kHz, lanes=%u, VS=%u, PE=%u\n", config->port, config->link_rate,
		 config->lane_count, config->voltage_swing, config->pre_emphasis);

	ret = dp_aux_write(iegd_dev, config->port, DPCD_TRAINING_LANE0_SET, buf, config->lane_count);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static int dp_set_training_pattern_and_lane_set(struct iegd_device *iegd_dev, const struct dp_link_config *config,
												u8 pattern)
{
	u8 buf[5];
	u8 lane_set = dp_get_lane_set(config);
	int size = config->lane_count + 1;
	int ret = 0;
	int i = 0;

	if (config->lane_count == 0 || config->lane_count > 4) {
		return -EINVAL;
	}

	buf[0] = pattern;
	for (i = 0; i < config->lane_count; i++) {
		buf[i + 1] = lane_set;
	}

	INFO("iegd: Setting DP training pattern %u and lane settings on DDI-%c\n", pattern & 0x3, 'A' + config->port);
	ret = dp_aux_write(iegd_dev, config->port, DPCD_TRAINING_PATTERN_SET, buf, size);
	if (ret != size) {
		return ret < 0 ? ret : -EIO;
	}

	return 0;
}

/**
 * dp_set_training_pattern - Set DP training pattern
 * @port: DDI port number
 * @pattern: Training pattern (0=none, 1=TPS1, 2=TPS2, 3=TPS3, 4=TPS4)
 *
 * Return: 0 on success, negative on failure
 */
int dp_set_training_pattern(struct iegd_device *iegd_dev, u8 port, u8 pattern)
{
	/*
	 * Write the full pattern byte to DPCD 0x102 (Training_Pattern_Set).
	 * Callers are responsible for OR-ing in DPCD_SCRAMBLING_DISABLE (bit 5)
	 * for TPS1/TPS2 as required by the DP spec.
	 */
	INFO("iegd: Setting DP training pattern %u on DDI-%c\n", pattern & 0x3, 'A' + port);
	{
		int ret = dp_aux_write(iegd_dev, port, DPCD_TRAINING_PATTERN_SET, &pattern, 1);

		if (ret == 1) {
			return 0;
		}
		return ret < 0 ? ret : -EIO;
	}
}

/**
 * dp_get_link_status - Read link status from sink
 * @port: DDI port number
 * @link_status: Buffer for link status (at least 6 bytes)
 *
 * Return: 0 on success, negative on failure
 */
int dp_get_link_status(struct iegd_device *iegd_dev, u8 port, u8 *link_status)
{
	/* DPCD 0x202–0x207: 6 bytes of per-lane status + alignment */
	int ret = dp_aux_read(iegd_dev, port, DPCD_LANE0_1_STATUS, link_status, 6);

	if (ret != 6) {
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

/**
 * dp_check_clock_recovery - Check if clock recovery is achieved
 * @link_status: Link status data from dp_get_link_status
 * @lane_count: Number of active lanes
 *
 * Return: true if clock recovery OK on all lanes, false otherwise
 */
bool dp_check_clock_recovery(const u8 *link_status, u8 lane_count)
{
	/*
	 * CR_DONE is bit 0 in each 4-bit lane-status nibble.
	 * Lane 0 is bits[3:0] of link_status[0], lane 1 is bits[7:4],
	 * lane 2 is bits[3:0] of link_status[1], lane 3 is bits[7:4].
	 */
	int lane = 0;

	for (lane = 0; lane < lane_count; lane++) {
		u8 byte = link_status[lane >> 1];
		u8 nibble = (lane & 1) ? (byte >> 4) : (byte & 0xf);

		if (!(nibble & DP_LANE_CR_DONE)) {
			return false;
		}
	}
	return true;
}

/**
 * dp_check_channel_eq - Check if channel equalization is achieved
 * @link_status: Link status data from dp_get_link_status
 * @lane_count: Number of active lanes
 *
 * Return: true if channel EQ OK on all lanes, false otherwise
 */
bool dp_check_channel_eq(const u8 *link_status, u8 lane_count)
{
	/*
	 * All lanes must have CR_DONE + CHANNEL_EQ_DONE + SYMBOL_LOCKED
	 * in their nibble, and link_status[2] bit 0 must be INTERLANE_ALIGN_DONE.
	 */
	const u8 lane_mask = DP_LANE_CR_DONE | DP_LANE_CHANNEL_EQ_DONE | DP_LANE_SYMBOL_LOCKED;
	int lane = 0;

	if (!(link_status[2] & DP_ALIGN_STATUS_INTERLANE_ALIGN_DONE)) {
		return false;
	}

	for (lane = 0; lane < lane_count; lane++) {
		u8 byte = link_status[lane >> 1];
		u8 nibble = (lane & 1) ? (byte >> 4) : (byte & 0xf);

		if ((nibble & lane_mask) != lane_mask) {
			return false;
		}
	}
	return true;
}

/**
 * dp_adjust_link_config - Adjust link config based on training feedback
 * @config: Link configuration to adjust
 * @link_status: Link status from sink (6 bytes, 0x202-0x207)
 *
 * Reads DPCD 0x206-0x207 (ADJUST_REQUEST_LANE0..3) from link_status[4:5]
 * and updates config->voltage_swing / pre_emphasis to the maximum requested
 * level across all active lanes, subject to DP spec limits.
 *
 * Return: 0 on success, negative on failure
 */
int dp_adjust_link_config(struct dp_link_config *config, const u8 *link_status)
{
	/*
	 * DPCD 0x206 (link_status[4]) = ADJUST_REQUEST_LANE0_1:
	 *   bits[1:0] = VS_LANE0, bits[3:2] = PE_LANE0
	 *   bits[5:4] = VS_LANE1, bits[7:6] = PE_LANE1
	 * DPCD 0x207 (link_status[5]) = ADJUST_REQUEST_LANE2_3:
	 *   bits[1:0] = VS_LANE2, bits[3:2] = PE_LANE2
	 *   bits[5:4] = VS_LANE3, bits[7:6] = PE_LANE3
	 */
	static const u8 vs_shift[4] = {0, 4, 0, 4};
	static const u8 pe_shift[4] = {2, 6, 2, 6};
	u8 adj[2] = {link_status[4], link_status[5]};
	int lane = 0;
	u8 max_vs = 0;
	u8 max_pe = 0;

	for (lane = 0; lane < config->lane_count && lane < 4; lane++) {
		u8 a = adj[lane / 2];
		u8 vs = (a >> vs_shift[lane]) & 0x3;
		u8 pe = (a >> pe_shift[lane]) & 0x3;

		if (vs > max_vs) {
			max_vs = vs;
		}
		if (pe > max_pe) {
			max_pe = pe;
		}
	}

	/*
	 * DP spec says VS=3 → PE=0, but some sinks request VS=3/PE=1 anyway.
	 * Honor PE=1 at VS=3 (we have a dedicated SNPS PHY preset for it); cap
	 * at PE=1 since there is no higher entry.  For VS<3 enforce VS+PE ≤ 3.
	 */
	if (max_vs >= 3) {
		max_vs = 3;
		if (max_pe > 1) {
			max_pe = 1;
		}
	} else if (max_vs + max_pe > 3) {
		max_pe = 3 - max_vs;
	}

	if (config->voltage_swing != max_vs || config->pre_emphasis != max_pe) {
		INFO("iegd: DDI-%c adjust: VS %u→%u PE %u→%u\n", 'A' + config->port, config->voltage_swing, max_vs,
			 config->pre_emphasis, max_pe);
	}

	config->voltage_swing = max_vs;
	config->pre_emphasis = max_pe;
	return 0;
}

/**
 * dp_set_tp_ctl - Set the DP_TP_CTL link training pattern field
 * @config:  Link config (uses config->pipe for the transcoder address,
 *           config->enhanced_frame for conditional ENHANCED_FRAME_EN)
 * @pattern: One of DP_TP_CTL_TPS1/TPS2/IDLE/NORMAL, optionally OR'd with
 *           DP_TP_CTL_SCRAMBLE_DISABLE during active training phases.
 *
 * Sets ENABLE unconditionally. Sets ENHANCED_FRAME_EN only when the sink
 * advertised ENHANCED_FRAME_CAP in DPCD 0x002 bit 7 — forcing it on for
 * sinks that don't support it can break link training.
 */
static void dp_set_tp_ctl(const struct dp_link_config *config, u32 pattern)
{
	u32 reg = TRANS_OFFSET(config->pipe) + DP_TP_CTL;
	u32 val = 0;
	u32 readback = 0;

	hal_read_reg(reg, &val);
	val &= ~(DP_TP_CTL_LINK_TRAIN_MASK | DP_TP_CTL_SCRAMBLE_DISABLE | DP_TP_CTL_ENHANCED_FRAME_EN);
	/* Set ENABLE unconditionally; set ENHANCED_FRAME_EN only if the sink
	 * advertised ENHANCED_FRAME_CAP in DPCD 0x002 bit 7. Forcing it on for
	 * sinks that don't support it can break link training. */
	val |= pattern | DP_TP_CTL_ENABLE;
	if (config->enhanced_frame) {
		val |= DP_TP_CTL_ENHANCED_FRAME_EN;
	}
	hal_write_reg(reg, val);

	/* Read back to confirm write; also needed to flush the write to hardware */
	hal_read_reg(reg, &readback);
	INFO("iegd: DP_TP_CTL pipe %u: wrote 0x%08x, reads 0x%08x\n", config->pipe, val, readback);
}

/**
 * dp_link_training_clock_recovery - Perform clock recovery phase
 * @iegd_dev: Device context owning the PHY.
 * @config: Link configuration
 *
 * Return: DP_TRAINING_SUCCESS or error code
 */
enum dp_training_status dp_link_training_clock_recovery(struct iegd_device *iegd_dev, struct dp_link_config *config)
{
	u8 link_status[6];
	int tries = 0;

	INFO("iegd: Starting DP clock recovery training on DDI-%c\n", 'A' + config->port);

	/* Switch transcoder to TPS1.  DP_TP_CTL was already set to TPS1 before
	 * DDI enable (bspec step 6d); this call is idempotent for new loads and
	 * ensures correct state if CR is re-entered after a lane-count change.
	 */
	dp_set_tp_ctl(config, DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);

	{
		u8 phy_vs = 0xFF;
		u8 phy_pe = 0xFF; /* track last PHY-applied levels */
		int ret = 0;

		for (tries = 0; tries < 5; tries++) {
			ret = dp_set_training_pattern_and_lane_set(iegd_dev, config, 1 | DPCD_SCRAMBLING_DISABLE);
			if (ret) {
				ERR("iegd: DDI-%c TPS1/link settings write failed: %d\n", 'A' + config->port, ret);
				return DP_TRAINING_FAILED_AUX;
			}

			/* Per bspec Link Training Notes: apply PHY swing whenever
			 * VS or PE changes, during CR as well as EQ. */
			if (config->voltage_swing != phy_vs || config->pre_emphasis != phy_pe) {
				ret = phy_dp_set_signal_levels(iegd_dev, config->port, config->voltage_swing, config->pre_emphasis,
											   config->lane_count, config->link_rate);
				if (ret) {
					ERR("iegd: DDI-%c PHY signal levels failed: %d\n", 'A' + config->port, ret);
					return DP_TRAINING_FAILED_CR;
				}
				phy_vs = config->voltage_swing;
				phy_pe = config->pre_emphasis;
			}

			oal_udelay(4000); /* DP spec: ≥100µs; be generous for slow monitors */

			ret = dp_get_link_status(iegd_dev, config->port, link_status);
			if (ret) {
				ERR("iegd: DDI-%c link status read failed: %d\n", 'A' + config->port, ret);
				return DP_TRAINING_FAILED_AUX;
			}
			INFO("iegd: DDI-%c link_status: %02x %02x %02x (try %d)\n", 'A' + config->port, link_status[0],
				 link_status[1], link_status[2], tries);
			if (dp_check_clock_recovery(link_status, config->lane_count)) {
				INFO("iegd: Clock recovery successful\n");
				return DP_TRAINING_SUCCESS;
			}

			dp_adjust_link_config(config, link_status);
		}
	}

	/* Expected on a marginal link: the caller bounces the PHY and steps
	 * down the rate ladder, and reports an error only if that fails too. */
	IEGD_WARN("iegd: DDI-%c clock recovery failed at %u kHz x%u (VS=%u PE=%u)\n", 'A' + config->port, config->link_rate,
			  config->lane_count, config->voltage_swing, config->pre_emphasis);
	return DP_TRAINING_FAILED_CR;
}

/**
 * dp_link_training_channel_eq - Perform channel equalization phase
 * @iegd_dev: Device context owning the PHY.
 * @config: Link configuration
 *
 * Return: DP_TRAINING_SUCCESS or error code
 */
enum dp_training_status dp_link_training_channel_eq(struct iegd_device *iegd_dev, struct dp_link_config *config)
{
	u8 link_status[6];
	int tries = 0;
	u8 phy_vs = 0xFF;
	u8 phy_pe = 0xFF; /* track last PHY-applied levels */

	INFO("iegd: Starting DP channel equalization training on DDI-%c\n", 'A' + config->port);

	/* Switch transcoder to TPS2 (keep scrambling disabled) */
	dp_set_tp_ctl(config, DP_TP_CTL_TPS2 | DP_TP_CTL_SCRAMBLE_DISABLE);

	for (tries = 0; tries < 5; tries++) {
		int ret = 0;

		ret = dp_set_training_pattern_and_lane_set(iegd_dev, config, 2 | DPCD_SCRAMBLING_DISABLE);
		if (ret) {
			ERR("iegd: DDI-%c TPS2/link settings write failed: %d\n", 'A' + config->port, ret);
			return DP_TRAINING_FAILED_AUX;
		}

		/*
		 * Apply physical drive strength via VDROVRD only when VS or PE
		 * has changed (avoids ~28 PHY message bus writes per iteration).
		 * CR uses the PHY default level; EQ is where fine-tuning matters.
		 */
		if (config->voltage_swing != phy_vs || config->pre_emphasis != phy_pe) {
			int sig_ret = phy_dp_set_signal_levels(iegd_dev, config->port, config->voltage_swing, config->pre_emphasis,
												   config->lane_count, config->link_rate);
			if (sig_ret) {
				ERR("iegd: DDI-%c PHY signal levels failed: %d\n", 'A' + config->port, sig_ret);
				return DP_TRAINING_FAILED_EQ;
			}
			phy_vs = config->voltage_swing;
			phy_pe = config->pre_emphasis;
		}

		oal_udelay(4000); /* DP spec: ≥400µs; be generous for slow monitors */

		ret = dp_get_link_status(iegd_dev, config->port, link_status);
		if (ret) {
			ERR("iegd: DDI-%c link status read failed: %d\n", 'A' + config->port, ret);
			return DP_TRAINING_FAILED_AUX;
		}
		INFO("iegd: DDI-%c eq_status: %02x %02x %02x adj:%02x %02x (try %d)\n", 'A' + config->port, link_status[0],
			 link_status[1], link_status[2], link_status[4], link_status[5], tries);
		if (dp_check_channel_eq(link_status, config->lane_count)) {
			INFO("iegd: Channel equalization successful\n");
			return DP_TRAINING_SUCCESS;
		}

		dp_adjust_link_config(config, link_status);
	}

	IEGD_WARN("iegd: DDI-%c channel equalization failed at %u kHz x%u (VS=%u PE=%u)\n", 'A' + config->port,
			  config->link_rate, config->lane_count, config->voltage_swing, config->pre_emphasis);
	return DP_TRAINING_FAILED_EQ;
}

/**
 * dp_sink_set_power - Write DPCD SET_POWER (0x600) to the sink
 * @port: DDI port number
 * @mode: DPCD_SET_POWER_D0 or DPCD_SET_POWER_D3
 *
 * Mirrors upstream drm_dp_dpcd_set_power().  The write is best-effort:
 * up to 3 attempts with 1 ms between retries.  Returns 0 on success,
 * -EIO if the sink does not ACK within the retry budget.  Callers that
 * treat this as best-effort may ignore the return value.
 */
static int dp_sink_set_power(struct iegd_device *iegd_dev, u8 port, u8 mode)
{
	int i = 0;

	for (i = 0; i < 3; i++) {
		if (dp_aux_write(iegd_dev, port, DPCD_SET_POWER, &mode, 1) == 1) {
			return 0;
		}
		oal_udelay(1000);
	}
	return -EIO;
}

/**
 * dp_link_training - Perform full DP link training
 * @iegd_dev: Device context owning the PHY.
 * @config: Link configuration (updated with actual trained values)
 *
 * Return: DP_TRAINING_SUCCESS or error code
 */
enum dp_training_status dp_link_training(struct iegd_device *iegd_dev, struct dp_link_config *config)
{
	enum dp_training_status ret = DP_TRAINING_FAILED_AUX;
	u8 dpcd[16];

	INFO("iegd: Starting DP link training on DDI-%c\n", 'A' + config->port);

	/* Initialize AUX channel */
	if (dp_aux_init(iegd_dev, config->port) < 0) {
		ERR("iegd: Failed to initialize AUX channel\n");
		return DP_TRAINING_FAILED_AUX;
	}

	/*
	 * If the caller already has valid DPCD (dpcd_done=true) skip straight to
	 * link-bandwidth programming.  This is used after PHY reprogram or a rate
	 * fallback bounce, so we avoid a redundant 800 ms D3→D0 cycle while
	 * still sending fresh LINK_BW_SET / LANE_COUNT_SET to the sink.
	 */
	if (config->dpcd_done) {
		goto skip_dpcd_init;
	}

	/*
	 * Force a D3 → D0 power cycle on the DP sink BEFORE reading DPCD.
	 *
	 * Background: when GOP fails to bring up a 4K monitor at boot, the
	 * monitor is left in a half-asleep state where its AUX transceiver
	 * responds but its DPCD ROM has not been fully populated.  In that
	 * state the first DPCD read either times out outright or returns
	 * stale/downgraded capabilities (e.g. rev=0x11 max_rate=0x0a on a
	 * monitor that actually advertises rev=0x12 max_rate=0x14 = HBR2).
	 * Training "succeeds" on the wire at HBR1 but the monitor never
	 * displays video — the user sees the monitor go into backlight-off
	 * power-save because the receiver was never really locked.
	 *
	 * Sending D3 → D0 before any DPCD access triggers the sink's clean
	 * power-on sequence: CDR/EQ are reset, the DPCD ROM is republished,
	 * and the subsequent DPCD read reflects the monitor's true caps.
	 * This is what i915 does (see intel_dp_set_power() called from
	 * intel_dp_link_acquire() before intel_dp_get_dpcd()).
	 *
	 * Both AUX writes are best-effort: if the sink is too asleep to ack
	 * the D3 write, we continue to the D3 hold + D0 write anyway.  The
	 * DPCD retry loop below will catch any real AUX failure.
	 */
	{
		/* Step 1: put sink into standby (D3) — best-effort */
		if (dp_sink_set_power(iegd_dev, config->port, DPCD_SET_POWER_D3) != 0) {
			DBG("iegd: DDI-%c SET_POWER D3 did not ack — sink may already be asleep; continuing\n", 'A' + config->port);
		} else {
			DBG("iegd: DDI-%c sink SET_POWER D3 sent, waiting %u ms\n", 'A' + config->port, DP_D3_HOLD_MS);
		}
		oal_msleep(DP_D3_HOLD_MS); /* clean wait — no AUX during CDR reset */

		/* Step 2: wake sink to normal operation (D0) — best-effort */
		if (dp_sink_set_power(iegd_dev, config->port, DPCD_SET_POWER_D0) != 0) {
			DBG("iegd: DDI-%c SET_POWER D0 did not ack — proceeding to DPCD probe anyway\n", 'A' + config->port);
		}
		/*
		 * Wait for the sink to actually be ready after D0 wake.
		 * The DP spec allows the receiver up to 1 ms to be responsive
		 * (DPCD 0x000E TRAINING_AUX_RD_INTERVAL), but monitors that were
		 * mid-power-down when insmod ran can take much longer.  Poll the
		 * DPCD revision byte until it returns a non-zero value (indicating
		 * the AUX receiver is fully active) for up to 1 second.
		 */
		{
			int j = 0;
			u8 rev = 0;

			for (j = 0; j < DP_SINK_AUX_RETRIES; j++) {
				if (dp_aux_read(iegd_dev, config->port, DPCD_REV, &rev, 1) == 1 && rev != 0) {
					break;
				}
				oal_msleep(DP_D0_WAKE_SLEEP_MS);
			}
			if (rev == 0) {
				DBG("iegd: DDI-%c sink AUX still not ready after D0 wake — proceeding anyway\n", 'A' + config->port);
			}
		}
		/*
		 * The AUX transceiver (checked above) comes up before the main-link
		 * CDR/EQ circuitry.  After a fast rmmod/insmod cycle, AUX can be
		 * responsive within milliseconds while the main receiver still needs
		 * time to complete its power-on sequence.  Starting TPS1 too early
		 * results in partial lane lock followed by complete sink silence
		 * (all link-status bytes 0x00).  A fixed hold-off ensures the
		 * receiver is fully ready before any training pattern is sent.
		 */
		oal_msleep(DP_D0_MAIN_LINK_MS);
		INFO("iegd: DDI-%c sink SET_POWER D3→D0 cycle complete\n", 'A' + config->port);
	}

	/*
	 * Read DPCD to get sink capabilities, now that the sink has been
	 * woken to D0.  AUX is normally ready after the D0 sequence above,
	 * but we still retry for up to 2 seconds in case the sink is slow
	 * to publish its DPCD ROM.
	 *
	 * Always do a confirming re-read after a short settle delay and
	 * prefer the newer values if they advertise higher capability (later
	 * DPCD revision or faster max link rate).  Some monitors return
	 * downgraded caps (e.g. rev=0x11 max_rate=0x0a) on the first
	 * successful read while their DPCD ROM is still being populated,
	 * then publish their real caps (e.g. rev=0x12 max_rate=0x14) once
	 * fully initialised.  Gating the re-read on whether the first read
	 * required retries misses the case where the first read succeeded
	 * but returned stale values.
	 */
	{
		int i = 0;
		int dpcd_ok = 0;
		u8 dpcd2[16];

		for (i = 0; i < DP_SINK_AUX_RETRIES; i++) {
			if (dp_read_dpcd(iegd_dev, config->port, dpcd) >= 0) {
				dpcd_ok = 1;
				break;
			}
			DBG("iegd: DDI-%c AUX retry %d/%d (sink not ready yet)\n", 'A' + config->port, i + 1, DP_SINK_AUX_RETRIES);
			oal_msleep(DP_LINK_READY_SLEEP_MS);
		}
		if (!dpcd_ok) {
			ERR("iegd: Failed to read DPCD after retries\n");
			return DP_TRAINING_FAILED_AUX;
		}

		/* Confirming re-read: always take the higher-capability values */
		oal_msleep(DP_LINK_READY_SLEEP_MS);
		if (dp_read_dpcd(iegd_dev, config->port, dpcd2) >= 0) {
			if (dpcd2[0] > dpcd[0] || dpcd2[1] > dpcd[1] || (dpcd2[2] & 0x1f) > (dpcd[2] & 0x1f)) {
				DBG("iegd: DDI-%c DPCD post-wake upgrade: "
					"rev 0x%02x->0x%02x max_rate 0x%02x->0x%02x lanes 0x%02x->0x%02x\n",
					'A' + config->port, dpcd[0], dpcd2[0], dpcd[1], dpcd2[1], dpcd[2], dpcd2[2]);
				memcpy(dpcd, dpcd2, 14);
			} else if (dpcd2[0] != dpcd[0] || dpcd2[1] != dpcd[1] || dpcd2[2] != dpcd[2]) {
				DBG("iegd: DDI-%c DPCD re-read differs but not higher; keeping first read\n", 'A' + config->port);
			}
		}
	}

	/* Get maximum link capabilities.
	 *
	 * We pass the freshly-read DPCD buffer (which may already reflect the
	 * post-wake upgrade from the re-read above) so we don't redo the AUX
	 * transactions and risk reading values that differ from what we just
	 * trusted.  Both _cached helpers decode only the byte passed in;
	 * they do not issue AUX transactions.
	 */
	dp_get_max_link_rate_cached(dpcd[1], &config->link_rate);
	dp_get_max_lane_count_cached(dpcd[2], &config->lane_count, &config->enhanced_frame);

	/* C20 ports (Type-C) only support HBR on this platform; clamp down
	 * from any HBR2 capability the sink advertises. */
	if (iegd_port_is_c20(iegd_dev, config->port) && config->link_rate > DP_LINK_RATE_2700) {
		config->link_rate = DP_LINK_RATE_2700;
		DBG("iegd: DDI-%c C20 port — clamping link rate to HBR (%u kHz)\n", 'A' + config->port, DP_LINK_RATE_2700);
	}

	INFO("iegd: Link capabilities: %u kHz, %u lanes\n", config->link_rate, config->lane_count);

	/* Validate that the negotiated rate is one the PHY can handle.
	 * dp_get_max_link_rate_cached() only yields RBR, HBR or HBR2, and the
	 * C20 clamp above handles HBR2, so the only rate the PHY cannot drive
	 * at this point is RBR on a C20 port (Type-C on PTL-family), which has
	 * no RBR PLL table.  Fail early with a clear message rather than
	 * propagating a confusing PHY error.
	 */
	if (config->link_rate == DP_LINK_RATE_1620 && iegd_port_is_c20(iegd_dev, config->port)) {
		ERR("iegd: DDI-%c C20 port cannot drive RBR (%u kHz); sink offers no HBR\n", 'A' + config->port,
			config->link_rate);
		return DP_TRAINING_FAILED_CR;
	}

	/*
	 * If the PHY was programmed at a different rate than DPCD reports, fail
	 * immediately so the caller can reprogram the PHY and retry.
	 * Training with a mismatched symbol clock forces VS escalation to level 2
	 * (CDR can't lock at the correct rate) and may leave the C10 PHY analog
	 * state in a degraded condition that persists into the bounce retry.
	 * We set dpcd_done=true so the next call skips D3→D0 and re-read — the
	 * AUX channel is already up and config reflects the real sink caps.
	 * The caller detects the rate mismatch via dp_config.link_rate != phy_cfg.link_rate
	 * and reprograms the PHY before retrying; the specific fail code is not checked.
	 */
	if (config->phy_link_rate != 0 && config->link_rate != config->phy_link_rate) {
		INFO("iegd: DDI-%c PHY at %u kHz but DPCD reports %u kHz — reprogram PHY before training\n", 'A' + config->port,
			 config->phy_link_rate, config->link_rate);
		config->dpcd_done = true;
		return DP_TRAINING_FAILED_CR;
	}

skip_dpcd_init:
	/* Initialize training parameters (always, including on dpcd_done re-entry). */
	config->voltage_swing = 0;
	config->pre_emphasis = 0;

	/*
	 * Write LINK_BW_SET (0x100) and LANE_COUNT_SET (0x101) to the sink
	 * before starting any training phases.  The DP spec requires these to
	 * be set so the sink is working at the same link rate and lane count as
	 * the source.  Without them, the sink may retain stale values from a
	 * previous session (e.g., GOP), which can cause training to proceed at
	 * mismatched parameters.
	 */
	{
		/* BW code: 0x06=RBR 0x0A=HBR 0x14=HBR2 0x1E=HBR3 */
		u8 bw_code = 0;

		if (config->link_rate >= 810000) {
			bw_code = 0x1E;
		} else if (config->link_rate >= 540000) {
			bw_code = 0x14;
		} else if (config->link_rate >= 270000) {
			bw_code = 0x0A;
		} else {
			bw_code = 0x06;
		}
		u8 lane_bw[2];
		int aux_ret = 0;

		lane_bw[0] = bw_code;
		/* LANE_COUNT_SET: bits[4:0]=lanes, bit7=ENHANCED_FRAME_EN (only if sink cap set) */
		lane_bw[1] = (u8)(config->lane_count & 0x1F) | (config->enhanced_frame ? 0x80u : 0u);
		aux_ret = dp_aux_write(iegd_dev, config->port, DPCD_LINK_BW_SET, lane_bw, 2);
		if (aux_ret != 2) {
			ERR("iegd: DDI-%c LINK_BW_SET/LANE_COUNT_SET write failed: %d\n", 'A' + config->port, aux_ret);
			return DP_TRAINING_FAILED_AUX;
		}
	}

	/*
	 * Single-shot CR + EQ, matching i915/Xe's intel_dp_link_train_all_phys.
	 * Each helper already implements the standard intra-phase VS/PE
	 * escalation per DP spec.  We do NOT retry the whole CR+EQ sequence
	 * here at the same rate: if CR or EQ fails, return failure and let
	 * the caller perform a full PHY/DDI buffer bounce + retrain.  An
	 * in-place D3->D0 cycle does not reset the sink's analog front-end
	 * once it has wedged on bad symbols (observed on ACER B286HK after
	 * a NORMAL hand-over into an out-of-sync link); only dropping the
	 * source's differential signal via DDI_BUF_CTL recovers it.
	 */
	ret = dp_link_training_clock_recovery(iegd_dev, config);
	if (ret != DP_TRAINING_SUCCESS) {
		dp_set_training_pattern(iegd_dev, config->port, 0);
		/* Normalise DP_TP_CTL back to TPS1 so the source is in a
		 * consistent state regardless of which phase failed. */
		dp_set_tp_ctl(config, DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
		return ret;
	}
	ret = dp_link_training_channel_eq(iegd_dev, config);
	if (ret != DP_TRAINING_SUCCESS) {
		dp_set_training_pattern(iegd_dev, config->port, 0);
		/* EQ failure leaves DP_TP_CTL in TPS2; revert to TPS1. */
		dp_set_tp_ctl(config, DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
		return ret;
	}

	/* Spec step 6o-p: clear DPCD 0x102, IDLE until min_idles_sent, NORMAL */
	dp_set_training_pattern(iegd_dev, config->port, 0);
	dp_set_tp_ctl(config, DP_TP_CTL_IDLE);
	{
		u32 _val = 0;

		hal_wait_us(TRANS_OFFSET(config->pipe) + DP_TP_STATUS, DP_TP_STATUS_MIN_IDLES_SENT, DP_TP_STATUS_MIN_IDLES_SENT,
					1000, &_val);
	}
	dp_set_tp_ctl(config, DP_TP_CTL_NORMAL);

	INFO("iegd: DP link training complete: %u kHz, %u lanes, VS=%u, PE=%u\n", config->link_rate, config->lane_count,
		 config->voltage_swing, config->pre_emphasis);
	dp_log_sink_diag(iegd_dev, config->port, "post-train");

	return DP_TRAINING_SUCCESS;
}

/**
 * dp_link_down - Disable DP link and signal the sink to stand by
 * @port: DDI port number
 * @pipe: Transcoder/pipe number (for DP_TP_CTL and DP_TP_STATUS)
 * @release_aux: Also release the AUX channel power request
 *
 * Performs protocol-side DP teardown after the caller disables the pipe,
 * transcoder, and DDI buffer:
 *
 *  1. Clear the sink's TRAINING_PATTERN_SET (DPCD 0x102 = 0x00) so the
 *     sink exits whatever training state it may be holding.  Callers
 *     should do this before calling dp_link_training() with the
 *     DPCD-clear path, but doing it here as well makes dp_disable()
 *     idempotent with respect to a partially-trained session.
 *
 *  2. Write SET_POWER D3 (DPCD 0x600 = 0x02) to put the sink in standby.
 *     The next insmod will D3→D0 cycle the sink before training
 *     (dp_link_training always does this), giving the sink's CDR/EQ
 *     logic a clean reset regardless of how the previous session ended.
 *
 *  3. Clear DP_TP_CTL ENABLE without first selecting IDLE so the next init
 *     gets a genuine 0→1 edge.
 *     i915 (intel_ddi_post_disable, DISPLAY_VER >= 14) and GOP
 *     (PtlDisableTranscoder) both do this.  Without it, the 0→1 edge
 *     that re-arms the DP transport state machine for TPS1 never fires.
 *
 *  4. Zero TRANS_MSA_MISC and the M/N/TU registers so a subsequent HDMI
 *     init on the same pipe does not inherit DP-only values.
 *
 * The caller is responsible for the hardware teardown that follows:
 * disable_pipe_and_transcoder(), disable_ddi_buf(),
 * disable_transcoder_clock(), DDI IO power disable, and PHY/PLL disable.
 */
static void dp_link_down(struct iegd_device *iegd_dev, u8 port, u8 pipe, bool release_aux)
{
	u32 tp_val = 0;
	u8 pat = 0;

	INFO("iegd: Disabling DP on DDI-%c (pipe %u)\n", 'A' + port, pipe);

	/*
	 * Step 1: Clear TRAINING_PATTERN_SET in the sink (DPCD 0x102 = 0x00).
	 *
	 * This tells the sink's link layer to exit any active training state.
	 * Best-effort — the AUX channel may already be down if the pixel clock
	 * or PLL has been disabled, so ignore errors here.
	 */
	dp_set_training_pattern(iegd_dev, port, pat);

	/* Diagnostic: snapshot sink readiness right before we send D3.  In a
	 * working session the panel is active here; in a failed session the
	 * panel never woke.  Compare SINK_STATUS/SINK_COUNT between the two. */
	dp_log_sink_diag(iegd_dev, port, "pre-D3");

	/*
	 * Step 2: Put sink in standby (D3).  This resets the sink's CDR and
	 * equaliser state so the next D3→D0 cycle in dp_link_training() starts
	 * from a known good initial condition.
	 */
	dp_sink_set_power(iegd_dev, port, DPCD_SET_POWER_D3); /* best-effort */
	INFO("iegd: DDI-%c sink SET_POWER D3 (standby)\n", 'A' + port);

	/*
	 * Step 3: Clear DP_TP_CTL ENABLE.  This gives the next init a genuine
	 * 0→1 edge to re-arm the DP transport state machine for TPS1.
	 */
	hal_read_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, &tp_val);
	tp_val &= ~DP_TP_CTL_ENABLE;
	hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, tp_val);

	/*
	 * Step 4: Zero DP-specific transcoder registers.
	 *
	 * TRANS_MSA_MISC and the M/N/TU registers share the transcoder address
	 * space with HDMI equivalents (e.g. TRANS_MSA_MISC at 0x410 overlaps
	 * VIDEO_DIP_CTL in some HDMI contexts).  Zeroing them here ensures a
	 * subsequent HDMI init on the same pipe does not inherit stale DP values.
	 */
	hal_write_reg(TRANS_OFFSET(pipe) + TRANS_MSA_MISC, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_M1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_N1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_M1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_N1, 0);
	if (release_aux) {
		dp_aux_fini(iegd_dev, port);
	}

	INFO("iegd: DDI-%c DP link disabled\n", 'A' + port);
}

/* dp_disable - Full DP link teardown, including AUX power release */
void dp_disable(struct iegd_device *iegd_dev, u8 port, u8 pipe) { dp_link_down(iegd_dev, port, pipe, true); }

/*
 * Link-down for in-place retrain: keep the AUX power well requested.  On TGL
 * the AUX well only powers up while DDI IO is still off, so once DDI IO is
 * enabled a released AUX well cannot be re-acquired for the retrain.
 */
static void dp_link_teardown_keep_aux(struct iegd_device *iegd_dev, u8 port, u8 pipe)
{
	dp_link_down(iegd_dev, port, pipe, false);
}

/**
 * trans_ddi_port_from_select - Decode TRANS_DDI_SELECT field to port index
 * @active_ddi_sel: Raw TRANS_DDI_SELECT field value
 *
 * The TRANS_DDI_SELECT encoding is non-contiguous (value 3 is unused and
 * USBC ports start at 4), so this helper maps the field to a zero-based
 * DDI port index.
 *
 * Return: Port index on success, or -1 if the encoding is not recognized.
 */
static int trans_ddi_port_from_select(u32 active_ddi_sel)
{
	switch (active_ddi_sel >> TRANS_DDI_SELECT_SHIFT) {
	case 1:
		return 0;
	case 2:
		return 1;
	case 4:
		return 2;
	case 5:
		return 3;
	default:
		return -1;
	}
}

/**
 * dp_program_mntu - Program DP transport M/N/TU registers for a pipe
 * @pipe: Pipe index
 * @link_rate_khz: DP link rate in kHz
 * @lane_count: Active DP lane count
 * @pxl_clk_khz: Pixel clock in kHz
 * @bpp: Bits per pixel
 *
 * Programs PIPE_DATA_M/N and PIPE_LINK_M/N with the computed transport
 * parameters for the active DP stream.
 *
 * Return: 0 on success, or -EINVAL if input parameters are invalid.
 */
static int dp_program_mntu(u8 pipe, u32 link_rate_khz, u8 lane_count, u32 pxl_clk_khz, u8 bpp)
{
	const u32 data_n = 0x800000;
	const u32 link_n = 0x080000;
	const u32 tu = 64;
	u64 link_bw = 0;
	u32 data_m = 0;
	u32 link_m = 0;

	if (!lane_count || !link_rate_khz || !pxl_clk_khz) {
		ERR("iegd: program_dp_mntu: invalid params (link=%u lanes=%u pxl=%u)\n", link_rate_khz, lane_count,
			pxl_clk_khz);
		return -EINVAL;
	}

	link_bw = (u64)link_rate_khz * lane_count;

	data_m = (u32)div_u64((u64)pxl_clk_khz * bpp * data_n, link_bw * 8);
	link_m = (u32)div_u64((u64)pxl_clk_khz * link_n, link_rate_khz);

	DBG("iegd: DP M/N: pxl=%u kHz  link_bw=%llu kHz  bpp=%u\n", pxl_clk_khz, link_bw, bpp);
	DBG("iegd:   DATA_M=0x%08x  DATA_N=0x%08x  TU=%u\n", data_m, data_n, tu);
	DBG("iegd:   LINK_M=0x%08x  LINK_N=0x%08x\n", link_m, link_n);

	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_M1,
				  REG_FIELD_PREP(PIPE_DATA_M_TU_MASK, tu - 1) | (data_m & PIPE_M_VALUE_MASK));
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_N1, data_n);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_M1, link_m);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_N1, link_n);

	return 0;
}

/**
 * dp_prepare_phy - Fill default DP PHY configuration values and pre-select HBR2 for high-BW modes
 * @iegd_dev: IEGD device context
 * @phy_cfg: PHY configuration to initialize
 * @pxl_clk_khz: Pixel clock in kHz
 *
 * Sets baseline DP PHY values and checks if HBR2 pre-selection is needed for high-bandwidth modes.
 * For pixel clocks exceeding HBR 4-lane payload capacity (~360 MHz at 8 bpc), upgrades link rate
 * to HBR2 (5.4 Gbps) on C10 ports; other ports start at HBR (2.7 Gbps).
 */
static void dp_prepare_phy(struct iegd_device *iegd_dev, struct phy_config *phy_cfg, u32 pxl_clk_khz)
{
	phy_cfg->lane_count = DP_LANE_COUNT_4;
	phy_cfg->link_rate = DP_LINK_RATE_2700;
	phy_cfg->voltage_swing = 0;
	phy_cfg->pre_emphasis = 0;

	/*
	 * Pre-select HBR2 (5.4 Gbps) when the pixel clock exceeds the
	 * effective HBR 4-lane payload capacity (~360 MHz at 8 bpc, conserv-
	 * atively keyed off the HBR link rate itself at 270 MHz).  This means
	 * the PHY/PLL is programmed at the correct symbol rate from the first
	 * enable, avoiding a mandatory bounce for high-bandwidth modes such as
	 * 4K@30 (297 MHz pixel clock).  If DPCD later reports a lower rate the
	 * bounce path will reprogram the PHY accordingly.
	 *
	 * C20 ports (Type-C) only support HBR on this platform; restrict
	 * pre-selection to C10 ports.
	 */
	if (pxl_clk_khz > DP_LINK_RATE_2700 && iegd_port_is_c10(iegd_dev, phy_cfg->port)) {
		phy_cfg->link_rate = DP_LINK_RATE_5400;
		DBG("iegd: DDI-%c pixel clock %u kHz > HBR threshold — pre-selecting HBR2 (%u kHz) for PHY init\n",
			'A' + phy_cfg->port, pxl_clk_khz, DP_LINK_RATE_5400);
	}

	DBG("iegd: DP defaults for PHY init: %u kHz, %u lanes\n", phy_cfg->link_rate, phy_cfg->lane_count);
}

/**
 * dp_teardown_session - Tear down active DP session on a pipe
 * @iegd_dev: IEGD device context
 * @port: Target output port for upcoming configuration
 * @pipe: Pipe index to tear down
 *
 * Disables active transport/training state, resets DP transport registers,
 * and ensures stale DDI buffer state is cleared before reconfiguration.
 */
static void dp_teardown_session(struct iegd_device *iegd_dev, u8 port, u8 pipe)
{
	u32 trans_conf = 0;
	u32 trans_ddi = 0;
	u32 active_ddi_sel = 0;

	hal_read_reg(TRANS_OFFSET(pipe) + TRANS_CONF, &trans_conf);
	hal_read_reg(TRANS_OFFSET(pipe) + TRANS_DDI_FUNC_CTL, &trans_ddi);
	active_ddi_sel = trans_ddi & TRANS_DDI_SELECT_MASK;

	if ((trans_conf & TRANSCONF_ENABLE) || (trans_ddi & TRANS_DDI_FUNC_ENABLE)) {
		int active_port_i =
			(active_ddi_sel != TRANS_DDI_SELECT_NONE) ? trans_ddi_port_from_select(active_ddi_sel) : (int)port;
		u8 active_port = (active_port_i >= 0) ? (u8)active_port_i : port;
		u32 tp_ctl = 0;

		DBG("iegd: pipe %u transcoder active (DDI 0x%x) — tearing down before init\n", pipe,
			active_ddi_sel >> TRANS_DDI_SELECT_SHIFT);

		hal_read_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, &tp_ctl);
		disable_pipe_and_transcoder(pipe);
		disable_ddi_buf(iegd_dev, active_port);
		if (tp_ctl & DP_TP_CTL_ENABLE) {
			DBG("iegd: pipe %u: active DP link detected — sending link-down after port disable\n", pipe);
			dp_disable(iegd_dev, active_port, pipe);
		}
		disable_transcoder_clock(pipe);
	}

	hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + TRANS_MSA_MISC, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_M1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_N1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_M1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_N1, 0);
}

/**
 * dp_prepare_link - Program initial DP transport training state
 * @iegd_dev: IEGD device context
 * @port: DP output port index
 * @pipe: Pipe index
 * @lane_count: Number of active DP lanes
 * @link_rate_khz: Active link rate programmed in PHY init
 *
 * Enables DP transport pattern 1 and applies baseline PHY signal levels.
 *
 * Return: 0 on success, or a negative error code from PHY programming.
 */
static int dp_prepare_link(struct iegd_device *iegd_dev, u8 port, u8 pipe, u8 lane_count, u32 link_rate_khz)
{
	hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, DP_TP_CTL_ENABLE | DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
	return phy_dp_set_signal_levels(iegd_dev, port, 0, 0, lane_count, link_rate_khz);
}

/**
 * dp_finish_link - Complete training and enable steady DP transport
 * @iegd_dev: IEGD device context
 * @port: DP output port index
 * @pipe: Pipe index
 * @pxl_clk_khz: Pixel clock in kHz
 * @lane_count: In: lane count the PHY and DDI buffer were programmed with.
 *	Out: lane count currently programmed into the PHY/DDI buffer; updated
 *	whenever the link is reprogrammed, so it is valid on failure too.
 *
 * Runs link training, programs transport M/N/TU state, and switches transport
 * to normal operation for active scanout.
 *
 * Return: 0 on success, or a negative error code.
 */
static int dp_finish_link(struct iegd_device *iegd_dev, u8 port, u8 pipe, u32 pxl_clk_khz, u8 *lane_count)
{
	struct dp_link_config dp_config = {0};
	enum dp_training_status dp_status = DP_TRAINING_FAILED_AUX;
	const struct display_proto_ops *proto_ops = display_dp_get_ops();
	struct phy_config phy_cfg = {0};
	int ret = 0;

	if (!lane_count) {
		return -EINVAL;
	}

	dp_config.platform = iegd_dev->platform;
	dp_config.port = port;
	dp_config.pipe = pipe;
	dp_config.lane_count = DP_LANE_COUNT_4;
	dp_config.voltage_swing = 0;
	dp_config.pre_emphasis = 0;

	/*
	 * Record the rate the PHY was actually programmed at in Phase 2
	 * (dp_prepare_phy): HBR2 for high-bandwidth modes on C10 ports, HBR
	 * otherwise.  dp_link_training() compares phy_link_rate against the
	 * sink's DPCD-reported max rate and, on mismatch, takes the early-exit
	 * that signals the caller to reprogram the PHY before retraining.
	 * Leaving phy_link_rate at 0 would disable that path, so it must mirror
	 * the pre-selection logic in dp_prepare_phy exactly.
	 */
	dp_config.link_rate = DP_LINK_RATE_2700;
	if (pxl_clk_khz > DP_LINK_RATE_2700 && iegd_port_is_c10(iegd_dev, port)) {
		dp_config.link_rate = DP_LINK_RATE_5400;
	}
	dp_config.phy_link_rate = dp_config.link_rate;

	/*
	 * Mirror the phy_config that display_init built for the first phy_init()
	 * so the in-place PHY-bounce retrain / rate fallback below can reprogram
	 * the PHY/PLL to the DPCD-negotiated rate with the DDI buffer disabled.
	 */
	phy_cfg.platform = iegd_dev->platform;
	phy_cfg.device = iegd_dev;
	phy_cfg.port = port;
	phy_cfg.lane_count = *lane_count;
	phy_cfg.pxl_clk_khz = pxl_clk_khz;
	phy_cfg.link_rate = dp_config.phy_link_rate;
	phy_cfg.is_dp = true;
	phy_cfg.voltage_swing = 0;
	phy_cfg.pre_emphasis = 0;

	oal_msleep(DP_LINK_SETTLE_MS);
	DBG("iegd: Starting DP link training (AUX now active)\n");
	dp_status = dp_link_training(iegd_dev, &dp_config);

	/*
	 * Mirror i915/Xe's retrain model: on any training failure (CR, EQ, AUX,
	 * or the NEEDS_PHY_REPROGRAM early-exit) bounce the PHY and try once
	 * more.  Dropping DDI_BUF_ENABLE removes the differential signal so the
	 * sink resets its CDR/AFE; re-enabling drives a fresh 0->1 edge that
	 * returns the PHY lanes to P0 — the same effect as a full insmod cycle
	 * but in-place.  A sink-only D3->D0 is insufficient (the sink AFE is not
	 * power-gated by SET_POWER D3).
	 */
	if (dp_status != DP_TRAINING_SUCCESS) {
		int bret = 0;

		IEGD_WARN("iegd: Link training failed (%d) — bouncing DDI-%c PHY and retraining once\n", dp_status, 'A' + port);
		disable_ddi_buf(iegd_dev, port);
		oal_msleep(DP_LINK_SETTLE_MS); /* let sink observe signal-gone */

		/*
		 * If DPCD negotiation settled on a different link rate than the PHY
		 * was pre-programmed with (typical: 270000 kHz pre-selection but the
		 * sink reports HBR2/540000), reprogram the PHY/PLL now that the DDI
		 * buffer is disabled.  Without this the symbol clock stays wrong and
		 * CR fails permanently.
		 */
		if (dp_config.link_rate != phy_cfg.link_rate) {
			DBG("iegd: DDI-%c PHY at %u kHz/%u lanes, sink needs %u kHz/%u lanes — reprogramming PHY\n", 'A' + port,
				phy_cfg.link_rate, phy_cfg.lane_count, dp_config.link_rate, dp_config.lane_count);
			phy_cfg.link_rate = dp_config.link_rate;
			phy_cfg.lane_count = dp_config.lane_count;
			bret = phy_init(&phy_cfg);
			if (bret != 0) {
				IEGD_WARN("iegd: DDI-%c PHY reprogram at %u kHz failed (%d)\n", 'A' + port, dp_config.link_rate, bret);
			}
		}

		/* Re-do the pre-DDI-enable setup (TPS1 + initial signal levels) so
		 * the second enable is bit-identical to the first. */
		if (bret == 0) {
			hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL,
						  DP_TP_CTL_ENABLE | DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
			bret = phy_dp_set_signal_levels(iegd_dev, port, 0, 0, dp_config.lane_count, dp_config.link_rate);
		}
		if (bret == 0) {
			bret = enable_ddi_buf(iegd_dev, port, dp_config.lane_count, proto_ops);
		}
		if (bret == 0) {
			*lane_count = dp_config.lane_count;
			oal_msleep(DP_LINK_SETTLE_MS);
			/* Restart from VS=0/PE=0 and mark the PHY as now at the
			 * negotiated rate so NEEDS_PHY_REPROGRAM does not fire again. */
			dp_config.phy_link_rate = dp_config.link_rate;
			dp_config.voltage_swing = 0;
			dp_config.pre_emphasis = 0;
			dp_status = dp_link_training(iegd_dev, &dp_config);
		} else {
			IEGD_WARN("iegd: DDI-%c PHY bounce failed (%d) — cannot retrain\n", 'A' + port, bret);
			return bret;
		}
	}

	/*
	 * Rate fallback: if the bounce retrain still fails, step down through
	 * HBR1 (270000 kHz) and RBR (162000 kHz), skipping any rate that is not
	 * below the current one or cannot carry the mode (see
	 * dp_min_link_rate_khz()).  C20 PHYs have no RBR PLL table, so RBR is
	 * skipped there.
	 */
	if (dp_status != DP_TRAINING_SUCCESS) {
		static const u32 fallback_rates[] = {DP_LINK_RATE_2700, DP_LINK_RATE_1620};
		const u32 min_rate = dp_min_link_rate_khz(pxl_clk_khz, dp_config.lane_count);
		int idx = 0;

		for (idx = 0; idx < ARRAY_SIZE(fallback_rates) && dp_status != DP_TRAINING_SUCCESS; idx++) {
			u32 rate = fallback_rates[idx];
			int bret2 = 0;

			if (rate >= dp_config.link_rate) {
				continue;
			}
			if (rate == DP_LINK_RATE_1620 && iegd_port_is_c20(iegd_dev, port)) {
				continue;
			}

			if (rate < min_rate) {
				IEGD_WARN("iegd: DDI-%c %u kHz insufficient for %u kHz pixel clock (need %u kHz/lane) — "
						  "no lower rate can carry the mode\n",
						  'A' + port, rate, pxl_clk_khz, min_rate);
				break;
			}

			IEGD_WARN("iegd: DDI-%c training failed at %u kHz — falling back to %u kHz\n", 'A' + port,
					  dp_config.link_rate, rate);
			disable_ddi_buf(iegd_dev, port);
			oal_msleep(DP_LINK_SETTLE_MS);

			phy_cfg.link_rate = rate;
			phy_cfg.lane_count = dp_config.lane_count;
			bret2 = phy_init(&phy_cfg);
			if (bret2 == 0) {
				hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL,
							  DP_TP_CTL_ENABLE | DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
				bret2 = phy_dp_set_signal_levels(iegd_dev, port, 0, 0, dp_config.lane_count, rate);
			}
			if (bret2 == 0) {
				bret2 = enable_ddi_buf(iegd_dev, port, dp_config.lane_count, proto_ops);
			}
			if (bret2 == 0) {
				*lane_count = dp_config.lane_count;
				oal_msleep(DP_LINK_SETTLE_MS);
				/* dpcd_done=true: keep the fallback link_rate and skip the
				 * D3->D0 re-read; the buffer bounce already reset the
				 * sink CDR. */
				dp_config.link_rate = rate;
				dp_config.phy_link_rate = rate;
				dp_config.dpcd_done = true;
				dp_config.voltage_swing = 0;
				dp_config.pre_emphasis = 0;
				dp_status = dp_link_training(iegd_dev, &dp_config);
			} else {
				IEGD_WARN("iegd: DDI-%c %u kHz fallback PHY init failed (%d)\n", 'A' + port, rate, bret2);
			}
		}

		if (dp_status != DP_TRAINING_SUCCESS) {
			ERR("iegd: DDI-%c link training failed after all attempts (%d) — aborting\n", 'A' + port, dp_status);
			return -ENOLINK;
		}
	}
	DBG("iegd: DP link trained: %u kHz, %u lanes\n", dp_config.link_rate, dp_config.lane_count);

	/*
	 * The fallback ladder never steps down to a rate that cannot carry the
	 * mode, so this only fires when the sink's own maximum (e.g. an RBR- or
	 * HBR-only monitor) is too low for the requested pixel clock.  No retry
	 * can help; reject the mode rather than enable an over-capacity stream
	 * that would scan out blank or corrupted.  The caller tears down the DDI
	 * buffer and PHY; leave the trained link idle rather than in NORMAL.
	 */
	if (dp_min_link_rate_khz(pxl_clk_khz, dp_config.lane_count) > dp_config.link_rate) {
		ERR("iegd: DDI-%c %u kHz x%u cannot carry a %u kHz pixel clock (need %u kHz/lane) — rejecting mode\n",
			'A' + port, dp_config.link_rate, dp_config.lane_count, pxl_clk_khz,
			dp_min_link_rate_khz(pxl_clk_khz, dp_config.lane_count));
		dp_set_tp_ctl(&dp_config, DP_TP_CTL_IDLE);
		return -ENOSPC;
	}

	/*
	 * Training succeeded but DPCD negotiation may have settled on fewer lanes
	 * than the DDI buffer was opened with (e.g. a 2-lane sink with a 4-lane
	 * default open).  Bounce the DDI buffer to realign PORT_BUF_CTL1/DDI_BUF_CTL
	 * with the negotiated lane count before enabling transport.
	 */
	if (dp_config.lane_count != *lane_count) {
		DBG("iegd: DDI-%c lane count adjusted %u->%u after training — rebouncing DDI buffer\n", 'A' + port, *lane_count,
			dp_config.lane_count);
		disable_ddi_buf(iegd_dev, port);
		oal_msleep(DP_LINK_SETTLE_MS);
		ret = enable_ddi_buf(iegd_dev, port, dp_config.lane_count, proto_ops);
		if (ret) {
			ERR("iegd: DDI-%c DDI buffer re-enable for lane adjustment failed: %d\n", 'A' + port, ret);
			return ret;
		}
		*lane_count = dp_config.lane_count;
	}

	ret = dp_program_mntu(pipe, dp_config.link_rate, dp_config.lane_count, pxl_clk_khz, /* bpp */ 24);
	if (ret) {
		ERR("iegd: Failed to program DP M/N/TU: %d\n", ret);
		return ret;
	}

	hal_write_reg(TRANS_OFFSET(pipe) + TRANS_MSA_MISC, TRANS_MSA_SYNC_CLK | TRANS_MSA_8_BPC);
	hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL,
				  DP_TP_CTL_ENABLE | (dp_config.enhanced_frame ? DP_TP_CTL_ENHANCED_FRAME_EN : 0) | DP_TP_CTL_NORMAL);

	DBG("iegd: DP transport enabled (TRANS_MSA_MISC=0x21, DP_TP_CTL=0x%08x)\n",
		(u32)(DP_TP_CTL_ENABLE | (dp_config.enhanced_frame ? DP_TP_CTL_ENHANCED_FRAME_EN : 0) | DP_TP_CTL_NORMAL));
	return 0;
}

/**
 * dp_cleanup_port - Disable DP transport if still enabled
 * @port: DP output port index
 * @pipe: Pipe index
 *
 * Sends link disable sequence only when DP transport is currently enabled.
 */
static void dp_cleanup_port(struct iegd_device *iegd_dev, u8 port, u8 pipe)
{
	u32 tp_val = 0;

	hal_read_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, &tp_val);
	if (tp_val & DP_TP_CTL_ENABLE) {
		dp_disable(iegd_dev, port, pipe);
	} else {
		dp_aux_fini(iegd_dev, port);
	}
}

/**
 * dp_validate_mode - DP-specific mode validation and pixel clock extraction
 * @mode: Mode lookup result for requested geometry/refresh
 * @width: Requested width in pixels
 * @height: Requested height in pixels
 * @refresh_rate: Requested refresh rate in Hz
 * @pxl_clk_khz: Output pixel clock in kHz
 *
 * Return: 0 on success, negative error code on failure
 */
static int dp_validate_mode(const struct display_mode_info *mode, u32 width, u32 height, u32 refresh_rate,
							u32 *pxl_clk_khz)
{
	if (!mode) {
		ERR("iegd: Unsupported DP resolution %ux%u@%u\n", width, height, refresh_rate);
		ERR("       Supported DP: 640x480, 1024x768, 1280x720, 1920x1080, 2560x1440 @60Hz; 3840x2160 @30Hz @60Hz\n");
		return -EINVAL;
	}

	*pxl_clk_khz = mode->pixel_clock_khz;
	return 0;
}

/**
 * dp_prepare_session - DP-specific session preparation hook
 * @pipe: Pipe index
 */
static void dp_prepare_session(UNUSED u8 pipe) {}

/**
 * dp_trans_ddi_proto_bits - DP-specific TRANS_DDI protocol bits
 * @hsync_positive: true for +Hsync polarity
 * @vsync_positive: true for +Vsync polarity
 *
 * Return: protocol-related bits for TRANS_DDI_FUNC_CTL
 */
static u32 dp_trans_ddi_proto_bits(bool hsync_positive, bool vsync_positive)
{
	u32 bits = TRANS_DDI_MODE_SELECT_DP_SST;

	if (hsync_positive) {
		bits |= TRANS_DDI_PHSYNC;
	}
	if (vsync_positive) {
		bits |= TRANS_DDI_PVSYNC;
	}

	return bits;
}

/**
 * dp_port_buf_ctl1_width - DP-specific PORT_BUF_CTL1 width mapping
 * @lane_count: Active lane count
 * @width_bits: Output width field bits
 *
 * Return: 0 on success, negative error code on invalid @lane_count
 */
static int dp_port_buf_ctl1_width(u8 lane_count, u32 *width_bits)
{
	switch (lane_count) {
	case 1:
		*width_bits = XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X1;
		return 0;
	case 2:
		*width_bits = XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X2;
		return 0;
	case 4:
		*width_bits = XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X4;
		return 0;
	default:
		return -EINVAL;
	}
}

/**
 * dp_aux_i2c_xfer - I2C-over-AUX transaction wrapper for shared EDID code
 * @port:       DDI port number
 * @send:       Request header + payload bytes to send
 * @send_bytes: Number of bytes in @send
 * @recv:       Receive buffer for reply bytes
 * @recv_size:  Maximum bytes to store in @recv
 *
 * Thin adapter so display_edid.c can issue I2C-over-AUX EDID reads through the
 * protocol ops table without referencing display_dp.h directly.
 *
 * Return: see dp_aux_xfer() (I2C protocol semantics).
 */
static int dp_aux_i2c_xfer(struct iegd_device *iegd_dev, u8 port, const u8 *send, int send_bytes, u8 *recv,
						   int recv_size)
{
	return dp_aux_xfer(iegd_dev, port, DP_AUX_PROTOCOL_I2C, send, send_bytes, recv, recv_size);
}

/*
 * dp_prepare_aux - Request AUX power ahead of the EDID probe where the platform
 * needs it before DDI IO is enabled; dp_link_training() later reuses the request.
 */
static int dp_prepare_aux(struct iegd_device *iegd_dev, u8 port)
{
	return iegd_dev->platform_desc->display_dp_ops->aux_before_ddi_io ? dp_aux_init(iegd_dev, port) : 0;
}

/* dp_release_aux - Drop an AUX request taken by dp_prepare_aux() on bring-up failure */
static void dp_release_aux(struct iegd_device *iegd_dev, u8 port)
{
	if (iegd_dev->platform_desc->display_dp_ops->aux_before_ddi_io) {
		dp_aux_fini(iegd_dev, port);
	}
}

static const struct display_proto_ops dp_ops = {
	.panel_type = DISPLAY_PANEL_DP,
	.validate_mode = dp_validate_mode,
	.teardown_session = dp_teardown_session,
	.prepare_phy = dp_prepare_phy,
	.prepare_session = dp_prepare_session,
	.trans_ddi_proto_bits = dp_trans_ddi_proto_bits,
	.port_buf_ctl1_width = dp_port_buf_ctl1_width,
	.prepare_link = dp_prepare_link,
	.finish_link = dp_finish_link,
	.cleanup_port = dp_cleanup_port,
	.wait_sink_sync = dp_wait_sink_port0_in_sync,
	.link_teardown = dp_link_teardown_keep_aux,
	.aux_i2c_xfer = dp_aux_i2c_xfer,
	.prepare_aux = dp_prepare_aux,
	.release_aux = dp_release_aux,
};

/**
 * display_dp_get_ops - Return DP protocol ops table
 *
 * Return: Pointer to static DP protocol ops
 */
const struct display_proto_ops *display_dp_get_ops(void) { return &dp_ops; }
