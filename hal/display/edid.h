
/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * EDID Read Functions
 * Needed for GMBUS initialization and communication
 * Needed for EDID Parsing
 */

#ifndef _DISPLAY_EDID_H_
#define _DISPLAY_EDID_H_

#include "iegd.h"

struct display_proto_ops;
#define EDID_LENGTH 128U		  /* bytes in one EDID block */
#define EDID_HEADER_LEN 8U		  /* fixed preamble length */
#define EDID_NUM_STD_TIMINGS 8U	  /* standard timing descriptor slots */
#define EDID_NUM_DESCRIPTORS 4U	  /* detail / monitor descriptor slots */
#define EDID_DESCRIPTOR_LEN 18U	  /* bytes per descriptor block */
#define EDID_MONITOR_NAME_LEN 14U /* max chars incl. NUL */
#define EDID_SERIAL_LEN 14U		  /* max chars incl. NUL */
#define EDID_MFR_ID_LEN 4U		  /* 3 chars + NUL */

/* ================================================================
 * CEA-861 Extension Block Definitions
 * ================================================================ */

#define CEA_EXT_TAG 0x02U	/* CEA-861 extension block tag       */
#define CEA_DATA_BLK_OFF 4U /* data block collection start byte  */

/* CEA data block tag codes (bits [7:5] of each block header byte) */
#define CEA_TAG_AUDIO 1U
#define CEA_TAG_VIDEO 2U
#define CEA_TAG_VSDB 3U
#define CEA_TAG_SPEAKER_ALLOC 4U
#define CEA_TAG_EXTENDED 7U /* sub-tag in payload byte 0 */

/* CEA capability flags (byte 3 of the CEA extension block) */
#define CEA_CAP_UNDERSCAN 0x80U	  /* underscan IT formats supported */
#define CEA_CAP_BASIC_AUDIO 0x40U /* basic audio supported */
#define CEA_CAP_YCBCR444 0x20U	  /* YCbCr 4:4:4 supported */
#define CEA_CAP_YCBCR422 0x10U	  /* YCbCr 4:2:2 supported */

#define CEA_SAD_LEN 3U			 /* bytes per Short Audio Descriptor */
#define CEA_SPEAKER_ALLOC_LEN 3U /* bytes in Speaker Allocation block */

/* Fixed-size array limits */
#define CEA_MAX_AUDIO_DESCS 10U
#define CEA_MAX_VIDEO_DESCS 20U
#define CEA_MAX_DTDS 6U
#define CEA_MAX_VSDB_LEN 28U /* max VSDB payload after 3-byte OUI */

/* Descriptor block tags */
#define EDID_DESC_DUMMY 0x10U
#define EDID_DESC_RANGE_LIMITS 0xFDU
#define EDID_DESC_MONITOR_NAME 0xFCU
#define EDID_DESC_SERIAL_NUM 0xFFU
#define EDID_DESC_DTD_MIN_CLOCK 0x01U /* pixel clock > 0 => it is a DTD */

/* EDID DTD flags bit definitions (EDID 1.3/1.4 spec) */
#define EDID_DTD_FLAG_VSYNC_POLARITY (1 << 2)	   /* Bit 2: VSync polarity (1=positive) */
#define EDID_DTD_FLAG_HSYNC_POLARITY (1 << 1)	   /* Bit 1: HSync polarity (1=positive) */
#define EDID_DTD_FLAG_SYNC_TYPE_MASK (0x03 << 3)   /* Bits 3-4: Sync signal type */
#define EDID_DTD_SYNC_TYPE_DIGITAL_SEP (0x03 << 3) /* Digital Separate Sync */

/* I2C transaction timeout:25 msec (2500 * 10 usec) */
#define GMBUS_TXN_TIMEOUT (2500)

/* I2C transaction timeout for AUX bus: 300 msec */
#define AUXBUS_TXN_TIMEOUT (300)

#define MAX_I2C_MESSAGE_SIZE (511)

/**
 * struct iegd_gmbus_i2c_msg - I2C-over-GMBUS transfer description
 * @slave_addr: 7-bit slave address, left-aligned for GMBUS use
 * @len: Transfer length in bytes
 * @buf: Data buffer for the transaction
 * @transfer_dir: Direction flag (read or write)
 */
struct iegd_gmbus_i2c_msg
{
	u16 slave_addr;
	u16 len;
	u8 *buf;
	u8 transfer_dir;
};

/**
 * struct edid_dtd - Detailed Timing Descriptor (18 bytes)
 */
struct edid_dtd
{
	u32 pixel_clock_khz; /* pixel clock in kHz */
	u16 h_active;		 /* horizontal active pixels */
	u16 h_blanking;		 /* horizontal blanking pixels */
	u16 v_active;		 /* vertical active lines	*/
	u16 v_blanking;		 /* vertical blanking lines */
	u16 h_front_porch;	 /* horizontal front porch */
	u16 h_sync_width;	 /* horizontal sync pulse width */
	u16 v_front_porch;	 /* vertical front porch */
	u16 v_sync_width;	 /* vertical sync pulse width */
	u16 h_image_mm;		 /* horizontal image size (mm) */
	u16 v_image_mm;		 /* vertical image size (mm) */
	u8 h_border;		 /* horizontal border */
	u8 v_border;		 /* vertical border */
	u8 flags;			 /* sync type / polarity flags	*/
};

