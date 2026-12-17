/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_display_caps.h"
#include "hal.h"

/* Module parameter to enable debug on load */
bool iegd_debug_enabled = false;
module_param_named(debug_enabled, iegd_debug_enabled, bool, 0644);
MODULE_PARM_DESC(debug_enabled, "Enable debug messages on module load (default: false)");

/* Display initialization parameters */
u32 iegd_width = 0;
module_param_named(width, iegd_width, uint, 0444);
MODULE_PARM_DESC(width, "Display width in pixels (0=auto-detect from EDID, default: 0)");

u32 iegd_height = 0;
module_param_named(height, iegd_height, uint, 0444);
MODULE_PARM_DESC(height, "Display height in pixels (0=auto-detect from EDID, default: 0)");

u32 iegd_port = 1;
module_param_named(port, iegd_port, uint, 0444);
MODULE_PARM_DESC(
	port,
	"DDI port number (0=DDI-A, 1=DDI-B, ...; 0-3 on PTL/WCL, 0-2 on TGL, 0-4 with TGL Dekel PHY support, default: 1)");

u32 iegd_pipe = 0;
module_param_named(pipe, iegd_pipe, uint, 0444);
MODULE_PARM_DESC(pipe, "Pipe number 0-3 (default: 0)");

uint iegd_proto = IEGD_ENABLE_HDMI ? IEGD_PROTO_HDMI : IEGD_PROTO_DP;
module_param_named(proto, iegd_proto, uint, 0444);
MODULE_PARM_DESC(proto, "Display protocol: 0=HDMI, 1=DP, 2=DP/USB-C (default: build default)");

uint iegd_fb_tiling = IEGD_FB_TILING_AUTO;
module_param_named(fb_tiling, iegd_fb_tiling, uint, 0444);
MODULE_PARM_DESC(fb_tiling, "Framebuffer tiling mode: 0=linear, 1=xtile, 2=tile4, 3=tile-y (default: per-platform)");

u32 iegd_refresh = 60;
module_param_named(refresh, iegd_refresh, uint, 0444);
MODULE_PARM_DESC(refresh, "Display refresh rate in Hz (supported: 30, 60; DP also supports 3840x2160@60; default: 60)");

char *iegd_display0;
module_param_named(display0, iegd_display0, charp, 0444); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
MODULE_PARM_DESC(display0, "Display configuration: NAME,PIPE,WIDTH,HEIGHT,REFRESH (e.g. HDMI-0,0,1920,1200,60)");

char *iegd_display1;
module_param_named(display1, iegd_display1, charp, 0444); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
MODULE_PARM_DESC(display1, "Display configuration: NAME,PIPE,WIDTH,HEIGHT,REFRESH (e.g. DP_USBC-1,1,3840,2160,60)");

char *iegd_display2;
module_param_named(display2, iegd_display2, charp, 0444); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
MODULE_PARM_DESC(display2, "Display configuration: NAME,PIPE,WIDTH,HEIGHT,REFRESH");

char *iegd_display3;
module_param_named(display3, iegd_display3, charp, 0444); // NOLINT(bugprone-multi-level-implicit-pointer-conversion)
MODULE_PARM_DESC(display3, "Display configuration: NAME,PIPE,WIDTH,HEIGHT,REFRESH");

int iegd_parse_display_param(const char *spec, struct iegd_display_param *param)
{
	char buffer[128] = {0};
	char *cursor = buffer;
	char *field = NULL;
	char *name = NULL;
	char *port_str = NULL;
	u32 values[4] = {0};
	int i = 0;

	if (!spec || !param || strscpy(buffer, spec, sizeof(buffer)) < 0) {
		return -EINVAL;
	}

	name = strsep(&cursor, ",");
	if (!name) {
		return -EINVAL;
	}
	if (strncmp(name, "HDMI-", 5) == 0) {
		param->proto = IEGD_PROTO_HDMI;
		port_str = name + 5;
	} else if (strncmp(name, "DP_USBC-", 8) == 0) {
		param->proto = IEGD_PROTO_DP_USBC;
		port_str = name + 8;
	} else if (strncmp(name, "DP-", 3) == 0) {
		param->proto = IEGD_PROTO_DP;
		port_str = name + 3;
	} else {
		return -EINVAL;
	}
	if (!*port_str || kstrtou32(port_str, 10, &param->port) || param->port > IEGD_MAX_PORT) {
		return -EINVAL;
	}

	for (i = 0; i < ARRAY_SIZE(values); i++) { // NOLINT(readability-math-missing-parentheses)
		field = strsep(&cursor, ",");
		if (!field || !*field || kstrtou32(field, 10, &values[i])) {
			return -EINVAL;
		}
	}
	if (cursor || !iegd_proto_supported((enum iegd_display_proto)param->proto)) {
		return -EINVAL;
	}

	param->pipe = values[0];
	param->width = values[1];
	param->height = values[2];
	param->refresh = values[3];
	if (param->pipe > IEGD_MAX_PIPE || (param->refresh != 30 && param->refresh != 60)) {
		return -EINVAL;
	}

	return 0;
}
