
// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * Handles GMBUS Communication for HDMI connector
 * Required for display EDID read and parsing.
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/edid.h"
#include "display/ops.h"
#include "display/gmbus_map.h"
#include "regs/cmn_gmbus_regs.h"
#include "regs/cmn_aux_regs.h"

/* Slave address for EDID reads */
#define IEGD_EDID_SLAVE_ADDR (0x50)

/* I2C transfer direction */
#define IEGD_EDID_I2C_READ (0)
#define IEGD_EDID_I2C_WRITE (1)

/* Byte offsets within the 128-byte EDID block */
enum edid_byte_offset
{
	OFF_HEADER = 0U,
	OFF_MFR_ID = 8U,
	OFF_PRODUCT_CODE = 10U,
	OFF_SERIAL_NUM = 12U,
	OFF_MFG_WEEK = 16U,
	OFF_MFG_YEAR = 17U,
	OFF_VERSION = 18U,
	OFF_REVISION = 19U,
	OFF_VID_INPUT = 20U,
	OFF_H_SCREEN = 21U,
	OFF_V_SCREEN = 22U,
	OFF_GAMMA = 23U,
	OFF_FEATURES = 24U,
	OFF_STD_TIMING = 38U,  /* 8 × 2-byte entries	*/
	OFF_DESCRIPTORS = 54U, /* 4 × 18-byte blocks	*/
	OFF_EXT_COUNT = 126U,
	OFF_CHECKSUM = 127U
};

/* Standard timing aspect ratios (encoded as 2-bit field in byte 1) */
enum edid_aspect_ratios
{
	STD_AR_16_10 = 0U,
	STD_AR_4_3,
	STD_AR_5_4,
	STD_AR_16_9
};

/* DTD byte sub-offsets within a descriptor block */
enum edid_dtd_byte_offsets
{
	DTD_PIX_CLK_LO = 0U,
	DTD_PIX_CLK_HI,
	DTD_H_ACT_LO,
	DTD_H_BLK_LO,
	DTD_H_ACT_BLK_HI,
	DTD_V_ACT_LO,
	DTD_V_BLK_LO,
	DTD_V_ACT_BLK_HI,
	DTD_H_FP,
	DTD_H_SW,
	DTD_V_FP_SW,
	DTD_SYNC_HI,
	DTD_H_IMG_LO,
	DTD_V_IMG_LO,
	DTD_IMG_HI,
	DTD_H_BORDER,
	DTD_V_BORDER,
	DTD_FLAGS
};

/* Byte offsets within the 128-byte CEA extension block */
enum cea_block_byte_offset
{
	CEA_OFF_TAG = 0U,		  /* must equal CEA_EXT_TAG (0x02)         */
	CEA_OFF_REVISION = 1U,	  /* CEA-861 revision number               */
	CEA_OFF_DTD_START = 2U,	  /* byte offset d of first 18-byte DTD    */
	CEA_OFF_CAPABILITIES = 3U /* underscan/audio/YCbCr/native-DTD flags */
};

/* Monitor descriptor data starts at byte 5 within the 18-byte block */
enum edid_desc_data
{
	MON_DESC_DATA_OFF = 5U,
	MON_DESC_DATA_LEN = 13U
};

/**
 * struct iegd_edid_lock - Serialized access guard for EDID transactions
 * @init: True once the mutex has been initialized
 * @lock: Mutex protecting the associated EDID transport path
 */
struct iegd_edid_lock
{
	bool init;
	oal_mutex lock;
};

static const u8 edid_header_magic[EDID_HEADER_LEN] = {0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x00U};
static struct iegd_edid_lock gmbus_sync = {.init = false};
static struct iegd_edid_lock aux_sync = {.init = false};

/*
 * edid_verify_header - Validate EDID header magic
 * @raw: raw hex bytes read from display device
 *
 * Returns 0 if the first 8 bytes match the EDID magic; -EINVAL otherwise.
 */
static int edid_verify_header(const u8 *raw)
{
	u8 idx = 0;
	int result = 0;

	for (idx = 0U; idx < EDID_HEADER_LEN; idx++) {
		if (raw[idx] != edid_header_magic[idx]) {
			result = -EINVAL;
			ERR("iegd: Invalid header detected in EDID\n");
			break;
		}
	}
	return result;
}

/*
 * edid_verify_checksum — Validate EDID checksum
 * Sum of all 128 bytes must equal 0 (mod 256).
 * @raw: raw hex bytes read from display device
 *
 * Returns 0 on valid checksum, bad checksum otherwise
 */
static int edid_verify_checksum(const u8 *raw)
{
	u8 idx = 0;
	u8 sum = 0;

	for (idx = 0U; idx < (u8)EDID_LENGTH; idx++) {
		sum = (u8)(sum + raw[idx]);
	}
	return (sum == 0U) ? 0 : -EINVAL;
}

/*
 * edid_decode_mfr_id — Manufacturer ID is packed as
 * three 5-bit fields in bytes 8-9
 * @raw: raw bytes read from display device
 * @mfr_id: manufacture ID
 */
static void edid_decode_mfr_id(const u8 *raw, char *mfr_id)
{
	u16 word = (u16)(((u16)raw[OFF_MFR_ID] << 8U) | (u16)raw[OFF_MFR_ID + 1U]);

	mfr_id[0] = (char)((u8)('@') + (u8)((word >> 10U) & 0x1FU));
	mfr_id[1] = (char)((u8)('@') + (u8)((word >> 5U) & 0x1FU));
	mfr_id[2] = (char)((u8)('@') + (u8)(word & 0x1FU));
	mfr_id[3] = '\0';
}

/*
 * edid_decode_std_timings — 8 slots × 2 bytes each, starting at byte 38.
 * Byte 0: ((h_active / 8) - 31)  → h_active = (byte0 + 31) × 8
 * Byte 1[7:6]: aspect ratio; Byte 1[5:0]: refresh = value + 60
 * Unused slot value: 0x01 0x01.
 * @raw: raw bytes read from display device
 * @timings: output array of decoded standard timing entries
 */
