/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef _IEGD_DISPLAY_CAPS_H_
#define _IEGD_DISPLAY_CAPS_H_

#include "iegd_ioctl.h"

#ifndef __KERNEL__
#include <stdbool.h>
#endif

/*
 * IEGD_ENABLE_HDMI / IEGD_ENABLE_DP are always supplied by the build system
 * (see the top-level Makefile, which passes -DIEGD_ENABLE_*=<0|1>).  At least
 * one protocol must be enabled; enforce that as a compile-time assertion
 * rather than a preprocessor conditional.
 */
_Static_assert(IEGD_ENABLE_HDMI || IEGD_ENABLE_DP, "At least one display protocol must be enabled");

/**
 * iegd_supported_protocols_desc - Human-readable list of built-in protocols
 *
 * Return: Static string naming the protocols compiled into this build.
 */
static inline const char *iegd_supported_protocols_desc(void)
{
	if (IEGD_ENABLE_HDMI) {
		return IEGD_ENABLE_DP ? "HDMI, DP, DP/USB-C" : "HDMI";
	}

	return "DP, DP/USB-C";
}

/**
 * iegd_proto_is_dp - Check whether a protocol is DisplayPort-based
 * @proto: Requested display protocol
 *
 * Return: true for DP/DP-USB-C protocols, false otherwise.
 */
static inline bool iegd_proto_is_dp(enum iegd_display_proto proto)
{
	return proto == IEGD_PROTO_DP || proto == IEGD_PROTO_DP_USBC;
}

/**
 * iegd_proto_supported - Check whether a protocol is enabled in this build
 * @proto: Requested display protocol
 *
 * Return: true when the protocol is compiled in, false otherwise.
 */
static inline bool iegd_proto_supported(enum iegd_display_proto proto)
{
	if (proto == IEGD_PROTO_HDMI) {
		return IEGD_ENABLE_HDMI;
	}

	if (iegd_proto_is_dp(proto)) {
		return IEGD_ENABLE_DP;
	}

	return false;
}

/**
 * iegd_proto_name - Convert protocol enum to a short display string
 * @proto: Display protocol enum value
 *
 * Return: Stable human-readable protocol name.
 */
static inline const char *iegd_proto_name(enum iegd_display_proto proto)
{
	switch (proto) {
	case IEGD_PROTO_HDMI:
		return "HDMI";
	case IEGD_PROTO_DP:
		return "DP";
	case IEGD_PROTO_DP_USBC:
		return "DP/USB-C";
	default:
		return "unknown";
	}
}

/**
 * iegd_default_display_proto - Get build-default display protocol
 *
 * Return: HDMI when enabled, otherwise DP.
 */
static inline enum iegd_display_proto iegd_default_display_proto(void)
{
	return IEGD_ENABLE_HDMI ? IEGD_PROTO_HDMI : IEGD_PROTO_DP;
}

#endif /* _IEGD_DISPLAY_CAPS_H_ */