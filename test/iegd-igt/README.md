<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# IEGD-IGT

IEGD-IGT is a small native framework for running IEGD tests through `/dev/iegd`.
This README is focused on the
framework structure and how to run it.

## Folder Structure

```text
test/iegd-igt/
|-- Makefile
|-- README.md
|-- TESTING_STRATEGY.md
|-- run-tests.sh
|-- test-list.txt
|-- lib/
|   |-- iegd_ioctl.h        <- kernel ABI header (sourced directly from cmn/)
|   |-- iegd_igt_core.h/.c  <- test framework (runner, logging, macros)
|   |-- iegd_igt_lib.h/.c   <- driver ioctl wrappers
|   `-- iegd_igt_kmod.h/.c  <- kernel module load/unload helpers
|-- testcases/
|   |-- get_info_api.c
|   `-- core_module_load.c
|-- tools/
|   `-- iegd_igt_gettime.c  <- monotonic clock helper for run-tests.sh
`-- build/             <- build output (generated)
    |-- bin/
    |   |-- get_info_api
    |   |-- core_module_load
    |   `-- iegd_igt_gettime
    |-- lib/
    `-- testcases/
```

## Pictorial Flow

```text
Makefile
   |
   +--> builds lib/iegd_igt_core.c    (framework)
   +--> builds lib/iegd_igt_lib.c     (ioctl wrappers)
   +--> builds lib/iegd_igt_kmod.c    (module helpers)
   +--> builds testcases/get_info_api.c
   +--> builds testcases/core_module_load.c
   +--> builds tools/iegd_igt_gettime.c
   |
   `--> creates binaries: build/bin/get_info_api
                          build/bin/core_module_load
                          build/bin/iegd_igt_gettime

test-list.txt
   |
   `--> used by run-tests.sh

run-tests.sh
   |
   +--> reads enabled binaries from test-list.txt
   +--> expands subtests via --list-subtests
   +--> runs each subtest via --run-subtest
   +--> writes logs/, results.json, and report.html
   `--> returns exit 0 (all pass), 1 (any fail), 77 (all skipped)
```

## Prerequisites

- `gcc` — to build the test binaries
- `make`
- `awk`, `sed`, `grep` — standard POSIX tools used by `run-tests.sh` (present on all Linux systems)
- IEGD kernel module loaded and `/dev/iegd` present — required at runtime to run tests against the driver

The `ggtt_format` test runs without a loaded driver. It checks a userspace
reference PTE format defined in `testcases/ggtt_tgl_pte.h`; it does not compile
driver `.c` files or exercise the driver's encoder. Driver encoder behavior
requires a kernel-side test or an exposed driver interface.

## Manual Execution Procedure

```text
Build
  -> List subtests
  -> Run one subtest or full binary
  -> Check console output
```

### 1. Build

```bash
cd test/iegd-igt
make
```

### 2. List subtests

```bash
./build/bin/get_info_api --list-subtests
```

### 3. Run one subtest

```bash
sudo ./build/bin/get_info_api --run-subtest subtest_01_get_info_null_user_buf
```

### 4. Run full binary

```bash
sudo ./build/bin/get_info_api
```

### 5. Optional device override

```bash
sudo ./build/bin/get_info_api --device /dev/iegd0
```

## Automation Execution Procedure

```text
Build
  -> List suite entries
  -> Run run-tests.sh
  -> Review results directory
```

### 1. Build

```bash
cd test/iegd-igt
make
```

### 2. List enabled entries

```bash
./run-tests.sh -l
```

### 3. Run automation

```bash
sudo ./run-tests.sh
```

### 4. Optional filters

```bash
sudo ./run-tests.sh -t 'get_info_api'             # run only matching tests
sudo ./run-tests.sh -d /dev/iegd0 -o /tmp/iegd-results.json  # override device and output file
sudo ./run-tests.sh -s                             # print results as a formatted table
```

## Result Output

```text
test/iegd-igt/results/
`-- <timestamp>/
    |-- logs/
    |   `-- <binary>@<subtest>.log
    |-- results.json
    |-- report.html
    `-- selected-tests.txt
```

- `logs/` — one log file per subtest run
- `results.json` — machine-readable summary (total/pass/fail/skip + per-entry status)
- `report.html` — self-contained HTML report with inline logs; open in a browser
- `selected-tests.txt` — list of entries that were executed

## Makefile Targets

| Target | Description |
|---|---|
| `make` / `make all` | Build all test binaries |
| `make check` | Build then run all tests via `run-tests.sh` |
| `make debug` | Build with `-g -DDEBUGON` for debugging |
| `make clean` | Remove the `build/` directory |
| `make check-pci-ids-sync` | Fail if supported PCI IDs in `get_info_api.c` drift from `hal/pciids.h` (CI) |
