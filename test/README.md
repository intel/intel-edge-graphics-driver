<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# IEGD Test Programs

This directory contains test programs for the Intel Edge Graphics Driver (IEGD).

## Test Programs

### 1. `iegd_info_test`
**Purpose**: Tests device information retrieval functionality.

**Features**:
- Tests `IEGD_IOCTL_GET_INFO` IOCTL command
- Displays vendor ID, device ID, and driver version
- Includes device identification (Intel PTL/BMG recognition)
- Decodes version numbers into readable format

**Usage**:
```bash
./iegd_info_test
```

**Sample Output**:
```
IEGD Device Information Test
============================
Successfully opened /dev/iegd

Retrieving device information...
✓ Device Info retrieved successfully:
  Vendor ID: 0x8086 (Intel Corporation)
  Device ID: 0xb08f (Intel Edge Graphics Device - PTL)
  Driver Version: 0x00000901 (v0.9.1)

Device information test completed successfully.
```

## Building

### Build all programs:
```bash
make test
```

### Build everything (kernel module + test programs):
```bash
make
```

### Clean all build artifacts:
```bash
make clean
```

## Prerequisites

1. IEGD kernel module must be loaded:
   ```bash
   sudo insmod ../iegd.ko
   ```

2. Device node must exist:
   ```bash
   ls -la /dev/iegd
   ```

## IOCTL Interface

The test programs use the shared IOCTL interface defined in `../cmn/iegd_ioctl.h`:

- `IEGD_IOCTL_GET_INFO` - Get device information (tested by `iegd_info_test`)

## Test Suite Organization

The tests are organized by functionality:

- **Device Information**: `iegd_info_test` - Basic device identification and driver version

This modular approach allows for:
- **Focused Testing**: Each program tests specific functionality
- **Easier Debugging**: Issues can be isolated to specific areas
- **Flexible Execution**: Run only the tests relevant to your development
- **Better Maintenance**: Changes to one area don't affect other tests

## Error Handling

All programs include comprehensive error handling:
- Device open failures
- IOCTL command failures  
- Parameter validation
- User-friendly error messages