static void edid_decode_std_timings(const u8 *raw, struct edid_std_timing *timings)
{
	u8 idx = 0;
	u8 byte0 = 0;
	u8 byte1 = 0;
	u8 ar = 0;
	u16 h = 0;

	for (idx = 0U; idx < (u8)EDID_NUM_STD_TIMINGS; idx++) {
		byte0 = raw[OFF_STD_TIMING + ((u8)(idx * 2U))];
		byte1 = raw[OFF_STD_TIMING + ((u8)(idx * 2U)) + 1U];

		/* Unused slot */
		if ((byte0 == 0x01U) && (byte1 == 0x01U)) {
			timings[idx].valid = 0U;
			continue;
		}

		h = (u16)(((u16)byte0 + 31U) * 8U);
		ar = (u8)((byte1 >> 6U) & 0x03U);

		timings[idx].h_active = h;
		timings[idx].refresh_hz = (u8)((byte1 & 0x3FU) + 60U);
		timings[idx].valid = 1U;

		switch (ar) {
		case STD_AR_16_10:
			timings[idx].v_active = (u16)((h * 10U) / 16U);
			break;
		case STD_AR_4_3:
			timings[idx].v_active = (u16)((h * 3U) / 4U);
			break;
		case STD_AR_5_4:
			timings[idx].v_active = (u16)((h * 4U) / 5U);
			break;
		case STD_AR_16_9:
		default:
			timings[idx].v_active = (u16)((h * 9U) / 16U);
			break;
		}
	}
}

/*
 * edid_decode_dtd — Decodes one 18-byte Detailed Timing Descriptor block.
 * @blk: raw bytes read from display device, indexed to DTD block
 * @dtd: Detailed Timing Descriptor
 */
static void edid_decode_dtd(const u8 *blk, struct edid_dtd *dtd)
{
	/* Pixel clock: bytes [1:0] × 10 kHz */
	dtd->pixel_clock_khz = (((u32)blk[DTD_PIX_CLK_HI] << 8U) | (u32)blk[DTD_PIX_CLK_LO]) * 10U;

	/* Horizontal: active (12-bit), blanking (12-bit) */
	dtd->h_active = (u16)(((u16)(blk[DTD_H_ACT_BLK_HI] & 0xF0U) << 4U) | (u16)blk[DTD_H_ACT_LO]);
	dtd->h_blanking = (u16)(((u16)(blk[DTD_H_ACT_BLK_HI] & 0x0FU) << 8U) | (u16)blk[DTD_H_BLK_LO]);

	/* Vertical: active (12-bit), blanking (12-bit) */
	dtd->v_active = (u16)(((u16)(blk[DTD_V_ACT_BLK_HI] & 0xF0U) << 4U) | (u16)blk[DTD_V_ACT_LO]);
	dtd->v_blanking = (u16)(((u16)(blk[DTD_V_ACT_BLK_HI] & 0x0FU) << 8U) | (u16)blk[DTD_V_BLK_LO]);

	/* Front porch and sync widths (10-bit each, upper 2 bits in byte 11) */
	dtd->h_front_porch = (u16)((((u16)blk[DTD_SYNC_HI] >> 6U) & 0x03U) << 8U) | (u16)blk[DTD_H_FP];
	dtd->h_sync_width = (u16)((((u16)blk[DTD_SYNC_HI] >> 4U) & 0x03U) << 8U) | (u16)blk[DTD_H_SW];
	dtd->v_front_porch = (u16)((((u16)blk[DTD_SYNC_HI] >> 2U) & 0x03U) << 4U) | (u16)((blk[DTD_V_FP_SW] >> 4U) & 0x0FU);
	dtd->v_sync_width = (u16)(((u16)blk[DTD_SYNC_HI] & 0x03U) << 4U) | (u16)(blk[DTD_V_FP_SW] & 0x0FU);

	/* Image size (mm) */
	dtd->h_image_mm = (u16)(((u16)(blk[DTD_IMG_HI] & 0xF0U) << 4U) | (u16)blk[DTD_H_IMG_LO]);
	dtd->v_image_mm = (u16)(((u16)(blk[DTD_IMG_HI] & 0x0FU) << 8U) | (u16)blk[DTD_V_IMG_LO]);

	dtd->h_border = blk[DTD_H_BORDER];
	dtd->v_border = blk[DTD_V_BORDER];
	dtd->flags = blk[DTD_FLAGS];
}

/*
 * edid_decode_range — Decodes a Range Limits descriptor (tag 0xFD).
 * @raw: raw bytes read from display device
 * @range: Range Limits
 */
static void edid_decode_range(const u8 *blk, struct edid_range_limits *range)
{
	range->min_vrate_hz = blk[MON_DESC_DATA_OFF];
	range->max_vrate_hz = blk[MON_DESC_DATA_OFF + 1];
	range->min_hrate_khz = blk[MON_DESC_DATA_OFF + 2];
	range->max_hrate_khz = blk[MON_DESC_DATA_OFF + 3];
	range->max_pixel_clock_mhz = (u16)((u16)blk[MON_DESC_DATA_OFF + 4] * 10U);
}

/*
 * edid_extract_string — copies printable ASCII from a monitor descriptor
 * data field (13 bytes starting at blk[5]) into dst, up to max_len-1
 * chars, NUL-terminated, stripping trailing non-printable characters.
 */
static void edid_extract_string(const u8 *blk, char *dst, u8 max_len)
{
	u8 idx = 0;
	u8 out = 0U;
	u8 c = 0;
	u8 limit = 0;
	if (max_len == 0U) {
		return;
	}
	limit = (u8)(max_len - 1U); /* reserve one byte for NULL */

	for (idx = 0U; (idx < (u8)MON_DESC_DATA_LEN) && (out < limit); idx++) {
		c = blk[(u8)(MON_DESC_DATA_OFF + idx)];
		if (c == (u8)'\n') {
			break; /* EDID string terminator */
		}
		if ((c >= 0x20U) && (c <= 0x7EU)) { /* printable ASCII only */
			dst[out] = (char)c;
			out++;
		}
	}
	dst[out] = '\0';
}

