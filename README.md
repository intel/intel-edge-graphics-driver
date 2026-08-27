<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# Intel Edge Graphics Driver

Intel Edge Graphics Driver (IEGD) is a lightweight reference driver for Intel
Xe-architecture integrated GPUs. The driver is structured to support embedded
and real-time operating system porting, with a small Linux out-of-tree module
used as the reference implementation.

## Supported Hardware

IEGD currently supports Panther Lake (PTL) and Wildcat Lake (WCL) integrated
GPUs. Supported PCI device matching is defined in `ial/iegd_pci.c`.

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

Useful build targets:

```bash
make help       # list available targets
make debug      # build with debug symbols
make test       # build test programs only
make clean      # remove build artifacts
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
sudo ./test/iegd_mode_test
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
choosing DP and HDMI display components and generates a `.tar.gz` archive with
the selected configuration baked into the bundle.

Run the configurator locally:

```bash
make configurator
```

The command starts a local server at `http://127.0.0.1:8000` and attempts to
open a browser. In headless environments, open the URL manually. Generated
archives are saved under `tools/configurator/output/`.

