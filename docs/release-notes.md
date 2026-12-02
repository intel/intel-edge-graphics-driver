<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# IEGD Release Notes

## Purpose

This alpha release provides an open-source reference Linux graphics driver for
customer porting, integration study, and early evaluation. It is intended as a
source snapshot, not as a historical changelog.

## What's New Since Alpha 1

- **Added:** Tiger Lake (TGL) iGPU support, including display and render.
- **Added:** Multi-display support.
- **Added:** Kconfig-based build with per-platform selection.
- **Changed:** The userspace API (`cmn/iegd_ioctl.h`) is not compatible with
  Alpha 1: buffer ioctls are renamed to `*_GPUVM`, `SET_MODE` is removed, and
  display and exec behavior changed. See `docs/porting-guide.md`.
- **Fixed:** Display bring-up robustness and static-analysis findings.
- **Improved:** Test coverage.

## Supported Capabilities

- Character-device-based userspace interface through `/dev/iegd`.
- Buffer allocation, mapping, sharing, and cleanup paths.
- GPU execution queue and batchbuffer submission infrastructure.
- GGTT and PPGTT address-space management.
- DP or HDMI display bring-up with modesets during module load across multiple
  outputs, plus framebuffer scanout paths.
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
- TGL support is new and has had less validation than PTL and WCL.
- Performance, power management, suspend/resume, and error recovery behavior may
  be incomplete or platform-dependent.
- Security and robustness validation is ongoing.
- TGL: minor rendering corruption has been observed in the 3D cube demo, which
  is the only demo that uses a depth buffer.
- TGL: rendering on a dual-display system with both HDMI and DisplayPort has not
  yet been tested.
- The parallel-submission stress test (`iegd_parallel_submit_test`) can fail at
  higher load (for example, 16 threads and 100 iterations). It passes at the
  default settings. This has been seen on all platforms.

## Release Artifacts

- Source tree for the reference driver.
- Build system files (`Makefile` and `Kconfig`) and external-module build flow.
- Public UAPI headers under `cmn/`.
- HAL, OAL, and IAL source layers.
- Test programs and test scripts under `test/`.
- Documentation under `docs/`.
- Customer bundle configurator under `tools/configurator/`.
- License and security documentation.