/*
 * edid_decode_descriptors — dispatch all 4 descriptor blocks
 * Descriptor has total of 18 bytes in EDID
 */
static void edid_decode_descriptors(const u8 *raw, struct iegd_edid_info *info)
{
	u8 idx = 0;
	const u8 *blk = NULL;
	u8 tag = 0;
	u32 clk = 0;

	for (idx = 0U; idx < (u8)EDID_NUM_DESCRIPTORS; idx++) {
		blk = &raw[OFF_DESCRIPTORS + (idx * (u8)EDID_DESCRIPTOR_LEN)];

		/* Pixel clock bytes are non-zero for a DTD block */
		clk = ((u32)blk[1U] << 8U) | (u32)blk[0U];

		if (clk != 0U) {
			/* Detailed Timing Descriptor */
			if (idx == 0U) { /* slot 0 is always the preferred DTD */
				edid_decode_dtd(blk, &info->preferred_dtd);
				info->preferred_dtd_valid = 1U;
			}
		} else {
			/* Monitor descriptor — tag at byte 3 */
			tag = blk[3U];
			switch (tag) {
			case EDID_DESC_MONITOR_NAME:
				edid_extract_string(blk, info->monitor_name, (u8)EDID_MONITOR_NAME_LEN);
				break;

			case EDID_DESC_SERIAL_NUM:
				edid_extract_string(blk, info->serial_str, (u8)EDID_SERIAL_LEN);
				break;

			case EDID_DESC_RANGE_LIMITS:
				edid_decode_range(blk, &info->range);
				info->range_valid = 1U;
				break;

			default:
				/* Dummy or unsupported descriptor — skip */
				break;
			}
		}
	}
}

/**
 * edid_parse_base_block() — Extract EDID information from hex bytes read.
 *
 * @raw: in : 128-byte raw EDID buffer
 * @info: out : caller-allocated output structure; zeroed here before use
 *
 * Returns 0 on success, negative error code on any validation
 * failure.  On failure the content of *info is undefined.
 *
 */
static int edid_parse_base_block(const u8 *raw, struct iegd_edid_info *info)
{
	int res = 0;

	if ((raw == NULL) || (info == NULL)) {
		return -EINVAL;
	}

	/* EDID Header validation */
	res = edid_verify_header(raw);
	if (res != 0) {
		return res;
	}

	/* EDID Checksum validation */
	res = edid_verify_checksum(raw);
	if (res != 0) {
		ERR("iegd: Invalid checksum in EDID\n");
		return res;
	}

	/* EDID version sanity: only version 1 is handled */
	if (raw[OFF_VERSION] != 1U) {
		ERR("iegd: Only EDID version 1 is handled, current version %d\n", raw[OFF_VERSION]);
		return -EINVAL;
	}
	info->edid_version = raw[OFF_VERSION];
	info->edid_revision = raw[OFF_REVISION];

	/* Manufacturer and product identity */
	edid_decode_mfr_id(raw, info->mfr_id);
	info->product_code = (u16)(((u16)raw[OFF_PRODUCT_CODE + 1U] << 8U) | (u16)raw[OFF_PRODUCT_CODE]);
	info->serial_number = ((u32)raw[OFF_SERIAL_NUM + 3U] << 24U) | ((u32)raw[OFF_SERIAL_NUM + 2U] << 16U) |
						  ((u32)raw[OFF_SERIAL_NUM + 1U] << 8U) | (u32)raw[OFF_SERIAL_NUM];
	info->mfg_week = raw[OFF_MFG_WEEK];
	info->mfg_year = (u16)(1990U + (u16)raw[OFF_MFG_YEAR]);

	/* Video input definition (byte 20) */
	info->digital_input = (u8)((raw[OFF_VID_INPUT] >> 7U) & 0x01U);
	info->h_screen_cm = raw[OFF_H_SCREEN];
	info->v_screen_cm = raw[OFF_V_SCREEN];
	info->gamma_x100 = (raw[OFF_GAMMA] == 0xFFU) ? 0U : raw[OFF_GAMMA];

	/* Standard timings */
	edid_decode_std_timings(raw, info->std_timings);

	/* Descriptor blocks */
	edid_decode_descriptors(raw, info);

	info->num_extensions = raw[OFF_EXT_COUNT];

	return 0;
}

/*
 * cea_parse_audio_block - Decode a CEA Audio Data Block (tag 1)
 * @blk: pointer to first payload byte (immediately after the header byte)
 * @len: payload length in bytes; must be a multiple of CEA_SAD_LEN (3)
 * @info: destination CEA info structure
 *
 */
static void cea_parse_audio_block(const u8 *blk, u8 len, struct iegd_cea_block_info *info)
{
	u8 off = 0U;
	u8 count = 0U;

	if (!info->num_sads) {
		while (((u8)(off + (u8)CEA_SAD_LEN) <= len) && (count < (u8)CEA_MAX_AUDIO_DESCS)) {
			info->sads[count].format = (u8)((blk[off] >> 3U) & 0x0FU);
			info->sads[count].max_channels = (u8)((blk[off] & 0x07U) + 1U);
			info->sads[count].sample_rates = blk[(u8)(off + 1U)];
			info->sads[count].bitdepth_or_bps = blk[(u8)(off + 2U)];
			count++;
			off = (u8)(off + (u8)CEA_SAD_LEN);
		}
	}
	info->num_sads = count;
}

/*
 * cea_parse_video_block - Decode a CEA Video Data Block (tag 2)
 * @blk: pointer to first payload byte
 * @len: payload length in bytes; one byte per Short Video Descriptor
 * @info: destination CEA info structure
 *
 */
