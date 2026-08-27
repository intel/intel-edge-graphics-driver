<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# IEGD Driver — RTOS Porting & Certification Guide

**Document revision:** `30cfc9a1d38224f734496e7986a2796366274996` (2026-08-19)

> This document is stamped against a specific git commit hash. When the
> driver source is updated, this document must be revised and re-stamped
> with the new commit hash. An out-of-date stamp indicates the document
> may not reflect the current source.

---

## Table of Contents

1. [Introduction](#1-introduction)
2. [Architecture Overview](#2-architecture-overview)
3. [IOCTL Interface Reference](#3-ioctl-interface-reference)
4. [OAL Porting Guide](#4-oal-porting-guide)
5. [Memory Architecture](#5-memory-architecture)
6. [Command Submission (Batch Buffers)](#6-command-submission-batch-buffers)
7. [GuC Firmware](#7-guc-firmware)
8. [Display Subsystem](#8-display-subsystem)
9. [Interrupt Handling](#9-interrupt-handling)
10. [Threading and Concurrency Model](#10-threading-and-concurrency-model)
11. [PCI Device Initialisation and Teardown](#11-pci-device-initialisation-and-teardown)
12. [Error Handling and Propagation](#12-error-handling-and-propagation)
13. [Build System and Dependencies](#13-build-system-and-dependencies)
14. [Test Suite Overview](#14-test-suite-overview)
15. [DO-178C / Avionics Safety Considerations](#15-do-178c--avionics-safety-considerations)


## 1. Introduction

IEGD (Intel Edge Graphics Driver) is a lightweight, standalone driver for
Intel Xe-architecture integrated GPUs targeting embedded and real-time
deployments. It is structured for portability outside the Linux kernel
mainline.

### 1.1 Supported Hardware

Supported-device matching is defined by the PCI ID table in
`ial/iegd_pci.c` (`iegd_pci_ids[]`), which currently registers
`INTEL_PTL_IDS(...)` and `INTEL_WCL_IDS(...)`. The `hal/pciids.h` header
contains a broader macro catalog for multiple Intel platforms, but only IDs
referenced by `iegd_pci_ids[]` are matched by this driver build. The driver
currently targets Intel **Panther Lake (PTL)** and **Wildcat Lake (WCL)** SoCs:

| Platform | PCI Vendor | Notes |
|---|---|---|
| Panther Lake (PTL) | 0x8086 | Port A = C10 PHY; ports B, TC1, TC2 = C20 PHY |
| Wildcat Lake (WCL) | 0x8086 | Ports A, B = C10 PHY; ports TC1, TC2 = C20 PHY |

Up to 4 display pipes (A–D) and 4 DDI ports (0–3) are supported.

### 1.2 Scope of This Document

This guide targets engineers who are:

- Porting IEGD to a target RTOS (VxWorks, QNX, Green Hills INTEGRITY, Zephyr, etc.)
- Evaluating the driver for integration into an avionics or safety-critical system
- Preparing certification evidence (DO-178C or equivalent)

---

## 2. Architecture Overview

The driver is divided into three layers. All OS-specific operations are
abstracted in the OAL layer. Both IAL and HAL depend on OAL primitives; IAL
additionally calls into HAL for hardware operations. No layer reaches upward.

```
 ┌──────────────────────────────────────────────┐
 │  User Application                            │
 │  (open/ioctl/mmap on /dev/iegd)              │
 └────────────────────┬─────────────────────────┘
                      │ system call / IOCTL
 ┌────────────────────▼─────────────────────────┐
 │  IAL  Interaction Abstraction Layer          │
 │  ial/iegd.c  ial/iegd_pci.c                  │
 │  ial/iegd_params.c  ial/iegd_ioctl.c         │
 │  — char device registration                  │
 │  — PCI probe/remove                          │
 │  — IOCTL dispatch table                      │
 └────────────────────┬─────────────────────────┘
                      │ calls HAL functions
 ┌────────────────────▼─────────────────────────┐
 │  HAL  Hardware Abstraction Layer             │
 │  hal/device.c  hal/registers.c               │
 │  hal/interrupt.c  hal/guc.c  hal/guc_ct.c    │
 │  hal/ggtt.c  hal/ppgtt.c  hal/vam.c          │
 │  hal/exec_queue.c  hal/lrc.c  hal/wopcm.c    │
 │  hal/display/*.c  hal/buffer.c  hal/idr.c    │
 │  — GPU engine management                     │
 │  — Memory management (GGTT/PPGTT/VAM)        │
 │  — GuC firmware load and CT protocol         │
 │  — Display pipeline (DP, HDMI)               │
 │  — Interrupt service                         │
 └────────────────────┬─────────────────────────┘
                      │ calls OAL primitives
 ┌────────────────────▼─────────────────────────┐
 │  OAL  OS Abstraction Layer                   │
 │  oal/oal.h  oal/memory.c  oal/oal_compat.h   │
 │  — memory allocation                         │
 │  — DMA mapping                               │
 │  — mutexes, spinlocks, waitqueues            │
 │  — PCI access, MMIO mapping                  │
 │  — IRQ registration                          │
 │  — timing / delay                            │
 └──────────────────────────────────────────────┘
```

**Dependency clarification:** While the diagram shows the primary vertical data flow,
both IAL and HAL call OAL primitives directly. IAL uses OAL for PCI probe/removal,
device enable/disable, and memory allocation; HAL uses OAL for all GPU-hardware
access. This ensures all OS dependencies are centralised in OAL for RTOS porting.

### 2.1 IAL — Interaction Abstraction Layer

`ial/` contains everything that touches the OS kernel interface:

- **`iegd_pci.c`** — PCI probe/remove callbacks, BAR mapping, MSI setup
- **`iegd.c`** — character device file operations (`open`, `release`, `mmap`, `ioctl`)
- **`iegd_params.c`** — module parameters (`debug_enabled`, `width`, `height`, `port`, `pipe`, `proto`, `fb_tiling`, `refresh`)
- **`iegd_ioctl.c`** — IOCTL dispatch: validates arguments, calls into HAL

On open, the IAL allocates per-open file-private state which holds the
PPGTT, buffer handle table, and exec queue table.

### 2.2 HAL — Hardware Abstraction Layer

`hal/` contains all hardware logic. All OS services go through OAL.
Key subsystems:

| File(s) | Subsystem |
|---|---|
| `device.c` | Top-level device init/deinit, forcewake, PAT |
| `mocs.c`, `mocs.h` | MOCS (Memory Object Control State) table programming |
| `registers.c` | MMIO read/write/poll primitives |
| `interrupt.c` | ISR, pipe vblank enable/disable |
| `guc.c`, `guc_ct.c`, `guc_submit.c` | GuC firmware load, CT ring, submission |
| `ggtt.c`, `ppgtt.c`, `vam.c` | GPU memory management |
| `exec_queue.c`, `lrc.c`, `ring_ops.c` | Command submission pipeline |
| `hangcheck.c` | Per-exec-queue hang detection and recovery |
| `buffer.c` | Buffer object lifecycle |
| `display/init.c`, `display/pipe.c`, `display/dp.c`, `display/hdmi.c`, `display/phy.c`, `display/fb.c`, `display/edid.c`, `display/power.c` | Display subsystem |
| `wopcm.c` | WOPCM layout computation |
| `idr.c` | Custom handle allocator used for BO/global handles |

### 2.3 OAL — OS Abstraction Layer

`oal/oal.h` is a single header that maps every OS service used by HAL to
a prefixed symbol (`oal_*`). On Linux this is done via `#define` and thin
`static inline` wrappers. Porting to a new OS means providing implementations
of the symbols declared in `oal.h`. See [Section 4](#4-oal-porting-guide)
for a porting-focused reference, and treat `oal/oal.h` as the authoritative
full API list.

### 2.4 Common Headers (`cmn/`)

- **`iegd_ioctl.h`** — IOCTL numbers, structs, and enums shared between kernel and userspace
- **`iegd_types.h`** — Primitive type aliases (`u8`, `u32`, `s32`, etc.)
- **`debug.h`** — `DBG()`, `ERR()`, `WARN()` macros

---

## 3. IOCTL Interface Reference

All documented IOCTLs use magic byte `'i'` (`IEGD_MAGIC`). The device node is `/dev/iegd`.

### 3.1 IOCTL Table

| IOCTL | Number | Direction | Struct | Description |
|---|---|---|---|---|
| `IEGD_IOCTL_GET_INFO` | 1 | read | `iegd_info` | Query vendor/device ID and driver version |
| `IEGD_IOCTL_SET_MODE` | 2 | write | `iegd_mode` | Accept and log a requested display mode; hardware mode set is not currently implemented |
| `IEGD_IOCTL_PAGE_FLIP` | 3 | write | `iegd_page_flip` | Queue a page flip to the specified scanout BO handle |
| `IEGD_IOCTL_ALLOC_BO` | 4 | read/write | `iegd_alloc_bo` | Allocate a GPU buffer object |
| `IEGD_IOCTL_FREE_BO` | 5 | write | `iegd_bo_handle` | Free a buffer object |
| `IEGD_IOCTL_EXEC_QUEUE_CREATE` | 6 | read/write | `iegd_exec_queue_create` | Create a GPU execution queue |
| `IEGD_IOCTL_EXEC_QUEUE_DESTROY` | 7 | write | `iegd_exec_queue_destroy` | Destroy an execution queue |
| `IEGD_IOCTL_EXEC_BATCHBUFFER` | 8 | read/write | `iegd_exec_batchbuffer` | Submit a batch buffer for execution |
| `IEGD_IOCTL_WAIT_PAGE_FLIP` | 9 | read/write | `iegd_page_flip_wait` | Wait for page-flip completion (bounded timeout) or query current completion seqno |
| `IEGD_IOCTL_IMPORT_BO` | 10 | read/write | `iegd_import_bo` | Import a shared buffer from another context |
| `IEGD_IOCTL_WAIT_SEQNO` | 11 | read/write | `iegd_wait_seqno` | Wait for a submission completion sequence number |
| `IEGD_IOCTL_GET_DISPLAY_INFO` | 12 | read | `iegd_display_info` | Query active scanout geometry/layout for scanout BO sizing |
| `IEGD_IOCTL_GET_TELEMETRY` | 20 | read | `iegd_telemetry_snapshot_user` | Query a unified telemetry snapshot: device identity, GT frequency/caps, RC6, throttle reasons, per-engine utilization, GPU memory usage, and GT reset count |

This table covers the externally relevant runtime IOCTL interface. It excludes
the debug-only `IEGD_IOCTL_DEBUG_WEDGE` hook (index 14), which is restricted to
privileged recovery/hangcheck testing and is not part of the normal integration
contract.

> **ABI compatibility:** Rebuild all userspace clients against the matching
> `cmn/iegd_ioctl.h`; IOCTL command numbers and structure layouts may differ
> across driver versions.

`IEGD_IOCTL_GET_DISPLAY_INFO` provides scanout geometry (`width`, `height`,
`stride`, `tiling`, `format`) without allocating a framebuffer object.
Userspace can then allocate scanout BOs explicitly with
`IEGD_IOCTL_ALLOC_BO` + `IEGD_ALLOC_SCANOUT`.

`IEGD_IOCTL_SET_MODE` is currently a stub entry point: it copies and logs the
requested mode structure but does not reprogram the active display pipeline.

### 3.2 Typical Application Flow

```
open("/dev/iegd")
  └─ IAL allocates per-open file-private state (PPGTT, handle table, exec queue table)

IEGD_IOCTL_GET_INFO          — verify driver/device identity
IEGD_IOCTL_GET_DISPLAY_INFO  — query active scanout geometry/layout
IEGD_IOCTL_ALLOC_BO          — allocate command/data buffers
  └─ returns: handle, gpu_addr (PPGTT VA)
mmap(..., fd, handle)        — map buffer into CPU address space (handle is passed as mmap offset)
IEGD_IOCTL_EXEC_QUEUE_CREATE — create a render or blitter queue
  └─ returns: exec_queue_id
<write GPU commands into mapped buffer>
IEGD_IOCTL_EXEC_BATCHBUFFER  — submit for execution
  └─ returns: seqno
IEGD_IOCTL_FREE_BO
IEGD_IOCTL_EXEC_QUEUE_DESTROY
close("/dev/iegd")
  └─ IAL frees per-open file-private state, unmaps PPGTT, releases all handles
```

### 3.3 Key Structures

#### `iegd_info`
```c
struct iegd_info {
    u32 vendor_id;  // [out] PCI vendor ID (Intel: 0x8086)
    u32 device_id;  // [out] PCI device ID
    u32 version;    // [out] encoded driver version: 0x00MMmmpp (major<<16 | minor<<8 | patch)
};
```

`version` encodes the driver release in `0x00MMmmpp` format: bits [23:16] = major,
[15:8] = minor, [7:0] = patch. During the pre-1.0 phase (major == 0) the ABI is
not yet stable; integrators should check that major matches the version tested
against before relying on any IOCTL contract.

#### `iegd_alloc_bo`
```c
struct iegd_alloc_bo {
    u32 size;           // [in]  bytes requested
    u32 vma_alignment;  // [in]  GPU VA alignment hint (0 defaults to 1; otherwise power-of-two; allocations remain page-granular, so sub-page values do not yield finer GPU VA placement)
    u32 handle;         // [out] per-context handle
    u32 flags;          // [in]  IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL | IEGD_ALLOC_BIND | IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED
    u64 gpu_addr;       // [out] PPGTT virtual address
    u32 global_handle;  // [out] cross-process handle (if IEGD_ALLOC_GLOBAL)
    u32 pad;            // reserved, must be zero
};
```

`IEGD_ALLOC_WB` selects write-back caching (default is write-combine).
`IEGD_ALLOC_GLOBAL` registers the buffer in a device-global IDR so it can be
imported by another context via `IEGD_IOCTL_IMPORT_BO`.
`IEGD_ALLOC_BIND` pre-binds the BO in PPGTT at allocation time.
`IEGD_ALLOC_SCANOUT` allocates a display scanout BO; it requires scanout
ownership (first opener) and may only be combined with `IEGD_ALLOC_COMPRESSED`
(all other flag combinations are rejected with `-EINVAL`).
`IEGD_ALLOC_COMPRESSED` (bit 4) maps the BO through a PAT entry with
`COMP_EN=1`, enabling Xe2 flat-CCS render compression. Requires the BIOS to
have enabled the flat-CCS metadata carveout; the driver checks this at probe
time (`has_flat_ccs`) and returns `-EOPNOTSUPP` if the carveout is absent.
Userspace must also program `RENDER_SURFACE_STATE` with a matching Compression
Format for surfaces to actually be compressed. May be combined with
`IEGD_ALLOC_SCANOUT` to allocate a compressed scanout BO (the display engine
decompresses on scan-out).
For this path, the driver derives allocation size from the active display
geometry (`stride * height`) and updates `args->size` to the computed value;
the caller-provided input size is not used for the final scanout allocation.

#### `iegd_bo_handle`
`IEGD_IOCTL_FREE_BO` uses `iegd_bo_handle`. Its `reserved` field must be zero
(MBZ); non-zero values are rejected with `-EINVAL`.

#### `iegd_exec_batchbuffer`
```c
struct iegd_exec_batchbuffer {
    u64 batch_handles;    // [in]  userspace ptr to u32[] of batch BO handles
    u32 num_batchbuffers; // [in]  number of batch buffers
    u32 exec_queue_id;    // [in]  queue to submit on
    u64 bo_handles;       // [in]  userspace ptr to u32[] of all BO handles
    u32 bo_handle_count;  // [in]  number of entries in bo_handles
    u32 seqno;            // [out] completion sequence number
};
```

The driver validates `bo_handles` and `batch_handles` at the IOCTL boundary
before HAL submission:

- Rejects zero handles in both arrays
- Rejects duplicate entries in `bo_handles`
- Rejects any `batch_handles` entry not present in `bo_handles`

Duplicate entries in `batch_handles` are permitted for multi-LRC use cases.

### 3.4 Engine Classes

```c
enum iegd_engine_class {
    IEGD_ENGINE_CLASS_RENDER  = 0,
    IEGD_ENGINE_CLASS_BLITTER = 1,
};
```

### 3.5 Display Protocols

```c
enum iegd_display_proto {
    IEGD_PROTO_HDMI    = 0,  // HDMI over native DDI
    IEGD_PROTO_DP      = 1,  // DisplayPort over native DDI
    IEGD_PROTO_DP_USBC = 2,  // DP Alt-mode over USB-C (requires TCSS firmware)
};
```

Ports 0–3 and pipes 0–3 are valid. `IEGD_MAX_PORT = 3`, `IEGD_MAX_PIPE = 3`.

Protocol availability is build-configurable through `IEGD_ENABLE_HDMI` and
`IEGD_ENABLE_DP` (see Section 13.4). At least one display protocol must be
enabled in a build.

---

## 4. OAL Porting Guide

For HAL, OAL is the primary interface to host-OS services. Porting IEGD to a
new RTOS always requires providing implementations of symbols defined in
`oal/oal.h`.

The IAL layer is Linux-specific by design: it handles character-device
registration, IOCTL dispatch, `copy_from_user`/`copy_to_user` at the
kernel/userspace boundary, module parameters, PCI probe/remove hooks, and Linux
module lifecycle macros. RTOS ports are expected to **replace IAL entirely**
with a thin RTOS-specific dispatch layer that calls directly into HAL. The
provided `ial/` code is a reference for which HAL entry points exist and what
arguments they expect, not a starting point for incremental adaptation.

The Linux implementation in `oal/oal.h` and `oal/memory.c` serves as the
reference. The mapping below covers the primary symbols used in the porting
flow; use `oal/oal.h` as the authoritative complete `oal_*` API inventory.

### 4.1 Type Aliases

HAL uses the following OAL type aliases. Each must be defined or aliased to an
equivalent type in the target OS (for example via typedef or macro):

| OAL type | Linux equivalent | Notes |
|---|---|---|
| `oal_mutex_t` | `struct mutex` | Sleepable mutex (typedef form) |
| `oal_mutex` | `struct mutex` | Bare alias used directly as a type (e.g. `oal_mutex guc_id_lock`) |
| `oal_spinlock_t` | `spinlock_t` | Non-sleeping, IRQ-safe spinlock |
| `oal_waitqueue_head_t` | `wait_queue_head_t` | Wait queue |
| `oal_kref_t` | `struct kref` | Reference counter |
| `oal_page_t` | `struct page` | Physical memory page descriptor |
| `oal_sg_table_t` | `struct oal_sg_table` (wraps `struct sg_table`) | Opaque, DMA-mapped segment table built from a buffer's pages |
| `oal_dma_direction_t` | `enum dma_data_direction` | DMA transfer direction: `OAL_DMA_TO_DEVICE`, `OAL_DMA_FROM_DEVICE`, `OAL_DMA_BIDIRECTIONAL` |
| `oal_list_head_t` | `struct list_head` | Intrusive doubly-linked list |
| `oal_work_t` | `struct work_struct` | Deferred work item |
| `oal_pci_dev_t` | `struct pci_dev` | PCI device descriptor |
| `oal_device_t` | `struct device` | Generic device |
| `oal_dma_addr_t` | `dma_addr_t` | DMA/bus address |
| `oal_iomem_t` | `void __iomem` | MMIO-mapped pointer |
| `oal_ktime_t` | `ktime_t` | High-resolution timestamp |
| `oal_atomic_t` | `atomic_t` | 32-bit atomic integer |
| `oal_atomic64_t` | `atomic64_t` | 64-bit atomic integer |

### 4.2 Memory Allocation

| OAL symbol | Linux equivalent | Semantics |
|---|---|---|
| `oal_zalloc(size)` | `kzalloc(size, GFP_KERNEL)` | Zeroed allocation, may sleep |
| `oal_malloc(size)` | `kmalloc(size, GFP_KERNEL)` | Uninitialized, may sleep |
| `oal_malloc_array(n, size)` | `kmalloc_array(n, size, GFP_KERNEL)` | Array allocation |
| `oal_kvmalloc_array(n, size)` | `kvmalloc_array(n, size, GFP_KERNEL)` | Array allocation with a large-allocation (vmalloc-class) fallback |
| `oal_free(ptr)` | `kfree(ptr)` | Free any of the above |
| `oal_kvfree(ptr)` | `kvfree(ptr)` | Free memory returned by `oal_kvmalloc_array` |
| `oal_kcalloc(n, size, flags)` | `kcalloc(n, size, flags)` | Zeroed array, explicit flags |
| `oal_alloc_page(flags)` | `alloc_page(flags)` | Allocate one physical page |
| `oal_alloc_pages(flags, order)` | `alloc_pages(flags, order)` | Allocate 2^order pages |
| `oal___free_page(page)` | `__free_page(page)` | Free a single page |
| `oal_vmalloc_to_page(addr)` | `vmalloc_to_page(addr)` | VA to page struct |
| `oal_kmap(page)` | `kmap(page)` | Map page to kernel VA |
| `oal_kunmap(page)` | `kunmap(page)` | Unmap page |
| `oal_vmap(pages, n, flags, prot)` | `vmap(...)` | Map page array to contiguous VA |
| `oal_vunmap(addr)` | `vunmap(addr)` | Unmap vmap range |

> **RTOS note:** On an RTOS without virtual memory, `oal_kmap`/`oal_vmap` may
> be no-ops if physical addresses are directly accessible. `oal_alloc_page`
> must return physically contiguous memory if IOMMU is not present.

### 4.3 DMA Mapping

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_dma_map_page(dev, page, offset, size, dir)` | `dma_map_page(...)` | Map a single page for DMA |
| `oal_dma_unmap_page(dev, addr, size, dir)` | `dma_unmap_page(...)` | Unmap a single page |
| `oal_sg_table_alloc_from_pages(&table, pages, n_pages, size)` | `sg_alloc_table_from_pages(...)` | Build a scatter-gather table from a buffer's page array and return it through the output pointer |
| `oal_sg_table_map(dev, table, direction)` | `dma_map_sgtable(...)` | Map a table's segments for DMA; idempotent if already mapped for the same device and direction, fails with `-EBUSY` otherwise |
| `oal_sg_table_for_each_dma_segment(table, callback, data)` | `for_each_sgtable_dma_sg(...)` | Invoke `callback(dma_address, length, data)` for each mapped DMA segment, in order |
| `oal_sg_table_free(&table)` | `dma_unmap_sgtable(...)` + `sg_free_table(...)` | Unmap (if mapped), free the table, and set the caller's pointer to `NULL` |

Buffer objects own one `oal_sg_table_t` per allocation (`hal/buffer.c`); GPU
virtual-address binding (GGTT/PPGTT/DPT) programs page tables by walking the
mapped table via `oal_sg_table_for_each_dma_segment()` rather than iterating
a raw scatterlist. If the target platform has no IOMMU, DMA addresses are
often physical addresses, but these calls are still not just casts:
non-coherent systems may require cache maintenance and sync operations in
map/unmap paths. If an IOMMU is present, these functions must also program
address translation.

### 4.4 Synchronisation Primitives

#### Mutexes (sleepable)
| OAL symbol | Linux equivalent |
|---|---|
| `oal_mutex_init(m)` | `mutex_init(m)` |
| `oal_mutex_lock(m)` | `mutex_lock(m)` |
| `oal_mutex_unlock(m)` | `mutex_unlock(m)` |
| `oal_mutex_trylock(m)` | `mutex_trylock(m)` |
| `oal_mutex_destroy(m)` | `mutex_destroy(m)` |

#### Spinlocks (non-sleeping, IRQ-safe)
| OAL symbol | Linux equivalent |
|---|---|
| `oal_spin_lock_init(sl)` | `spin_lock_init(sl)` |
| `oal_spin_lock(sl)` | `spin_lock(sl)` |
| `oal_spin_unlock(sl)` | `spin_unlock(sl)` |
| `oal_spin_lock_irqsave(sl, flags)` | `spin_lock_irqsave(sl, flags)` |
| `oal_spin_unlock_irqrestore(sl, flags)` | `spin_unlock_irqrestore(sl, flags)` |

#### Wait queues
| OAL symbol | Linux equivalent |
|---|---|
| `oal_init_waitqueue_head(wq)` | `init_waitqueue_head(wq)` |
| `oal_wake_up_all(wq)` | `wake_up_all(wq)` |
| `oal_wait_event_timeout(wq, cond, timeout)` | `wait_event_timeout(...)` |
| `oal_wait_event_interruptible_timeout(wq, cond, timeout)` | `wait_event_interruptible_timeout(...)` |
| `oal_msecs_to_jiffies(ms)` | `msecs_to_jiffies(ms)` |

> **RTOS note:** Wait queues are used in the page-flip completion path
> (`IEGD_IOCTL_WAIT_PAGE_FLIP`) and in GuC CT response waiting. On an RTOS,
> these should map to the native blocking wait primitive (semaphore, event
> flag, condvar, etc.) with a timeout.

### 4.5 Atomic Operations

| OAL symbol | Linux equivalent |
|---|---|
| `oal_atomic_set(a, v)` | `atomic_set(a, v)` |
| `oal_atomic_xchg(a, v)` | `atomic_xchg(a, v)` |
| `oal_atomic64_set(a, v)` | `atomic64_set(a, v)` |
| `oal_atomic64_inc_return(a)` | `atomic64_inc_return(a)` |

### 4.6 Timing and Delays

| OAL symbol | Linux equivalent | Notes |
|---|---|---|
| `oal_ktime_get()` | `ktime_get()` | Monotonic timestamp |
| `oal_ktime_add_ms(kt, ms)` | `ktime_add_ms(kt, ms)` | Add milliseconds |
| `oal_ktime_add_us(kt, us)` | `ktime_add_us(kt, us)` | Add microseconds |
| `oal_ktime_before(a, b)` | `ktime_before(a, b)` | Compare timestamps |
| `oal_udelay(us)` | `udelay(us)` | Busy-wait, microseconds |
| `oal_mdelay(ms)` | `mdelay(ms)` | Busy-wait, milliseconds |
| `oal_usleep_range(min, max)` | `usleep_range(min, max)` | Sleepable delay |
| `oal_msleep(ms)` | `msleep(ms)` | Sleepable delay, milliseconds |

> **RTOS note:** `oal_udelay` and `oal_mdelay` are busy-wait and must not
> yield the CPU. They are used in time-critical hardware polling sequences
> (forcewake, MMIO poll). `oal_usleep_range` and `oal_msleep` may yield and
> are only called from sleepable contexts.

### 4.7 IRQ Registration

| OAL symbol | Linux equivalent |
|---|---|
| `oal_request_irq(irq, handler, flags, name, dev_id)` | `request_irq(...)` |
| `oal_free_irq(irq, dev_id)` | `free_irq(irq, dev_id)` |
| `oal_pci_alloc_irq_vectors(pdev, min, max, flags)` | `pci_alloc_irq_vectors(...)` |
| `oal_pci_free_irq_vectors(pdev)` | `pci_free_irq_vectors(pdev)` |
| `oal_pci_irq_vector(pdev, nr)` | `pci_irq_vector(pdev, nr)` |
| `oal_pci_msix_enabled(pdev)` | `pdev->msix_enabled` |

The driver uses MSI or MSI-X. `OAL_PCI_IRQ_MSI` and `OAL_PCI_IRQ_MSIX` must
be defined to the flag values the RTOS uses for the `oal_pci_alloc_irq_vectors`
call.

### 4.8 PCI Access

| OAL symbol | Linux equivalent |
|---|---|
| `oal_pci_enable_device(pdev)` | `pci_enable_device(pdev)` |
| `oal_pci_disable_device(pdev)` | `pci_disable_device(pdev)` |
| `oal_pci_set_master(pdev)` | `pci_set_master(pdev)` |
| `oal_dma_set_mask_and_coherent(dev, mask)` | `dma_set_mask_and_coherent(...)` |
| `oal_vga_disable_legacy_decoding(pdev)` | `vga_set_legacy_decoding(..., VGA_RSRC_NONE)` |
| `oal_pci_request_region(pdev, bar, name)` | `pci_request_region(...)` |
| `oal_pci_release_region(pdev, bar)` | `pci_release_region(...)` |
| `oal_pci_resource_start(pdev, bar)` | `pci_resource_start(pdev, bar)` |
| `oal_pci_resource_len(pdev, bar)` | `pci_resource_len(pdev, bar)` |
| `oal_pci_iomap(pdev, bar, maxlen)` | `pci_iomap(pdev, bar, maxlen)` |
| `oal_iounmap(addr)` | `iounmap(addr)` |
| `oal_pci_register_driver(drv)` | `pci_register_driver(drv)` |
| `oal_pci_unregister_driver(drv)` | `pci_unregister_driver(drv)` |

### 4.9 Memory Ordering

| OAL symbol | Linux equivalent |
|---|---|
| `oal_mb()` | `mb()` — full memory barrier |
| `oal_rmb()` | `rmb()` — read barrier |
| `oal_wmb()` | `wmb()` — write barrier |
| `oal_read_once(x)` | `READ_ONCE(x)` |
| `oal_write_once(x, v)` | `WRITE_ONCE(x, v)` |

### 4.10 Cache Attribute Control

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_set_pages_array_wc(pages, n)` | `set_pages_array_wc(...)` | Set pages write-combine |
| `oal_set_pages_array_wb(pages, n)` | `set_pages_array_wb(...)` | Set pages write-back |

These are called during buffer allocation to set CPU cache attributes. On
platforms without page-attribute control (e.g. some RTOS environments),
these may be no-ops if the default cache policy is acceptable.

### 4.11 Firmware Loading

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_firmware_t` | `struct firmware` | Opaque firmware blob descriptor |
| `oal_request_firmware(fw, name, dev)` | `request_firmware(...)` | Load firmware from filesystem |
| `oal_release_firmware(fw)` | `release_firmware(fw)` | Release firmware blob and free memory |
| `oal_firmware_data(fw)` | `fw->data` | Access firmware binary payload pointer |
| `oal_firmware_size(fw)` | `fw->size` | Access firmware binary size in bytes |

The driver uses firmware loading for GuC microcode (see [Section 7](#7-guc-firmware)).
On an RTOS without a filesystem, implement these functions to either:
- Return a pre-linked firmware blob from firmware tables or kernel image sections, or
- Provide equivalent access to RTOS-specific firmware loading mechanisms

### 4.12 Timeout Deadlines

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_timeout_deadline_t` | `unsigned long` (jiffies) | Opaque timeout/deadline type |
| `oal_timeout_deadline_ms(ms)` | `jiffies + msecs_to_jiffies(ms)` | Create deadline from milliseconds |
| `oal_timeout_remaining(deadline)` | `deadline - jiffies` | Compute remaining ticks until deadline |
| `oal_timeout_remaining_clamped(deadline, max_wait)` | `min(remaining, max_wait)` | Compute remaining time, clamped to maximum wait |

These helpers abstract GuC CT timeout polling loops from direct Linux `jiffies` usage.
On an RTOS, implement the deadline type as an opaque timebase (e.g. nanoseconds,
CPU ticks, or scheduler ticks) and provide conversion functions that maintain
wrap-safe arithmetic.

### 4.13 Deferred Work (Workqueue)

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_queue_highpri_system_work(work)` | `queue_work(system_highpri_wq, work)` | Queue work to high-priority system queue |

This function is used in interrupt handlers to defer non-critical work (GuC G2H
message draining, page-flip teardown) to a high-priority worker task. On an RTOS:
- Implement this as queuing to a dedicated high-priority kernel task or workqueue
- Ensure the worker task can run without blocking critical paths
- Use real synchronization primitives (spinlocks/semaphores) as the HAL does

### 4.14 MMIO Register Access

| Symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_mmio_read32_offset(base, offset)` | `readl(base + offset)` | Read 32-bit MMIO register |
| `oal_mmio_write32_offset(base, offset, val)` | `writel(val, base + offset)` | Write 32-bit MMIO register |
| `mmio_read32(base, reg)` | Wrapper around `readl()` | Read with debug logging |
| `mmio_write32(base, reg, val)` | Wrapper around `writel()` | Write with debug logging |

The `mmio_*` entries are convenience wrappers used by HAL. They add debug
logging and call the OAL raw-offset accessors; they are not separate RTOS
porting hooks.

These functions are the primary interface for GPU register access. The `mmio_*`
variants include debug logging output. On an RTOS, `oal_mmio_read32_offset` and
`oal_mmio_write32_offset` must perform volatile reads/writes with proper memory
ordering (equivalent to `readl`/`writel` semantics).

### 4.15 ID Allocation (IDR/IDA)

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_idr_init(idr)` | `idr_init(idr)` | Initialize ID radix tree |
| `oal_idr_alloc(idr, ptr, start, end, flags)` | `idr_alloc(idr, ptr, start, end, flags)` | Allocate next available ID |
| `oal_idr_find(idr, id)` | `idr_find(idr, id)` | Look up pointer by ID |
| `oal_idr_remove(idr, id)` | `idr_remove(idr, id)` | Remove ID and free entry |
| `oal_idr_replace(idr, ptr, id)` | `idr_replace(idr, ptr, id)` | Replace pointer for existing ID |
| `oal_idr_for_each_entry(idr, entry, id)` | `idr_for_each_entry(idr, entry, id)` | Iterate all ID/pointer pairs |
| `oal_idr_get_next(idr, &id)` | `idr_get_next(idr, &id)` | Find the next entry at or after `id` and update `id` for iteration |
| `oal_idr_destroy(idr)` | `idr_destroy(idr)` | Destroy IDR and free memory |
| `oal_ida_init(ida)` | `ida_init(ida)` | Initialize simple ID allocator |
| `oal_ida_alloc_max(ida, max, flags)` | `ida_alloc_max(ida, max, flags)` | Allocate ID ≤ max |
| `oal_ida_free(ida, id)` | `ida_free(ida, id)` | Free allocated ID |
| `oal_ida_destroy(ida)` | `ida_destroy(ida)` | Destroy IDA and free memory |

The custom IDR and VAM also use the red-black-tree compatibility layer in
`oal/oal_rbtree.h`. The RTOS port must provide equivalent `struct rb_root` and
`struct rb_node` types and these operations:

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_rb_add(node, root, less)` | `rb_add(node, root, less)` | Insert a node using the ordering callback |
| `oal_rb_erase(node, root)` | `rb_erase(node, root)` | Remove a node |
| `oal_rb_entry(node, type, member)` | `rb_entry(node, type, member)` | Recover the containing structure |
| `oal_rb_first(root)` / `oal_rb_last(root)` | `rb_first(root)` / `rb_last(root)` | Find the lowest or highest node |
| `oal_rb_next(node)` / `oal_rb_prev(node)` | `rb_next(node)` / `rb_prev(node)` | Traverse to an adjacent node |
| `oal_rbtree_postorder_for_each_entry_safe(pos, n, root, member)` | `rbtree_postorder_for_each_entry_safe(...)` | Safely traverse and free tree entries |

Custom `iegd_idr_*` is used for buffer object handles and global handle storage;
OAL IDR (`oal_idr_*`) is used for exec queue IDs and other lookup tables. IDA is
used for GuC context IDs in the SLRC path (MLRC IDs use bitmap allocation). On
an RTOS, provide efficient integer ID allocation/lookup structures (hash tables,
arrays, or dedicated ID allocators).

### 4.16 Linked Lists

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_init_list_head(list)` | `INIT_LIST_HEAD(list)` | Initialize list head |
| `oal_list_add_tail(entry, head)` | `list_add_tail(entry, head)` | Add entry at tail |
| `oal_list_del_init(entry)` | `list_del_init(entry)` | Remove and reinitialize entry |
| `oal_list_empty(head)` | `list_empty(head)` | Test if list is empty |
| `oal_list_for_each_entry_safe(iter, tmp, head, member)` | `list_for_each_entry_safe(...)` | Iterate safely (safe to remove during iteration) |

Doubly-linked intrusive lists are used for command ring tracking and GPU
object lifecycle management. These should be implemented as standard circular
doubly-linked lists with container-of semantics.

### 4.17 Atomic Operations (Extended)

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_atomic_read(a)` | `atomic_read(a)` | Read atomic value |
| `oal_atomic_inc(a)` | `atomic_inc(a)` | Atomic increment |
| `oal_atomic_dec(a)` | `atomic_dec(a)` | Atomic decrement |
| `oal_atomic_try_cmpxchg(a, expected, new)` | `atomic_try_cmpxchg(a, expected, new)` | Compare-and-swap with expected update |
| `oal_atomic_or(val, a)` | `atomic_or(val, a)` | Atomic bitwise OR |
| `oal_atomic_and(val, a)` | `atomic_and(val, a)` | Atomic bitwise AND |
| `oal_atomic64_read(a)` | `atomic64_read(a)` | Read 64-bit atomic value |

Extended atomic operations are used in seqno tracking, reference counting
validation, and hardware state polling. These must be lock-free and SMP-safe.

### 4.18 Reference Counting

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_kref_init(kref)` | `kref_init(kref)` | Initialize reference counter |
| `oal_kref_get(kref)` | `kref_get(kref)` | Increment reference count |
| `oal_kref_get_unless_zero(kref)` | `kref_get_unless_zero(kref)` | Increment if count > 0 |
| `oal_kref_put(kref, release_fn)` | `kref_put(kref, release_fn)` | Decrement and call release_fn if count reaches zero |

Reference counting is used for buffer object lifetimes. The `release_fn` callback
is invoked when the final reference is released, typically to free memory or
deregister resources. On an RTOS, implement as atomic counter with optional
callback on zero-reach.

### 4.19 Character Device and Module Management

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_alloc_chrdev_region(&devt, baseminor, count, name)` | `alloc_chrdev_region(...)` | Allocate device major/minor numbers and write the result through `devt` |
| `oal_unregister_chrdev_region(devt, count)` | `unregister_chrdev_region(devt, count)` | Release device numbers |
| `oal_cdev_init(cdev, fops)` | `cdev_init(cdev, fops)` | Initialize character device structure |
| `oal_cdev_add(cdev, devno, count)` | `cdev_add(cdev, devno, count)` | Register character device in kernel |
| `oal_cdev_del(cdev)` | `cdev_del(cdev)` | Unregister character device |
| `oal_cdev_set_owner(cdev, owner)` | `cdev->owner = owner` | Set module owner |
| `oal_class_create(name)` | `class_create(name)` | Create sysfs device class |
| `oal_class_destroy(classp)` | `class_destroy(classp)` | Destroy sysfs device class |
| `oal_device_create(classp, parent, devno, drvdata, name)` | `device_create(...)` | Create sysfs device node |
| `oal_device_destroy(classp, devno)` | `device_destroy(classp, devno)` | Remove sysfs device node |
| `oal_pci_set_drvdata(pdev, data)` | `pci_set_drvdata(pdev, data)` | Attach driver private data to PCI device |
| `oal_pci_get_drvdata(pdev)` | `pci_get_drvdata(pdev)` | Retrieve driver private data from PCI device |

These functions manage the `/dev/iegd` character device lifecycle. On an RTOS
without sysfs, device creation may be a no-op; focus on allocating device numbers
and registering file operations.

### 4.20 Workqueue (Extended)

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_init_work(work, fn)` | `INIT_WORK(work, fn)` | Initialize work item with callback |
| `oal_cancel_work_sync(work)` | `cancel_work_sync(work)` | Cancel pending work and wait for completion |
| `oal_schedule_work(work)` | `schedule_work(work)` | Queue work on system workqueue |
| `oal_alloc_workqueue(fmt, flags, max_active)` | `alloc_workqueue(fmt, flags, max_active)` | Allocate named workqueue |
| `oal_destroy_workqueue(wq)` | `destroy_workqueue(wq)` | Destroy workqueue after flushing pending work |
| `oal_schedule_delayed_work(work, delay)` | `schedule_delayed_work(work, delay)` | Queue work with delay (in jiffies) |
| `oal_cancel_delayed_work_sync(work)` | `cancel_delayed_work_sync(work)` | Cancel delayed work and wait |
| `oal_mod_delayed_work(wq, work, delay)` | `mod_delayed_work(wq, work, delay)` | Reschedule delayed work with new delay |

Extended workqueue operations are used for GuC G2H draining, page-flip completion,
and recovery/reset handling. On an RTOS, map to task queues or thread pools with
support for delayed execution.

### 4.21 Bit Manipulation and Utility Functions

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_hweight8(val)` | `hweight8(val)` | Count set bits in 8-bit value |
| `oal_ilog2(val)` | `ilog2(val)` | Integer log2 (floor) of positive value |
| `oal_fls(val)` | `__fls(val)` | Find 0-based index of most-significant set bit (undefined for 0) |
| `oal_get_order(size)` | `get_order(size)` | Compute 2^order ≥ size |
| `oal_split_page(page, order)` | `split_page(page, order)` | Split higher-order page into single pages |
| `oal_memcpy(dst, src, size)` | `memcpy(dst, src, size)` | Copy memory |
| `oal_memset(ptr, val, size)` | `memset(ptr, val, size)` | Set memory to value |
| `oal_snprintf(buf, size, fmt, ...)` | `snprintf(buf, size, fmt, ...)` | Formatted string output |
| `oal_container_of(ptr, type, member)` | `container_of(ptr, type, member)` | Get struct pointer from member pointer |
| `oal_offsetof(type, member)` | `offsetof(type, member)` | Get byte offset of struct member |

Bit manipulation functions are used in register bit-field extraction and page
order computation. Preserve Linux `__fls()` semantics for `oal_fls` (0-based
MSB index, undefined for zero input).

### 4.22 Error Pointer Utilities

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_is_err(ptr)` | `IS_ERR(ptr)` | Test if pointer encodes an error |
| `oal_ptr_err(ptr)` | `PTR_ERR(ptr)` | Extract error code from pointer |
| `oal_err_ptr(error)` | `ERR_PTR(error)` | Encode error code as pointer |

These utilities allow functions to return error codes via pointer return values,
avoiding separate error output parameters. Typically implemented by reserving
the upper page of the address space for error codes (e.g., errors in range
`[-4096, 0)` on x86/x64).

### 4.23 IRQ Work (Bottom-Half)

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_init_irq_work(work, func)` | `init_irq_work(work, func)` | Initialize IRQ work structure |
| `oal_irq_work_queue(work)` | `irq_work_queue(work)` | Queue work for deferred execution (even from NMI context) |
| `oal_irq_work_sync(work)` | `irq_work_sync(work)` | Wait for queued work to complete |

IRQ work is a lightweight deferred mechanism suitable for NMI-safe contexts.
On an RTOS, may map to an IPI-based or deferred interrupt handler.

### 4.24 Capability Checks

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_capable(cap)` | `capable(cap)` | Check if caller has capability |
| `OAL_CAP_SYS_ADMIN` | `CAP_SYS_ADMIN` | System administration capability |
| `OAL_CAP_SYS_NICE` | `CAP_SYS_NICE` | Nice/scheduling capability |

Used to gate privileged operations, including `IEGD_IOCTL_DEBUG_WEDGE`
(`OAL_CAP_SYS_ADMIN`) and high exec-queue priority requests
(`OAL_CAP_SYS_NICE`). On an RTOS without a Linux-style capability model, map
`oal_capable()` to an equivalent OS privilege/role policy. Do not stub
`oal_capable()` to always return true unless those privileged operations are
disabled or enforced by other platform security controls.

### 4.25 Debug and Assertion Macros

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `OAL_BUG_ON(cond)` | `BUG_ON(cond)` | Panic if condition is true |
| `OAL_WARN_ON(cond)` | `WARN_ON(cond)` | Warn and return true if condition is true |
| `OAL_WARN_ON_ONCE(cond)` | `WARN_ON_ONCE(cond)` | Warn once and return true |
| `OAL_BUILD_BUG_ON(cond)` | `BUILD_BUG_ON(cond)` | Compile-time assertion |
| `OAL_BUILD_BUG_ON_ZERO(cond)` | `BUILD_BUG_ON_ZERO(cond)` | Compile-time assertion yielding zero value |

Debug macros aid in development and certification by catching invalid conditions
early. On production systems, `WARN_ON` may be mapped to logging instead of
CPU halt.

### 4.26 Bitmap Operations

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_bitmap_zalloc(nbits)` | `bitmap_zalloc(nbits)` | Allocate zeroed bitmap |
| `oal_bitmap_free(bitmap)` | `bitmap_free(bitmap)` | Free bitmap allocation |
| `oal_bitmap_find_free_region(bitmap, bits, order)` | `bitmap_find_free_region(...)` | Find 2^order contiguous free bits |
| `oal_bitmap_release_region(bitmap, pos, order)` | `bitmap_release_region(bitmap, pos, order)` | Mark 2^order bits as free starting at position |

Bitmaps are used for lane/port masks in display PHY programming and engine
selection. On an RTOS, implement as allocated bitfield arrays with atomic
or mutex-protected access for allocation/release.

### 4.27 Additional Timing Functions

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_ktime_after(a, b)` | `ktime_after(a, b)` | Compare if timestamp a is after b |
| `oal_ktime_sub(a, b)` | `ktime_sub(a, b)` | Subtract two timestamps |
| `oal_ktime_to_ns(kt)` | `ktime_to_ns(kt)` | Convert timestamp to nanoseconds |
| `oal_nsecs_to_jiffies(ns)` | `nsecs_to_jiffies(ns)` | Convert nanoseconds to scheduler ticks |
| `oal_max_schedule_timeout` | `MAX_SCHEDULE_TIMEOUT` | Maximum value suitable for wait timeouts |
| `oal_local_clock()` | `local_clock()` | Read local CPU clock counter |
| `oal_read_poll_timeout(op, val, cond, sleep_us, timeout_us, args)` | `read_poll_timeout(...)` | Poll a condition with timeout and sleep intervals |

Additional timing helpers support fine-grained timestamp arithmetic and polling
loops used in hardware bring-up and timeout management. `oal_local_clock` is
CPU-cycle accurate and used for performance profiling.

### 4.28 Miscellaneous Accessors and Utility Functions

| OAL symbol | Linux equivalent | Purpose |
|---|---|---|
| `oal_page_to_phys(page)` | `page_to_phys(page)` | Convert struct page to physical address |
| `oal_pci_vendor_id(pdev)` | `pdev->vendor` | Read PCI vendor ID field |
| `oal_pci_device_id(pdev)` | `pdev->device` | Read PCI device ID field |
| `oal_pci_name(pdev)` | `pci_name(pdev)` | Get PCI device name string (e.g. "0000:00:02.0") |
| `oal_pci_dev_to_device(pdev)` | `&pdev->dev` | Get generic device structure from PCI device |
| `oal_pci_resource_flags(pdev, bar)` | `pci_resource_flags(pdev, bar)` | Get BAR resource flags (IORESOURCE_IO, IORESOURCE_MEM, etc.) |
| `oal_device_uevent_change(dev, envp)` | `kobject_uevent_env(...)` | Send device change uevent to userspace (sysfs/udev) |
| `oal_for_each_if(condition)` | Conditional skip macro | Skip loop iteration if condition is false |
| `oal_noop_llseek` | `noop_llseek` | File seek operation that is a no-op (for character devices) |

These accessor and utility functions provide low-level hardware identification,
event notification, and iteration helpers. Most are straightforward field reads;
`oal_device_uevent_change` is used to emit uevents for device recovery status changes
(e.g., WEDGED=<reason> on GPU recovery or reset). On an RTOS without udev/sysfs,
device uevents may be no-ops.

---

## 5. Memory Architecture

### 5.1 Overview

The GPU uses a two-level virtual address space:

```
 CPU VA ──► Physical pages ──► DMA addresses (via scatter-gather)
                    │
                    └──► GGTT (global, identity-ish mapping for firmware)
                    └──► PPGTT (per-process, full GPU virtual space)
```

### 5.2 Virtual Address Manager (VAM)

`hal/vam.c` implements a red-black tree allocator for GPU virtual address
ranges. It is used by both GGTT and PPGTT to carve out sub-ranges.

Key functions:
- `vam_init(root, base_addr, size)` — initialise a VA pool
- `vam_alloc(root, size, align)` — allocate a range (top-down, high-address-first)
- `vam_alloc_at(root, addr, size)` — allocate at a fixed address
- `vam_free(root, node)` — return a range to the pool
- `vam_fini(root)` — destroy the pool

The VAM uses a `oal_mutex_t` for thread safety. On an RTOS, this must be a
real mutex that can be acquired from task context.

### 5.3 GGTT — Global Graphics Translation Table

The GGTT maps a contiguous GPU-visible address window to physical pages. It is
used for:
- GuC firmware binary
- GuC ADS (Additional Data Structure)
- GuC CT (Command Transport) ring buffers
- Display framebuffers (scanout)

The GGTT is a flat array of 64-bit PTEs stored in MMIO space (BAR 0,
upper half). In the current implementation, GGTT size is derived from the
fixed driver-defined bounds (`IEGD_GGTT_TOP - WOPCM_SIZE`) and allocations are
managed through a VAM instance.

On Xe2-class platforms, GGTT TLB invalidation uses the descriptor-pair
interface (`GUC_GGTT_TLB_INV_DESC1` then `...DESC0`) and this path is
also exercised during recovery/rebind flows to avoid stale translations.

### 5.4 PPGTT — Per-Process Graphics Translation Table

Each open file has its own file-private PPGTT. This provides
address-space isolation between applications.

The PPGTT is a 4-level page table (matching x86-64 conventions for Xe
hardware). Allocations are tracked through a per-context VAM instance.

When `IEGD_IOCTL_ALLOC_BO` is called, the driver:
1. Allocates physical pages
2. Maps them into the PPGTT at the requested alignment
3. Returns the PPGTT VA as `gpu_addr` to the application

### 5.5 Buffer Objects

A buffer object (`struct iegd_buffer`) wraps:
- A DMA-mapped segment table (`oal_sg_table_t`) built from the buffer's physical pages
- The GGTT or PPGTT mapping
- Cache attribute (WB or WC)
- A reference count (`oal_kref_t`)

Buffer page counts are validated before allocation: sizes that would overflow
the page-count computation or exceed `INT_MAX` pages are rejected with
`-E2BIG` rather than silently truncating, and the backing page-pointer array
is allocated with `oal_kvmalloc_array()`/`oal_kvfree()` so a large page count
can fall back to a vmalloc-class allocation instead of failing a high-order
`kmalloc_array()`.

Buffer lifetimes are reference-counted. Buffers created with
`IEGD_ALLOC_GLOBAL` are additionally registered in the device-global IDR
(`iegd_device.global_idr`) for cross-process sharing.

Per-file handles are published to the custom IDR only after the buffer object
is fully initialized. Handle creation gives the object one reference owned by
the handle and one caller-owned setup reference. `ALLOC_BO` and `IMPORT_BO`
retain that setup reference while completing post-creation work such as
reading the GPU virtual address, binding a scanout buffer, or registering a
global handle. They drop it on every success and error path after that work is
complete. A concurrent `FREE_BO` may remove the handle and drop the
handle-owned reference, but cannot free the object while the setup reference
is held. An RTOS port must preserve this publication ordering and reference
ownership; the IDR mutex protects handle-table updates but does not replace
buffer-object reference counting.

### 5.6 Safety Considerations

- **PPGTT isolation:** Each context maps only its own buffers. Submission
  validates that all batch buffer handles appear in the provided `bo_handles`
  list, preventing a process from executing commands in another process's
  address space.
- **No dynamic GGTT growth:** The GGTT size is fixed at probe time.
- **Page-aligned allocations:** All GPU allocations are at minimum
  `PAGE_SIZE`-aligned (typically 4 KiB on x86 Linux builds). Alignment
  requirements for command ring buffers are larger.

---

## 6. Command Submission (Batch Buffers)

### 6.1 Execution Queue

An execution queue (`struct iegd_exec_queue`) represents a logical GPU engine
context bound to a specific engine class (Render or Blitter).

Creation (`IEGD_IOCTL_EXEC_QUEUE_CREATE`):
1. Selects the hardware engine for the requested class
2. Allocates a GuC context ID from `ctx_ids` IDA
3. Allocates an LRC (Logical Ring Context) buffer
4. Registers the context with GuC via the CT protocol
5. Programs per-queue GuC scheduling policies (timeslice, preempt timeout,
   priority) after registration

Destruction (`IEGD_IOCTL_EXEC_QUEUE_DESTROY`):
1. Sets minimum preemption timeout to 1 µs to force the context off the engine
2. Sends `XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET` (DISABLE) via CT and waits for
   the ACK (this is an early ACK — the context is not yet fully quiesced)
3. Waits for the async `SCHED_CONTEXT_MODE_DONE` G2H notification (up to 2 s);
   DEREGISTER must not be sent until this event arrives
4. Sends `XE_GUC_ACTION_DEREGISTER_CONTEXT` via CT
5. Waits ~10 ms before releasing the GuC context ID, allowing GuC to finish
  asynchronous DEREGISTER processing after the ACK
6. Frees the context ID and GuC context bookkeeping
7. Releases the LRC buffer

> **RTOS note:** Step 3 requires the CT G2H dispatch loop to remain active
> during destroy. Keep both the `guc_id` and the LRC alive through step 5:
> the delay prevents context-ID reuse from racing with GuC's asynchronous
> DEREGISTER processing. If the target platform can surface a
> `DEREGISTER_CONTEXT_DONE`-style event, wait on that instead of using a
> fixed sleep.

### 6.2 LRC — Logical Ring Context

The LRC is a GPU buffer holding the ring buffer and the hardware context save
area. Its layout is defined in `hal/regs/xe_lrc_layout.h`. The driver
initialises the ring buffer head/tail and programs the context register state
before first submission.

### 6.3 Batch Buffer Submission

`IEGD_IOCTL_EXEC_BATCHBUFFER` flow:

```
Userspace provides:
  - exec_queue_id
  - bo_handles[]  — list of all BOs to bind
  - batch_handles[] — subset that are batch buffers

Driver:
1. Validates handle arrays at IOCTL boundary (zero-handle checks, duplicate
  `bo_handles` rejection, batch-membership check)
2. Constructs a MI_BATCH_BUFFER_START chain in the ring
3. On first submit for a queue, sends `XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET`
  (ENABLE) via CT
4. Kicks execution with `XE_GUC_ACTION_SCHED_CONTEXT` via CT
5. Returns seqno (rolling `u32`; wraps on overflow, with value 0 reserved)

For preemption support, ring emission keeps arbitration enabled during batch
execution and only disables arbitration around fence/interrupt epilogue writes.
```

The GuC schedules execution on the hardware engine. There is no CPU-side ring
polling during execution.

### 6.4 Sequence Numbers and Completion

Each submission returns a `seqno`. The counter is a rolling `u32` that wraps,
and `seqno == 0` is reserved as "not yet written". Userspace can wait for completion of a
previously submitted seqno on a given exec queue via
`IEGD_IOCTL_WAIT_SEQNO`. `timeout_ns == 0` performs a non-blocking poll,
`timeout_ns > 0` performs a bounded relative wait, and `timeout_ns < 0`
waits indefinitely. Page-flip completion (display) is awaited separately via
`IEGD_IOCTL_WAIT_PAGE_FLIP`.
For `timeout_ns > 0`, the kernel updates `timeout_ns` on return with the
remaining timeout (or `0` on timeout). On timeout — including a poll where
the seqno has not yet passed — `WAIT_SEQNO` returns `-ETIME`. Note that
`WAIT_PAGE_FLIP` uses `-ETIMEDOUT` instead; userspace must handle both.

The driver also runs per-exec-queue hangcheck monitoring and recovery.
A confirmed hang always triggers a GT reset — per-queue SCHED_DISABLE alone
does not reset the hardware engine, so GT reset is unconditional. Recovery
attempts to preserve unaffected queues by replaying in-flight work after
the reset; only repeated reset failures escalate to a permanently wedged device.

> **RTOS note:** `GDRST` (`GRDOM_FULL`) clears the PAT and MOCS register banks
> on the main GT. Any custom reset path must re-invoke `pat_init()` and
> `mocs_init()` (both in `hal/`) before re-enabling engines or GuC/CT traffic;
> skipping this leaves the hardware in an undefined caching state.

---

## 7. GuC Firmware

### 7.1 Role of the GuC

The GuC (Graphics Micro Controller) is an embedded Arm-based processor on the
GPU die. IEGD uses it for:
- **Command scheduling:** All execution queue creation, destruction, and
  batch buffer submission goes through the GuC via the CT protocol.
- **Context save/restore:** GuC manages preemption and context switching.

SLPC (System-Level Power Controller) is enabled for GuC-managed dynamic
frequency/power behavior.

### 7.2 Firmware Loading Sequence

```
1. Compute WOPCM layout (wopcm.c)
   — Determines GuC base and size within WOPCM
   — Programs DMA_GUC_WOPCM_OFFSET and GUC_WOPCM_SIZE registers

2. Load firmware binary (guc.c: iegd_guc_init)
  — Requests firmware blob via OAL `oal_request_firmware()`
   — Parses CSS header: extracts ucode_size, rsa_size, version
  — Allocates GGTT-mapped buffer (`dev->guc.fw.bo`)
   — Copies firmware image into GGTT buffer

3. Initialise ADS (`guc.c`, structures in `guc_ads.h`)
   — Allocates ADS buffer in GGTT
   — Fills in engine instance data, register save/restore lists

4. Boot GuC (guc.c)
   — Writes SOFT_SCRATCH CTL parameters
   — Triggers DMA transfer to WOPCM
   — Polls GUC_STATUS for GUC_LOAD_STATUS_READY (0xF0)

5. Enable CT (guc_ct.c: iegd_ct_enable)
   — Allocates shared CT buffer (H2G + G2H rings) in GGTT
   — Sends CONTROL_CTB H2G/G2H enable messages
```

### 7.3 Firmware Version and Binary

The firmware binary is loaded from the filesystem path specified in `guc.c`.
The filename encodes the device family and version. The CSS header within the
binary provides the version triple (`major.minor.patch`).

### 7.4 Avionics Qualification Considerations

The GuC firmware binary is a **third-party binary** (Intel-signed, closed
source). For avionics programs, its classification and certification treatment
should be determined by the system integrator and certification authority in
accordance with AMC 20-152A and project-specific compliance plans.
Refer to Intel *Microcode for Avionics Position Paper* (**#766212**), where
available through Intel documentation channels.

---

## 8. Display Subsystem

### 8.1 Overview

The display stack handles bringing up a display output from power-on to
active scanout:

```
display/power.c   — port/pipe power wells and clock gating
display/phy.c     — C10/C20 PHY lane programming (data rates, voltages)
display/dp.c      — DisplayPort link training (AUX channel, DPCD negotiation, retry/fallback)
display/hdmi.c    — HDMI-specific link setup and mode programming
display/edid.c    — EDID base + CEA extension parse (modes/capabilities), including I2C-over-AUX for DP
display/init.c    — top-level initialisation sequencer
display/pipe.c    — pipe and plane register programming
display/fb.c      — framebuffer allocation and scanout programming
```

### 8.2 Initialisation Sequence

Display hardware is initialised once by `device_init()` during PCI probe, using
the display configuration supplied at driver load time. It is not reconfigurable
by userspace at runtime:

```
1. Validate the configured port, pipe, and protocol (bounds check against IEGD_MAX_PORT/PIPE)
2. Power on DDI (display_power)
3. Program PHY (display_phy)
   — PTL port A: C10 PHY
   — PTL ports B/TC1/TC2: C20 PHY
   — WCL ports A/B: C10 PHY
   — WCL ports TC1/TC2: C20 PHY
4. If DP/DP_USBC: run link training (display_dp — AUX channel handshake with retry/fallback)
5. If `width` or `height` is zero, read EDID (display_edid), including CEA extension block when present
  and I2C-over-AUX EDID reads for DP links
  — selects mode from the configured `width`, `height`, and `refresh` values
6. Program pipe/transcoder registers (display_pipe)
7. Initialise scanout geometry and layout (display_fb)
8. Keep the plane disabled until the first userspace page flip enables scanout
9. Enable vblank interrupts for the pipe (interrupt_display_postinstall)
```

### 8.3 Module Parameters

Display configuration is set only at module load time. These parameters are
read-only after load; an RTOS port must provide equivalent fixed configuration
before calling `device_init()`:

| Parameter | Default | Description |
|---|---|---|
| `width` | 0 | Horizontal resolution; `0` = auto-detect native resolution from EDID (falls back to `1920` if EDID read fails) |
| `height` | 0 | Vertical resolution; `0` = auto-detect native resolution from EDID (falls back to `1080` if EDID read fails) |
| `port` | 1 | DDI port (0–3) |
| `pipe` | 0 | Display pipe (0–3) |
| `proto` | Build default | Protocol (0=HDMI, 1=DP, 2=DP USB-C); default is HDMI when enabled, otherwise DP |
| `fb_tiling` | 2 | Framebuffer tiling mode (0=linear, 1=xtile, 2=tile4) |
| `refresh` | 60 | Preferred refresh for mode selection (30/60 where available) |

When `width` or `height` is zero, the EDID autodetect path allocates its
`struct iegd_edid_info` buffer with `oal_zalloc()` and releases it with
`oal_free()` on both success and failure. The RTOS OAL must support this
allocation in probe context. An allocation failure causes display
initialisation to fail with `-ENOMEM`; the driver logs the failure and continues
loading without an active display.

For HDMI mode selection, the driver attempts a 60 Hz mode first and falls back
to 30 Hz when needed (for example 3840x2160@30). Supported HDMI timings include
2560x1440@60 and 3840x2160@30 in addition to other supported modes.

For DP mode selection on supported PTL/WCL platforms and sinks, the driver
attempts higher link rates (including HBR2 where required for higher bandwidth
timings such as 3840x2160@60) and may fall back to lower negotiated rates (for
example HBR1) when the mode bandwidth allows.

### 8.4 Page Flip

`IEGD_IOCTL_PAGE_FLIP` queues a flip of an explicit scanout BO handle
(allocated via `IEGD_ALLOC_SCANOUT`) on the next vblank. The flip is confirmed
via `IEGD_IOCTL_WAIT_PAGE_FLIP`, which supports two modes: `flags == 0` blocks
until completion with a bounded ~50 ms timeout (`-ETIMEDOUT` on timeout), while
`IEGD_PAGE_FLIP_QUERY` returns immediately with the current completed sequence.
The implementation uses a per-pipe waitqueue and spinlock
(`iegd_device.irq.flip[pipe]`).

For userspace-managed scanout flow, applications query geometry with
`IEGD_IOCTL_GET_DISPLAY_INFO`, allocate one or more scanout BOs, render into
those BOs, then submit handle-based page flips.

Page-flip and scanout BO allocation are restricted to the current scanout owner
(first opener). Ownership is released on close so a subsequent opener can claim
display control.

### 8.5 Hot-Plug

Hot-plug detection events (HPD) are wired through the interrupt handler but
the driver does not attempt dynamic mode re-negotiation. For avionics use,
hot-plug handling should be disabled or restricted to a supervised startup
sequence.

---

## 9. Interrupt Handling

### 9.1 Architecture

The driver uses a single MSI or MSI-X interrupt vector. `interrupt_install()`
is implemented in `hal/interrupt.c` (declared in `hal/hal.h`) and called by
`ial/iegd_pci.c` during PCI probe; it allocates the MSI vector and issues the
`oal_request_irq()` call.

```
ISR entry (interrupt.c)
  ├─ Read and clear top-level interrupt status register
  ├─ If display interrupt:
  │    ├─ Read DE_PIPE interrupt status per pipe
  │    ├─ If vblank: signal page-flip completion waitqueue
  │    └─ Acknowledge pipe interrupt
  ├─ If GT engine user interrupt:
  │    └─ Wake engine job completion waitqueue (MI_USER_INTERRUPT path)
  └─ If GuC interrupt:
       └─ Wake G2H worker (processes GuC-to-Host CT messages)
```

### 9.2 Key Functions

| Function | Description |
|---|---|
| `interrupt_init(dev)` | Zero-initialise IRQ state, set up pipe flip tracking |
| `interrupt_install(dev)` | Allocate MSI vector, call `oal_request_irq()` |
| `interrupt_uninstall(dev)` | `oal_free_irq()`, release MSI vector |
| `interrupt_display_postinstall(dev)` | Unmask display engine master interrupt |
| GT engine IRQ handler path | Dispatch engine user interrupts and wake job completion waiters |
| `irq_enable_pipe_vblank(dev, pipe)` | Unmask vblank for a specific pipe |
| `irq_disable_pipe_vblank(dev, pipe)` | Mask vblank for a specific pipe |

### 9.3 RTOS Porting Notes

- The ISR (`oal_irq_handler_fn_t`) must be registered as a hard IRQ handler —
  no deferred processing inside the ISR beyond signalling.
- The page-flip completion path uses `oal_spin_lock_irqsave` inside the ISR
  to update `flip[pipe].completed_seq` and wake waiters — this requires the
  spinlock to be IRQ-safe on the target RTOS.
- GuC G2H processing is deferred via `oal_queue_highpri_system_work(&ct->g2h_worker)`.
  On an RTOS this should map to queueing work to a dedicated high-priority worker/task,
  not executing inline in the ISR.
- The shadow IMR registers (`de_pipe_imr[]`) must be kept consistent with the
  hardware IMR when interrupts are enabled/disabled.

---

## 10. Threading and Concurrency Model

### 10.1 Mutexes (sleepable)

| Lock | Location | Protects |
|---|---|---|
| `iegd_device.display_lock` | `ial/iegd.h` | Active-display geometry queries, scanout BO allocation, page flips, and scanout teardown |
| `iegd_device.ct.ct_lock` | `ial/iegd.h` | GuC CT H2G ring writes and G2H fence lookup |
| `iegd_device.guc.submission_state.guc_id_lock` | `ial/iegd.h` | Exec queue ID allocation (IDR/IDA) |
| `iegd_priv->ppgtt.idr.lock`, `iegd_device.global_idr.lock` | `hal/idr.h` | Serialize per-file and global handle-table publication, removal, and reuse; reference counting still protects object lifetime |
| `vam_root.lock` | `hal/vam.h` | GPU VA range tree (per GGTT/PPGTT instance) |

Mutexes are held only from task (non-interrupt) context and may sleep.

### 10.2 Spinlocks (IRQ-safe)

| Lock | Location | Protects |
|---|---|---|
| `flip[pipe].lock` | `ial/iegd.h` | Per-pipe page-flip state (updated from ISR) |

Spinlocks are acquired with `oal_spin_lock_irqsave` in the ISR and
`oal_spin_lock` / `oal_spin_lock_irqsave` from task context.

### 10.3 Blocking Paths

| Path | May block? | Notes |
|---|---|---|
| `IEGD_IOCTL_ALLOC_BO` | Yes | Memory allocation (`oal_zalloc`) may sleep |
| `IEGD_IOCTL_EXEC_BATCHBUFFER` | Yes | May wait on reset/recovery, blocking CT submission/registration, or in-flight credit availability; returns after queuing work, with job completion waited separately via `IEGD_IOCTL_WAIT_SEQNO` |
| `IEGD_IOCTL_EXEC_QUEUE_CREATE` | Yes | CT roundtrip to GuC |
| `IEGD_IOCTL_WAIT_PAGE_FLIP` | Yes | Blocks on vblank waitqueue (with timeout) |
| `device_init()` display initialisation | Yes | Runs during PCI probe; PHY bring-up includes `oal_usleep_range` delays and EDID autodetect may allocate memory |
| ISR | Never | Spinlock only, no allocation, no sleep |

### 10.4 RTOS Task Model

For an RTOS port, the recommended task structure is:

| Task | Priority | Responsibility |
|---|---|---|
| Application task(s) | User | IOCTL callers |
| GuC G2H worker | High | Process GuC-to-Host CT messages |
| Display worker (optional) | Medium | Deferred display events |
| Interrupt handler | Highest | ISR — minimal work, signal tasks |

---

## 11. PCI Device Initialisation and Teardown

### 11.1 Probe Sequence (`ial/iegd_pci.c`)

```
pci_probe()
  1. Allocate and initialise `struct iegd_device`
  2. oal_pci_enable_device()
  3. oal_pci_set_master()          — enable DMA bus mastering
  4. oal_dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(46))
  5. Request available PCI BAR regions (BAR2 may be non-fatal if reserved)
  6. oal_vga_disable_legacy_decoding()
  7. oal_pci_iomap(BAR 0)          — map MMIO + GTT aperture
  8. hal_set_mmio_base()
  9. Prepare cdev/locks/global IDR and set `pci_set_drvdata`
  10. ggtt_init()
  11. interrupt_init() + interrupt_install()
  12. device_init()                — HAL top-level initialisation (includes GuC initialisation and one-time display bring-up)
  13. Register char device (cdev_add, device_create)
```

### 11.2 Remove Sequence

```
pci_remove()
  1. Cancel async recovery/reset workers
  2. interrupt_uninstall()
  3. device_deinit()
  4. Tear down global IDR and synchronization primitives
  5. ggtt_fini()
  6. Destroy userspace device node and cdev
  7. oal_iounmap(mmio_base)
  8. Release all requested BAR regions
  9. oal_pci_disable_device()
  10. Free `struct iegd_device`
```

### 11.3 Power Management

The driver does not explicitly call PCI power-state transition APIs during
probe/remove; it enables/disables the device and does not implement runtime
PM transitions.

---

## 12. Error Handling and Propagation

### 12.1 Return Conventions

Externally visible HAL/IAL entry points return either `0` on success or a
negative errno-style value on failure (e.g. `-ENOMEM`, `-EINVAL`,
`-ETIMEDOUT`). Internal pointer-returning helpers may use error pointers
(`oal_err_ptr(...)` / `ERR_PTR(...)`) and are consumed via
`oal_is_err(...)` / `oal_ptr_err(...)`.

`iegd_ioctl()` translates HAL error codes directly into the `ioctl()` return
value seen by userspace.

### 12.2 Error Categories

| Category | Example causes | Recovery |
|---|---|---|
| Resource exhaustion | PPGTT full, per-context BO/exec-queue limits reached | Return `-ENOMEM`/`-ENOSPC`/`-EMFILE`, caller must free resources |
| Invalid argument | Bad handle, out-of-range port | Return `-EINVAL`, no state change |
| Hardware timeout | GuC boot timeout, MMIO poll timeout | Return `-ETIMEDOUT`, device state may be inconsistent |
| GuC firmware error | Bad RSA signature, WOPCM overlap | Return `-EIO`, device unusable until reset |
| Queue banned/recovery in progress | Repeated hangs or unrecoverable queue state | Return `-ECANCELED` for affected queue waiters/submissions |
| Device wedged | Terminal recovery failure | Return `-EIO`; block new submissions until rebind/reset |
| OAL allocation failure | `oal_zalloc` returns NULL | Return `-ENOMEM`, fully unwound |

### 12.3 GuC Load Failure Codes

`guc.c` decodes two different `GUC_STATUS` fields on boot failure and logs
field-specific errors:

| GS_UKERNEL_MASK code | Meaning |
|---|---|
| `0xF0` | Ready (success) |
| `0x02` | Device ID / build mismatch |
| `0x70` | uKernel exception |
| `0x71` | Init/ADS data invalid |
| `0x74` | MMIO save/restore list invalid |
| `0x75` | Workaround KLV init error |

| GS_BOOTROM_MASK code | Meaning |
|---|---|
| `0x13` | No key found |
| `0x50` | RSA signature verification failed |
| `0x73` | PAVPC check failed |
| `0x74` | WOPCM check failed |
| `0x77` | Jump to uKernel failed |
| `0x7E` | Bootrom exception |

### 12.4 Logging

- `ERR(fmt, ...)` — always-on error messages (maps to `oal_err` = `pr_err`)
- `WARN(fmt, ...)` — always-on warnings (maps to `oal_warn` = `pr_warn`)
- `DBG(fmt, ...)` — debug messages, compiled out in release builds

---

## 13. Build System and Dependencies

### 13.1 Directory Layout

```
Makefile          — top-level kernel module build
cmn/              — shared headers (no .c files)
hal/              — hardware abstraction (C sources + headers)
ial/              — kernel interface (C sources + headers)
oal/              — OS abstraction (C sources + headers)
test/             — test applications (separate Makefile)
```

### 13.2 Linux Kernel Build

On Linux, the driver builds as a kernel module:

```sh
make              # builds iegd.ko
make clean        # removes build artifacts
make configurator # launches local HTML5 customer bundle configurator
```

The Makefile sets `KDIR` (defaulting to the running kernel's build directory)
and uses the standard `$(MAKE) -C $(KDIR) M=$(PWD) modules` pattern.

### 13.3 RTOS Build Adaptation

For an RTOS port, the Makefile should be replaced with the target build
system. The key inputs are:

1. All `.c` files in `hal/`, `hal/display/`, `oal/`
2. A new RTOS-specific IAL replacement (see [Section 4](#4-oal-porting-guide)); the
  provided `ial/` sources are Linux-specific and are not compiled into an RTOS port,
  but serve as the reference for which HAL entry points to call and what arguments
  they expect.
3. Include paths: `cmn/`, `ial/`, `oal/`, `hal/`, `hal/regs/`
  (instruction headers under `hal/instructions/` are referenced via the
  `hal/` include root). `ial/` must be in the include path even though no
  `ial/*.c` files are compiled: virtually every HAL compilation unit includes
  `iegd.h` (which lives in `ial/` and defines `struct iegd_device`, the central
  HAL device structure). Omitting it causes immediate build failures.
4. A new `oal/oal.h` and `oal/memory.c` targeting the RTOS (see [Section 4](#4-oal-porting-guide))
5. The `oal/oal_compat.h` file provides helpers for constructs that may not
  exist on all platforms (e.g. `oal/oal_rbtree.h` for the red-black tree used by VAM)

### 13.4 Compile-time Configuration

There are no `#ifdef RTOS` guards in the HAL — all OS dependencies are
cleanly isolated in OAL. In addition to `oal/oal.h`, display protocol
inclusion and optional subsystems are controlled at build time via top-level Makefile flags:

- `IEGD_ENABLE_HDMI=1|0` — Enable HDMI display protocol
- `IEGD_ENABLE_DP=1|0` — Enable DisplayPort protocol
- `IEGD_ENABLE_SYSFS=1|0` — Enable runtime sysfs tuning nodes (Linux only)

At least one display protocol must be enabled. The `IEGD_ENABLE_SYSFS` flag controls
runtime frequency and power-profile tuning interfaces; it is Linux-specific and can
be safely disabled in RTOS ports.

### 13.5 Optional Firmware Files

The driver supports an optional static display configuration file:

- **`monitor.conf`** — Static modeline parser for pre-configured display modes.
  If present in the firmware search path, the driver will parse display timing
  definitions from this file to supplement or override EDID-derived modes.
  Firmware file acquisition is performed through OAL firmware APIs
  (`oal_request_firmware`/`oal_release_firmware`).
  This file is optional and the driver falls back to EDID parsing if not found.

### 13.6 Customer Bundle Configurator

The repository includes a local HTML5 configurator for generating
customer-specific source bundles:

```sh
make configurator
```

This starts a local server and opens `http://127.0.0.1:8000` when possible.
The configurator can generate `.tar.gz` bundles with selected display-component
inclusion and a generated bundle manifest.

---

## 14. Test Suite Overview

### 14.1 Structure

```
test/
├── iegd_info_test.c         — GET_INFO ioctl, basic device open/close
├── iegd_mode_test.c         — SET_MODE and display geometry query paths
├── iegd_mmap_test.c         — buffer allocation and CPU mmap
├── iegd_render_test.c       — render engine batch buffer submission
├── iegd_3dcube.c            — textured rotating cube render test (depth/HiZ path)
├── iegd_bb_blit.c           — blitter engine test
├── iegd_mem_stress_test.c   — repeated allocation/free under load
├── iegd_parallel_submit_test.c — concurrent submission from multiple threads
├── iegd_prism.c             — compositor/display integration test
├── display-test/            — display output tests (framebuffer, BMP rendering)
└── iegd-igt/                — IGT-style structured test suite
    ├── testcases/
    │   ├── core_module_load.c        — module load/unload
    │   ├── core_exec_queue.c         — core exec queue lifecycle
    │   ├── get_info_api.c            — GET_INFO API contract
    │   ├── alloc_bo_api.c            — ALLOC_BO API contract
    │   ├── free_bo_api.c             — FREE_BO API contract
    │   ├── import_bo_api.c           — IMPORT_BO API contract
    │   ├── exec_queue_create_api.c   — EXEC_QUEUE_CREATE API contract
    │   ├── exec_queue_destroy_api.c  — EXEC_QUEUE_DESTROY API contract
    │   ├── exec_batchbuffer_api.c    — EXEC_BATCHBUFFER API contract
    │   ├── sec_exec_bounds.c         — security: out-of-bounds submission
    │   ├── sec_param_validation.c    — security: invalid argument handling
    │   ├── sec_memory.c              — security: allocation zeroing/scrubbing checks
    │   ├── sec_resource_limits.c     — security: per-context resource limit enforcement
    │   ├── sec_privilege.c           — security: device-node privilege checks
    │   ├── sec_sharing.c             — security: IMPORT_BO global-handle validation and cross-context behavior
    │   ├── sec_wait_seqno.c          — security: WAIT_SEQNO input validation and context isolation
    │   └── sec_zombie_context.c      — security: cleanup after process termination
    ├── tools/GIO/              — offline testcase inventory sync tooling (GIO export -> TCM import workbook)
    └── run-tests.sh
```

### 14.2 Running Tests

```sh
cd test && make
./iegd_info_test
./iegd_render_test
cd iegd-igt && ./run-tests.sh
```

Tests require `/dev/iegd` to be present (driver loaded and device present).

For CI validation, the repository also provides a unified runner entry point:

```sh
test/run-ci-tests.sh -k <path/to/iegd.ko> -o <results.json> -i <run_id>
```

This runner dispatches the registered suites from `test/runner-list.txt`
(static analysis adapters, IGT, and display tests) and emits a unified result
set used by CI status reporting.

### 14.3 Using Tests as Verification Evidence

For certification, the `iegd-igt/` test cases provide structured pass/fail
output that can be collected as verification evidence. Key tests for a
safety-critical evaluation:

| Test | Verifies |
|---|---|
| `core_module_load` | Driver probes and removes cleanly |
| `get_info_api` | GET_INFO contract validation |
| `alloc_bo_api` / `free_bo_api` / `import_bo_api` | BO API contract and parameter validation |
| `exec_queue_create_api` / `exec_queue_destroy_api` / `exec_batchbuffer_api` | Exec queue and submission IOCTL contract checks |
| `sec_exec_bounds` | Batch buffer outside BO list is rejected |
| `sec_param_validation` | Invalid API arguments are rejected with expected errno paths |
| `sec_resource_limits` | Per-context BO/exec-queue limits are enforced without wedging the device |
| `sec_sharing` | IMPORT_BO global-handle validation and cross-context buffer-sharing behavior |
| `sec_wait_seqno` | WAIT_SEQNO argument validation and per-context queue isolation |
| `sec_zombie_context` | Queue/BO cleanup after abrupt process termination |

Additional functional stress/demo coverage (for graphics-path confidence, not
API contract conformance) includes `iegd_3dcube` for textured 3D + depth/HiZ
rendering behavior.

---

## 15. DO-178C / Avionics Safety Considerations

### 15.1 Design Assurance Level

This section records known considerations for DO-178C certification.
DAL target determination is out of scope for this document.

### 15.2 Dynamic Memory Allocation

The driver uses dynamic memory allocation (`oal_zalloc`, page allocation)
during initialisation and per `open()` call. This is acceptable for DAL C/D
where runtime memory allocation is permitted. For DAL A/B, a static memory
pool approach for `oal_zalloc` should be considered.

Dynamic allocation **is** performed during steady-state command submission:
each `EXEC_BATCHBUFFER` call allocates a job struct (`oal_zalloc` in
`hal/guc_submit.c`), a per-submission BO pointer array (`oal_malloc_array`),
and a hardware fence (`oal_zalloc` in `hal/hw_fence.c`). These are freed on
job completion. Interrupt handling remains allocation-free.

For DAL A/B, a static slab or pool allocator should back `oal_zalloc` and
`oal_malloc_array` so that per-submission allocation has bounded latency and
cannot fail at runtime.

### 15.3 Determinism

Known non-deterministic behaviours:

| Behaviour | Location | Mitigation |
|---|---|---|
| GuC CT roundtrip latency | `guc_ct.c` | Bounded by timeout parameters |
| MMIO poll loops | `registers.c` | All polls have explicit timeout parameters |
| Memory allocation latency | `oal_zalloc`, `oal_malloc_array` (per submission) | Mitigate by using bounded, pre-allocated memory pools sized during system integration |
| Display PHY bring-up delays | `display/phy.c` | Bounded `oal_usleep_range` calls |

The interrupt handler (`interrupt.c`) is bounded: no allocation, no blocking,
spinlock only.

### 15.4 Static Analysis

The repository includes `.clang-tidy` configuration for static analysis.
Static analysis is executed in CI/CD and the results are captured as pipeline
artifacts (not committed to git):

- **clang-tidy** — run via CI jobs
- **Coverity** — run via CI jobs with project-specific integration

The module build does not disable kernel stack protector hardening. Stack
canary instrumentation follows the kernel configuration
(`CONFIG_STACKPROTECTOR`/`CONFIG_STACKPROTECTOR_STRONG`) used by the target
build environment.

### 15.5 Traceability

For traceability from requirements to implementation, the IOCTL interface
(`cmn/iegd_ioctl.h`) defines the external API. In this repository, the source
artifacts used for traceability are available: IOCTL definitions, test cases in
`test/iegd-igt/testcases/`, and Doxygen call graphs in the documentation
package. Establishing the requirements baseline and maintaining the
requirement-to-test-to-code traceability matrix are responsibilities of the
certification program.

### 15.6 Known Limitations

- No hardware fault injection testing has been performed
- Hang recovery is implemented; additional long-duration stress coverage and
  platform-specific recovery qualification may still be required for target DAL
- Hot-plug events during operation are not handled deterministically
- Functional testing has been performed with IOMMU both enabled and disabled.
  A formal platform-level analysis of IOMMU impact (isolation, fault
  containment, and performance) is not included in this document.

---

*End of document — IEGD Porting & Certification Guide*
