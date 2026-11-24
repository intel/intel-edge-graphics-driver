<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# IEGD Release Notes

## Purpose

This alpha release provides an open-source reference Linux graphics driver for
customer porting, integration study, and early evaluation. It is intended as a
source snapshot, not as a historical changelog.

## Supported Capabilities

- Character-device-based userspace interface through `/dev/iegd`.
- Buffer allocation, mapping, sharing, and cleanup paths.
- GPU execution queue and batchbuffer submission infrastructure.
- GGTT and PPGTT address-space management.
- DP or HDMI display bring-up with a single modeset during module load, plus
  framebuffer scanout paths.
- Customer bundle configurator support for source package customization.
- Test programs and scripts under `test/` for smoke, render, memory, telemetry,
  display, and stress coverage.

## Platform Scope

- Supported platforms: TGL, PTL, and WCL iGPUs.
- Validated Linux kernel versions: v6.17 and v7.1. Other recent Linux kernel
  versions are expected to work but have not been validated for this release.
- Supported build environment: Linux host with compatible kernel headers and a C
  toolchain suitable for external kernel module builds.

## Known Limitations

- IEGD is released as reference software for evaluation and porting.
- Performance, power management, suspend/resume, and error recovery behavior may
  be incomplete or platform-dependent.
- Security and robustness validation is ongoing.

## Release Artifacts

- Source tree for the reference driver.
- Build system files and external-module build flow.
- Public UAPI headers under `cmn/`.
- HAL, OAL, and IAL source layers.
- Test programs and test scripts under `test/`.
- Documentation under `docs/`.
- Customer bundle configurator under `tools/configurator/`.
- License and security documentation.