static void cea_parse_video_block(const u8 *blk, u8 len, struct iegd_cea_block_info *info)
{
	u8 idx = 0U;
	u8 raw_byte = 0U;

	for (idx = 0U; (idx < len) && (info->num_svds < (u8)CEA_MAX_VIDEO_DESCS); idx++) {
		raw_byte = blk[idx];
		if ((raw_byte & 0x7FU) == 0U) {
			continue; /* VIC 0 reserved — skip */
		}
		info->svds[info->num_svds].vic = (u8)(raw_byte & 0x7FU);
		info->svds[info->num_svds].native = (u8)((raw_byte >> 7U) & 0x01U);
		info->num_svds++;
	}
}

/*
 * cea_parse_vsdb - Decode a Vendor Specific Data Block (tag 3)
 * @blk: pointer to first payload byte (OUI byte 0)
 * @len: total payload length in bytes; minimum 3 for the IEEE OUI
 * @info: destination CEA info structure
 *
 */
static void cea_parse_vsdb(const u8 *blk, u8 len, struct iegd_cea_block_info *info)
{
	u8 copy_len = 0U;
	u8 idx = 0U;

	if ((info->vsdb_valid != 0U) || (len < 3U)) {
		return;
	}

	/* IEEE OUI:3 bytes, packed little-endian into u32 */
	info->vsdb.ieee_oui = (u32)blk[0U] | ((u32)blk[1U] << 8U) | ((u32)blk[2U] << 16U);

	copy_len = ((u8)(len - 3U) < (u8)CEA_MAX_VSDB_LEN) ? (u8)(len - 3U) : (u8)CEA_MAX_VSDB_LEN;

	for (idx = 0U; idx < copy_len; idx++) {
		info->vsdb.payload[idx] = blk[(u8)(3U + idx)];
	}
	info->vsdb.payload_len = copy_len;
	info->vsdb_valid = 1U;
}

/*
 * cea_parse_speaker_alloc - Decode a Speaker Allocation Data Block (tag 4)
 * @blk: pointer to first payload byte
 * @len: payload length in bytes; CEA-861 mandates exactly 3 bytes
 * @info: destination CEA info structure
 *
 */
static void cea_parse_speaker_alloc(const u8 *blk, u8 len, struct iegd_cea_block_info *info)
{
	u8 idx = 0U;

	if (len < (u8)CEA_SPEAKER_ALLOC_LEN) {
		return; /* malformed block — skip */
	}
	for (idx = 0U; idx < (u8)CEA_SPEAKER_ALLOC_LEN; idx++) {
		info->speaker_alloc[idx] = blk[idx];
	}
	info->speaker_alloc_valid = 1U;
}

/*
 * cea_parse_data_blocks - Iterate and dispatch all CEA data blocks
 * @raw:128-byte CEA extension block buffer
 * @dtd_start: byte offset d (raw[2]) of the first DTD; 0 means no data blocks
 * @info:destination CEA info structure
 *
 */
static void cea_parse_data_blocks(const u8 *raw, u8 dtd_start, struct iegd_cea_block_info *info)
{
	u8 off = (u8)CEA_DATA_BLK_OFF;
	u8 tag = 0U;
	u8 blk_len = 0U;

	if ((dtd_start != 0U) && (dtd_start <= (u8)CEA_DATA_BLK_OFF)) {
		return; /* no data block collection present */
	}

	/*
	 * dtd_start is sink-supplied (raw[2], up to 0xFF).  The block is only
	 * EDID_LENGTH bytes, so treat anything beyond its last byte as "data
	 * blocks run to the end of the block"; otherwise the payload bound below
	 * would be checked against an offset outside the buffer and the block
	 * parsers could read past it.
	 */
	if (dtd_start > (u8)(EDID_LENGTH - 1U)) {
		dtd_start = (u8)(EDID_LENGTH - 1U);
	}

	while (off < dtd_start) {
		/* Guard: a header byte must still be within the region */
		if (off >= (u8)(EDID_LENGTH - 1U)) {
			break;
		}

		tag = (u8)((raw[off] >> 5U) & 0x07U);
		blk_len = (u8)(raw[off] & 0x1FU);
		off = (u8)(off + 1U); /* advance past header byte */

		/* Payload must not overflow the data block region */
		if ((u8)(off + blk_len) > dtd_start) {
			break; /* malformed — stop iteration */
		}

		switch (tag) {
		case CEA_TAG_AUDIO:
			cea_parse_audio_block(&raw[off], blk_len, info);
			break;
		case CEA_TAG_VIDEO:
			cea_parse_video_block(&raw[off], blk_len, info);
			break;
		case CEA_TAG_VSDB:
			cea_parse_vsdb(&raw[off], blk_len, info);
			break;
		case CEA_TAG_SPEAKER_ALLOC:
			cea_parse_speaker_alloc(&raw[off], blk_len, info);
			break;
		case CEA_TAG_EXTENDED:
		default:
			/* Extended or reserved data block — skip payload */
			break;
		}
		/* Guard against u8 wrap-around before advancing */
		if (blk_len > (u8)((u8)(EDID_LENGTH - 1U) - off)) {
			break;
		}
		off = (u8)(off + blk_len); /* advance to next block */
	}
}

/*
 * cea_parse_dtds - Decode 18-byte Detailed Timing Descriptors in a CEA block
 * @raw: 128-byte CEA extension block buffer
 * @dtd_start: byte offset of the first DTD (raw[2]); 0 means no DTDs
 * @info: destination CEA info structure
 *
 */
static void cea_parse_dtds(const u8 *raw, u8 dtd_start, struct iegd_cea_block_info *info)
{
	u8 off = dtd_start;
	u8 count = 0U;

	if (dtd_start == 0U) {
		return; /* byte 2 == 0: no DTDs present */
	}

	/* dtd_start must leave room for at least one 18-byte descriptor */
	if (dtd_start > (u8)((u8)EDID_LENGTH - 1U - (u8)EDID_DESCRIPTOR_LEN)) {
		return;
	}

	while ((off <= (u8)((u8)EDID_LENGTH - 1U - (u8)EDID_DESCRIPTOR_LEN)) && (count < (u8)CEA_MAX_DTDS)) {
		/* Padding / terminator: first two bytes both zero */
		if ((raw[off] == 0U) && (raw[(u8)(off + 1U)] == 0U)) {
			break;
		}
		edid_decode_dtd(&raw[off], &info->dtds[count]);
		count++;
		off = (u8)(off + (u8)EDID_DESCRIPTOR_LEN);
	}
	info->num_dtds = count;
}

