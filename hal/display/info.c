// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 *
 * Static display configuration file parser (monitor.conf).
 */

#include "oal.h"
#include "display/edid.h"

#define MONITOR_CONFIG_FILE "monitor.conf"
MODULE_FIRMWARE(MONITOR_CONFIG_FILE);

#define MAX_MODELINES 8

/**
 * is_space - Check if character is whitespace
 * @c: Character to check
 *
 * Return: true if whitespace, false otherwise
 */
static inline bool is_space(char c)
{
	return (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f');
}

/**
 * is_digit - Check if character is a decimal digit
 * @c: Character to check
 *
 * Return: true if digit (0-9), false otherwise
 */
static inline bool is_digit(char c) { return (c >= '0' && c <= '9'); }

/**
 * is_xdigit - Check if character is a hexadecimal digit
 * @c: Character to check
 *
 * Return: true if hex digit (0-9, a-f, A-F), false otherwise
 */
static inline bool is_xdigit(char c)
{
	return ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
}

/**
 * to_lower - Convert character to lowercase
 * @c: Character to convert
 *
 * Return: lowercase version of character if uppercase, unchanged otherwise
 */
static inline char to_lower(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return c;
}

/**
 * struct modeline_timing - Parsed Xorg-style modeline timing entry
 * @mode_name: Mode label from the configuration file
 * @pixel_clock: Pixel clock in kHz
 * @hdisplay: Horizontal active pixels
 * @hsync_start: Horizontal sync start
 * @hsync_end: Horizontal sync end
 * @htotal: Horizontal total pixels
 * @vdisplay: Vertical active lines
 * @vsync_start: Vertical sync start
 * @vsync_end: Vertical sync end
 * @vtotal: Vertical total lines
 */
struct modeline_timing
{
	char mode_name[64];
	u32 pixel_clock; // kHz
	u16 hdisplay;
	u16 hsync_start;
	u16 hsync_end;
	u16 htotal;
	u16 vdisplay;
	u16 vsync_start;
	u16 vsync_end;
	u16 vtotal;
};

/**
 * struct monitor_config - Parsed monitor.conf contents
 * @name: Monitor name string
 * @preferred_mode: Requested preferred mode name
 * @modelines: Parsed modeline entries
 * @modeline_count: Number of valid modelines in @modelines
 * @width_mm: Physical width in millimeters
 * @height_mm: Physical height in millimeters
 * @product_code: Monitor product code
 */
struct monitor_config
{
	char name[256];
	char preferred_mode[64];
	struct modeline_timing modelines[MAX_MODELINES];
	u8 modeline_count;
	u16 width_mm;
	u16 height_mm;
	u16 product_code; // Product code in hex
};

/**
 * skip_spaces_const - Skip leading whitespace in a bounded string
 * @str: Input string pointer
 * @max_len: Maximum number of characters to examine
 *
 * Return: pointer to first non-whitespace character or end of examined region
 */
static const char *skip_spaces_const(const char *str, size_t max_len)
{
	size_t i = 0;

	while (i < max_len && *str && is_space(*str)) {
		str++;
		i++;
	}
	return str;
}

/**
 * skip_keyword - Skip a non-whitespace keyword token
 * @str: Input string pointer
 * @end: Pointer to end of string
 *
 * Return: pointer past the keyword token
 */
static const char *skip_keyword(const char *str, const char *end)
{
	str = skip_spaces_const(str, end - str);
	while (str < end && !is_space(*str)) {
		str++;
	}
	return str;
}

/**
 * find_char - Find first occurrence of character in bounded string
 * @str: String to search
 * @c: Character to find
 * @max_len: Maximum number of characters to search
 *
 * Return: pointer to first occurrence of character, or NULL if not found
 */
static const char *find_char(const char *str, char c, size_t max_len)
{
	size_t i = 0;

	for (i = 0; i < max_len; i++) {
		if (str[i] == c) {
			return &str[i];
		}
		if (str[i] == '\0') {
			break;
		}
	}
	return NULL;
}

/**
 * extract_quoted_string - Extract string enclosed in double quotes
 * @src: Source string containing quoted text
 * @src_len: Length of source string
 * @dst: Destination buffer for extracted string
 * @dst_size: Size of destination buffer
 *
 * Return: 0 on success, -EINVAL if quotes not found or malformed
 */
static int extract_quoted_string(const char *src, size_t src_len, char *dst, size_t dst_size)
{
	const char *start = NULL;
	const char *end = NULL;
	size_t len = 0;

	start = find_char(src, '"', src_len);
	if (!start) {
		return -EINVAL;
	}

	start++;
	end = find_char(start, '"', src_len - (start - src));
	if (!end) {
		return -EINVAL;
	}

	len = end - start;
	if (len >= dst_size) {
		len = dst_size - 1;
	}

	oal_memcpy(dst, start, len);
	dst[len] = '\0';

	return 0;
}

/**
 * parse_uint - Parse unsigned decimal integer from string
 * @str: Pointer to string pointer (updated to position after number)
 * @end: Pointer to end of string
 * @value: Pointer to store parsed value
 *
 * Return: 0 on success, -EINVAL if no digits found, -ERANGE on overflow
 */
static int parse_uint(const char **str, const char *end, u32 *value)
{
	u32 result = 0;
	const char *p = *str;
	bool found_digit = false;

	p = skip_spaces_const(p, end - p);

	while (p < end && is_digit(*p)) {
		u32 digit = *p - '0';

		/* Check for overflow */
		if (result > (U32_MAX - digit) / 10) {
			return -ERANGE;
		}

		result = (result * 10) + digit;
		p++;
		found_digit = true;
	}

	if (!found_digit) {
		return -EINVAL;
	}

	*value = result;
	*str = p;
	return 0;
}

/**
 * parse_clock_mhz - Parse pixel clock value in MHz and convert to kHz
 * @str: Pointer to string pointer (updated to position after number)
 * @end: Pointer to end of string
 * @khz: Pointer to store parsed value in kHz
 *
 * Return: 0 on success, -EINVAL if invalid format, -ERANGE on overflow
 */
static int parse_clock_mhz(const char **str, const char *end, u32 *khz)
{
	u32 integral = 0, fractional = 0;
	const char *p = *str;
	int ret = 0;

	p = skip_spaces_const(p, end - p);

	/* Parse integer part */
	ret = parse_uint(&p, end, &integral);
	if (ret) {
		return ret;
	}

	/* Check for decimal point */
	if (p < end && *p == '.') {
		u32 frac_val = 0;
		u32 divisor = 1;
		const char *frac_start = ++p;

		while (p < end && is_digit(*p) && divisor < 1000) {
			frac_val = (frac_val * 10) + (*p - '0');
			divisor *= 10;
			p++;

			/* Limit fractional precision */
			if (divisor >= 1000) {
				/* Drain any remaining fractional digits */
				while (p < end && is_digit(*p)) {
					p++;
				}
				break;
			}
		}

		/* Convert fractional part to kHz */
		if (p > frac_start) {
			fractional = (frac_val * 1000) / divisor;
		}
	}

	/* integral * 1000 + fractional must fit in a u32 (fractional is below 1000) */
	if (integral > (U32_MAX - fractional) / 1000) {
		return -ERANGE;
	}
	*khz = ((integral * 1000) + fractional);
	*str = p;

	if (*khz == 0) {
		ERR("Invalid pixel clock: %u kHz\n", *khz);
		return -EINVAL;
	}
	return 0;
}

/**
 * parse_modeline - Parse Xorg-style modeline entry and add to config
 * @line: Line containing modeline definition
 * @line_len: Length of line
 * @config: Monitor config structure to populate
 *
 * Return: 0 on success, negative error code on failure
 */
static int parse_modeline(const char *line, size_t line_len, struct monitor_config *config)
{
	const char *p = line;
	const char *end = line + line_len;
	u32 values[8] = {0};
	int i = 0;
	int ret = 0;
	struct modeline_timing *ml = NULL;

	if (config->modeline_count >= MAX_MODELINES) {
		ERR("Too many modelines (max %d)\n", MAX_MODELINES);
		return -EINVAL;
	}

	ml = &config->modelines[config->modeline_count];

	/* Skip "Modeline" keyword */
	p = skip_keyword(p, end);

	/* Extract mode name */
	ret = extract_quoted_string(p, end - p, ml->mode_name, sizeof(ml->mode_name));
	if (ret) {
		return ret;
	}

	/* Move past the quoted mode name */
	p = find_char(p, '"', end - p);
	if (!p) {
		return -EINVAL;
	}
	p = find_char(p + 1, '"', end - (p + 1));
	if (!p) {
		return -EINVAL;
	}
	p++;

	/* Parse pixel clock (MHz -> kHz) */
	ret = parse_clock_mhz(&p, end, &ml->pixel_clock);
	if (ret) {
		return ret;
	}

	/* Parse 8 timing values */
	for (i = 0; i < 8; i++) {
		ret = parse_uint(&p, end, &values[i]);
		if (ret) {
			return ret;
		}

		/* Validate range for u16 */
		if (values[i] > U16_MAX) {
			return -ERANGE;
		}
	}

	ml->hdisplay = values[0];
	ml->hsync_start = values[1];
	ml->hsync_end = values[2];
	ml->htotal = values[3];
	ml->vdisplay = values[4];
	ml->vsync_start = values[5];
	ml->vsync_end = values[6];
	ml->vtotal = values[7];

	/* Validate timing relationships */
	if (ml->hsync_start < ml->hdisplay || ml->hsync_end < ml->hsync_start || ml->htotal < ml->hsync_end) {
		return -EINVAL;
	}

	if (ml->vsync_start < ml->vdisplay || ml->vsync_end < ml->vsync_start || ml->vtotal < ml->vsync_end) {
		return -EINVAL;
	}

	config->modeline_count++;
	return 0;
}

/**
 * parse_display_size - Parse DisplaySize line and extract physical dimensions
 * @line: Line containing DisplaySize definition
 * @line_len: Length of line
 * @config: Monitor config structure to populate
 *
 * Return: 0 on success, -EINVAL on parse error or out of range
 */
static int parse_display_size(const char *line, size_t line_len, struct monitor_config *config)
{
	const char *p = line;
	const char *end = line + line_len;
	u32 width = 0;
	u32 height = 0;
	int ret = 0;

	/* Skip "DisplaySize" keyword */
	p = skip_keyword(p, end);

	ret = parse_uint(&p, end, &width);
	if (ret || width > U16_MAX) {
		return -EINVAL;
	}

	ret = parse_uint(&p, end, &height);
	if (ret || height > U16_MAX) {
		return -EINVAL;
	}

	config->width_mm = width;
	config->height_mm = height;

	return 0;
}

/**
 * parse_product_code - Parse ProductCode line and extract hexadecimal value
 * @line: Line containing ProductCode definition
 * @line_len: Length of line
 * @config: Monitor config structure to populate
 *
 * Return: 0 on success, -EINVAL if no hex digits found, -ERANGE if out of range
 */
static int parse_product_code(const char *line, size_t line_len, struct monitor_config *config)
{
	const char *p = line;
	const char *end = line + line_len;
	const char *hex_start = NULL;
	u32 value = 0;

	/* Skip "ProductCode" keyword */
	p = skip_keyword(p, end);

	/* Skip whitespace */
	p = skip_spaces_const(p, end - p);

	/* Check for 0x prefix */
	if (p + 1 < end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		p += 2;
	}

	hex_start = p;

	/* Parse hex digits */
	while (p < end && is_xdigit(*p)) {
		u32 digit = is_digit(*p) ? (u32)(*p - '0') : (u32)(to_lower(*p) - 'a' + 10);

		/* Check for overflow (max 0xFFFF for 2 bytes) */
		if (value > 0xFFF) {
			return -ERANGE;
		}

		value = (value << 4) | digit;
		p++;
	}

	if (p == hex_start) {
		/* No hex digits found */
		return -EINVAL;
	}

	if (value > 0xFFFF) {
		return -ERANGE;
	}

	/* Store as u16 */
	config->product_code = (u16)value;

	return 0;
}

/**
 * parse_preferred_mode - Parse PreferredMode line and extract mode name
 * @line: Line containing PreferredMode definition
 * @line_len: Length of line
 * @config: Monitor config structure to populate
 *
 * Return: 0 on success, negative error code on failure
 */
static int parse_preferred_mode(const char *line, size_t line_len, struct monitor_config *config)
{
	const char *p = line;
	const char *end = line + line_len;

	/* Skip "PreferredMode" keyword */
	p = skip_keyword(p, end);

	/* Extract preferred mode name */
	return extract_quoted_string(p, end - p, config->preferred_mode, sizeof(config->preferred_mode));
}

/**
 * starts_with - Check if line starts with specified keyword
 * @line: Line to check
 * @len: Length of line
 * @keyword: Keyword to match
 *
 * Return: true if line starts with keyword (as complete token), false otherwise
 */
static bool starts_with(const char *line, size_t len, const char *keyword)
{
	size_t keyword_len = strlen(keyword);
	const char *p = skip_spaces_const(line, len);
	len -= (size_t)(p - line);
	line = p;

	if (len < keyword_len || memcmp(line, keyword, keyword_len) != 0) {
		return false;
	}

	/* Ensure keyword is not a prefix of a longer token */
	return (len == keyword_len || is_space(line[keyword_len]));
}

/**
 * parse_monitor_section - Parse [Monitor "name"] section header
 * @line: Line containing section header
 * @line_len: Length of line
 * @config: Monitor config structure to populate
 *
 * Return: 0 on success, -EINVAL if not a valid Monitor section
 */
static int parse_monitor_section(const char *line, size_t line_len, struct monitor_config *config)
{
	const char *p = line;
	size_t len = line_len;

	/* Trim leading whitespace */
	p = skip_spaces_const(p, len);
	len = line_len - (p - line);

	/* Look for [Monitor "name"] */
	if (len < 12 || p[0] != '[' || memcmp(p + 1, "Monitor", 7) != 0) {
		return -EINVAL; /* Not a Monitor section */
	}

	return extract_quoted_string(p, len, config->name, sizeof(config->name));
}

/**
 * load_monitor_config_firmware - Load and parse monitor.conf firmware file
 * @dev: IEGD device structure
 * @fw_name: Firmware filename to load
 * @config: Monitor config structure to populate with parsed data
 *
 * Return: 0 on success, negative error code on failure
 */
static int load_monitor_config_firmware(struct iegd_device *dev, const char *fw_name, struct monitor_config *config)
{
	const char *data = NULL, *line_start = NULL, *line_end = NULL;
	size_t remaining = 0, line_len = 0;
	const oal_firmware_t *fw = NULL;
	bool in_section = false;
	bool modeline_found = false;
	int ret = 0;

	ret = oal_request_firmware(&fw, fw_name, oal_pci_dev_to_device(dev->pdev));
	if (ret) {
		ERR("iegd: Failed to load monitor config %s: %d\n", fw_name, ret);
		return ret;
	}

	oal_memset(config, 0, sizeof(*config));

	data = oal_firmware_data(fw);
	remaining = oal_firmware_size(fw);
	line_start = data;

	while (remaining > 0) {
		/* Find end of line */
		line_end = memchr(line_start, '\n', remaining);
		if (!line_end) {
			line_end = data + oal_firmware_size(fw);
		}

		line_len = line_end - line_start;

		/* Skip CR if present (CRLF line endings) */
		if (line_len > 0 && line_start[line_len - 1] == '\r') {
			line_len--;
		}
		/* Trim leading whitespace once for the entire line */
		const char *trimmed = skip_spaces_const(line_start, line_len);
		size_t trimmed_len = line_len - (size_t)(trimmed - line_start);

		/* Skip empty lines and comments */
		if (trimmed_len > 0 && trimmed[0] != '#') {
			/* Try to parse as monitor section header first */
			if (trimmed[0] == '[' && starts_with(trimmed, trimmed_len, "[Monitor")) {
				/* Check for multiple monitor sections before modifying state */
				if (in_section) {
					ERR("Multiple [Monitor] sections are not supported\n");
					ret = -EINVAL;
					goto cleanup;
				}
				ret = parse_monitor_section(trimmed, trimmed_len, config);
				if (ret == 0) {
					/* Successfully parsed [Monitor "name"] */
					in_section = (config->name[0] != '\0');
				} else {
					/* Failed to parse monitor section header */
					ERR("Invalid Monitor section format\n");
					goto cleanup;
				}
			} else if (in_section) {
				if (starts_with(trimmed, trimmed_len, "Modeline")) {
					ret = parse_modeline(trimmed, trimmed_len, config);
					if (ret) {
						ERR("Failed to parse modeline: %d\n", ret);
						goto cleanup;
					}
					modeline_found = true;
				} else if (starts_with(trimmed, trimmed_len, "PreferredMode")) {
					ret = parse_preferred_mode(trimmed, trimmed_len, config);
					if (ret) {
						ERR("Failed to parse PreferredMode: %d\n", ret);
						goto cleanup;
					}
				} else if (starts_with(trimmed, trimmed_len, "DisplaySize")) {
					ret = parse_display_size(trimmed, trimmed_len, config);
					if (ret) {
						ERR("Failed to parse DisplaySize: %d\n", ret);
						goto cleanup;
					}
				} else if (starts_with(trimmed, trimmed_len, "ProductCode")) {
					ret = parse_product_code(trimmed, trimmed_len, config);
					if (ret) {
						ERR("Failed to parse ProductCode: %d\n", ret);
						goto cleanup;
					}
				}
			}
		}

		/* Move to next line */
		remaining -= (line_end - line_start);
		if ((line_end < data + oal_firmware_size(fw)) && (remaining > 0)) {
			remaining--; /* Skip newline */
			line_start = line_end + 1;
		} else {
			break;
		}
	}
cleanup:
	oal_release_firmware(fw);

	if (ret == 0 && (!modeline_found || config->modeline_count == 0)) {
		ERR("Invalid or incomplete monitor config\n");
		return -EINVAL;
	}

	if (ret == 0) {
		DBG("Loaded monitor: %s (%d modelines, preferred mode: %s ProductCode: 0x%04X)\n", config->name,
			config->modeline_count, config->preferred_mode, config->product_code);
	}

	return ret;
}

/**
 * iegd_get_display_info - Load and populate display information from monitor config
 * @dev: Pointer to the iegd device structure
 * @edid_info: Pointer to edid_info structure to be populated with display timing data
 *
 * This function loads the monitor configuration from the monitor.conf file
 * (expected at /lib/firmware/monitor.conf on the system), parses the modeline timings,
 * and populates the provided edid_info structure with the preferred display mode.
 * The function extracts detailed timing descriptor (DTD) information
 * including pixel clock, resolution, blanking intervals, sync timings, and physical
 * dimensions.
 *
 * The monitor configuration file uses Xorg-style syntax with sections containing:
 * - [Monitor "name"]: Section header with monitor name
 * - Modeline: Display timing definitions in Xorg modeline format
 * - PreferredMode: Optional preferred mode selection
 * - DisplaySize: Physical dimensions in millimeters
 *
 * Return: 0 on success, negative error code on failure
 *         -EINVAL if dev or edid_info is NULL, or if config is invalid/incomplete
 *         -ENOMEM if memory allocation for config structure fails
 */
int iegd_get_display_info(struct iegd_device *dev, struct iegd_edid_info *edid_info)
{
	struct modeline_timing *selected_ml = NULL;
	struct monitor_config *config = NULL;
	int i = 0;
	int ret = 0;

	if (!dev || !edid_info) {
		return -EINVAL;
	}

	config = oal_zalloc(sizeof(struct monitor_config));
	if (!config) {
		ERR("Failed to allocate monitor_config\n");
		return -ENOMEM;
	}

	/* Load monitor config */
	ret = load_monitor_config_firmware(dev, MONITOR_CONFIG_FILE, config);
	if (ret) {
		goto cleanup;
	}

	/* Select modeline: match PreferredMode or use first */
	selected_ml = &config->modelines[0]; // Default to first

	if (config->preferred_mode[0] != '\0') {
		for (i = 0; i < config->modeline_count; i++) {
			if (strcmp(config->modelines[i].mode_name, config->preferred_mode) == 0) {
				selected_ml = &config->modelines[i];
				break;
			}
		}
		if (i == config->modeline_count) {
			ERR("PreferredMode \"%s\" not found, falling back to first modeline\n", config->preferred_mode);
		}
	}

	DBG("Using modeline: %s (%ux%u @ %u kHz)\n", selected_ml->mode_name, selected_ml->hdisplay, selected_ml->vdisplay,
		selected_ml->pixel_clock);

	oal_memset(edid_info, 0, sizeof(*edid_info));

	strscpy(edid_info->monitor_name, config->name, sizeof(edid_info->monitor_name));

	/* Populate preferred DTD from selected modeline */
	edid_info->preferred_dtd.pixel_clock_khz = selected_ml->pixel_clock;
	edid_info->preferred_dtd.h_active = selected_ml->hdisplay;
	edid_info->preferred_dtd.v_active = selected_ml->vdisplay;

	/* Calculate blanking intervals */
	edid_info->preferred_dtd.h_blanking = selected_ml->htotal - selected_ml->hdisplay;
	edid_info->preferred_dtd.v_blanking = selected_ml->vtotal - selected_ml->vdisplay;

	/* Calculate sync timings */
	edid_info->preferred_dtd.h_front_porch = selected_ml->hsync_start - selected_ml->hdisplay;
	edid_info->preferred_dtd.h_sync_width = selected_ml->hsync_end - selected_ml->hsync_start;
	edid_info->preferred_dtd.v_front_porch = selected_ml->vsync_start - selected_ml->vdisplay;
	edid_info->preferred_dtd.v_sync_width = selected_ml->vsync_end - selected_ml->vsync_start;

	/* Physical dimensions */
	edid_info->preferred_dtd.h_image_mm = config->width_mm;
	edid_info->preferred_dtd.v_image_mm = config->height_mm;

	/* Convert mm to cm for screen size fields */
	edid_info->h_screen_cm = (u8)min_t(u32, (config->width_mm + 5) / 10, U8_MAX);
	edid_info->v_screen_cm = (u8)min_t(u32, (config->height_mm + 5) / 10, U8_MAX);

	/* Mark preferred DTD as valid */
	edid_info->preferred_dtd_valid = 1;

	/* Set digital input flag */
	edid_info->digital_input = 1;

	edid_info->product_code = config->product_code;

cleanup:
	if (config) {
		oal_free(config);
	}

	return ret;
}
