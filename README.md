<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# Intel Edge Graphics Driver

Intel Edge Graphics Driver (IEGD) is a lightweight reference driver for Intel
Xe-architecture integrated GPUs. The driver is structured to support embedded
and real-time operating system porting, with a small Linux out-of-tree module
used as the reference implementation.

## Supported Hardware

IEGD currently supports Panther Lake (PTL), Wildcat Lake (WCL), and Tiger Lake
(TGL) integrated GPUs. GPU rendering is available on TGL, PTL, and WCL when
built with `IEGD_ENABLE_RENDER=1`; OpenGL user-space integration also requires
`IEGD_ENABLE_OPENGL_FEATURES=1`. TGL does not support flat-CCS compression.
Supported PCI device matching is defined in `ial/iegd_pci.c`.

## Build

Build the kernel module and test programs from the repository root:

```bash
make -j$(nproc)
```

By default, the build uses the running kernel's headers from
`/lib/modules/$(uname -r)/build`. To build against a different kernel tree or
header package, set `KDIR`:

```bash
KDIR=/path/to/kernel/headers make -j$(nproc)
```

The driver features (platforms, DP, HDMI, EDID, rendering, sysfs controls) are
selected with Kconfig. The first build generates `.config` from `defconfig`
using the kernel's `scripts/kconfig/conf` tool from `KDIR`; if that tool is not
available, seed the configuration manually with `cp defconfig .config`. A `.config` made by
an older checkout can lack newer options; `make olddefconfig` adds them with
their defaults. To change the configuration:

```bash
make menuconfig   # interactive configuration
```

At least one platform (PTL/WCL or TGL) and one display protocol (HDMI or DP) must
stay enabled; `make` stops with an error otherwise.

`IEGD_ENABLE_<FEATURE>=...` on the `make` command line is rejected when it
disagrees with `.config`; use the Kconfig targets instead.

Useful build targets:

```bash
make help       # list available targets
make debug      # build with debug symbols
make test       # build test programs only
make clean      # remove build artifacts (keeps .config)
make mrproper   # remove build artifacts and .config
```

## Load the Driver

Build IEGD against the same kernel version that will load it. Before loading
IEGD, make sure other GPU drivers are not bound to the device. The `xe`, `i915`,
and `efifb` drivers can interfere with IEGD initialization.

For test systems, the kernel command line can blacklist the conflicting drivers:

```text
modprobe.blacklist=xe,i915 video=efifb:off
```

Load the module from the repository root:

```bash
sudo insmod ./iegd.ko
```

Confirm that the driver loaded and created its device node:

```bash
ls -l /dev/iegd
dmesg | tail
```

Unload the module when finished:

```bash
sudo rmmod iegd
```

## Run Test Programs

The default `make` target builds the test programs under `test/`. With the
driver loaded, run individual tests from the repository root, for example:

```bash
sudo ./test/iegd_info_test
sudo ./test/display-test/iegd_display_show_display_info
```

Some tests require display hardware access, render command submission, or a
loaded `/dev/iegd` device. See `test/README.md` for the test program inventory.

## Documentation

Public documentation:

- [docs/porting-guide.md](docs/porting-guide.md) covers architecture, OS
  abstraction layer guidance, IOCTL details, display subsystem notes, and the
  test-suite overview.
- [test/README.md](test/README.md) describes the user-space test programs.
- [tools/configurator/README.md](tools/configurator/README.md) describes the
  customer bundle configurator.

## Customer Bundle Configurator

The configurator is an optional packaging tool for producing a smaller source
bundle for a selected implementation configuration. It currently supports
choosing platforms (PTL/WCL, TGL), display components (DP, HDMI, EDID), and
rendering, and generates a `.tar.gz` archive that contains a matching Kconfig
`.config` and `defconfig`. At least one platform and one display protocol must
stay selected.

Run the configurator locally:

```bash
make configurator
```

The command starts a local server at `http://127.0.0.1:8000` and attempts to
open a browser. In headless environments, open the URL manually. Generated
archives are saved under `tools/configurator/output/`.

Multiple display configuration:
  Display outputs can be configured with `display0` through `display3`. Each
  parameter uses the format `DISPLAY-NAME,PIPE,WIDTH,HEIGHT,REFRESH`.
  The port and protocol are derived from the display name: `HDMI-N`, `DP-N`,
  or `DP_USBC-N` for DP Alt-mode over USB-C.
  Set width and height to 0 to use the display's EDID mode.

    `sudo insmod ./iegd.ko display0=HDMI-0,0,1920,1200,60 display1=DP_USBC-1,1,3840,2160,60`

  When no `displayN` parameters are provided, the legacy single-display
  parameters (`port`, `pipe`, `proto`, `width`, `height`, and `refresh`) are
  used. Display entries must be well-formed and use unique ports and pipes.