/**
 * edid_parse_cea_block - Parse a 128-byte CEA-861 extension block
 *
 * @raw: in : 128-byte buffer containing the CEA extension block
 *             (second 128-byte block read from the display device)
 * @cea: out: caller-allocated destination structure; zeroed on entry
 *
 * Validates the CEA extension tag (byte 0 must be 0x02) and the block
 * checksum, then decodes the capability flags (byte 3), the data block
 * collection (bytes 4 .. d-1), and any embedded Detailed Timing
 * Descriptors (bytes d .. 125) into the provided @cea structure.
 *
 * Returns  0 on success
 *         -EINVAL on NULL pointer, tag mismatch, or checksum failure
 */
static int edid_parse_cea_block(const u8 *raw, struct iegd_cea_block_info *cea)
{
	int res = 0;
	u8 dtd_start = 0U;
	u8 caps = 0U;

	if ((!raw) || (!cea)) {
		return -EINVAL;
	}

	/* Verify CEA extension block tag */
	if (raw[CEA_OFF_TAG] != (u8)CEA_EXT_TAG) {
		ERR("iegd: Unexpected CEA extension tag 0x%02X (expected 0x02)\n", (unsigned int)raw[CEA_OFF_TAG]);
		return -EINVAL;
	}

	/* Verify block checksum (reuses base-block checksum rule: sum of 128 bytes == 0) */
	res = edid_verify_checksum(raw);
	if (res != 0) {
		ERR("iegd: CEA extension block checksum failed\n");
		return res;
	}

	/* Byte 1: CEA-861 revision */
	cea->cea_revision = raw[CEA_OFF_REVISION];

	/*
	 * Byte 2: byte offset d of the first 18-byte DTD.
	 * 0 means no DTDs and no data block collection.
	 * 4 means no data blocks but DTDs may start at byte 4.
	 */
	dtd_start = raw[CEA_OFF_DTD_START];

	if ((dtd_start != 0U) && (dtd_start < CEA_DATA_BLK_OFF)) {
		ERR("iegd: Invalid CEA DTD start offset %u\n", (unsigned int)dtd_start);
		return -EINVAL;
	}

	/* Byte 3: capability and native-DTD-count flags */
	caps = raw[CEA_OFF_CAPABILITIES];
	cea->underscan = (u8)((caps & (u8)CEA_CAP_UNDERSCAN) != 0U ? 1U : 0U);
	cea->basic_audio = (u8)((caps & (u8)CEA_CAP_BASIC_AUDIO) != 0U ? 1U : 0U);
	cea->ycbcr444 = (u8)((caps & (u8)CEA_CAP_YCBCR444) != 0U ? 1U : 0U);
	cea->ycbcr422 = (u8)((caps & (u8)CEA_CAP_YCBCR422) != 0U ? 1U : 0U);
	cea->num_native_dtds = (u8)(caps & 0x0FU);

	/* Decode data block collection (bytes 4 .. dtd_start-1) */
	cea_parse_data_blocks(raw, dtd_start, cea);

	/* Decode embedded DTDs (bytes dtd_start .. 125) */
	cea_parse_dtds(raw, dtd_start, cea);

	return 0;
}

/**
 * iegd_gmbus_reset_bus - Reset GMBUS bus/interface
 * @dev: in: IEGD device structure
 *
 * Reset GMBUS to bring the bus back to an idle state
 * after bus errors or at initialization.
 */
static void iegd_gmbus_reset_bus(struct iegd_device *dev)
{
	if (!dev) {
		return;
	}

	/* Reset GMBUS */
	hal_write_reg(GMBUS0, 0);
	hal_write_reg(GMBUS4, 0);
}

/**
 * iegd_gmbus_init - Initialize HDMI GMBUS
 * @dev: in : IEGD device structure
 * @port: in : DDI port number, used for GMBUS mapping
 *
 * Initializes the GMBUS for I2C communication in HDMI.
 * I2C is used for reading EDID from connected display device.
 *
 * Return: 0 on success, negative error code on failure
 */
static int iegd_gmbus_init(struct iegd_device *dev, u8 port)
{
	const struct iegd_gmbus_map_ops *gmbus_ops = NULL;
	const u32 *pin_map = NULL;
	u32 gmbus0 = 0;

	if (!dev) {
		ERR("iegd: Invalid device pointer\n");
		return -EINVAL;
	}

	gmbus_ops = dev->platform_desc->gmbus_map_ops;
	pin_map = gmbus_ops && gmbus_ops->pin_map ? gmbus_ops->pin_map() : NULL;
	if (!pin_map) {
		ERR("iegd: GMBUS not supported on platform %s\n", dev->platform_desc->name);
		return -EINVAL;
	}
	if (port >= MAX_DDI_PORTS || !pin_map[port]) {
		ERR("iegd: Invalid port number %d on platform %d\n", port, dev->platform);
		return -EINVAL;
	}
	gmbus0 = pin_map[port];

	iegd_gmbus_reset_bus(dev);

	/* Set DDC clock frequency */
	gmbus0 |= GMBUS_RATE_100KHZ;

	hal_write_reg(GMBUS0, gmbus0);

	return 0;
}

/**
 * iegd_gmbus_i2c_transfer - Transfer a single or multiple I2C messages over GMBUS
 *
 * @dev: in: IEGD device structure
 * @msgs: in : I2C messages to be transmitted
 * @num: in : Number of messages to be transmitted
 *
 * Return: 0 on successful I2C transaction, negative error code on failure
 */
