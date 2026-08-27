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
MODULE_PARM_DESC(port, "DDI port number 0-3 (0=DDI-A, 1=DDI-B, default: 1)");

u32 iegd_pipe = 0;
module_param_named(pipe, iegd_pipe, uint, 0444);
MODULE_PARM_DESC(pipe, "Pipe number 0-3 (default: 0)");

uint iegd_proto = IEGD_ENABLE_HDMI ? IEGD_PROTO_HDMI : IEGD_PROTO_DP;
module_param_named(proto, iegd_proto, uint, 0444);
MODULE_PARM_DESC(proto, "Display protocol: 0=HDMI, 1=DP, 2=DP/USB-C (default: build default)");

uint iegd_fb_tiling = 2;
module_param_named(fb_tiling, iegd_fb_tiling, uint, 0444);
MODULE_PARM_DESC(fb_tiling, "Framebuffer tiling mode: 0=linear, 1=xtile, 2=tile4 (default: 2)");

u32 iegd_refresh = 60;
module_param_named(refresh, iegd_refresh, uint, 0444);
MODULE_PARM_DESC(refresh, "Display refresh rate in Hz (supported: 30, 60; DP also supports 3840x2160@60; default: 60)");
