<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# Display Test Utilities

This directory contains userspace display test tools that exercise IEGD ioctls
for bring-up, framebuffer upload, and visual validation.

## Programs

### 1) `display_image_copy_bmp`

Loads a BMP (24-bit or 32-bit), converts it to XRGB8888 in userspace, and
copies it into the mapped back buffer before presenting with page flip.

Primary use:
- verify pixel-format correctness and image upload path.

Ioctls used:
- `IEGD_IOCTL_GET_DISPLAY_LIST`
- `IEGD_IOCTL_ALLOC_GPUVM`
- `IEGD_IOCTL_CLOSE_GPUVM`
- `IEGD_IOCTL_WAIT_PAGE_FLIP`
- `IEGD_IOCTL_PAGE_FLIP`

### 2) `play_intel_animation`

Generates a simple animated Intel logo in userspace (no external assets
required), and pushes each frame to the framebuffer.

Primary use:
- temporal update test (multiple frame uploads over time).

Ioctls used:
- `IEGD_IOCTL_GET_DISPLAY_LIST`
- `IEGD_IOCTL_ALLOC_GPUVM`
- `IEGD_IOCTL_CLOSE_GPUVM`
- `IEGD_IOCTL_WAIT_PAGE_FLIP`
- `IEGD_IOCTL_PAGE_FLIP`

### 3) `iegd_display_show_display_info`

Prints the active display geometry reported by the driver.

Primary use:
- quick sanity check of the display configuration after driver load.

Ioctls used:
- `IEGD_IOCTL_GET_DISPLAY_LIST`

## Build

Build all tools:

```bash
make -C test/display-test
```

Build one tool:

```bash
make -C test/display-test display_image_copy_bmp
```

## Example Usage

Show a BMP image:

```bash
./test/display-test/display_image_copy_bmp ./test/display-test/cat.bmp
```

Play animation once / loop:

```bash
./test/display-test/play_intel_animation
./test/display-test/play_intel_animation loop
```