static int iegd_gmbus_i2c_transfer(struct iegd_device *dev, struct iegd_gmbus_i2c_msg *msgs, int num)
{
	unsigned int loop = 0;
	unsigned int len = 0;
	unsigned int i = 0;
	u32 val = 0;
	int res = 0;
	u8 *buf = NULL;

	if (!dev || !msgs || num <= 0) {
		return -EINVAL;
	}

	/* Wait for Bus Idle before start of any transaction */
	res = hal_wait_for_clear_reg(GMBUS2, GMBUS_ACTIVE, GMBUS_TXN_TIMEOUT);
	if (res) {
		ERR("iegd: Warning : GMBUS Bus is not idle %d\n", res);
		return res;
	}
	hal_write_reg(GMBUS4, (GMBUS_HW_RDY_EN | GMBUS_IDLE_EN | GMBUS_NAK_EN));

	for (i = 0; i < num; i++) {

		if (!msgs[i].buf || msgs[i].len == 0 || msgs[i].len > MAX_I2C_MESSAGE_SIZE) {
			return -EINVAL;
		}

		if (IEGD_EDID_I2C_WRITE == msgs[i].transfer_dir) {
			len = msgs[i].len;
			loop = 0;
			val = 0;

			/* Write First 4 byte data */
			buf = msgs[i].buf;
			while (len && loop < 4) {
				val |= (u32)(*buf++) << (8 * loop++);
				len--;
			}
			hal_write_reg(GMBUS3, val);

			/* Set Slave address and Enable transfer */
			val = ((msgs[i].slave_addr << GMBUS_SLAVE_ADDR_SHIFT) | (msgs[i].len << GMBUS_BYTE_COUNT_SHIFT) |
				   (GMBUS_CYCLE_NO_INDEX_STOP) | GMBUS_SLAVE_WRITE | GMBUS_SW_RDY);
			hal_write_reg(GMBUS1, val);

			res = hal_wait_for_set_reg(GMBUS2, GMBUS_HW_RDY, GMBUS_TXN_TIMEOUT);
			if (res) {
				hal_read_reg(GMBUS2, &val);
				ERR("iegd: GMBUS %s during first write transaction\n", (val & GMBUS_NAK) ? "NAK" : "timed out");
				iegd_gmbus_reset_bus(dev);
				return res;
			}
			/* Wait for the write cycle to finish before programming next transaction */
			res = hal_wait_for_clear_reg(GMBUS2, GMBUS_ACTIVE, GMBUS_TXN_TIMEOUT);
			if (res) {
				ERR("iegd: GMBUS offset-write: bus did not go idle after write cycle programming");
				iegd_gmbus_reset_bus(dev);
				return res;
			}

			/* Write remaining bytes */
			while (len) {
				val = 0;
				loop = 0;
				/* Send remaining bytes */
				do {
					val |= (u32)(*buf++) << (8 * loop++);
					len--;
				} while (len && loop < 4);
				hal_write_reg(GMBUS3, val);

				/* Wait for transmission to be completed */
				res = hal_wait_for_set_reg(GMBUS2, GMBUS_HW_RDY, GMBUS_TXN_TIMEOUT);
				if (res) {
					hal_read_reg(GMBUS2, &val);
					ERR("iegd:GMBUS %s during write transaction\n", (val & GMBUS_NAK) ? "NAK" : "timed out");
					iegd_gmbus_reset_bus(dev);
					return res;
				}
			}
		} else if (IEGD_EDID_I2C_READ == msgs[i].transfer_dir) {
			len = msgs[i].len;
			buf = msgs[i].buf;

			/*  Set Slave address and Enable transfer */
			val = ((msgs[i].slave_addr << GMBUS_SLAVE_ADDR_SHIFT) | (msgs[i].len << GMBUS_BYTE_COUNT_SHIFT) |
				   (GMBUS_CYCLE_NO_INDEX_STOP) | GMBUS_SLAVE_READ | GMBUS_SW_RDY);
			hal_write_reg(GMBUS1, val);

			/* Wait for the transaction to actually start before polling HW_RDY,
			 * otherwise HW_RDY can be observed as already set (from command accept)
			 * and GMBUS3 may return 0 for the first word. */
			res = hal_wait_for_set_reg(GMBUS2, GMBUS_ACTIVE, GMBUS_TXN_TIMEOUT);
			if (res) {
				ERR("iegd: GMBUS read: bus did not enter active state after read cycle programming\n");
				iegd_gmbus_reset_bus(dev);
				return res;
			}

			while (len) {
				/* Wait for HW Ready or NAK */
				res = hal_wait_for_set_reg(GMBUS2, GMBUS_HW_RDY, GMBUS_TXN_TIMEOUT);
				if (res) {
					hal_read_reg(GMBUS2, &val);
					ERR("iegd:GMBUS %s during read transaction\n", (val & GMBUS_NAK) ? "NAK" : "timed out");
					iegd_gmbus_reset_bus(dev);
					return res;
				}

				/* Read GMBUS Data buffer register */
				hal_read_reg(GMBUS3, &val);
				loop = 0;

				do {
					*buf++ = val & 0xff;
					val >>= 8;
				} while (--len && ++loop < 4);
			}
		} else {
			return -EINVAL;
		}

		/* Generate Stop Condition */
		val = GMBUS_SW_RDY | GMBUS_CYCLE_STOP;
		hal_write_reg(GMBUS1, val);
		/* Check for Bus Idle */
		res = hal_wait_for_clear_reg(GMBUS2, GMBUS_ACTIVE, GMBUS_TXN_TIMEOUT);
		if (res) {
			ERR("iegd: GMBUS Bus is not idle after STOP %d\n", res);
		}
	}

	return res;
}

/* ================================================================
 * DisplayPort AUX Channel Interface
 * ================================================================ */

/**
 * aux_i2c_xfer_with_retry - Execute AUX I2C transfer with DEFER retry logic
 * @port: in : port number
 * @txbuf: transmit buffer with AUX message header and optional data
 * @tx_size: number of bytes to transmit
 * @rxbuf: receive buffer for reply
 * @rx_size: size of receive buffer
 * @rx_bytes: output - actual bytes received
 *
 * Performs AUX transfer with automatic retry on DEFER response.
 * Returns 0 on ACK, negative error code on NACK/timeout/error.
 */