/**
 * struct edid_range_limits - Monitor range limits (Descriptor tag 0xFD)
 */
struct edid_range_limits
{
	u8 min_vrate_hz;		 /* minimum vertical rate (Hz) */
	u8 max_vrate_hz;		 /* maximum vertical rate (Hz) */
	u8 min_hrate_khz;		 /* minimum horizontal rate (kHz) */
	u8 max_hrate_khz;		 /* maximum horizontal rate (kHz) */
	u16 max_pixel_clock_mhz; /* maximum pixel clock (MHz) */
};

/**
 * struct edid_std_timing - Decoded standard timing entry
 */
struct edid_std_timing
{
	u16 h_active;  /* horizontal active pixels */
	u16 v_active;  /* vertical active lines */
	u8 refresh_hz; /* vertical refresh rate (Hz) */
	u8 valid;	   /* 1 = slot is populated */
};
/**
 * struct edid_cea_sad - Short Audio Descriptor
 */
struct edid_cea_sad
{
	u8 format;			/* audio format code (bits [6:3] of byte 0)  */
	u8 max_channels;	/* maximum channel count (1–8) */
	u8 sample_rates;	/* supported sample rate bitmask (byte 1) */
	u8 bitdepth_or_bps; /* byte 2: bit-depth (LPCM) or max bit-rate */
};

/**
 * struct edid_cea_svd - Short Video Descriptor
 */
struct edid_cea_svd
{
	u8 vic;	   /* Video Identification Code (bits [6:0]) */
	u8 native; /* 1 = native mode (bit 7 of raw byte was set) */
};

/**
 * struct edid_cea_vsdb - Vendor Specific Data Block (CEA-861 §7.5.4)
 */
struct edid_cea_vsdb
{
	u32 ieee_oui;				  /* 24-bit IEEE OUI, little-endian */
	u8 payload[CEA_MAX_VSDB_LEN]; /* bytes following the OUI */
	u8 payload_len;				  /* valid bytes in payload[] */
};

/**
 * struct iegd_cea_block_info - Parsed CEA-861 extension block
 */
struct iegd_cea_block_info
{
	u8 cea_revision; /* CEA-861 revision number (byte 1) */

	/* Capability flags decoded from byte 3 */
	u8 underscan;		/* 1 = underscan IT formats supported */
	u8 basic_audio;		/* 1 = basic audio supported */
	u8 ycbcr444;		/* 1 = YCbCr 4:4:4 supported */
	u8 ycbcr422;		/* 1 = YCbCr 4:2:2 supported */
	u8 num_native_dtds; /* count of native DTDs (bits [3:0]) */

	/* Short Audio Descriptors */
	struct edid_cea_sad sads[CEA_MAX_AUDIO_DESCS];
	u8 num_sads;

	/* Short Video Descriptors */
	struct edid_cea_svd svds[CEA_MAX_VIDEO_DESCS];
	u8 num_svds;

	/* Vendor Specific Data Block */
	struct edid_cea_vsdb vsdb;
	u8 vsdb_valid;

	/* Speaker Allocation Data Block */
	u8 speaker_alloc[CEA_SPEAKER_ALLOC_LEN];
	u8 speaker_alloc_valid;

	/* Detailed Timing Descriptors embedded in this CEA block */
	struct edid_dtd dtds[CEA_MAX_DTDS];
	u8 num_dtds;
};

/**
 * struct iegd_edid_info - Top-level parsed EDID structure
 */
struct iegd_edid_info
{
	char mfr_id[EDID_MFR_ID_LEN];
	u16 product_code;
	u32 serial_number;
	u8 mfg_week;
	u16 mfg_year;

	/* EDID version */
	u8 edid_version;
	u8 edid_revision;

	/* Video input */
	u8 digital_input; /* 1 = digital, 0 = analog  */
	u8 h_screen_cm;
	u8 v_screen_cm;
	u8 gamma_x100; /* (gamma - 1.0) * 100      */

	struct edid_dtd preferred_dtd;
	u8 preferred_dtd_valid;

	char monitor_name[EDID_MONITOR_NAME_LEN];
	char serial_str[EDID_SERIAL_LEN];

	struct edid_range_limits range;
	u8 range_valid;

	struct edid_std_timing std_timings[EDID_NUM_STD_TIMINGS];

	/* Extension count */
	u8 num_extensions;
	/* CEA-861 extension block (populated when num_extensions >= 1) */
	struct iegd_cea_block_info cea;
	u8 cea_valid;
};

void iegd_edid_init(void);
int iegd_get_edid(struct iegd_device *dev, u8 port, const struct display_proto_ops *proto_ops,
				  struct iegd_edid_info *info);

int iegd_get_display_info(struct iegd_device *dev, struct iegd_edid_info *edid_info);
#endif /* _DISPLAY_EDID_H_ */