static int aux_i2c_xfer_with_retry(struct iegd_device *dev, const struct display_proto_ops *proto_ops, u8 port,
								   const u8 *txbuf, int tx_size, u8 *rxbuf, int rx_size, int *rx_bytes)
{
	u8 reply_code = 0;
	int retry = 0;
	int res = 0;

	if (!proto_ops || !proto_ops->aux_i2c_xfer) {
		return -EOPNOTSUPP;
	}

	/* Retry loop for DEFER responses */
	for (retry = 0; retry < DP_AUX_I2C_DEFER_MAX_RETRIES; retry++) {
		/* Issue the I2C-over-AUX transaction through the protocol ops */
		res = proto_ops->aux_i2c_xfer(dev, port, txbuf, tx_size, rxbuf, rx_size);
		if (res < 0) {
			DBG("iegd: AUX transport error %d, retrying attempt %d\n", res, retry + 1);
			oal_msleep(AUXBUS_TXN_TIMEOUT);
			continue; /* Retry */
		}

		*rx_bytes = res;
		/* Parse reply, Check for ACK/NACK/DEFER */
		if (*rx_bytes < 1) {
			ERR("iegd: AUX reply too short: %d bytes\n", *rx_bytes);
			return -EIO;
		}

		reply_code = (rxbuf[0] >> 4) & 0xF;

		if (DP_AUX_I2C_REPLY_ACK == reply_code) {
			return 0; /* Success */
		} else if (DP_AUX_I2C_REPLY_DEFER == reply_code) {
			DBG("iegd: AUX I2C DEFER, retry %d\n", retry);
			oal_udelay(DP_AUX_I2C_DEFER_DELAY_US);
			continue; /* Retry */
		} else {
			ERR("iegd: AUX I2C NAK/error: reply=0x%x\n", rxbuf[0]);
			return -EIO;
		}
	}
	/* Check if all retries exhausted */
	ERR("iegd: AUX I2C max retries exceeded (DEFER or transport errors)\n");
	return -ETIMEDOUT;
}

/**
 * aux_i2c_transfer - Transfer I2C messages over DisplayPort AUX channel
 * @port: in : port number
 * @msgs: I2C messages to transfer
 * @num: number of messages
 *
 * Implements I2C-over-AUX protocol for DisplayPort EDID reads.
 *
 * Returns 0 on success, negative error code on failure.
 */
static int aux_i2c_transfer(struct iegd_device *dev, const struct display_proto_ops *proto_ops, u8 port,
							struct iegd_gmbus_i2c_msg *msgs, int num)
{
	u8 txbuf[AUX_MAX_PAYLOAD_BYTES] = {0};
	u8 rxbuf[AUX_MAX_PAYLOAD_BYTES] = {0};
	int remaining_bytes = 0;
	bool use_mot = false;
	int recv_bytes = 0;
	int chunk_size = 0;
	int copy_idx = 0;
	int tx_size = 0;
	int offset = 0;
	int res = 0;
	int i = 0;

	if (!msgs || num <= 0) {
		return -EINVAL;
	}

	for (i = 0; i < num; i++) {

		if (!msgs[i].buf || msgs[i].len == 0 || msgs[i].len > MAX_I2C_MESSAGE_SIZE) {
			return -EINVAL;
		}
		remaining_bytes = msgs[i].len;
		offset = 0;

		/* Each AUX message can send/receive in 16 bytes chunk */
		while (remaining_bytes > 0) {
			chunk_size = (remaining_bytes < AUX_I2C_MAX_CHUNK_SIZE) ? remaining_bytes : AUX_I2C_MAX_CHUNK_SIZE;

			/* Build AUX message header (4 bytes) and transmit data */
			txbuf[1] = (u8)((msgs[i].slave_addr >> 8) & 0xFF);
			txbuf[2] = (u8)(msgs[i].slave_addr & 0xFF);
			txbuf[3] = (u8)(chunk_size - 1);

			if (IEGD_EDID_I2C_WRITE == msgs[i].transfer_dir) {
				use_mot = (remaining_bytes > AUX_I2C_MAX_CHUNK_SIZE) || (i < num - 1);
				txbuf[0] = (u8)(use_mot ? DP_AUX_I2C_WRITE_MOT : DP_AUX_I2C_WRITE) << 4;

				for (copy_idx = 0; copy_idx < chunk_size; copy_idx++) {
					txbuf[copy_idx + 4] = msgs[i].buf[offset + copy_idx];
				}
				tx_size = DP_AUX_HEADER_SIZE + chunk_size;

				res = aux_i2c_xfer_with_retry(dev, proto_ops, port, txbuf, tx_size, rxbuf, sizeof(rxbuf), &recv_bytes);
				if (res < 0) {
					return res;
				}

			} else if (IEGD_EDID_I2C_READ == msgs[i].transfer_dir) {
				use_mot = (remaining_bytes > AUX_I2C_MAX_CHUNK_SIZE) || (i < num - 1);
				txbuf[0] = (u8)(use_mot ? DP_AUX_I2C_READ_MOT : DP_AUX_I2C_READ) << 4;
				tx_size = DP_AUX_HEADER_SIZE;

				res = aux_i2c_xfer_with_retry(dev, proto_ops, port, txbuf, tx_size, rxbuf, sizeof(rxbuf), &recv_bytes);
				if (res < 0) {
					return res;
				}

				/* Validate reply has at least the header byte */
				if (recv_bytes < 1) {
					ERR("iegd: AUX I2C read reply missing header byte\n");
					return -EIO;
				}

				/* Copy received data (skip 1-byte reply header) */
				recv_bytes -= 1;
				if (recv_bytes > chunk_size) {
					recv_bytes = chunk_size;
				} else if (recv_bytes < chunk_size) {
					ERR("iegd: AUX I2C short read: expected %d, received %d\n", chunk_size, recv_bytes);
					return -EIO;
				}
				for (copy_idx = 0; copy_idx < recv_bytes; copy_idx++) {
					msgs[i].buf[offset + copy_idx] = rxbuf[copy_idx + 1];
				}
			} else {
				return -EINVAL;
			}
			/* Advance to next chunk */
			offset += chunk_size;
			remaining_bytes -= chunk_size;

		} /* End of while (remaining_bytes > 0) */
	}

	return 0;
}

/**
 * iegd_edid_init - One-time initialisation of iegd edid, to be called once before calling iegd_get_edid()
 */
void iegd_edid_init(void)
{
	if (false == gmbus_sync.init) {
		oal_mutex_init(&gmbus_sync.lock);
		gmbus_sync.init = true;
	}

	if (false == aux_sync.init) {
		oal_mutex_init(&aux_sync.lock);
		aux_sync.init = true;
	}
}

/**
 * iegd_get_edid - Get the edid information of connected display device
 *
 * @dev:  in : IEGD device structure
 * @port: in : port number
 * @is_dp:in : Connector type, 1 for dp, 0 for hdmi
 * @info: out: Extracted EDID info
 *
 * Return: 0 if EDID is successfully read and parsed, negative error code if I2C transaction or EDID parsing fails.
 */
int iegd_get_edid(struct iegd_device *dev, u8 port, const struct display_proto_ops *proto_ops,
				  struct iegd_edid_info *info)
{
	struct iegd_gmbus_i2c_msg msg[2];
	bool is_dp = proto_ops && (proto_ops->panel_type == DISPLAY_PANEL_DP);
	u8 write_buf = 0;
	u8 *data = NULL;
	int res = 0;

	if (!dev || !info || !proto_ops || port > IEGD_MAX_PORT) {
		return -EINVAL;
	}

	if (!gmbus_sync.init || !aux_sync.init) {
		ERR("iegd: Get edid called without initialization\n");
		return -EINVAL;
	}

	*info = (struct iegd_edid_info){0};

	data = (u8 *)oal_zalloc((size_t)(EDID_LENGTH * 2U)); /* Base and Extended block */
	if (!data) {
		return -ENOMEM;
	}

	if (!is_dp) {
		oal_mutex_lock(&gmbus_sync.lock);

		res = iegd_gmbus_init(dev, port);
		if (res < 0) {
			goto out_hdmi;
		}

		/* Use GMBUS for HDMI port */
		msg[0].slave_addr = IEGD_EDID_SLAVE_ADDR;
		msg[0].transfer_dir = IEGD_EDID_I2C_WRITE;
		msg[0].len = 1;
		write_buf = 0;
		msg[0].buf = &write_buf;

		msg[1].slave_addr = IEGD_EDID_SLAVE_ADDR;
		msg[1].transfer_dir = IEGD_EDID_I2C_READ;
		msg[1].len = EDID_LENGTH;
		msg[1].buf = data;
		res = iegd_gmbus_i2c_transfer(dev, &msg[0], 2);
		if (res < 0) {
			ERR("iegd: GMBUS I2C transfer failed: %d\n", res);
			goto out_hdmi;
		}

		res = edid_parse_base_block(&data[0], info);
		if (res < 0) {
			INFO("iegd: EDID parsing failed with error code %d\n", res);
			goto out_hdmi;
		}
		/* Check for EDID additional block */
		if (info->num_extensions > 0) {
			write_buf = 0x80;
			msg[0].buf = &write_buf;
			msg[1].buf = &data[EDID_LENGTH];

			res = iegd_gmbus_i2c_transfer(dev, &msg[0], 2);
			if (res < 0) {
				ERR("iegd: GMBUS I2C transfer failed for second EDID block %d\n", res);
				goto out_hdmi;
			}

			res = edid_parse_cea_block(&data[EDID_LENGTH], &info->cea);
			if (res < 0) {
				ERR("iegd: CEA extension block parsing failed: %d\n", res);
				res = 0; /* non-fatal: base block data remains valid */
			} else {
				info->cea_valid = 1U;
			}
		}
	out_hdmi:
		oal_mutex_unlock(&gmbus_sync.lock);

	} else {
		oal_mutex_lock(&aux_sync.lock);

		/* Use AUX bus for display port */
		msg[0].slave_addr = IEGD_EDID_SLAVE_ADDR;
		msg[0].transfer_dir = IEGD_EDID_I2C_WRITE;
		msg[0].len = 1;
		write_buf = 0;
		msg[0].buf = &write_buf;

		msg[1].slave_addr = IEGD_EDID_SLAVE_ADDR;
		msg[1].transfer_dir = IEGD_EDID_I2C_READ;
		msg[1].len = EDID_LENGTH;
		msg[1].buf = data;

		res = aux_i2c_transfer(dev, proto_ops, port, &msg[0], 2);
		if (res < 0) {
			ERR("iegd: AUX I2C transfer failed: %d\n", res);
			goto out_dp;
		}

		res = edid_parse_base_block(&data[0], info);
		if (res < 0) {
			INFO("iegd: DP EDID parsing failed with error code %d\n", res);
			goto out_dp;
		}
		/* Check for EDID additional block */
		if (info->num_extensions > 0) {
			write_buf = 0x80;
			msg[0].buf = &write_buf;
			msg[1].buf = &data[EDID_LENGTH];

			res = aux_i2c_transfer(dev, proto_ops, port, &msg[0], 2);
			if (res < 0) {
				ERR("iegd: AUX I2C transfer failed for second EDID block %d\n", res);
				goto out_dp;
			}

			res = edid_parse_cea_block(&data[EDID_LENGTH], &info->cea);
			if (res < 0) {
				ERR("iegd: AUX/DP CEA extension block parsing failed: %d\n", res);
				res = 0;
			} else {
				info->cea_valid = 1U;
			}
		}
	out_dp:
		oal_mutex_unlock(&aux_sync.lock);
	}

	oal_free(data);
	return res;
}
