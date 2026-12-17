<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

# IEGD Driver — RTOS Porting & Certification Guide

**Document revision:** `cf8d638847e7f6eab0656f04b501c36b4d1828d9` (2026-12-12)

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
`ial/iegd_pci.c` (`iegd_pci_ids[]`), which registers `IEGD_PLATFORM_PCI_IDS`
from `hal/platform/platform.h`. With `IEGD_ENABLE_PTL=1` this expands to
`INTEL_PTL_IDS(...)` and `INTEL_WCL_IDS(...)`, and with `IEGD_ENABLE_TGL=1` it
also includes `INTEL_TGL_IDS(...)`. Each entry's `driver_data` points to the
matching platform descriptor (`struct iegd_platform_desc`:
`iegd_platform_desc_ptl`, `iegd_platform_desc_wcl`, or `iegd_platform_desc_tgl`,
defined in `hal/platform/platform_ptl.c`, `platform_wcl.c`, and
`platform_tgl.c`), which carries the platform identifier, a human-readable name,
the number of DDI ports, the DBUF size, an architectural capability mask (`caps`: the
`IEGD_CAPS_<X>` set from `cmn/iegd_caps.h`, which decides the default and permitted scanout
tilings and whether flat-CCS compression is accepted), and the platform's HAL ops tables. The `cmn/pciids.h` header contains the broader
platform macro catalog, but only IDs referenced by `IEGD_PLATFORM_PCI_IDS` are
matched by this driver build. The driver currently targets Intel
**Tiger Lake (TGL)**, **Panther Lake (PTL)**, and **Wildcat Lake (WCL)** SoCs:

| Platform | PCI Vendor | Notes |
|---|---|---|
| Tiger Lake (TGL) | 0x8086 | Gen12 combo PHY, ports A–C (0–2); optional Dekel PHY on ports 3 and 4 (fixed connection, DP only; `IEGD_ENABLE_TGL_DKL`); the combo PHY is itself optional (`IEGD_ENABLE_TGL_COMBO`); rendering when enabled in the build |
| Panther Lake (PTL) | 0x8086 | Port A = C10 PHY; ports B, TC1, TC2 = C20 PHY |
| Wildcat Lake (WCL) | 0x8086 | Ports A, B = C10 PHY; ports TC1, TC2 = C20 PHY |

Up to 4 display pipes (A–D) and 4 DDI ports (0–3) are supported on PTL; WCL
implements pipes A–C only. Up to four outputs can be driven concurrently, each
on a unique port and pipe (`IEGD_MAX_DISPLAYS = 4`). TGL implements three combo
DDI ports (0–2) and pipes A–D, so at most three outputs can be driven; because
TGL has two combo DPLLs, a third output must use exactly the same PLL
configuration as one of the other two, otherwise its bring-up fails with
`-EBUSY`.

**Platform identification in an RTOS port:** The replacement IAL must map the
PCI device ID to the matching `struct iegd_platform_desc`, then set
`iegd_device.platform`, `iegd_device.platform_desc`, and
`iegd_device.render_enabled` (`IEGD_ENABLE_RENDER &&
!platform_desc->device_ops->display_only`) before calling `ggtt_init()` or
`interrupt_install()`. From then on, GGTT encoding, the ISR, forcewake and PAT,
and every display power/PHY/output step dispatch through the descriptor. The
render hooks test `render_enabled` at runtime; because `struct iegd_device` is
allocated zeroed, leaving it unset silently disables render even on
render-capable platforms.

**Adding a platform:**

1. Add `IEGD_PLATFORM_<X>` to `enum iegd_platform` and define
   `iegd_platform_desc_<x>` in `hal/platform/platform_<x>.c`, setting
   `num_ddi_ports`, `dbuf_size_blocks` (divided evenly across active pipes),
   `caps` (an `IEGD_CAPS_<X>` set, defined in `cmn/iegd_caps.h`), and every ops
   table below. Members not marked optional are called
   unconditionally and must be non-NULL.
   - `gmbus_map_ops` (`display/gmbus_map.h`): `pin_map()`.
   - `device_ops` (`device_platform.h`): `force_wake_get` (returns 0 or a
     negative errno), `force_wake_put`, `pat_init`, optional `flat_ccs_probe`,
     `cache_gt_types`/`cache_gt_count` (GTs woken for PAT/MOCS), `has_mocs`,
     `display_only`.
   - `display_output_ops` (`display/output_platform.h`): `configure_pipe_misc`,
     `configure_pipe_runtime_controls`, `configure_cdclk`,
     `enable_trans_ddi_func`, `enable_ddi_buf`, `disable_ddi_buf`,
     `ddi_buf_ctl_reg`, optional `reset_shared_display_state`,
     `plane_wm_num_levels`, `has_sagv_wm`.
   - `display_power_ops` (`display/power_platform.h`): `enable_dbuf`,
     `disable_dbuf`, `enable_ddi`, `disable_ddi`, `disable_all_ddi`; optional
     `init`/`fini` (called from `device_init()`/`device_deinit()`),
     `prepare_ddi` (enable the pipe power wells before PHY init; when set,
     `enable_ddi` only enables DDI IO power and runs after PHY init), and
     `pipe_powered` (NULL means pipe registers are always accessible).
   - `display_phy_ops` (`display/phy_platform.h`): `phy_init`,
     `phy_dp_set_signal_levels`, `phy_disable`, and optional `phy_pre_init`
     (PHY analog state before the power wells are enabled; TGL calls it from its
     power init).
   - `display_dp_ops` (`display/dp_platform.h`): `aux_get_regs`, `aux_init`,
     `aux_transaction_control`, and `aux_data_stride` (AUX register layout and
     transaction control); optional `aux_fini` and `aux_transaction_timeout_us`
     (AUX reply poll limit, with a default); and the `aux_before_ddi_io` flag
     (request AUX power while DDI IO is still off).
   - `interrupt_ops` (`interrupt_platform.h`): `handler` (top-level ISR),
     `reset`, `postinstall`, optional `display_reset_sources` and
     `display_ack_sources`, plus the `display_gate_until_flip` and
     `display_report_underrun` flags.
   - `ggtt_ops` (`ggtt_platform.h`): `encode`, `invalidate_tlb`.
   - `display_phy_info` (optional): per-port PHY assignment, used only by the
     PTL/WCL backend.
   - Render-only tables, set only when the driver is built with
     `IEGD_ENABLE_RENDER` (NULL otherwise):
     - `guc_fw_info` (`guc_platform.h`): the GuC firmware `path`
       (`iegd/<x>_guc_70.bin`) and `struct iegd_guc_ops` (`init`, `fini`, `reload`,
       `wopcm_reinit`, and `mocs_index`, the uncached MOCS index programmed into the
       GuC shim). A platform without a firmware mapping fails GuC init with `-ENODEV`.
     - `gt_pm_ops` (`guc_pc_platform.h`): GT frequency caps and actual frequency,
       C-state and EU topology reads (Section 7.1).
     - `ppgtt_ops` (`ppgtt_platform.h`): PTE and PAT encoding, bind-time PAT
       validation and the context root descriptor (Section 5.4).
     - `mocs_ops` (`mocs_platform.h`): MOCS table programming (Section 7.2).
     - `lrc_ops` (`lrc_platform.h`): the context register-state layout and sizes
       (Section 6.2).
2. Add the platform's PCI ID macro (`cmn/pciids.h`) to `IEGD_PLATFORM_PCI_IDS`,
   guarded by `IEGD_ENABLE_<X>`, and add the IDs to `known_device_ids[]` in
   `test/iegd-igt/testcases/get_info_api.c`, the `check-pci-ids-sync` target
   in `test/iegd-igt/Makefile`, and the table in `test/iegd_platform_helper.h`
   (which gives the test programs the platform's `IEGD_CAPS_<X>`).
3. Put the platform-specific register definitions in `hal/regs/<x>_*.h`, include
   them from the `cmn_*` register headers under `IEGD_ENABLE_<X>` (shared
   definitions live in the `cmn_*` headers themselves), and declare the `extern`
   ops under the same guard.
4. Name backend sources `*_<x>.c`, and add an `IEGD_ENABLE_<X>` Kconfig symbol
   with a prompt and a matching Makefile source filter (Section 13.4). List
   every file that exists only for the platform (its `*_<x>.*` sources and
   `hal/regs/<x>_*.h` headers) in an `# iegd-prune:` comment in the symbol's
   `config` block, so a customer bundle that excludes the platform drops them
   (Section 13.6). The list is explicit, so a file added later must be added to
   it; the pruned-file tests in `test/iegd-igt/tools/test_configurator.py` scan
   for files named like the platform and fail if one is missing (extend them for
   the new platform). At least one platform must stay enabled, which the
   configurator enforces with an `# iegd-require-one-of:` comment in the Kconfig.
   That comment relates two options, so revisit it when adding a third platform.
5. `IEGD_MAX_PORT`/`IEGD_MAX_PIPE` are global caps; ports or pipes the platform
   lacks must be rejected by its own power/output/PHY backends, as TGL does for
   port 3.
6. The render stack is per-platform behind `guc_fw_info`, `gt_pm_ops`, `ppgtt_ops`,
   `mocs_ops` and `lrc_ops`, and the GuC, PPGTT and LRC layouts differ between Xe2
   and Gen12 (Sections 5.4, 6.2 and 7); set `display_only = true` unless the
   platform provides all of them. Tiger Lake renders with `display_only = false`.
   `render_enabled` (`IEGD_ENABLE_RENDER` and not `display_only`) gates both GuC
   init and GuC G2H interrupt dispatch.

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
 │  ial/iegd_ioctl_render.c  ial/iegd_sysfs.c   │
 │  ial/iegd_page_flip_async.c                  │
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
 │  hal/render.c  hal/gt_irq.c  hal/file_priv.c │
 │  hal/platform/*.c                            │
 │  hal/*_ptl.c  hal/*_tgl.c  hal/regs/*.h      │
 │  — GPU engine management                     │
 │  — Memory management (GGTT/PPGTT/VAM)        │
 │  — GuC firmware load and CT protocol         │
 │  — Display pipeline (DP, HDMI)               │
 │  — Interrupt service                         │
 │  — Per-platform backends (device, GGTT, IRQ, │
 │    display output/PHY/power)                 │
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

Render, submission, PPGTT, GuC, and GT-interrupt code is optional
(`IEGD_ENABLE_RENDER`, Section 13.4): a display-only build keeps the same
IAL/HAL/OAL layering but has no GPU execution path. Render availability is also
decided per device at probe time: `iegd_device.render_enabled` is set only when
render is compiled in and the platform is render-capable. TGL is render-capable;
its render stack is enabled when `IEGD_ENABLE_RENDER=1` (Section 3.1). In this
guide, a *render-enabled device* means `render_enabled` is set, and
*display-only* means render is disabled for that device or build.

**Dependency clarification:** While the diagram shows the primary vertical data flow,
both IAL and HAL call OAL primitives directly. IAL uses OAL for PCI probe/removal,
device enable/disable, and memory allocation; HAL uses OAL for all GPU-hardware
access. This ensures all OS dependencies are centralised in OAL for RTOS porting.

### 2.1 IAL — Interaction Abstraction Layer

`ial/` contains everything that touches the OS kernel interface:

- **`iegd_pci.c`** — PCI probe/remove callbacks, BAR mapping, MSI setup
- **`iegd.c`** — character device file operations (`open`, `release`, `read`, `poll`, `mmap`, `ioctl`)
- **`iegd_params.c`** — module parameters (`debug_enabled`, `width`, `height`, `port`, `pipe`, `proto`, `fb_tiling`, `refresh`, `display0`–`display3`) and the `displayN` string parser `iegd_parse_display_param()` called by HAL `device_init()`
- **`iegd_ioctl.c`** — IOCTL dispatch: validates arguments, calls into HAL
- **`iegd_ioctl_render.c`** — EXEC_QUEUE_*/EXEC_BATCHBUFFER/WAIT_SEQNO/GET_TELEMETRY/DEBUG_WEDGE handlers (render builds only; rejected with `-EOPNOTSUPP` on devices without render, see Section 3.1)
- **`iegd_page_flip_async.c`** — `IEGD_PAGE_FLIP_ASYNC` worker and the per-file completion-event queue behind `read()`/`poll()` (built only with `IEGD_ENABLE_OPENGL_FEATURES=1`)
- **`iegd_sysfs.c`** — runtime frequency/power tuning nodes under `/sys/class/iegd/iegd/gt_freq/`. Built only with `IEGD_ENABLE_SYSFS=1` and `IEGD_ENABLE_RENDER=1`; not created in display-only builds.
  - Read-only: `act_freq`, `cur_freq`, `rp0_freq`, `rpn_freq`, `rpe_freq`, `rpa_freq`, `throttle_reasons`.
  - Read-write through SLPC: `min_freq`, `max_freq`, `power_profile`.
  - Frequencies are in MHz.
  - `throttle_reasons` reads `GT0_PERF_LIMIT_REASONS` under main-GT forcewake and prints `none`, or a hex mask and reason names (`pl1`, `pl2`, `pl4`, `thermal`, `prochot`, `ratl`, `vr_thermal`, `vr_tdc`, `inefficient`).
  - Its software `IEGD_THROTTLE_*` bits are not the raw mask that `GET_TELEMETRY.throttle_reasons` reports.

On open, the IAL calls `file_priv_init()` (`hal/file_priv.c`) to allocate
per-open state: the GPUVM handle table (`gpuvm_idr`) and the completion-event
queue. On a render-enabled device it also allocates `iegd_priv->render`
(`struct iegd_file_private_render`, `hal/exec_internal.h`), which holds the
per-file PPGTT and the exec queue table; in display-only builds `render` is NULL
and the close/fini hooks skip render teardown.

### 2.2 HAL — Hardware Abstraction Layer

`hal/` contains all hardware logic. All OS services go through OAL.
Key subsystems:

| File(s) | Subsystem |
|---|---|
| `device.c` | Top-level device init/deinit; dispatches forcewake and PAT through `device_ops` |
| `device_platform.h`, `device_ptl.c`, `device_tgl.c` | Per-platform device ops: forcewake, PAT (Xe2 table on the PTL/WCL main and media GTs; Gen12 table on the TGL main GT), flat-CCS probe, MOCS capability, display-only flag |
| `mocs.c`, `mocs.h`, `mocs_platform.h`, `mocs_ptl.c`, `mocs_tgl.c` | MOCS (Memory Object Control State) programming and the per-platform tables (`struct iegd_mocs_ops`): Xe2 writes its table into `GLOBAL_MOCS` per GT; Gen12 writes 64 entries into `GLOBAL_MOCS` and the `LNCFCMOCS` L3 bank on the main GT. On TGL, entries 0 and 1 are programmed uncached, because the display engine does not see the LLC and a scanout surface that leaves the MOCS field at 0, or selects entry 1, would otherwise be scanned out stale; the other undefined entries are filled with entry 2 (write-back), and entry 3 is uncached |
| `registers.c` | MMIO read/write/poll primitives |
| `interrupt.c` | Common interrupt code: MSI install/uninstall, display (vblank/underrun) dispatch `display_irq_handler()`, display IRQ reset/postinstall, pipe vblank enable/disable, GT/GuC IRQ reset |
| `interrupt_platform.h`, `interrupt_ptl.c`, `interrupt_tgl.c` | Platform top-level ISR, reset, and postinstall (`struct iegd_interrupt_ops`) |
| `gt_irq.c` | GT engine and GuC interrupt dispatch |
| `guc.c`, `guc_ct.c`, `guc_submit.c` | GuC firmware load, CT ring, submission |
| `ggtt.c`, `ppgtt.c`, `vam.c` | GPU memory management |
| `ppgtt_platform.h`, `ppgtt_ptl.c`, `ppgtt_tgl.c` | Per-platform PPGTT ops (`struct iegd_ppgtt_ops`): PTE and PAT encoding, bind-time PAT validation, and the context root descriptor (Xe2 PML5 root page, Gen12 raw PML4 address) |
| `lrc_platform.h`, `lrc_ptl.c`, `lrc_tgl.c` | Per-platform LRC register-state layouts and sizes (`struct iegd_lrc_ops`) |
| `ggtt_platform.h`, `ggtt_ptl.c`, `ggtt_tgl.c` | Per-platform GGTT PTE encoding and TLB invalidation (`struct iegd_ggtt_ops`) |
| `exec_queue.c`, `lrc.c`, `ring_ops.c` | Command submission pipeline |
| `hangcheck.c` | Per-exec-queue hang detection and recovery |
| `buffer.c` | GPUVM lifecycle |
| `render_buffer.c`, `buffer_bind.c` | Per-GPUVM PPGTT bind state; `IEGD_IOCTL_BIND_GPUVM` |
| `exec_queue_seqno.c`, `guc_fence_wait.c` | Per-queue seqno page; EXEC in-fence CPU waits |
| `hw_engine.c`, `hw_fence.c` | Hardware engine setup; hardware fences and completion signalling |
| `render.c` | Render bring-up/teardown (MOCS, flat-CCS probe, engines, GuC, reset/wedge workers, telemetry, PMU) |
| `telemetry.c`, `pmu/*.c`, `guc_pc.c`, `guc_pc_platform.h`, `guc_pc_ptl.c`, `guc_pc_tgl.c` | Telemetry snapshot, engine utilisation, GuC SLPC frequency control, and the per-platform frequency, C-state and EU-topology reads (`struct iegd_gt_pm_ops`) |
| `file_priv.c` | Per-open state (handle table, event queue, render hooks) |
| `display/init.c`, `display/pipe.c`, `display/dp.c`, `display/hdmi.c`, `display/fb.c`, `display/edid.c`, `display/info.c`, `display/gmbus_map_<platform>.c` | Display subsystem (including per-platform DDC/GMBUS pin maps) |
| `display/output.c`, `display/output_platform.h`, `display/output_ptl.c`, `display/output_tgl.c` | Per-platform output ops: CDCLK, TRANS_DDI_FUNC_CTL, DDI buffer enable/disable, pipe misc/runtime controls, watermark levels |
| `display/dp_platform.h`, `display/dp_ptl.c`, `display/dp_tgl.c` | Per-platform DP AUX backend: register layout, transaction control and timeout, AUX power sequencing (TGL requests AUX power before DDI IO) |
| `display/phy.c`, `display/phy_platform.h`, `display/phy_ptl.c`, `display/phy_tgl.c` | PHY dispatcher; PTL/WCL C10/C20 over the CX0 message bus, TGL dispatches each port to the combo or the Dekel PHY |
| `display/combo_tgl.c` | Optional (`IEGD_ENABLE_TGL_COMBO`) TGL Gen12 combo PHY (DDI-A–C): DPLL0/1 allocation, PHY compensation (`phy_pre_init`), DP signal levels |
| `display/dkl_tgl.c`, `display/tc_tgl.c`, `display/tgl_phy.h` | Optional (`IEGD_ENABLE_TGL_DKL`) TGL Dekel PHY support: PLL, clock routing and DP signal levels (`dkl_tgl.c`); FIA PHY-ownership and lane-count handshake (`tc_tgl.c`); shared declarations and disabled-build stubs (`tgl_phy.h`) |
| `display/power.c`, `display/power_platform.h`, `display/power_ptl.c`, `display/power_tgl.c` | Power-well dispatcher; PTL/WCL PW_1 request, PW_2/PW_A–D and DBUF S0–S3, TGL PCH reset handshake, PW1–PW5, DDI IO A–C, DC-state disable, DBUF S0 |
| `regs/cmn_*.h`, `regs/ptl_*.h`, `regs/tgl_*.h` | Register definitions; the `cmn_*` headers hold the shared definitions and include the platform-specific `ptl_*`/`tgl_*` headers by `IEGD_ENABLE_PTL`/`IEGD_ENABLE_TGL` |
| `wopcm.c` | WOPCM layout computation |
| `idr.c` | Custom handle allocator used for GPUVM/global handles |
| `platform/platform.h`, `platform/platform_ptl.c`, `platform/platform_wcl.c`, `platform/platform_tgl.c` | Platform descriptors (`struct iegd_platform_desc`) and the `IEGD_PLATFORM_PCI_IDS` match list consumed by the IAL PCI table |

Files compiled only with `IEGD_ENABLE_RENDER=1`: `exec_queue.c`,
`exec_queue_seqno.c`, `guc.c`, `guc_ct.c`, `guc_pc.c`, `guc_submit.c`,
`guc_fence_wait.c`, `buffer_bind.c`, `gt_irq.c`, `hangcheck.c`, `hw_engine.c`,
`hw_fence.c`, `lrc.c`, `mocs.c`, `ppgtt.c`, `render.c`, `render_buffer.c`,
`ring_ops.c`, `telemetry.c`, `wopcm.c`, `pmu/*.c`, and the per-platform render
backends `guc_pc_{ptl,tgl}.c`, `lrc_{ptl,tgl}.c`, `mocs_{ptl,tgl}.c` and
`ppgtt_{ptl,tgl}.c`. `exec_queue_seqno.c`,
`guc_fence_wait.c`, and `buffer_bind.c` additionally require
`IEGD_ENABLE_OPENGL_FEATURES=1`.

Files compiled only with `IEGD_ENABLE_PTL=1` (Makefile `PTL_SRCS`):
`hal/*_ptl.c`, `hal/display/*_ptl.c`, `hal/display/*_wcl.c`,
`platform/platform_ptl.c`, and `platform/platform_wcl.c`. Files compiled only
with `IEGD_ENABLE_TGL=1` (`TGL_SRCS`): `hal/*_tgl.c`, `hal/display/*_tgl.c`,
and `platform/platform_tgl.c`. Backend `extern` declarations are guarded by the
same macros. The top-level `Makefile` is authoritative (see Section 13.3).

### 2.3 OAL — OS Abstraction Layer

`oal/oal.h` is a single header that maps every OS service used by HAL to
a prefixed symbol (`oal_*`). On Linux this is done via `#define` and thin
`static inline` wrappers. Porting to a new OS means providing implementations
of the symbols declared in `oal.h`. See [Section 4](#4-oal-porting-guide)
for a porting-focused reference, and treat `oal/oal.h` as the authoritative
full API list.

### 2.4 Common Headers (`cmn/`)

- **`iegd_ioctl.h`** — IOCTL numbers, structs, and enums shared between kernel and userspace
- **`iegd_display_caps.h`** — build-dependent display protocol availability (`IEGD_ENABLE_HDMI`/`IEGD_ENABLE_DP`)
- **`iegd_opengl_caps.h`** — build-dependent accepted-flag masks and limits (e.g. `iegd_alloc_gpuvm_valid_flags_mask()`, `iegd_exec_batchbuffer_max_fences()`) derived from `IEGD_ENABLE_OPENGL_FEATURES`
- **`iegd_caps.h`** — platform capability bits shared by the driver and userspace: `IEGD_CAP_TILE_{LINEAR,X,4,Y}` (laid out as `1 << IEGD_TILING_*`) and `IEGD_CAP_FLAT_CCS`, the per-platform sets `IEGD_CAPS_TGL`, `IEGD_CAPS_PTL` and `IEGD_CAPS_WCL`, and the helpers `iegd_caps_default_tiling()` and `iegd_caps_validate_tiling()`. The driver reads them from `platform_desc->caps`; no ioctl exposes them, so a userspace driver rebuilds them from the PCI ID
- **`cmn/pciids.h`** — Intel PCI device ID catalog macros (`INTEL_PTL_IDS`, `INTEL_WCL_IDS`, `INTEL_TGL_IDS`, ...), shared with the userspace tests
- **`iegd_render.h`** — `IEGD_RENDER_*` hooks that compile to render implementations or display-only stubs depending on `IEGD_ENABLE_RENDER`
- **`iegd_types.h`** — Primitive type aliases (`u8`, `u32`, `s32`, etc.)
- **`debug.h`** — `DBG()`, `ERR()`, `WARN()` macros

---

## 3. IOCTL Interface Reference

All documented IOCTLs use magic byte `'i'` (`IEGD_MAGIC`). The device node is `/dev/iegd`.

### 3.1 IOCTL Table

| IOCTL | Number | Direction | Struct | Description |
|---|---|---|---|---|
| `IEGD_IOCTL_GET_INFO` | 1 | read | `iegd_info` | Query vendor/device ID and driver version |
| `IEGD_IOCTL_PAGE_FLIP` | 3 | write | `iegd_page_flip` | Flip a scanout GPUVM handle to the selected display (`display_name`; empty = first initialized display); with `IEGD_PAGE_FLIP_ASYNC`, return immediately and deliver a completion event via `read()`/`poll()` |
| `IEGD_IOCTL_ALLOC_GPUVM` | 4 | read/write | `iegd_alloc_gpuvm` | Allocate a GPUVM |
| `IEGD_IOCTL_CLOSE_GPUVM` | 5 | write | `iegd_close_gpuvm` | Close a GPUVM handle |
| `IEGD_IOCTL_EXEC_QUEUE_CREATE` | 6 | read/write | `iegd_exec_queue_create` | Create a GPU execution queue; also returns a read-only seqno-page GPUVM handle and global handle |
| `IEGD_IOCTL_EXEC_QUEUE_DESTROY` | 7 | write | `iegd_exec_queue_destroy` | Destroy an execution queue (GuC teardown completes asynchronously) |
| `IEGD_IOCTL_EXEC_BATCHBUFFER` | 8 | read/write | `iegd_exec_batchbuffer` | Submit a batch buffer for execution, optionally after CPU-waiting on producer in-fences |
| `IEGD_IOCTL_WAIT_PAGE_FLIP` | 9 | read/write | `iegd_page_flip_wait` | Wait for page-flip completion (bounded timeout) or query current completion seqno; target selected by `display_name`, or by `pipe` when the name is empty |
| `IEGD_IOCTL_IMPORT_GPUVM` | 10 | read/write | `iegd_import_gpuvm` | Import a shared buffer from another context (optionally without a GPU VA via `IEGD_BIND_NO_VA`) |
| `IEGD_IOCTL_WAIT_SEQNO` | 11 | read/write | `iegd_wait_seqno` | Wait for a submission completion sequence number |
| `IEGD_IOCTL_GET_DISPLAY_LIST` | 13 | read | `iegd_display_list` | Query initialized display geometry/layout for scanout GPUVM sizing |
| `IEGD_IOCTL_BIND_GPUVM` | 15 | read/write | `iegd_bind_gpuvm` | Bind an allocated GPUVM at a caller-selected PPGTT VA with a caller-selected PAT index, or unbind it |
| `IEGD_IOCTL_GET_TELEMETRY` | 20 | read | `iegd_telemetry_snapshot_user` | Query a unified telemetry snapshot: device identity, GT frequency/caps, RC6, throttle reasons, per-engine utilization, GPU memory usage, and GT reset count |

This table covers the externally relevant runtime IOCTL interface. It excludes
the debug-only `IEGD_IOCTL_DEBUG_WEDGE` hook (index 14), which is restricted to
privileged recovery/hangcheck testing and is not part of the normal integration
contract. Command numbers 2 (formerly `SET_MODE`) and 12 (formerly
`GET_DISPLAY_INFO`) are retired and intentionally left unused.

> **Display-only builds:** With `IEGD_ENABLE_RENDER=0`, `IEGD_IOCTL_EXEC_QUEUE_CREATE`,
> `IEGD_IOCTL_EXEC_QUEUE_DESTROY`, `IEGD_IOCTL_EXEC_BATCHBUFFER`,
> `IEGD_IOCTL_WAIT_SEQNO`, `IEGD_IOCTL_GET_TELEMETRY`, and `IEGD_IOCTL_DEBUG_WEDGE`
> are compiled out and return `-ENOTTY`.
>
> There is no PPGTT: `IEGD_IOCTL_ALLOC_GPUVM` with `IEGD_ALLOC_BIND` or
> `IEGD_ALLOC_COMPRESSED` returns `-EOPNOTSUPP`, `IEGD_IOCTL_BIND_GPUVM`
> (always registered) returns `-EOPNOTSUPP` after argument validation, and
> `IEGD_IOCTL_IMPORT_GPUVM` succeeds with `gpu_addr` always 0. The display
> ioctls (`GET_DISPLAY_LIST`, `ALLOC_GPUVM` + `IEGD_ALLOC_SCANOUT`, `PAGE_FLIP`,
> `WAIT_PAGE_FLIP`, `CLOSE_GPUVM`) and `mmap` are unchanged.
>
> **Tiger Lake (TGL):** Rendering is available when `IEGD_ENABLE_RENDER=1`.
> This enables PPGTT, command submission, GuC firmware loading, recovery,
> telemetry/PMU, GT/GuC interrupt dispatch, and render-dependent sysfs nodes.
> Render-enabled TGL requires `iegd/tgl_guc_70.bin` in the firmware search path
> (Section 7.3). TGL does not support flat-CCS compression, so
> `IEGD_ALLOC_COMPRESSED` returns `-EOPNOTSUPP`. With rendering disabled, TGL
> follows the display-only behavior described above. In
> `IEGD_IOCTL_GET_TELEMETRY` snapshots, TGL reports `num_gts` = 1,
> `freq_rpa_mhz` = 0 (no verified pcode-approved RPa source, so 0 means
> "unknown"), and an inferred `gt_cstate` (0 when the actual frequency is
> non-zero, otherwise 3); its EU count comes from the inverted EU_DISABLE fuse.

> **`IEGD_ENABLE_OPENGL_FEATURES=0` builds:** `IEGD_ALLOC_NO_VA`,
> `IEGD_BIND_NO_VA`, `IEGD_PAGE_FLIP_ASYNC`, `num_fences > 0`, and any
> `iegd_exec_batchbuffer.flags` are rejected with `-EINVAL`; `IEGD_IOCTL_BIND_GPUVM` returns `-EOPNOTSUPP`;
> `seqno_bo_handle`/`seqno_global_handle` are returned as 0; `read()` returns
> `-ENOSYS` and `poll()` reports `EPOLLERR`.

> **ABI compatibility:** Rebuild all userspace clients against the matching
> `cmn/iegd_ioctl.h`; IOCTL command numbers and structure layouts may differ
> across driver versions.

`IEGD_IOCTL_GET_DISPLAY_LIST` provides the initialized display geometries
(`width`, `height`, `actual_height`, `stride`, `tiling`, `format`,
`display_index`, `display_name`) without allocating a scanout GPUVM. Userspace
selects the first entry for the default display, or scans `display_name` for an
exact canonical-name match, before allocating scanout GPUVMs explicitly with
`IEGD_IOCTL_ALLOC_GPUVM` + `IEGD_ALLOC_SCANOUT`.

### 3.2 Typical Application Flow

```
open("/dev/iegd")
  └─ IAL allocates per-open file-private state (handle table; plus PPGTT and exec queue table on render-enabled devices)

IEGD_IOCTL_GET_INFO          — verify driver/device identity
IEGD_IOCTL_GET_DISPLAY_LIST  — query initialized display geometry/layout and select an entry locally
IEGD_IOCTL_ALLOC_GPUVM          — allocate command/data buffers
  └─ returns: handle, gpu_addr (canonical 48-bit PPGTT VA)
mmap(..., fd, handle)        — map buffer into CPU address space (handle is passed as mmap offset)
IEGD_IOCTL_EXEC_QUEUE_CREATE — create a render or blitter queue
  └─ returns: exec_queue_id, seqno_bo_handle, seqno_global_handle
mmap(PROT_READ, fd, seqno_bo_handle) — optional zero-syscall completion polling (read-only)
<write GPU commands into mapped buffer>
IEGD_IOCTL_EXEC_BATCHBUFFER  — submit for execution (optional in-fences: producer seqno_global_handle + value)
  └─ returns: seqno
IEGD_IOCTL_WAIT_SEQNO        — wait for that seqno (or poll the mapped seqno page); do not flip if this fails
IEGD_IOCTL_PAGE_FLIP         — sync, or IEGD_PAGE_FLIP_ASYNC + poll()/read() for IEGD_EVENT_FLIP_COMPLETE
IEGD_IOCTL_CLOSE_GPUVM
IEGD_IOCTL_EXEC_QUEUE_DESTROY — returns immediately; GuC teardown runs on a worker
close("/dev/iegd")
  └─ IAL destroys remaining exec queues, drops unread events, and frees per-open state once async owners drain
```

`EXEC_BATCHBUFFER` is asynchronous and `PAGE_FLIP` does not synchronize with the
render queue in either mode: "sync" means the flip is armed before the ioctl
returns, not that rendering has finished. Clients must order the flip after
render completion themselves, and must not flip if the wait fails.

Display-only builds (`IEGD_ENABLE_RENDER=0`) use a CPU-rendered flow:
`GET_INFO` → `GET_DISPLAY_LIST` → `ALLOC_GPUVM(IEGD_ALLOC_SCANOUT)` → `mmap` →
CPU writes → `PAGE_FLIP` → `WAIT_PAGE_FLIP` → `CLOSE_GPUVM`.
`test/display-test/cpu_scanout_demo.c` is the reference for this flow.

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

#### `iegd_alloc_gpuvm`
```c
struct iegd_alloc_gpuvm {
    u32 size;           // [in]  bytes requested
    u32 vma_alignment;  // [in]  GPU VA alignment hint (0 defaults to 1; otherwise power-of-two; allocations remain page-granular, so sub-page values do not yield finer GPU VA placement)
    u32 handle;         // [out] per-context handle
    u32 flags;          // [in]  IEGD_ALLOC_WB | IEGD_ALLOC_GLOBAL | IEGD_ALLOC_BIND | IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED | IEGD_ALLOC_NO_VA
    u64 gpu_addr;       // [out] canonical 48-bit PPGTT virtual address (0 with IEGD_ALLOC_NO_VA; always 0 without render)
    u32 global_handle;  // [out] cross-process handle (if IEGD_ALLOC_GLOBAL)
    char display_name[IEGD_DISPLAY_NAME_LEN]; // [in] scanout display selector (e.g. "HDMI-0"); empty = first initialized display
    u32 pad;            // reserved, must be zero
};
```

`IEGD_ALLOC_WB` selects write-back caching (default is write-combine).
`IEGD_ALLOC_GLOBAL` registers the buffer in a device-global IDR so it can be
imported by another context via `IEGD_IOCTL_IMPORT_GPUVM`.
`IEGD_ALLOC_BIND` pre-binds the GPUVM in PPGTT at allocation time.
`IEGD_ALLOC_SCANOUT` allocates a display scanout GPUVM; it requires scanout
ownership (first opener) and may only be combined with `IEGD_ALLOC_GLOBAL` and
`IEGD_ALLOC_COMPRESSED` (other combinations are rejected with `-EINVAL`).
`SCANOUT|GLOBAL` lets another context import the scanout pages via
`IEGD_IOCTL_IMPORT_GPUVM` (for example a compositor client rendering into a
display buffer); page flips remain restricted to the scanout owner. On
render-enabled devices the GPUVM is also pinned in the context PPGTT, so
`gpu_addr` is a valid GPU address, returned in canonical form (a 48-bit VA
sign-extended from bit 47; see `iegd_gpu_va_canonical()` in `hal/ppgtt.h`);
display-only builds have no PPGTT, so
`gpu_addr` is always 0 and must not be treated as a usable GPU address. TGL
supports PPGTT when rendering is enabled but rejects `IEGD_ALLOC_COMPRESSED`
with `-EOPNOTSUPP` because it has no flat-CCS support.
`IEGD_ALLOC_COMPRESSED` (bit 4) maps the GPUVM through a PAT entry with
`COMP_EN=1`, enabling Xe2 flat-CCS render compression. The driver first checks
the platform's `IEGD_CAP_FLAT_CCS` capability bit (absent on TGL) and returns
`-EOPNOTSUPP` without it. It then requires the BIOS to have enabled the
flat-CCS metadata carveout, checked at probe time (`has_flat_ccs`), and returns
`-EOPNOTSUPP` if the carveout is absent.
Userspace must also program `RENDER_SURFACE_STATE` with a matching Compression
Format for surfaces to actually be compressed. On render-enabled devices, it
may be combined with `IEGD_ALLOC_SCANOUT` to allocate a compressed scanout
GPUVM (the display engine decompresses on scan-out).
For `IEGD_ALLOC_SCANOUT` allocations, the driver resolves `display_name` to an initialized display
(see *Display selection* below) and derives the allocation size from that
display's scanout geometry (`stride * height`), updating `args->size` to the
computed value; the caller-provided input size is not used for the final
scanout allocation.
`IEGD_ALLOC_NO_VA` (bit 5) allocates backing pages without reserving a PPGTT VA
(`gpu_addr` = 0). It is rejected with `-EINVAL` when combined with
`IEGD_ALLOC_BIND` or `IEGD_ALLOC_SCANOUT`, and in builds with
`IEGD_ENABLE_OPENGL_FEATURES=0`. Such a GPUVM can be mapped, shared, or bound
later with `IEGD_IOCTL_BIND_GPUVM`; until it has a VA, listing it in
`EXEC_BATCHBUFFER.gpuvm_handles` fails with `-EINVAL`, after any in-fence wait
(Section 6.3).

`IEGD_FORMAT_MOD_TILE64_XE2` (`(u64)0x02 << 56 | 0x80`) is an IEGD-private
format modifier (not a registered Linux DRM modifier). Userspace passes it so
Xe2 renders Tile-64 surfaces, which the display engine scans out through DPT
remapping.

#### `iegd_close_gpuvm`
`IEGD_IOCTL_CLOSE_GPUVM` uses `iegd_close_gpuvm`. Its `reserved` field must be zero
(MBZ); non-zero values are rejected with `-EINVAL`.

#### `iegd_import_gpuvm` and `iegd_bind_gpuvm`
```c
struct iegd_import_gpuvm {
    u32 global_handle;  // [in]  device-global handle from the exporter
    u32 handle;         // [out] per-context handle
    u32 flags;          // [in]  IEGD_BIND_NO_VA: import pages without a PPGTT VA; 0 = bind automatically
    u32 reserved;       // must be zero
    u64 gpu_addr;       // [out] importer canonical 48-bit PPGTT VA (0 with IEGD_BIND_NO_VA or without render)
};

struct iegd_bind_gpuvm {
    u32 handle;         // [in]  GPUVM handle
    u32 flags;          // [in]  IEGD_BIND_UNBIND to drop the explicit binding (pages kept); 0 = bind
    u64 gpu_addr;       // [in]  exact page-aligned PPGTT VA, low-48 or canonical form (ignored for UNBIND)
    u32 pat_index;      // [in]  PAT index, 0..IEGD_PAT_INDEX_MAX (15) (ignored for UNBIND)
    u32 reserved;       // must be zero
};
```

For both structures, non-zero `reserved` or unsupported `flags` return
`-EINVAL`. `IEGD_IOCTL_BIND_GPUVM` rules:

- `gpu_addr` may be given in low-48 form or in the canonical (sign-extended)
  form that `ALLOC_GPUVM`/`IMPORT_GPUVM` return; any other value in bits
  [63:48] returns `-EINVAL`. This check precedes the per-platform PAT check.
- `pat_index` must suit the GPUVM's cache mode. On PTL/WCL (Xe2): WC 0/3/6,
  WB 1/2/4/5, compressed 9/11/12. On TGL (Gen12): WC is index 1 only; WB is
  index 0 or 4-7 (per `gen12_pat_table`); indices 8 and above and compressed
  mappings are rejected. The ioctl layer additionally caps `pat_index` at
  `IEGD_PAT_INDEX_MAX` (15). Any other index, a misaligned or out-of-range VA,
  or an UNBIND without an explicit binding returns `-EINVAL`.
- Each PPGTT reserves a guard page at VA 2^47 (the start of the high half), so
  the sign-bit boundary is never mapped; binding over it returns `-ENOMEM`
  like any other VA overlap.
- Repeating an identical bind is idempotent. Changing VA or PAT while bound, or
  binding while in-flight jobs hold the GPUVM, returns `-EBUSY`; a VA overlap
  returns `-ENOMEM`.
- UNBIND keeps any `IEGD_ALLOC_BIND` pin. The override applies per handle, so
  imports of the same pages in other contexts are unaffected.
- Display-only builds and builds with `IEGD_ENABLE_OPENGL_FEATURES=0` return
  `-EOPNOTSUPP`.

#### `iegd_exec_queue_create` and `iegd_exec_fence`
```c
struct iegd_exec_queue_create {
    u32 engine_class;        // [in]  IEGD_ENGINE_CLASS_*
    u32 num_batchbuffers;    // [in]  LRCs per queue (multi-LRC when > 1)
    u32 priority;            // [in]  IEGD_EXEC_QUEUE_PRIORITY_NORMAL | IEGD_EXEC_QUEUE_PRIORITY_HIGH
    u32 exec_queue_id;       // [out] queue handle
    u32 seqno_bo_handle;     // [out] per-context handle of a 1-page read-only seqno GPUVM (0 if unavailable)
    u32 seqno_global_handle; // [out] device-global handle of the same page (0 if unavailable)
};

struct iegd_exec_fence {
    u32 seqno_global_handle; // [in] producer queue's seqno_global_handle
    u32 seqno_value;         // [in] seqno value to wait for
};
```

`IEGD_EXEC_QUEUE_PRIORITY_HIGH` requires `OAL_CAP_SYS_NICE` (see Section 4.24).
Seqno-page creation failure is non-fatal: both handles are returned as 0 and
userspace falls back to `IEGD_IOCTL_WAIT_SEQNO`.

#### `iegd_exec_batchbuffer`
```c
struct iegd_exec_batchbuffer {
    u64 batch_handles;       // [in]  userspace ptr to u32[] of batch GPUVM handles
    u32 num_batchbuffers;    // [in]  number of batch buffers
    u32 exec_queue_id;       // [in]  queue to submit on
    u64 gpuvm_handles;       // [in]  userspace ptr to u32[] of all GPUVM handles
    u32 gpuvm_handle_count;  // [in]  number of entries in gpuvm_handles
    u32 seqno;               // [out] completion sequence number
    u64 fences;              // [in]  userspace ptr to iegd_exec_fence[] (may be 0 when num_fences == 0)
    u32 num_fences;          // [in]  0..IEGD_EXEC_MAX_FENCES (64); 0 = no waits
    u32 flags;               // [in]  IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT, or 0
};
```

The driver validates `gpuvm_handles` and `batch_handles` at the IOCTL boundary
before HAL submission:

- Rejects zero handles in both arrays
- Rejects duplicate entries in `gpuvm_handles`
- Rejects any `batch_handles` entry not present in `gpuvm_handles`
- Rejects unknown `flags` bits (all bits with `IEGD_ENABLE_OPENGL_FEATURES=0`),
  `num_fences` above the build maximum (64, or 0 with
  `IEGD_ENABLE_OPENGL_FEATURES=0`), and `num_fences > 0` with a NULL `fences`

Duplicate entries in `batch_handles` are permitted for multi-LRC use cases.

Each in-fence is waited on in turn, for at most 200 ms. If a producer has not
reached `seqno_value` by then, `EXEC_BATCHBUFFER` fails with `-ETIME` before any
job is allocated, so nothing is queued and no seqno is returned; the caller can
retry or drop the frame. The first timeout ends the wait, so several stalled
producers cost one budget rather than one each. The budget is per fence, not
per call: a fence that signals just before its deadline is not a timeout and the
next fence starts a fresh 200 ms, so the total wait can still approach
64 x 200 ms, with or without the flag. A caller that wants to proceed anyway,
for example a compositor that should keep presenting other clients' buffers when
one client is late, sets `IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT` in `flags`. A
timeout is then tolerated: it is logged only at `DBG()` level, the remaining
fences are still waited on, and the batch is submitted, so it may read a surface
the producer is still writing. Userspace written against the earlier behaviour
(timeouts ignored) must set this flag to keep it.

#### Page flip and completion events
```c
struct iegd_page_flip {
    u32 handle;                               // [in] scanout GPUVM handle (IEGD_ALLOC_SCANOUT)
    char display_name[IEGD_DISPLAY_NAME_LEN]; // [in] display selector; empty = first initialized display
    u32 flags;                                // [in] IEGD_PAGE_FLIP_ASYNC or 0
    u64 user_data;                            // [in] echoed in the completion event (async only)
};

struct iegd_event {               // header of every record returned by read()
    u32 type;                     // IEGD_EVENT_FLIP_COMPLETE (1)
    u32 length;                   // total record size in bytes
};

struct iegd_flip_complete_event {
    struct iegd_event base;
    u32 pipe;                     // pipe the flip targeted
    u32 flags;                    // 0, or IEGD_FLIP_EVENT_INCOMPLETE if the flip did not latch
    u64 sequence;                 // per-pipe completed-flip counter (valid only without INCOMPLETE)
    u64 user_data;                // from iegd_page_flip.user_data
};
```

In `iegd_display_info`, `height` is the scanout height aligned up to the tile
super-row (use it for buffer sizing), and `actual_height` is the unaligned
panel height (use it for viewport and aspect-ratio computation).

#### Display selection (`display_name`)

`iegd_alloc_gpuvm`, `iegd_page_flip`, and `iegd_page_flip_wait` carry a
`char display_name[IEGD_DISPLAY_NAME_LEN]` (16 bytes; the driver forces NUL
termination). `IEGD_IOCTL_GET_DISPLAY_LIST` returns up to `IEGD_MAX_DISPLAYS`
(4) entries in `iegd_display_list.displays[]`, ordered by DDI port index. Each
entry carries `display_index` (the DDI port) and a canonical `display_name` of
the form `HDMI-<port>` or `DP-<port>`; DP Alt-mode over USB-C outputs are also
reported as `DP-<port>`. Names are matched case-insensitively against
initialized outputs only: an empty name selects the first initialized display
(lowest port), and an unmatched name returns `-EINVAL`. For
`IEGD_IOCTL_WAIT_PAGE_FLIP`, a non-empty `display_name` overrides `pipe`; an
empty name uses `pipe` directly.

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

Ports 0–4 and pipes 0–3 are valid. `IEGD_MAX_PORT = 4`, `IEGD_MAX_PIPE = 3`. The cap is global:
each platform's `num_ddi_ports` is the real limit (PTL/WCL 4, TGL 3, or 5 with `IEGD_ENABLE_TGL_DKL`),
and the teardown paths bound their port loops by it, so PTL/WCL never touch port 4.
WCL implements only pipes 0–2; the driver bounds-checks against
`IEGD_MAX_PIPE` only, so integrators must not configure pipe 3 on WCL.
With `IEGD_ENABLE_TGL_DKL` disabled, TGL implements only ports 0–2 (combo DDI-A–C): ports 3 and 4 pass the
`IEGD_MAX_PORT` check but `display_hw_init()` then fails with `-EINVAL`, so the
output is skipped (or, in legacy mode, the driver loads without a display).
With `IEGD_ENABLE_TGL_DKL` (default on; run on one board, DDI 4 only) ports 3
and 4 are driven through the Dekel (DKL) PHY. This is not Type-C support. It covers only a
DDI wired as a fixed connection to a plain DisplayPort connector (a
"legacy"/dedicated-external port in VBT terms): DisplayPort only (HDMI is
rejected with `-EOPNOTSUPP`), no hot-plug mode switching, no DP-alt or
Thunderbolt-alt, no USB and no lane reversal. The driver asks PCODE to block TC-cold
(`TGL_PCODE_TCCOLD`, the same mailbox request i915 uses) while it holds a Dekel
PHY, so it does not depend on firmware having done so. If the PHY still reads
all-ones the bring-up fails with `-EIO` instead of touching the Dekel registers. Only ports 3 and 4 are reachable because `IEGD_MAX_PORT` is 4.
Without the option the TGL backend drives only the combo-PHY ports. The combo PHY is
optional too (`IEGD_ENABLE_TGL_COMBO`); a Tiger Lake build needs at least one of the two,
and the Dekel PHY requires DisplayPort. Nothing rejects
`IEGD_PROTO_DP_USBC` on TGL (it is driven as DP on the combo port), so
configure TGL outputs as HDMI or DP.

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

Each backing buffer (`struct iegd_buffer_object`) owns one `oal_sg_table_t`
(`hal/buffer.c`); GPU virtual-address binding (GGTT/PPGTT/DPT) programs page
tables by walking the mapped table via `oal_sg_table_for_each_dma_segment()` rather than iterating
a raw scatterlist. If the target platform has no IOMMU, DMA addresses are
often physical addresses, but these calls are still not just casts:
non-coherent systems may require cache maintenance and sync operations in
map/unmap paths. If an IOMMU is present, these functions must also program
address translation.

The PPGTT page-table hierarchy (PML4, page directories, page tables, and the
scratch page) is mapped bidirectionally (`DMA_BIDIRECTIONAL`): the Gen12 page
walker writes access/dirty bits back into the tables, so the device needs write
access to them. A port that enforces per-direction IOMMU permissions must grant
device write on these mappings, otherwise the walk faults. The one exception is
the PTL/WCL PML5 root page (`hal/ppgtt_ptl.c`), which is mapped
`DMA_TO_DEVICE`; the device only reads it.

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
| `oal_wake_up(wq)` | `wake_up(wq)` |
| `oal_wake_up_all(wq)` | `wake_up_all(wq)` |
| `oal_wait_event_interruptible(wq, cond)` | `wait_event_interruptible(...)` |
| `oal_wait_event_timeout(wq, cond, timeout)` | `wait_event_timeout(...)` |
| `oal_wait_event_interruptible_timeout(wq, cond, timeout)` | `wait_event_interruptible_timeout(...)` |
| `oal_msecs_to_jiffies(ms)` | `msecs_to_jiffies(ms)` |

#### Poll (IAL only)
| OAL symbol | Linux equivalent |
|---|---|
| `oal_poll_t` | `__poll_t` |
| `oal_poll_wait(file, wq, table)` | `poll_wait(...)` |

> **RTOS note:** Wait queues are used in the page-flip completion path
> (`IEGD_IOCTL_WAIT_PAGE_FLIP` and the async-flip worker), the per-file event
> queue (`read()`/`poll()`), GuC CT response waiting, hardware-fence waits
> (`WAIT_SEQNO` and EXEC in-fence CPU waits), and exec-queue teardown draining
> at device removal. On an RTOS, these should map to the native blocking wait
> primitive (semaphore, event flag, condvar, etc.) with a timeout.
> `oal_poll_t`/`oal_poll_wait` are used only by the Linux IAL and are replaced
> along with it.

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

The driver uses firmware loading for GuC microcode (render-enabled devices only; see
[Section 7](#7-guc-firmware)) and for the optional `monitor.conf` (when
`IEGD_ENABLE_EDID=1`; see Section 13.5). A display-only build with EDID
disabled makes no firmware requests.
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

It also queues one async page-flip work item per pipe
(`iegd_device.async_flip[pipe].work`), each of which can sleep up to ~50 ms
waiting for vblank. The RTOS implementation must let at least one such item per
pipe run concurrently and must not block the GuC G2H worker or
`flip[pipe].put_work` behind them; a single-task implementation would serialise
multi-display async flips and could delay G2H draining by up to 50 ms per flip.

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

Custom `iegd_idr_*` is used for GPUVM handles and global handle storage;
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

Reference counting is used for GPUVM lifetimes. The `release_fn` callback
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
support for delayed execution. `oal_schedule_work` also runs asynchronous
exec-queue teardown (`iegd_exec_queue.destroy_work`), which can block for
seconds on GuC CT round-trips, so the worker that backs it must tolerate
long-running items.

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
ranges. It is used by the GGTT and, on render-enabled devices, by each PPGTT to carve
out sub-ranges.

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
- GuC firmware binary (render-enabled devices only)
- GuC ADS (Additional Data Structure) (render-enabled devices only)
- GuC CT (Command Transport) ring buffers (render-enabled devices only)
- Display framebuffers (scanout)

The GGTT is initialised during probe in all builds.

The GGTT is a flat array of 64-bit PTEs stored in MMIO space (BAR 0,
upper half). In the current implementation, GGTT size is derived from the
fixed driver-defined bounds (`IEGD_GGTT_TOP - WOPCM_SIZE`) and allocations are
managed through a VAM instance.

The PTE format is per platform (`platform_desc->ggtt_ops->encode`, also used
for DPT entries):

- PTL/WCL (`ggtt_ptl.c`): page address, present bit, and a PAT index in bits
  52, 53, 62, and 63 (WB=2, WC=3, compressed=9, compressed+WC=12).
- TGL (`ggtt_tgl.c`): page address and present bit only; cache and compression
  requests are ignored.

GGTT TLB invalidation (`ggtt_invalidate_tlb()`) runs only when a PTE has
changed since the last flush. It holds `ggtt.invalidate_lock` and main-GT
forcewake around `ggtt_ops->invalidate_tlb`, so it may sleep and must not be
called from atomic context:

- PTL/WCL (Xe2): the descriptor pair (`GUC_GGTT_TLB_INV_DESC1` then
  `...DESC0`), polling for completion for up to ~100 µs.
- TGL (Gen12): a write to `GUC_TLB_INV_CR`; there is no completion bit and no
  GuC is required.

If forcewake or the backend fails, the flush stays pending and the error (for
example `-ETIMEDOUT`) is returned; the caller must not use the new mapping. The
flush runs before first scanout and each page flip, after binding a DPT (a
failure is returned by the tiled `IEGD_ALLOC_SCANOUT` allocation, e.g.
`-ETIMEDOUT`), when an exec queue is first registered with the GuC, and unconditionally during
GT-reset recovery. It applies in all builds, including display-only builds and
TGL.

### 5.4 PPGTT — Per-Process Graphics Translation Table

On render-enabled devices, each open file has its own file-private PPGTT
(`iegd_priv->render->ppgtt`). This provides address-space isolation between
applications. Display-only builds create no PPGTT: GPUVMs have no GPU virtual
address (`gpu_addr` = 0), and scanout buffers reach the display engine only
through the GGTT (or a DPT for tiled surfaces). TGL has a PPGTT when rendering
is enabled.

The PPGTT covers a 48-bit address space on every platform and is built on a
4-level PML4 page table (matching x86-64 conventions for Xe hardware). What the
hardware is handed as the root differs per platform through
`struct iegd_ppgtt_ops` (`hal/ppgtt_platform.h`):

- PTL/WCL (`ppgtt_ptl.c`): the walk has five levels. A one-page PML5 root sits
  above the PML4 and its first entry holds the PML4 DMA address; the context
  image carries a PTE-encoded descriptor for the root page (present, writable,
  PAT index) in the PDP0 slots.
- TGL (`ppgtt_tgl.c`): the walk has four levels and there is no root page. The
  context image PDP0 slots carry the raw, page-aligned PML4 DMA address with no
  flag bits.

Handing the hardware the wrong form for the platform produces a GuC CAT
(catastrophic) error and the queue is banned. Allocations are tracked through
a per-context VAM instance that allocates top-down; a guard page is reserved
at 2^47 so no allocation straddles the sign-bit boundary. Display scanout
reaches the display engine differently on each platform: on PTL/WCL, tiled
scanout buffers are remapped through a DPT, while on TGL (no flat-CCS, no DPT)
X-tiled and Tile-Y scanout buffers are bound 1:1 into the GGTT.

When `IEGD_IOCTL_ALLOC_GPUVM` is called on a render-enabled device, the driver:
1. Allocates physical pages
2. Reserves a PPGTT VA range at the requested alignment (skipped with `IEGD_ALLOC_NO_VA`)
3. Writes page-table entries immediately only for `IEGD_ALLOC_BIND` or
   `IEGD_ALLOC_SCANOUT`; otherwise each `EXEC_BATCHBUFFER` binds the GPUVM for
   the job's lifetime
4. Returns the VA as `gpu_addr` (0 when no VA was reserved)

`IEGD_IOCTL_BIND_GPUVM` lets userspace place a GPUVM at an exact VA with an
explicit PAT index (see Section 3.3).

### 5.5 GPUVMs

A GPUVM is represented by two objects:
- `struct iegd_gpuvm` — the per-context, handle-visible wrapper that owns the
  handle lifetime. On render-enabled devices its `render` pointer
  (`struct iegd_render_gpuvm`, `hal/render_buffer.h`) holds the PPGTT VA node,
  bind refcount, and pin state; without render it is never allocated.
- `struct iegd_buffer_object` — the backing storage it points to, which owns:
  - A DMA-mapped segment table (`oal_sg_table_t`) built from the physical pages
  - The GGTT mapping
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

Per-file handles are published to the custom IDR only after the GPUVM
is fully initialized. Handle creation gives the object one reference owned by
the handle and one caller-owned setup reference. `ALLOC_GPUVM` and `IMPORT_GPUVM`
retain that setup reference while completing post-creation work such as
reading the GPU virtual address, binding a scanout buffer, or registering a
global handle. They drop it on every success and error path after that work is
complete. A concurrent `CLOSE_GPUVM` may remove the handle and drop the
handle-owned reference, but cannot free the object while the setup reference
is held. An RTOS port must preserve this publication ordering and reference
ownership; the IDR mutex protects handle-table updates but does not replace
GPUVM reference counting.

### 5.6 Safety Considerations

- **PPGTT isolation:** Each context maps only its own buffers. Submission
  validates that all batch buffer handles appear in the provided `gpuvm_handles`
  list, preventing a process from executing commands in another process's
  address space. (Render-enabled devices; display-only configurations have no GPU execution path.)
- **Seqno-page integrity:** Per-queue seqno pages are written only by the
  driver's fence-signal path. A writable `mmap` of one fails with `-EACCES`, and
  binding one into any PPGTT (ALLOC/IMPORT/EXEC/BIND) is refused, so a client
  cannot forge completion values. Consumers must import a seqno page with
  `IEGD_BIND_NO_VA`.
- **No dynamic GGTT growth:** The GGTT size is fixed at probe time.
- **Page-aligned allocations:** All GPU allocations are at minimum
  `PAGE_SIZE`-aligned (typically 4 KiB on x86 Linux builds). Alignment
  requirements for command ring buffers are larger.

---

## 6. Command Submission (Batch Buffers)

> **Render-enabled builds:** Sections 6 and 7 apply when
> `IEGD_ENABLE_RENDER=1` on a render-capable platform, including TGL.
> With render compiled out, there are no exec queues,
> LRCs, hangcheck, GT reset, or recovery paths; MOCS is not programmed; and GuC
> firmware is never requested, WOPCM is not partitioned, and the GuC is not
> booted. PAT is still programmed in all builds (on PTL/WCL, GGTT/DPT scanout
> PTEs encode PAT indices; TGL PTEs carry no PAT index).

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

Destruction (`IEGD_IOCTL_EXEC_QUEUE_DESTROY`) is asynchronous. The ioctl marks
the queue banned, decrements the per-context queue count, queues
`destroy_work` on the system workqueue, and returns 0 (or `-ENODEV` once device
removal has started). The worker performs steps 1–5 under the queue's
`submit_lock`; steps 6–7 run when the last queue reference is dropped:
1. Sets minimum preemption timeout to 1 µs to force the context off the engine
2. Sends `XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET` (DISABLE) via CT and waits for
   the ACK (this is an early ACK — the context is not yet fully quiesced)
3. Waits for the async `SCHED_CONTEXT_MODE_DONE` G2H notification for that DISABLE (up to
   2 s; the DONE an enable gets has runnable state 1 and is ignored, as in xe's
   `handle_sched_done()`);
   DEREGISTER must not be sent until this event arrives
4. Sends `XE_GUC_ACTION_DEREGISTER_CONTEXT` via CT
5. Waits ~10 ms before releasing the GuC context ID, allowing GuC to finish
  asynchronous DEREGISTER processing after the ACK
6. Frees the context ID and GuC context bookkeeping
7. Releases the LRC buffer

Once step 3 confirms the context is off the GPU, any job on the queue that has
not completed (a hung job, or one preempted at the 1 µs timeout and never to be
resumed) has its fence cancelled with `-ECANCELED`, so its cleanup runs and it
releases the queue, file and GPUVM references it holds. Hangcheck does not watch
a banned queue, so without this the job would keep those references, and the
memory behind them, until the module is reloaded. If the disable times out, a GT
reset is requested instead and the recovery path cancels the fences of banned
queues once the GPU is idle; a GuC context-reset notification for a banned queue
cancels them too. Closing a file whose queue still has a job in flight disables
the context the same way, synchronously in `release()`: each such queue can take
up to 640 ms plus 2 s, so a client that exits with many stuck queues is slow to
exit. The windows this does not close are listed in Section 15.7.

The `exec_queue_id` stays reserved (banned) in the per-file IDR until that
final release, so it is not reused while jobs from the old queue are still in
flight; userspace must not expect an immediate DESTROY + CREATE to return the
same ID. Concurrent teardowns serialise the single-slot SCHED_DONE wait on
`ct.sched_done_lock`. On close, `file_priv_close()` destroys any queues that
remain.

> **RTOS note:** Step 3 requires the CT G2H dispatch loop to remain active
> during destroy. Keep both the `guc_id` and the LRC alive through step 5:
> the delay prevents context-ID reuse from racing with GuC's asynchronous
> DEREGISTER processing. If the target platform can surface a
> `DEREGISTER_CONTEXT_DONE`-style event, wait on that instead of using a
> fixed sleep.

### 6.2 LRC — Logical Ring Context

The LRC is a GPU buffer holding the ring buffer and the hardware context save
area. The driver initialises the ring buffer head/tail and programs the context
register state before first submission.

The register-state layout is per platform, behind `struct iegd_lrc_ops`
(`hal/lrc_platform.h`; `hal/lrc_ptl.c`, `hal/lrc_tgl.c`):
`reg_offsets` (the register-state offset table per engine class),
`context_size`, `engine_state_size`, and `mi_mode_value_slot`.
`hal/regs/cmn_lrc_layout.h` holds only the slot indices shared by every
platform. Context sizes (including the 4 KiB per-process HWSP page) are:

| Platform | Render | Blitter |
|---|---|---|
| PTL/WCL | 16 KiB | 8 KiB |
| TGL | 56 KiB | 8 KiB |

The GuC ADS golden-context area and `eng_state_size` fields are derived from
these ops. When the initial context image is built, `reset_stop_ring()`
(`hal/lrc.c`) clears the STOP_RING bit in the MI_MODE value slot (and sets only
its upper-half write-mask bit), so the engine starts running rather than
stopped. That slot is 0x71 on PTL/WCL (both engine classes) and 0x61 on TGL
render; the TGL blitter context has no MI_MODE slot, so nothing is cleared there.

### 6.3 Batch Buffer Submission

`IEGD_IOCTL_EXEC_BATCHBUFFER` flow:

```
Userspace provides:
  - exec_queue_id
  - gpuvm_handles[]  — list of all GPUVMs to bind
  - batch_handles[] — subset that are batch buffers

Driver:
1. Validates handle arrays at IOCTL boundary (zero-handle checks, duplicate
  `gpuvm_handles` rejection, batch-membership check)
2. If `num_fences > 0`, blocks the submitting thread (no locks held) until each
  producer seqno page reaches `seqno_value` (200 ms per fence; a timeout fails
  the ioctl with `-ETIME` and stops the wait, unless
  `IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT` is set, in which case it is logged and the
  submission proceeds; an unknown producer handle, meaning its seqno page was
  freed, is skipped; a destroyed producer queue whose seqno page is still held by
  an open handle or an import is not skipped, so the wait runs against that
  page's last value and can reach the timeout; a handle that is not a seqno page
  returns `-EINVAL`; a ban of the producer is not reported: cancelling its
  pending jobs advances the exported seqno page, so the wait can complete
  successfully even though the producer's work failed)
3. Looks up each GPUVM handle (an unknown handle returns `-ENOENT`) and rejects a
  GPUVM without a PPGTT VA, such as an unbound `IEGD_ALLOC_NO_VA` or
  `IEGD_BIND_NO_VA` GPUVM, with `-EINVAL`. This follows the in-fence wait, so
  such a request can block for up to 200 ms per fence before it fails
4. Constructs a MI_BATCH_BUFFER_START chain in the ring
5. On first submit for a queue, sends `XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET`
  (ENABLE) via CT
6. Kicks execution with `XE_GUC_ACTION_SCHED_CONTEXT` via CT
7. Returns seqno (rolling `u32`; wraps on overflow, with value 0 reserved)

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
`IEGD_IOCTL_WAIT_PAGE_FLIP` or async flip events.
For `timeout_ns > 0`, the kernel updates `timeout_ns` on return with the
remaining timeout (or `0` on timeout). On timeout — including a poll where
the seqno has not yet passed — `WAIT_SEQNO` returns `-ETIME`. Note that
`WAIT_PAGE_FLIP` uses `-ETIMEDOUT` instead; userspace must handle both. An
`EXEC_BATCHBUFFER` in-fence timeout also returns `-ETIME`.

Each queue also exposes a 4 KiB seqno page (see `iegd_exec_queue_create`). The
fence-signal path (irq_work context, under the engine fence-IRQ lock) writes
the last completed seqno into its first `u32`, so userspace can check
completion with `(s32)(*page - seqno) >= 0` without a syscall, and another
process can pass the page's global handle as an EXEC in-fence.

The driver also runs per-exec-queue hangcheck monitoring and recovery.
A confirmed hang always triggers a GT reset — per-queue SCHED_DISABLE alone
does not reset the hardware engine, so GT reset is unconditional. Recovery
attempts to preserve unaffected queues by replaying in-flight work after
the reset; only repeated reset failures escalate to a permanently wedged device.

> **RTOS note:** `GDRST` (`GRDOM_FULL`) clears the PAT and MOCS register banks
> on the main GT. Any custom reset path must re-invoke `pat_init()` and
> `mocs_init()` (both in `hal/`) before re-enabling engines or GuC/CT traffic;
> skipping this leaves the hardware in an undefined caching state. On TGL,
> `mocs_init()` also restores the LNCFCMOCS L3 bank, which the reset clears as
> well.

---

## 7. GuC Firmware

### 7.1 Role of the GuC

The GuC (Graphics Micro Controller) is an embedded Arm-based processor on the
GPU die. IEGD uses it for:
- **Command scheduling:** All execution queue creation, destruction, and
  batch buffer submission goes through the GuC via the CT protocol.
- **Context save/restore:** GuC manages preemption and context switching.

SLPC (System-Level Power Controller) is enabled for GuC-managed dynamic
frequency/power behavior. The frequency caps used to bound it are read per
platform through `gt_pm_ops` (`get_freq_caps()` in `hal/guc_pc_ptl.c` and
`hal/guc_pc_tgl.c`; see `hal/guc_pc_platform.h`):

- PTL/WCL: RP0 and RPn from `MTL_RP_STATE_CAP`, RPe from
  `MTL_GT_RPE_FREQUENCY`, RPa from `MTL_GT_RPA_FREQUENCY`. The actual frequency
  comes from `MTL_MIRROR_TARGET_WP1`.
- TGL: RP0 and RPn from `GEN6_RP_STATE_CAP`, RPe from `GEN10_FREQ_INFO_REC`. RPa
  is reported as 0 (no verified pcode-approved source). `GEN12_RPSTAT1` is the
  actual-frequency source, not a cap.

After SLPC starts, the policy min/max are clamped down to the fused RP0.

### 7.2 Firmware Loading Sequence

```
1. Compute WOPCM layout (wopcm.c)
   — Determines GuC base and size within WOPCM
   — Programs DMA_GUC_WOPCM_OFFSET and GUC_WOPCM_SIZE registers

2. Load firmware binary (guc.c: iegd_guc_init)
  — Requests firmware blob via OAL `oal_request_firmware()`
   — Parses CSS header: extracts ucode_size, rsa_size, version
  — Allocates GGTT-mapped buffer (`dev->guc.fw.buf`)
   — Copies firmware image into GGTT buffer

3. Initialise ADS (`guc.c`, structures in `guc_ads.h`)
   — Allocates ADS buffer in GGTT, sizing the golden-context area from
     `lrc_ops->context_size()` for the render and blitter classes
   — Fills in engine instance data, register save/restore lists, and
     per-class `eng_state_size` from `lrc_ops->engine_state_size()`

4. Boot GuC (guc.c)
   — Writes SOFT_SCRATCH CTL parameters
   — Programs the GuC shim's uncached MOCS index from
     `guc_fw_info->ops->mocs_index()` (3 on TGL, 2 on PTL/WCL)
   — Triggers DMA transfer to WOPCM
   — Polls GUC_STATUS for GUC_LOAD_STATUS_READY (0xF0)

5. Enable CT (guc_ct.c: iegd_ct_enable)
   — Allocates shared CT buffer (H2G + G2H rings) in GGTT
   — Sends CONTROL_CTB H2G/G2H enable messages
```

### 7.3 Firmware Version and Binary

Render-enabled builds load GuC firmware from the filesystem path selected by
the platform descriptor: TGL uses `iegd/tgl_guc_70.bin`, while PTL/WCL use
`iegd/ptl_guc_70.bin`. Install the matching binary under the kernel firmware
search path. The CSS header within the binary provides the version triple
(`major.minor.patch`). A platform whose descriptor has no `guc_fw_info`
firmware mapping fails GuC init with `-ENODEV`. A build with
`IEGD_ENABLE_RENDER=0` does not request GuC firmware.

### 7.4 Avionics Qualification Considerations

The GuC firmware binary is a **third-party binary** (Intel-signed, closed
source). For avionics programs, its classification and certification treatment
should be determined by the system integrator and certification authority in
accordance with AMC 20-152A and project-specific compliance plans.
Refer to Intel *Microcode for Avionics Position Paper* (**#766212**), where
available through Intel documentation channels.

A display-only build (`IEGD_ENABLE_RENDER=0`) has no GuC firmware dependency,
which removes this third-party binary from that configuration's certification
scope. Render-enabled TGL builds require the TGL GuC binary and include it in
the firmware qualification scope.

---

## 8. Display Subsystem

### 8.1 Overview

The display stack handles bringing up a display output from power-on to
active scanout:

```
display/power.c   — power-well dispatcher → power_ptl.c (PW_1, PW_2/PW_A–D, DBUF S0–S3) / power_tgl.c (PW1–PW5, DDI IO, DBUF S0)
display/phy.c     — PHY dispatcher → phy_ptl.c (C10/C20 via CX0) / phy_tgl.c → combo_tgl.c (Gen12 combo PHY, DPLL0/1) / dkl_tgl.c (Dekel PHY)
display/output.c  — output dispatcher → output_ptl.c / output_tgl.c (CDCLK, TRANS_DDI_FUNC_CTL, DDI buffer, pipe misc/runtime, tiling)
display/dp.c      — DisplayPort link training (AUX channel, DPCD negotiation, retry/fallback)
display/dp_ptl.c, dp_tgl.c — per-platform DP AUX backends (register layout, timing, AUX power)
display/hdmi.c    — HDMI-specific link setup and mode programming
display/edid.c    — EDID base + CEA extension parse (modes/capabilities), including I2C-over-AUX for DP
display/info.c    — static monitor.conf mode parser (fallback when the EDID read fails)
display/init.c    — top-level initialisation sequencer
display/pipe.c    — pipe and plane register programming
display/fb.c      — framebuffer allocation and scanout programming
```

### 8.2 Initialisation Sequence

Display hardware is initialised once by `device_init()` during PCI probe.
After a single `display_gop_teardown_all()` sweep quiesces any outputs left
active by firmware, `device_init()` calls `display_power_init()`
(`display_power_ops->init`): on TGL this disables display DC states and DPMG
clock gating, enables the PCH reset handshake, programs the PCH RAWCLK, runs
Combo PHY compensation (`phy_pre_init`), verifies PG0, and enables PW1 and DBUF
slice 0 (a failure fails probe). On PTL/WCL (`power_init_xe3`) it requests PW_1
in `PWR_WELL_CTL2` and waits for its state bit (`-ETIMEDOUT` fails probe), then
waits for PG1 fuse distribution (`PTL_FUSE_STATUS` bit 26; a timeout only logs a
warning); this matters on boards where firmware never initialised display and
DBUF registers ignore writes until PW_1 is up. `display_hw_init()`
then runs once per configured output: once for the legacy single-display
parameters, or once per `displayN` entry (see Section 8.3). Display
configuration is not reconfigurable by userspace at runtime. For each output:

```
1. Validate the output's port, pipe, and protocol (bounds check against IEGD_MAX_PORT/PIPE)
2. Power on DBUF and the wells for the output's port/pipe (display_power → platform backend)
   — PTL/WCL: shared PW_2/PW_A/PW_B wells plus the pipe's own well; all four DBUF
     slices S0–S3 must latch their power request (`-ENODEV` otherwise) and report
     powered (`-ETIMEDOUT` otherwise), because the plane buffer allocator
     partitions the full `dbuf_size_blocks`
   — TGL (`prepare_ddi`): PW1 and PW2, DC states disabled, nested PW3–PW5 up to the
     pipe's well; the port's DDI IO well (ports 0–2 only) is enabled later, after
     the PHY is initialised (step 7)
3. DP/DP_USBC: tear down any DP session left on the pipe; on TGL (`aux_before_ddi_io`)
   then request AUX power, before the EDID probe and while DDI IO is still off
4. Select and validate the mode; this yields the pixel clock used by the next steps
   — If `width` or `height` is zero, read EDID (display_edid), including CEA extension block when
     present and I2C-over-AUX EDID reads for DP links; if the EDID read fails, consult monitor.conf
     (display_info)
   — Otherwise, or if neither supplies a mode (1920x1080 fallback), look the mode up from the
     configured `width`, `height`, and `refresh` values, with refresh fallback
5. DP/DP_USBC: choose the initial PHY lane count and link rate (HBR with 4 lanes; HBR2 is
   pre-selected for high-bandwidth modes on C10 ports only)
6. Configure CDCLK (configure_cdclk): PTL/WCL raise CDCLK to cover the highest active
   pixel clock; TGL keeps the BIOS value and fails the output if it is below half the
   pixel clock
7. Program PHY (display_phy)
   — TGL ports A/B/C: Gen12 combo PHY; PLL from DPLL0/DPLL1, reusing a matching BIOS PLL
     (RBR/HBR/HBR2 for DP)
   — PTL port A: C10 PHY (RBR/HBR/HBR2 for DP)
   — PTL ports B/TC1/TC2: C20 PHY (HBR only for DP)
   — WCL ports A/B: C10 PHY (RBR/HBR/HBR2 for DP)
   — WCL ports TC1/TC2: C20 PHY (HBR only for DP)
   — TGL: then enable the port's DDI IO power (`enable_ddi`)
8. Program pipe/transcoder registers (display_pipe)
9. Enable the transcoder clock and TRANS_DDI_FUNC_CTL; DP/DP_USBC: prepare the initial
   link training state; enable the DDI buffer
10. DP/DP_USBC: run link training (display_dp — AUX channel handshake with retry/fallback;
    each training pattern is written together with its lane settings in one AUX
    transaction) and enable steady DP transport. If the trained link cannot carry the
    mode's pixel clock, the mode is rejected with `-ENOSPC`
11. Program pipe runtime controls and pipe misc, disable the legacy VGA output, rewrite
    TRANS_DDI_FUNC_CTL, enable the transcoder, and wait for the pipe to run (`-ETIMEDOUT`
    if it does not); DP/DP_USBC then waits for the sink to report stream sync
12. Initialise scanout geometry and layout (display_fb); defaults are Tile-Y on TGL
  and Tile-4 on PTL/WCL unless `fb_tiling` selects another supported mode
13. Keep the plane disabled until the first userspace page flip enables scanout
14. Program display pipe interrupts (interrupt_display_postinstall); vblank stays masked
    until a page flip is queued (irq_enable_pipe_vblank). On PTL/WCL GEN11_DISPLAY_INT_CTL
    is enabled here; on TGL it stays disabled until the first flip unmasks vblank
```

Outputs share CDCLK and DBUF. On PTL/WCL, CDCLK is programmed for the highest
pixel clock among the outputs brought up so far and is only raised, never
lowered, until full display cleanup; the maximum is held in file-scope state in
`hal/display/output_ptl.c`. On TGL, CDCLK is never reprogrammed, and power-well
ownership is held in file-scope state in `hal/display/power_tgl.c`. A single
device instance is therefore assumed. When a primary plane is first enabled,
the platform's DBUF (`dbuf_size_blocks`: 2048 blocks on PTL/WCL, 1024 on TGL)
is divided evenly across active pipes. Shared power wells and DBUF stay powered
while any other output remains initialized, so a later output's bring-up failure
does not disturb outputs already running; `display_hw_cleanup()` releases them after all ports are down,
and `device_deinit()` then calls `display_power_fini()` to release the
platform's init-time requests (PW1/DBUF on TGL, PW_1 on PTL/WCL).

If bring-up fails, the output's AUX power request is released. Teardown mirrors
the enable order: where DDI IO power follows PHY init (TGL) it is released before
the PHY is disabled; otherwise the PHY is disabled first, because releasing the
shared PW2 removes power from the CX0 PHY.

### 8.3 Module Parameters

Display configuration is set only at module load time. These parameters are
read-only after load; an RTOS port must provide equivalent fixed configuration
(either the legacy single-display values or up to four `displayN` strings)
before calling `device_init()`:

| Parameter | Default | Description |
|---|---|---|
| `width` | 0 | Horizontal resolution; `0` = auto-detect native resolution from EDID (falls back to `1920` if neither EDID nor `monitor.conf` supplies a mode, or if EDID support is compiled out) |
| `height` | 0 | Vertical resolution; `0` = auto-detect native resolution from EDID (falls back to `1080` under the same conditions) |
| `port` | 1 | DDI port (0–3 on PTL/WCL, 0–2 on TGL) |
| `pipe` | 0 | Display pipe (0–3; 0–2 on WCL) |
| `proto` | Build default | Protocol (0=HDMI, 1=DP, 2=DP USB-C); default is HDMI when enabled, otherwise DP |
| `fb_tiling` | Auto (per-platform) | Framebuffer tiling mode: 0=linear, 1=xtile, 2=tile4 (PTL/WCL), 3=tile-y (TGL). Auto selects Tile-4 on PTL/WCL and Tile-Y on TGL |
| `refresh` | 60 | Preferred refresh for mode selection (30/60 where available) |
| `display0`..`display3` | unset | Per-output configuration `NAME,PIPE,WIDTH,HEIGHT,REFRESH`. `NAME` is `HDMI-<port>`, `DP-<port>`, or `DP_USBC-<port>` (port 0–3; 0–2 on TGL) and selects port and protocol; `WIDTH`/`HEIGHT` of `0` select the EDID mode; `REFRESH` must be 30 or 60. Example: `display0=HDMI-0,0,1920,1200,60 display1=DP_USBC-1,1,3840,2160,60` |

If any `displayN` is set, the legacy `width`, `height`, `port`, `pipe`,
`proto`, and `refresh` parameters are ignored (`fb_tiling` still applies to all
outputs). In `displayN` mode, a malformed entry, an unsupported or
build-disabled protocol, an out-of-range port or pipe, a refresh other than
30/60, trailing fields, or a port or pipe used by more than one entry causes
`device_init()`, and therefore PCI probe, to fail. Valid entries are brought up
in `display0`..`display3` order; an individual output that fails bring-up is
logged and skipped, but probe fails if none initialize. Note that USB-C outputs
are configured as `DP_USBC-<port>` but reported by `GET_DISPLAY_LIST` as
`DP-<port>`.

In legacy single-display mode, out-of-range values do not prevent the module
from loading: a `proto` above `IEGD_PROTO_MAX` or disabled in the build is
replaced by the build default, a `refresh` other than 30 or 60 is reset to 60,
and an `fb_tiling` unsupported by the selected platform (including values
above 3) falls back to that platform's default tiling. An out-of-range `port`
or `pipe`, or a `width`/`height` with no supported mode, makes display
initialisation fail; the driver logs the error and continues loading without an
active display.

`hal/device.c` reads the `iegd_display0`..`iegd_display3` strings and calls
`iegd_parse_display_param()`, both declared in `ial/iegd.h` and implemented in
`ial/iegd_params.c` using Linux string helpers. An RTOS IAL replacement must
provide these symbols (or equivalent fixed configuration) and should validate
its configuration the same way, or reject invalid configuration at build time.

When `width` or `height` is zero, the EDID autodetect path allocates its
`struct iegd_edid_info` buffer with `oal_zalloc()` and releases it with
`oal_free()` on both success and failure. The RTOS OAL must support this
allocation in probe context. An allocation failure causes display
initialisation to fail with `-ENOMEM`; in legacy single-display mode the driver
logs the failure and continues loading without an active display, and in
`displayN` mode that output is skipped.

For HDMI mode selection, the driver attempts a 60 Hz mode first and falls back
to 30 Hz when needed (for example 3840x2160@30). Supported HDMI timings include
2560x1440@60 and 3840x2160@30 in addition to other supported modes.

For DP mode selection, the driver trains at the sink's maximum link rate
(HBR2 where the sink and PHY support it, as needed for higher bandwidth
timings such as 3840x2160@60) and may fall back to lower rates (HBR1, then
RBR) when training fails and the mode bandwidth allows. If the sink's own
maximum rate and lane count cannot carry the mode, the mode is rejected with
`-ENOSPC` rather than enabling an over-capacity stream.

On TGL, combo-PHY DP supports RBR, HBR, and HBR2 (1, 2, or 4 lanes) and HDMI
requires four lanes. The PHY is first programmed at HBR (HBR2 is not
pre-selected, because that applies only to C10 ports) and reprogrammed if link
negotiation selects a different rate. Mode bandwidth is also bounded by the
BIOS-programmed CDCLK (Section 8.2).

### 8.4 Page Flip

`IEGD_IOCTL_PAGE_FLIP` flips to an explicit scanout GPUVM handle (allocated via
`IEGD_ALLOC_SCANOUT`) on the next vblank; if a flip is already pending on the
target pipe it returns `-EBUSY`. With `flags == 0` the flip is armed
synchronously under `display_lock` and confirmed via
`IEGD_IOCTL_WAIT_PAGE_FLIP`, which supports two modes: `flags == 0` blocks
until completion with a bounded ~50 ms timeout (`-ETIMEDOUT` on timeout), while
`IEGD_PAGE_FLIP_QUERY` returns immediately with the current completed sequence.
The implementation uses a per-pipe waitqueue and spinlock
(`iegd_device.irq.flip[pipe]`).

With `IEGD_PAGE_FLIP_ASYNC` (accepted only when `IEGD_ENABLE_OPENGL_FEATURES=1`),
the ioctl validates the flip, claims the target pipe's slot
(`iegd_device.async_flip[pipe]`), preallocates a completion event, queues the
pipe's work item on the high-priority workqueue, and returns. The worker arms
the flip under `display_lock`, drops the lock, waits up to ~50 ms for vblank,
and then queues exactly one `IEGD_EVENT_FLIP_COMPLETE` record to the requesting
file, read with `read()`/`poll()`. The event carries
`IEGD_FLIP_EVENT_INCOMPLETE` if the flip did not latch (pipe busy, timeout,
close, device removal, or a failed GGTT TLB flush). Each pipe has its own slot, so async flips to
different displays proceed concurrently; only the short register arm is
serialised. Errors:

- `-EBUSY` — the pipe's async slot is still in flight
- `-ENOSPC` — the per-file event-accounting budget is exhausted. The budget is
  4096 bytes, and each pending event is charged `sizeof(struct
  iegd_pending_event)` (the record plus a kernel list node, about 48 bytes on
  64-bit), so roughly 85 events can be pending per file
- `-ENOMEM` — the event preallocation failed
- `-ENODEV` — device removal has started

A flip, sync or async, first performs any pending GGTT TLB flush (Section 5.3),
which takes GT forcewake. If that flush fails (for example a forcewake or
invalidation timeout), a sync flip returns the error (e.g. `-ETIMEDOUT`) without
programming the plane, and an async flip delivers an
`IEGD_FLIP_EVENT_INCOMPLETE` event.

`read()` blocks until an event arrives (`-EAGAIN` with `O_NONBLOCK`) and
returns only whole records (`-EINVAL` if the buffer cannot hold one). Unread
events are discarded on close. Synchronous and asynchronous flips share one
plane-programming and buffer-rotation critical section
(`display_page_flip_locked()`), and page flip behaves the same in
render-enabled and display-only builds.

For userspace-managed scanout flow, applications query geometry with
`IEGD_IOCTL_GET_DISPLAY_LIST`, select the first initialized display by default
or an exact matching `display_name`, allocate one or more scanout GPUVMs, render
into those GPUVMs, then submit handle-based page flips.

Each flip is resolved to one display through `display_name`. Before the plane
is programmed, the driver rejects (`-EINVAL`) a GPUVM that is smaller than the
target's `stride * height` or whose stride/tiling differs from the target's
scanout layout, so a buffer allocated for one output can only be flipped to an
output with the same layout and no larger size.

Page-flip and scanout GPUVM allocation are restricted to the current scanout owner
(first opener). Ownership is released on close so a subsequent opener can claim
display control.

### 8.5 Hot-Plug

The driver does not enable hot-plug interrupts: on TGL the HPD, DE-port, and
PCH sources are masked and cleared at reset, and on PTL/WCL they are never
unmasked. No dynamic mode re-negotiation is performed. For avionics use,
hot-plug handling should be disabled or restricted to a supervised startup
sequence.

---

## 9. Interrupt Handling

### 9.1 Architecture

The driver uses a single MSI or MSI-X interrupt vector. `interrupt_install()`
is implemented in `hal/interrupt.c` (declared in `hal/hal.h`) and called by
`ial/iegd_pci.c` during PCI probe; it allocates the MSI vector and registers
the platform's top-level handler with `oal_request_irq()`. The handler, reset,
and postinstall sequences are selected per platform through
`struct iegd_interrupt_ops` (`hal/interrupt_platform.h`).

```
Platform ISR (platform_desc->interrupt_ops->handler)
  PTL/WCL irq_handler_ptl() (interrupt_ptl.c):
    ├─ Disable DG1_MSTR_TILE_INTR, read tile bits (none → re-arm, IRQ_NONE)
    └─ W1C-ack tile bits; read and W1C-ack GFX_MSTR_IRQ
  TGL interrupt_tgl_handler() (interrupt_tgl.c):
    └─ Disable GEN12_GFX_MSTR_INTR, read pending bits (none → re-arm, IRQ_NONE)
  Common dispatch:
    ├─ display_irq_handler() (interrupt.c), if display interrupt:
    │    ├─ Read and disable GEN11_DISPLAY_INT_CTL
    │    ├─ Per pending pipe: read and W1C-ack DE_PIPE IIR, then
    │    │    ├─ vblank: signal page-flip waitqueue; queue flip[pipe].put_work
    │    │    └─ FIFO underrun: log (masked on TGL)
    │    ├─ TGL: ack DE port/HPD/misc/PCH/audio IIRs (display_ack_sources)
    │    └─ Re-enable GEN11_DISPLAY_INT_CTL (TGL: only while a pipe has vblank unmasked)
    ├─ Render IRQ dispatch (render-enabled devices only, hal/gt_irq.c):
    │    GT user interrupt → engine completion; GuC → G2H worker
    └─ Re-arm the top-level gate (DG1_MSTR_TILE_INTR or GEN12_GFX_MSTR_INTR)
```

### 9.2 Key Functions

| Function | Description |
|---|---|
| `interrupt_init(dev)` | Zero-initialise IRQ state, set up pipe flip tracking |
| `interrupt_install(dev)` | Allocate MSI/MSI-X vector, `irq_reset()`, `oal_request_irq(interrupt_ops->handler)`, `irq_postinstall()` |
| `interrupt_uninstall(dev)` | `oal_free_irq()`, release MSI vector |
| `irq_reset(dev)` | `interrupt_ops->reset`: disable the master gate, `display_irq_reset()`, and `gt_guc_irq_reset()` |
| `irq_postinstall(dev)` | `interrupt_ops->postinstall`: render IRQ postinstall (render-enabled devices), then arm the master gate |
| `display_irq_handler(dev, master_ctl)` | Common display dispatch called from the platform ISR |
| `display_irq_reset(dev)` | Mask and clear pipe IMR/IER/IIR for powered pipes, plus `display_reset_sources` |
| `interrupt_display_postinstall(dev)` | Program IMR/IER for initialised pipes (FIFO underrun unmasked only with `display_report_underrun`); enable `GEN11_DISPLAY_INT_CTL` unless `display_gate_until_flip` (TGL) |
| `iegd_render_irq_dispatch(dev, master_ctl)` | GT engine user interrupts and GuC G2H notification (`hal/gt_irq.c`, render-enabled devices only) |
| `irq_enable_pipe_vblank(dev, pipe)` | W1C-flush the pipe IIR and unmask vblank; on TGL also enable `GEN11_DISPLAY_INT_CTL` |
| `irq_disable_pipe_vblank(dev, pipe)` | Mask vblank for a specific pipe |

### 9.3 RTOS Porting Notes

- The ISR (`oal_irq_handler_fn_t`) must be registered as a hard IRQ handler —
  no deferred processing inside the ISR beyond signalling.
- The page-flip completion path uses `oal_spin_lock_irqsave` inside the ISR
  to update `flip[pipe].completed_seq` and wake waiters — this requires the
  spinlock to be IRQ-safe on the target RTOS. The ISR then queues
  `flip[pipe].put_work` so the displaced buffer is freed in process context.
- (Render-enabled devices) GuC G2H processing is deferred via `oal_queue_highpri_system_work(&ct->g2h_worker)`.
  On an RTOS this should map to queueing work to a dedicated high-priority worker/task,
  not executing inline in the ISR.
- The shadow IMR registers (`de_pipe_imr[]`) must be kept consistent with the
  hardware IMR when interrupts are enabled/disabled.
- In display-only builds the ISR services only display interrupts, but
  `irq_reset()` still masks and clears GT/GuC sources. Keep this in an RTOS
  port: the top-level MSI gate is armed, and a stale unmasked GT/GuC source
  would never be acknowledged.
- `display_irq_reset()` consults `display_power_ops->pipe_powered` to skip
  unpowered pipes, so the platform descriptor must be set before
  `interrupt_install()`.
- On TGL (`display_gate_until_flip`), the ISR reopens `GEN11_DISPLAY_INT_CTL`
  only if a pipe's `de_pipe_imr[]` shadow has vblank unmasked, and
  `irq_enable_pipe_vblank()` reopens it from task context; shadow updates must
  be visible before that register write.

---

## 10. Threading and Concurrency Model

### 10.1 Mutexes (sleepable)

| Lock | Location | Protects |
|---|---|---|
| `iegd_device.scanout_owner_lock` | `ial/iegd.h` | First-opener scanout ownership (`scanout_owner`); taken before `display_lock`. Also held across the whole scanout teardown when the owner closes, so `open()` and the ownership checks for scanout `ALLOC_GPUVM` and `PAGE_FLIP` block for that time (Section 10.3) |
| `iegd_device.display_lock` | `ial/iegd.h` | Display-list queries, `display_name` target resolution, scanout GPUVM allocation, sync page-flip arm, async-flip slot state (`async_flip[pipe].pending`/`stopping`) and the async worker's register arm, `scanout_closing`, and scanout teardown. Not held across a vblank wait on the flip paths. Closing the scanout owner is the exception: it holds the lock across up to two 50 ms vblank waits per initialized pipe (Section 10.3), blocking other display operations, including flips from other file descriptors, for that time |
| `iegd_device.fw_lock` | `ial/iegd.h` | Per-GT forcewake reference counts (nested get/put); now also taken on display paths (GGTT TLB flush) in all builds |
| `iegd_ggtt.invalidate_lock` | `hal/ggtt.h` | GGTT TLB-invalidation pending check through hardware completion; taken inside `display_lock` (page flip) and `submit_lock` (first-submit registration), and takes `fw_lock` inside |
| `iegd_device.ct.ct_lock` | `ial/iegd.h` | GuC CT H2G ring writes and G2H fence lookup (render-enabled devices) |
| `iegd_device.ct.sched_done_lock` | `ial/iegd.h` | Single-slot SCHED_CONTEXT_MODE_DONE wait across concurrent exec-queue teardown workers (render-enabled devices) |
| `iegd_device.guc.submission_state.guc_id_lock` | `ial/iegd.h` | GuC context ID allocation (IDA/bitmap) (render-enabled devices) |
| `iegd_device.exec_queue_destroy_lock` | `ial/iegd.h` | Exec-queue teardown scheduling vs. the device-removal stop flag |
| `iegd_priv->render->exec_queue_lock` | `hal/exec_internal.h` | Per-file exec-queue IDR (lookup, ban, removal at final release) and count (render-enabled devices) |
| `iegd_exec_queue.submit_lock` | `hal/exec_types.h` | Per-queue submission state (seqno, ring/WQ tail, registration), held from fence init through GuC CT dispatch and against async teardown (render-enabled devices) |
| `iegd_priv->gpuvm_idr.lock`, `iegd_device.global_idr.lock` | `hal/idr.h` | Serialize per-file and global handle-table publication, removal, and reuse; reference counting still protects object lifetime |
| `iegd_buffer_object.lock` | `hal/buffer.h` | Per-buffer-object mapping state |
| `iegd_render_gpuvm.bind_lock` | `hal/render_buffer.h` | PPGTT bind refcount transitions (render-enabled devices) |
| `iegd_ppgtt.lock` | `hal/ppgtt.h` | PPGTT page-table updates (render-enabled devices) |
| `vam_root.lock` | `hal/vam.h` | GPU VA range tree (GGTT; per-file PPGTT in render-enabled devices) |

Mutexes are held only from task (non-interrupt) context and may sleep.

### 10.2 Spinlocks (IRQ-safe)

| Lock | Location | Protects |
|---|---|---|
| `iegd_device.irq.flip[pipe].lock` | `ial/iegd.h` | Per-pipe page-flip state (`pending`, `scanout_fb`, `prev_fb`, `completed_seq`) and the vblank IMR shadow; taken in the vblank ISR and, nested inside `display_lock`, by the sync and async flip paths |
| `iegd_file_private.event_lock` | `hal/file_priv.h` | Per-file completion-event list and `event_space` budget (async flips, `read()`/`poll()`, close) |
| `iegd_hw_fence_irq.lock` | `hal/hw_fence.h` | Pending hardware-fence list and fence state; taken from the engine-interrupt irq_work bottom half (render-enabled devices) |
| `iegd_device.rc6_lock`, `iegd_device.freq_lock` | `ial/iegd.h` | Telemetry RC6 residency accumulation and cached frequency state (render-enabled devices) |

Spinlocks are acquired with `oal_spin_lock_irqsave` in the ISR and
`oal_spin_lock` / `oal_spin_lock_irqsave` from task context. Lock order is
`display_lock` → `flip[pipe].lock`, `display_lock` → `event_lock`, and
`display_lock`/`submit_lock` → `ggtt.invalidate_lock` → `fw_lock`; never
acquire `display_lock` while holding a spinlock. The displaced buffer is freed
only after `flip[pipe].lock` is dropped.

### 10.3 Blocking Paths

| Path | May block? | Notes |
|---|---|---|
| `IEGD_IOCTL_ALLOC_GPUVM` | Yes | Memory allocation (`oal_zalloc`) may sleep |
| `IEGD_IOCTL_EXEC_BATCHBUFFER` | Yes | May wait on reset/recovery, blocking CT submission/registration, or in-flight credit availability; with in-fences, CPU-blocks before job allocation, up to 200 ms per fence in turn, so the total can approach 64 x 200 ms; a timeout ends the wait with `-ETIME` unless `IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT` is set, in which case it is tolerated and the remaining fences are still waited on; returns after queuing work, with job completion waited separately via `IEGD_IOCTL_WAIT_SEQNO` |
| `IEGD_IOCTL_EXEC_QUEUE_CREATE` | Yes | CT roundtrip to GuC |
| `IEGD_IOCTL_EXEC_QUEUE_DESTROY` | Mutex only | Returns after queuing teardown; the worker blocks on CT round-trips, the SCHED_DONE wait (≤2 s), and a ~10 ms DEREGISTER delay |
| `IEGD_IOCTL_PAGE_FLIP` | Yes (bounded) | Takes `display_lock`; never waits for vblank. If a GGTT flush is pending (first flip after a new scanout binding), takes `ggtt.invalidate_lock` and GT forcewake: the forcewake ACK busy-wait is bounded at 50 ms and Xe2 invalidation polling at ~100 µs. Async mode also allocates one event |
| `IEGD_IOCTL_WAIT_PAGE_FLIP` | Yes | Blocks on vblank waitqueue (with timeout) |
| `read()` on `/dev/iegd` | Yes | Interruptible, unbounded wait for an event unless `O_NONBLOCK` |
| Async page-flip worker | Yes | ≤50 ms vblank wait, outside `display_lock` |
| `close()` by the scanout owner | Yes | Holds `scanout_owner_lock` and `display_lock`; per initialized pipe, up to two bounded 50 ms vblank waits for plane disable, then `oal_cancel_work_sync()`. If the disable vblank never arrives, the flip is force-completed so the next owner is not blocked |
| PCI remove | Yes | Waits for accepted exec-queue teardown work and async flip workers to drain |
| `device_init()` display initialisation | Yes | Runs during PCI probe; PHY bring-up includes `oal_usleep_range` delays and EDID autodetect may allocate memory |
| ISR | Never | Spinlock only, no allocation, no sleep |

### 10.4 RTOS Task Model

For an RTOS port, the recommended task structure is:

| Task | Priority | Responsibility |
|---|---|---|
| Application task(s) | User | IOCTL callers |
| GuC G2H worker | High | Process GuC-to-Host CT messages (render-enabled devices) |
| Async page-flip workers | High | One per pipe; must run concurrently with each other and with the G2H worker (see Section 4.13) |
| Display worker | High | Displaced-framebuffer release (`flip[pipe].put_work`, queued from the vblank ISR) |
| Exec-queue teardown worker | Normal | GuC DISABLE/DEREGISTER off the ioctl path (render-enabled devices) |
| Interrupt handler | Highest | ISR — minimal work, signal tasks |

---

## 11. PCI Device Initialisation and Teardown

### 11.1 Probe Sequence (`ial/iegd_pci.c`)

```
iegd_pci_probe()
  1. Allocate `struct iegd_device`; initialise exec-queue teardown drain state;
     resolve the platform descriptor from the PCI ID `driver_data` and set
     `platform`/`platform_desc` and `render_enabled`
  2. oal_pci_enable_device()
  3. oal_pci_set_master()          — enable DMA bus mastering
  4. oal_dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(46))
  5. Request available PCI BAR regions (BAR2 may be non-fatal if reserved)
  6. oal_vga_disable_legacy_decoding()
  7. oal_pci_iomap(BAR 0)          — map MMIO + GTT aperture
  8. hal_set_mmio_base()
  9. Prepare cdev; init display/scanout-owner/forcewake locks, telemetry spinlocks,
     and per-pipe async-flip slots; init global IDR and set `pci_set_drvdata`
  10. ggtt_init()
  11. interrupt_init() + interrupt_install()
  12. device_init()                — GOP teardown, platform display power init, PAT on the
                                     platform's GTs (main+media on PTL/WCL, main on TGL),
                                     display bring-up, then render bring-up (MOCS, flat-CCS
                                     probe, engines, GuC load and submission, reset/wedge
                                     workers, telemetry, PMU) on render-enabled devices only
  13. Register char device (cdev_add, device_create)
  14. iegd_sysfs_init()            — no-op when sysfs is disabled or the device has no render
```

A forcewake timeout while programming PAT (all builds) or during render
bring-up (MOCS, flat-CCS probe, engine init) fails `device_init()` and
therefore probe; a forcewake failure during GuC load is logged and the driver
continues without GuC.

### 11.2 Remove Sequence

```
iegd_pci_remove()
  1. oal_cdev_del()                — stop new opens
  2. Stop and drain async exec-queue teardown (render-enabled devices; new DESTROY returns -ENODEV)
  3. iegd_sysfs_fini()
  4. Cancel async recovery/reset workers (render-enabled devices only; in display-only
     builds and on TGL these work items are never initialised and must not be cancelled)
  5. iegd_async_flip_shutdown()    — stop new async flips (-ENODEV), drain workers,
                                     complete unstarted requests with INCOMPLETE events
  6. interrupt_uninstall()
  7. device_deinit()               — render teardown including GT reset (render-enabled
                                     devices), then display_hw_cleanup() and display_power_fini()
  8. Tear down global IDR and synchronization primitives
  9. ggtt_fini()
  10. Destroy userspace device node
  11. oal_iounmap(mmio_base)
  12. Release all requested BAR regions
  13. oal_pci_disable_device()
  14. Clear drvdata and free `struct iegd_device`
```

The sequence assumes that no client has the device open when it runs; see
Section 15.7.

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
| Resource exhaustion | PPGTT full, per-context GPUVM/exec-queue limits reached | Return `-ENOMEM`/`-ENOSPC`/`-EMFILE`, caller must free resources |
| Invalid argument | Bad handle, out-of-range port, unknown `display_name` | Return `-EINVAL`, no state change |
| Unsupported on this build or device | Render-only IOCTLs with `IEGD_ENABLE_RENDER=0`; `IEGD_ALLOC_BIND`/`BIND_GPUVM` without a PPGTT; `IEGD_ALLOC_COMPRESSED` without flat-CCS | Return `-EOPNOTSUPP`, no state change |
| Permission | Non-owner scanout allocation or page flip, writable `mmap` of a seqno page | Return `-EACCES`, no state change |
| Busy / shutting down | Flip already pending on the pipe, async slot busy, BIND of a GPUVM used by an in-flight job, event queue full, device removal in progress | Return `-EBUSY` / `-ENOSPC` / `-ENODEV`; retry later or stop |
| Hardware timeout | GuC boot timeout, MMIO poll timeout, GT forcewake ACK timeout (50 ms), Xe2 GGTT TLB invalidation timeout | Return `-ETIMEDOUT`, device state may be inconsistent. A forcewake or GGTT-flush failure leaves the operation unperformed and the flush pending, so the caller may retry; during GT-reset recovery it declares the device wedged |
| GuC firmware error | Bad RSA signature, WOPCM overlap | Return `-EIO`, device unusable until reset |
| Queue banned/recovery in progress | Repeated hangs or unrecoverable queue state | Return `-ECANCELED` for affected queue waiters/submissions |
| Device wedged | Terminal recovery failure | Return `-EIO`; block new submissions until rebind/reset |
| OAL allocation failure | `oal_zalloc` returns NULL | Return `-ENOMEM`, fully unwound |

### 12.3 GuC Load Failure Codes

On render-enabled devices, `guc.c` decodes two different `GUC_STATUS` fields on boot
failure and logs field-specific errors:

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
Kconfig           — build-time feature options (CONFIG_IEGD_ENABLE_*)
defconfig         — default configuration (all features); .config is generated from it
cmn/              — shared headers (no .c files)
hal/              — hardware abstraction (C sources + headers)
ial/              — kernel interface (C sources + headers)
oal/              — OS abstraction (C sources + headers)
test/             — test applications (separate Makefile)
```

### 13.2 Linux Kernel Build

On Linux, the driver builds as a kernel module. Features are selected through
Kconfig (top-level `Kconfig`, base configuration in `defconfig`, active
configuration in `.config`):

```sh
make              # builds iegd.ko and the test programs under test/
make menuconfig   # interactive configuration (also: config, defconfig, oldconfig,
                  #   olddefconfig, savedefconfig, alldefconfig, allnoconfig, allyesconfig)
make clean        # removes build artifacts (keeps .config)
make mrproper     # also removes .config (alias: distclean)
make configurator # launches local HTML5 customer bundle configurator
```

The Makefile sets `KDIR` (defaulting to the running kernel's build directory)
and uses the standard `$(MAKE) -C $(KDIR) M=$(PWD) modules` pattern. If
`.config` is absent, a build target first generates it from `defconfig` using
the kernel's Kconfig tool `$(KDIR)/scripts/kconfig/conf` (override with
`CONF=<path>`); the build fails if that tool is unavailable, in which case seed
the configuration with `cp defconfig .config`. The other `*config` targets
(`config`, `defconfig`, `oldconfig`, `olddefconfig`, `savedefconfig`,
`alldefconfig`, `allnoconfig`, `allyesconfig`) also run `conf`. `menuconfig` does
not use `conf` and does not bootstrap a configuration first: it runs only an
ncurses front-end (`$(KDIR)/scripts/kconfig/mconf`, `kconfig-mconf`/`mconf` on
`PATH`, or `MCONF=<path>`), so with a standalone front-end installed it works
without the kernel's `conf` and can be used to create the initial `.config`.
`savedefconfig` overwrites the top-level `defconfig`, and
`IEGD_KCONFIG_CONFIG=<file>` selects an alternative configuration file.

### 13.3 RTOS Build Adaptation

For an RTOS port, the Makefile should be replaced with the target build
system. The key inputs are:

1. All `.c` files in `hal/`, `hal/display/`, `hal/platform/`, `hal/pmu/`, and `oal/`,
  minus any files excluded by the build flags in Section 13.4 (for a display-only
  build, omit the render-only set listed in Section 2.2; with `IEGD_ENABLE_PTL=0`
  omit the `PTL_SRCS` files, and with `IEGD_ENABLE_TGL=0` omit the `TGL_SRCS`
  files). The `PTL_SRCS`/`TGL_SRCS` lists and `ifeq` blocks in the top-level
  `Makefile` are authoritative.
2. A new RTOS-specific IAL replacement (see [Section 4](#4-oal-porting-guide)); the
  provided `ial/` sources are Linux-specific and are not compiled into an RTOS port,
  but serve as the reference for which HAL entry points to call and what arguments
  they expect. Per-open state is created and destroyed through
  `file_priv_init()`/`file_priv_close()`/`file_priv_fini()` (`hal/file_priv.c`),
  which call the `IEGD_RENDER_*` hooks in `cmn/iegd_render.h`.
3. Include paths: `cmn/`, `ial/`, `oal/`, `hal/`, `hal/platform/`, `hal/regs/`, `hal/pmu/`
  (instruction headers under `hal/instructions/` are referenced via the
  `hal/` include root). `ial/` must be in the include path even though no
  `ial/*.c` files are compiled: virtually every HAL compilation unit includes
  `iegd.h` (which lives in `ial/` and defines `struct iegd_device`, the central
  HAL device structure). Omitting it causes immediate build failures.
  `hal/platform/` is required because `ial/iegd.h` includes `platform.h`.
4. A new `oal/oal.h` and `oal/memory.c` targeting the RTOS (see [Section 4](#4-oal-porting-guide))
5. The `oal/oal_compat.h` file provides helpers for constructs that may not
  exist on all platforms (e.g. `oal/oal_rbtree.h` for the red-black tree used by VAM)
6. Definitions for every `IEGD_ENABLE_*` macro in Section 13.4 (the Linux Makefile passes
  them as `-D` flags). In particular, the `hal/regs/cmn_*` headers hold the shared
  register definitions and include the platform-specific `ptl_*`/`tgl_*` headers under
  `#if IEGD_ENABLE_PTL` / `#if IEGD_ENABLE_TGL`; if those macros are undefined, the
  platform-specific definitions are silently missing and the platform backends fail to
  compile.
  Headers such as `cmn/iegd_render.h` use `#if IEGD_ENABLE_RENDER` with no default;
  the Linux build catches a missing definition with `-Wundef -Werror`, but a
  toolchain without `-Wundef` silently treats it as 0. Flag values must match the
  source set chosen in item 1.
7. Weak-symbol support. Optional features use `__weak` fallback definitions that
  the strong implementation overrides when its source file is compiled (for
  example `display_page_flip_async`, `iegd_read`/`iegd_poll`,
  `iegd_exec_queue_init_seqno_page`, the EDID entry points, and
  `iegd_sysfs_init`). The RTOS toolchain must support weak symbols, or the port
  must link exactly one definition per configuration.

### 13.4 Compile-time Configuration

There are no `#ifdef RTOS` guards in the HAL — all OS dependencies are
cleanly isolated in OAL. In addition to `oal/oal.h`, platform support, display
protocol inclusion and optional subsystems are controlled at build time by
`IEGD_ENABLE_<FEATURE>=1|0` preprocessor macros, which also decide which source
files are compiled:

- `IEGD_ENABLE_PTL` — Build Panther Lake / Wildcat Lake platform support: the
  descriptors, the PCI IDs in `IEGD_PLATFORM_PCI_IDS`, and the PTL register
  definitions behind the `hal/regs/cmn_*` headers, and all PTL/WCL backend sources
  (`*_ptl.c`, `*_wcl.c`; Section 2.2). Must be enabled for PTL/WCL targets. In the
  Linux Kconfig it is an ordinary option, enabled by default; at least one of it
  and `IEGD_ENABLE_TGL` must be enabled.
- `IEGD_ENABLE_TGL` — Build Tiger Lake platform support: the descriptor, the TGL
  PCI IDs in `IEGD_PLATFORM_PCI_IDS`, and TGL backend sources (`*_tgl.c`). With
  `IEGD_ENABLE_RENDER=1`, this includes the TGL GuC, PPGTT, LRC, MOCS, and GT
  frequency backends as well as device, GGTT, interrupt, display, and GMBUS
  support. With rendering disabled, TGL is display-only (see Section 3.1).
- `IEGD_ENABLE_HDMI` — Enable HDMI display protocol
- `IEGD_ENABLE_DP` — Enable DisplayPort protocol
- `IEGD_ENABLE_EDID` — Enable EDID parsing and the static `monitor.conf` pathway
  (`hal/display/edid.c`, `hal/display/info.c`). When disabled, weak stubs return
  `-ENODEV`, so a display with `width`/`height` of 0 always uses the 1920x1080
  fallback mode; fixed-panel builds should set explicit geometry.
- `IEGD_ENABLE_RENDER` — Enable GPU rendering, submission, and GT management.
  When disabled, `IEGD_IOCTL_EXEC_QUEUE_CREATE`, `IEGD_IOCTL_EXEC_QUEUE_DESTROY`,
  `IEGD_IOCTL_EXEC_BATCHBUFFER`, `IEGD_IOCTL_WAIT_SEQNO`, `IEGD_IOCTL_GET_TELEMETRY`,
  and `IEGD_IOCTL_DEBUG_WEDGE` are not registered and return `-ENOTTY`. On TGL
  with rendering enabled, they are registered and serviced by the TGL render
  backends.
- `IEGD_ENABLE_OPENGL_FEATURES` — Enable the userspace GL integration uAPI:
  per-queue seqno pages, EXEC in-fences, `IEGD_PAGE_FLIP_ASYNC` with
  `read()`/`poll()` events, `IEGD_ALLOC_NO_VA`/`IEGD_BIND_NO_VA`, and
  `IEGD_IOCTL_BIND_GPUVM`. When disabled, `hal/exec_queue_seqno.c`,
  `hal/guc_fence_wait.c`, `hal/buffer_bind.c`, and `ial/iegd_page_flip_async.c`
  are excluded and the corresponding requests are rejected (see Section 3.1).
  Requires `IEGD_ENABLE_RENDER` (enforced by Kconfig), so display-only builds do
  not provide these features.
- `IEGD_ENABLE_SYSFS` — Enable runtime sysfs tuning nodes (Linux only; requires
  `IEGD_ENABLE_RENDER`, enforced by Kconfig)

In the Linux build these values come only from the Kconfig configuration
(`CONFIG_IEGD_ENABLE_<FEATURE>` in `.config`); select them with `make menuconfig`
or another `*config` target. Passing `IEGD_ENABLE_<FEATURE>=...` to `make` is
rejected when it disagrees with `.config`, because it would bypass the Kconfig
dependencies and the source pruning of configurator bundles. An RTOS build
system that replaces the Makefile defines the macros directly and must itself
honour the Kconfig dependencies (`IEGD_ENABLE_OPENGL_FEATURES` and
`IEGD_ENABLE_SYSFS` require `IEGD_ENABLE_RENDER`; `IEGD_ENABLE_EDID` requires
HDMI or DP; at least one display protocol and one platform). Only the
display-protocol rule is checked at compile time, by a `_Static_assert` in
`cmn/iegd_display_caps.h` that the HAL includes (which also covers the EDID
dependency); the other rules are not enforced.

At least one display protocol and one platform must be enabled. The `IEGD_ENABLE_SYSFS` flag controls
runtime frequency and power-profile tuning interfaces; it is Linux-specific and can
be safely disabled in RTOS ports. Setting `IEGD_ENABLE_RENDER=0` also removes these
render-dependent sysfs controls and produces a display-only driver.

### 13.5 Optional Firmware Files

The driver supports an optional static display configuration file:

- **`monitor.conf`** — Static modeline parser for pre-configured display modes.
  If present in the firmware search path, the driver parses display timing
  definitions from this file when the EDID read fails. The parser is implemented
  in `hal/display/info.c` and is compiled out with `IEGD_ENABLE_EDID=0`.
  Firmware file acquisition is performed through OAL firmware APIs
  (`oal_request_firmware`/`oal_release_firmware`).
  This file is optional; if it is absent or provides no mode, the driver uses the
  1920x1080 fallback mode.

### 13.6 Customer Bundle Configurator

The repository includes a local HTML5 configurator for generating
customer-specific source bundles:

```sh
make configurator
```

This starts a local server and opens `http://127.0.0.1:8000` when possible.
The configurator generates `.tar.gz` bundles from a selection of options, and a
generated bundle manifest. The options are discovered from the top-level
`Kconfig`: every `config` symbol with a prompt becomes an option (currently
PTL/WCL, Tiger Lake, DP, HDMI, EDID parsing, rendering, the OpenGL features, and
the sysfs controls), and promptless symbols keep their default. `depends on` is
honoured: an option whose dependencies are not met is unavailable and recorded as
not set. At least one platform and at least one of HDMI/DP must stay enabled; the
two platforms are independent options, so a `# iegd-require-one-of:` comment on
the Tiger Lake option makes the configurator enforce that (the `Makefile` also
rejects a configuration with neither).

An option whose `config` block carries an `# iegd-prune:` comment has those source
files physically removed from the bundle when it is deselected, together with the
files of every option that depends on it. Deselecting Rendering therefore produces
a display-only bundle without the render-only sources (the set in Section 2.2, plus
`hal/render_buffer.h`, `ial/iegd_ioctl_render.c`, and `ial/iegd_sysfs.c`). Both platform
options carry the comment, so deselecting PTL/WCL or Tiger Lake removes that
platform's backend sources and register headers from the bundle. Options without
the comment are build-gated only: the selection is recorded in the bundle's
`.config` and `defconfig` and no files are removed.

The bundle `Makefile` is not modified. Instead the bundle `Kconfig` is rewritten so
that each option whose files were removed has no prompt and is forced off (and, when
only one display protocol or only one platform ships, that one is forced on), so `make menuconfig`
cannot re-enable pruned code. Because the bundle ships a `.config`, building it does
not require the Kconfig `conf` tool.

The configurator is covered by an end-to-end harness,
`test/iegd-igt/tools/test_configurator.py`, which runs as the `configurator`
IGT test or standalone via `make -C test/iegd-igt test-configurator`. It checks
the HTTP API and input validation, source pruning, and that the selected
`IEGD_ENABLE_*` symbols appear in the bundle's generated `.config`/`defconfig`. Where kernel
headers are available it also builds each variant, and when run as root it loads
each variant and confirms that protocols disabled at build time fall back to the
build default. The harness selects the headers from `IEGD_KERNEL_HEADERS` (set in
`testbed/testbed.config` or the environment), defaulting to
`/lib/modules/$(uname -r)/build`, and passes the result to the bundle build as
`KDIR`. A `KDIR` set in the environment is ignored, so custom kernel headers must
be selected with `IEGD_KERNEL_HEADERS`; variant tests are skipped if the resolved
directory does not exist.

---

## 14. Test Suite Overview

### 14.1 Structure

```
test/
├── iegd_info_test.c         — GET_INFO ioctl, basic device open/close
├── iegd_mmap_test.c         — buffer allocation and CPU mmap
├── iegd_render_test.c       — render engine batch buffer submission
├── iegd_3dcube.c            — textured rotating cube render test (depth/HiZ path)
├── iegd_bb_blit.c           — blitter engine test
├── iegd_mem_stress_test.c   — repeated allocation/free under load
├── iegd_parallel_submit_test.c — concurrent submission from multiple threads
├── iegd_buffer_sharing.c    — cross-context buffer sharing (ALLOC_GLOBAL/IMPORT_GPUVM)
├── iegd_hangcheck_test.c    — hang detection, GT reset recovery, wedged state
├── iegd_telemetry_test.c    — GET_TELEMETRY validation
├── iegd_prism.c             — multi-monitor compositor/display integration test
├── iegd_platform_helper.h   — GET_INFO device-id → platform/`IEGD_CAP_*` lookup shared by the test programs
├── run-ci-tests.sh          — unified CI entry point (dispatches runner-list.txt)
├── runner-list.txt          — registered CI runner scripts
├── ADDING_TESTS.md          — CI runner contract and how to add a test category
├── display-test/            — display output tests (framebuffer, BMP rendering, cpu_scanout_demo for display-only builds)
├── opengles/                — out-of-tree OpenGL ES userspace stack (separate builds)
│   ├── mesa/                — Mesa iris/EGL/GBM + IEGD patch
│   ├── kmscube/             — kmscube + IEGD GBM/EGL display patch
│   └── weston/              — Weston + IEGD compositor backend
├── mesa-common/             — shared Mesa groundwork patch (INTEL_KMD_TYPE_IEGD)
└── iegd-igt/                — IGT-style structured test suite
    ├── testcases/
    │   ├── core_module_load.c        — module load/unload
    │   ├── core_exec_queue.c         — core exec queue lifecycle
    │   ├── ggtt_format.c             — TGL GGTT PTE format reference check (userspace model in ggtt_tgl_pte.h; does not exercise the driver)
    │   ├── get_info_api.c            — GET_INFO API contract
    │   ├── alloc_gpuvm_api.c         — ALLOC_GPUVM API contract
    │   ├── free_gpuvm_api.c          — CLOSE_GPUVM API contract
    │   ├── import_gpuvm_api.c        — IMPORT_GPUVM API contract
    │   ├── gpuvm_address_api.c       — canonical GPU virtual addresses across ALLOC/IMPORT/BIND_GPUVM
    │   ├── exec_queue_create_api.c   — EXEC_QUEUE_CREATE API contract
    │   ├── exec_queue_destroy_api.c  — EXEC_QUEUE_DESTROY API contract
    │   ├── exec_queue_destroy_stress.c — concurrent create/submit/destroy from 16 threads; fails on any step failure or a GT reset (full suite only)
    │   ├── exec_batchbuffer_api.c    — EXEC_BATCHBUFFER API contract
    │   ├── page_flip_api.c           — PAGE_FLIP API contract
    │   ├── wait_page_flip_api.c      — WAIT_PAGE_FLIP API contract
    │   ├── debug_wedge_api.c         — DEBUG_WEDGE privilege gate and recovery
    │   ├── display_initialization.c  — load-time display init and scanout validation
    │   ├── sched_preempt_clean.c     — GuC priority preemption without engine reset
    │   ├── sec_exec_bounds.c         — security: out-of-bounds submission
    │   ├── sec_param_validation.c    — security: invalid argument handling
    │   ├── sec_memory.c              — security: allocation zeroing/scrubbing checks
    │   ├── sec_resource_limits.c     — security: per-context resource limit enforcement
    │   ├── sec_privilege.c           — security: device-node privilege checks
    │   ├── sec_sharing.c             — security: IMPORT_GPUVM global-handle validation and cross-context behavior
    │   ├── sec_wait_seqno.c          — security: WAIT_SEQNO input validation and context isolation
    │   └── sec_zombie_context.c      — security: cleanup after process termination
    ├── testbed/testbed.config  — test-bed description (connected monitors, device node)
    ├── tools/GIO/              — GIO tooling: `gio_sync.py` syncs the testcase inventory (GIO export -> TCM import workbook) for framework, standalone, and display tests and the configurator's Python subtests; `gio-prerequisite.sh` sets up a GIO test cycle (writes `testbed.config`, builds the driver and tests, reloads `iegd.ko`)
    ├── tools/display_verify/   — camera-based visual verification helpers
    ├── tools/test_configurator.py — end-to-end customer bundle configurator harness (run as the `configurator` test)
    ├── test-list.txt           — enabled test binaries, in run order; a `[full-only]` section lists subtests the `bat` suite skips
    ├── run-ci-adapter.sh       — CI adapter (build, insmod, run, rmmod, unified JSON)
    └── run-tests.sh
```

The `opengles/` stack is not built by `test/Makefile`. Each subdirectory has
its own `make` that clones the upstream project, applies the IEGD patch, and
installs into a local `*-install/` directory; build `mesa/` first, since
kmscube and Weston link against its install. The stack takes its UAPI headers
directly from `cmn/`.

### 14.2 Running Tests

```sh
cd test && make
./iegd_info_test
./iegd_render_test
cd iegd-igt && make && sudo ./run-tests.sh -k -o results.json
```

Tests require `/dev/iegd` to be present (driver loaded and device present).
`test/Makefile` does not build `iegd-igt/`; run `make` there first, because
`run-tests.sh` skips any `test-list.txt` entry whose binary is missing from
`build/bin/`. `-k` reloads `iegd.ko` (default `../../iegd.ko`, overridable via
`IEGD_KO_PATH`) and requires root; `-o` writes a JSON summary, `-s` prints a
result table, `-t`/`-x` filter tests by regex, and `--suite full|bat` selects the
suite (`full`, the default, runs everything; `bat` skips the `[full-only]` entries
in `test-list.txt`, and is what PR CI runs). Some testcases
(`sec_privilege`, `debug_wedge_api`, `display_initialization`) require root and
report SKIP without it. Display testcases take the connected-monitor list
(`IEGD_DISPLAY`) from `testbed/testbed.config` (an environment value takes
precedence); protocols not declared there are skipped. The IGT runners read the
bench description from `IEGD_IGT_TESTBED_CONFIG` (default
`test/iegd-igt/testbed/testbed.config`); record the configuration used when
collecting verification evidence.

The display-oriented test applications `display_image_copy_bmp`,
`play_intel_animation`, `iegd_3dcube`, `iegd_prism`, and `iegd_render_test`
present on every display returned by `GET_DISPLAY_LIST` (and
`iegd_display_show_display_info` reports every display); pass `-d <name>`
(e.g. `HDMI-0`, `DP-1`) to target a single output. `cpu_scanout_demo` is the
exception: it renders only to the first initialized display, or to the display
named by an optional positional argument (`cpu_scanout_demo HDMI-0`).

The standalone render/display programs (`iegd_render_test`, `iegd_3d_primitive`,
`iegd_3dcube`, `iegd_prism`, `iegd_tile_test`, `iegd_telemetry_test`,
`multi-thread-bouncing-ball-cpu`) and the iegd-igt testcases that depend on the
platform (`display_initialization`, `gpuvm_address_api`) identify the device
through `IEGD_IOCTL_GET_INFO` using `test/iegd_platform_helper.h`, rather than
assuming Xe2. The helper supplies the platform and its `IEGD_CAP_*` mask: tests
pick the default tiling from `caps` (Tile-Y on TGL, Tile-4 on PTL/WCL), try
compression only when `IEGD_CAP_FLAT_CCS` is set, and select Gen12 or Xe2
batch-buffer encodings from the platform identity. A new platform's PCI IDs must
therefore be added to the helper's table (Section 1.1).

For CI validation, the repository also provides a unified runner entry point:

```sh
sudo test/run-ci-tests.sh -k <path/to/iegd.ko> [-o <results.json>] [-i <run_id>]
```

The runner must run as root. It invokes each script listed in
`test/runner-list.txt` with the same `-k`/`-o`/`-i` arguments and merges their
output into a unified JSON result set used by CI status reporting. Two runners
are currently registered: `tools/pr-check/run-ci-adapter.sh` (static analysis,
see Section 15.4) and `test/iegd-igt/run-ci-adapter.sh` (builds iegd-igt, loads
the module, runs the `bat` suite from `test-list.txt`, unloads). `display-test/` programs are not
registered as CI runners. `test/ADDING_TESTS.md` describes the runner contract.

To stay under GitHub's rate limit for creating commit statuses, PR CI reports one
check per test binary (`ci/igt/<name>`) rather than one per subtest. A failing
check's description names the failed subtests, and its "Details" link opens a
Gist report with the failure logs; passing checks link to the Actions run.

### 14.3 Using Tests as Verification Evidence

For certification, the `iegd-igt/` test cases provide structured pass/fail
output that can be collected as verification evidence. Key tests for a
safety-critical evaluation:

| Test | Verifies |
|---|---|
| `core_module_load` | Driver probes and removes cleanly |
| `get_info_api` | GET_INFO contract validation |
| `alloc_gpuvm_api` / `free_gpuvm_api` / `import_gpuvm_api` | GPUVM API contract and parameter validation |
| `exec_queue_create_api` / `exec_queue_destroy_api` / `exec_batchbuffer_api` | Exec queue and submission IOCTL contract checks, including in-fence timeout handling (`-ETIME` by default, `IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT`) and unknown-flag rejection |
| `exec_queue_destroy_stress` | 16 threads, each with its own fd, repeat create, submit, wait and destroy 100 times; fails if a step fails or the GT reset count from `GET_TELEMETRY` rose (guards the single-slot `SCHED_CONTEXT_MODE_DONE` wait of Section 6.1; skips without telemetry) |
| `core_exec_queue` | Exec queue lifecycle per engine class and cleanup on fd teardown |
| `page_flip_api` / `wait_page_flip_api` | PAGE_FLIP / WAIT_PAGE_FLIP argument validation, bounded wait, scanout functional check, and per-pipe concurrent async flips with same-pipe `-EBUSY` |
| `gpuvm_address_api` | Canonical GPU virtual addresses returned by ALLOC_GPUVM/IMPORT_GPUVM round-trip through BIND_GPUVM, and malformed high address bits are rejected with `EINVAL` (3 subtests) |
| `display_initialization` | Load-time display initialisation: modes, tiling, refresh fallback, scanout ownership, cleanup across reloads |
| `sched_preempt_clean` | GuC priority preemption completes at an arbitration point without engine-reset fallback |
| `debug_wedge_api` | DEBUG_WEDGE privilege gate; submission fails while wedged and the device recovers |
| `sec_exec_bounds` | Batch buffer outside GPUVM list is rejected |
| `sec_param_validation` | Invalid API arguments are rejected with expected errno paths |
| `sec_memory` | New GPUVMs are zero-filled and freed GPUVMs are scrubbed before reuse |
| `sec_privilege` | Unprivileged open of the device node is denied (`EACCES`) |
| `sec_resource_limits` | Per-context GPUVM/exec-queue limits are enforced without wedging the device |
| `sec_sharing` | IMPORT_GPUVM global-handle validation and cross-context buffer-sharing behavior |
| `sec_wait_seqno` | WAIT_SEQNO argument validation and per-context queue isolation |
| `sec_zombie_context` | Queue/GPUVM cleanup after abrupt process termination |

Additional functional coverage (outside `iegd-igt`, and not API contract
conformance) includes `iegd_hangcheck_test` (hang detection, GT reset recovery,
and wedged state; see Section 15.6), `iegd_buffer_sharing` (cross-context
sharing), and `iegd_3dcube` (textured 3D + depth/HiZ rendering behavior). The
`test/opengles/` stack (Mesa, kmscube, Weston) is OpenGL ES integration test
infrastructure built from patched third-party sources; it is not part of the
driver baseline and is not structured verification evidence.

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
`hal/guc_submit.c`), a per-submission GPUVM pointer array (`oal_malloc_array`),
and a hardware fence (`oal_zalloc` in `hal/hw_fence.c`). These are freed on
job completion. Submissions with in-fences also allocate the fence array
(`oal_malloc_array`) and a wait fence per un-retired in-fence (`oal_zalloc` in
`hal/guc_fence_wait.c`), and each exec queue allocates a one-page seqno buffer
at creation. Each `IEGD_PAGE_FLIP_ASYNC` request allocates one completion
event (`oal_zalloc` in `ial/iegd_page_flip_async.c`), freed when read and
bounded by the per-file event-accounting budget (about 85 pending events, see
Section 8.4). Interrupt handling remains allocation-free.

For DAL A/B, a static slab or pool allocator should back `oal_zalloc` and
`oal_malloc_array` so that per-submission allocation has bounded latency and
cannot fail at runtime.

### 15.3 Determinism

Known non-deterministic behaviours:

| Behaviour | Location | Mitigation |
|---|---|---|
| GuC CT roundtrip latency | `guc_ct.c` | Bounded by timeout parameters (render-enabled devices) |
| EXEC in-fence CPU wait | `guc_fence_wait.c` | Bounded at 200 ms per fence, so the total can approach 64 x 200 ms; a timeout ends the wait with `-ETIME`, or is tolerated and the remaining fences are still waited on with `IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT` |
| Async page-flip completion | `ial/iegd_page_flip_async.c` | Per-pipe vblank wait bounded at ~50 ms; cross-pipe concurrency depends on the OAL workqueue (Section 4.13) |
| MMIO poll loops | `registers.c` | All polls have explicit timeout parameters |
| Memory allocation latency | `oal_zalloc`, `oal_malloc_array` (per submission) | Mitigate by using bounded, pre-allocated memory pools sized during system integration |
| Display PHY/PLL and power-well bring-up | `display/phy_ptl.c`, `display/combo_tgl.c`, `display/dkl_tgl.c`, `display/power*.c` | Bounded `oal_udelay` busy-waits and timed register polls |
| DP AUX transaction | `display/dp.c`, `display/dp_<platform>.c` | SEND_BUSY poll bounded at 10 ms (`aux_transaction_timeout_us`), past the 1.6 ms (PTL) / 4 ms (TGL) hardware reply timer; a timeout is returned to the caller |
| GT forcewake acquisition / GGTT TLB flush | `device_<platform>.c`, `ggtt.c` | Busy-poll bounded at 50 ms (forcewake ACK) and ~100 µs (Xe2 invalidation); runs on page flip and DPT bind only when a GGTT flush is pending; failure returns `-ETIMEDOUT` |

The platform interrupt handlers (`interrupt_ptl.c`, `interrupt_tgl.c`) and the
common `display_irq_handler()` (`interrupt.c`) are bounded: no allocation, no blocking,
spinlock only.

### 15.4 Static Analysis

The repository includes `.clang-tidy` configuration for static analysis.
Static analysis is executed in CI/CD and the results are captured as pipeline
artifacts (not committed to git):

- **clang-tidy** — run via CI jobs
- **Coverity** — run via CI jobs with project-specific integration. In addition,
  an informational `coverity/new-issues` check on each PR compares the PR's
  Coverity snapshot with the `dev` baseline and annotates the issues the PR adds
  (`tools/pr-check/coverity_check.py`). It never blocks a merge and is off unless
  the repository variable `COVERITY_PR_CHECK` is `on`.

PR gating runs through `tools/pr-check/pr-check.sh` (registered as a CI runner
in `test/runner-list.txt`), which performs four checks: every commit builds; no
`<linux/*>` includes outside `oal/` and `cmn/`; clang-tidy on changed `.c`
files; and clang-format on changed files. Userspace code under `test/` is
exempt from the kernel-header isolation check, and `test/opengles/` sources
(patched Mesa/kmscube/Weston) are excluded from clang-tidy. Static-analysis
evidence for certification should therefore be scoped to the driver sources
(`cmn/`, `hal/`, `ial/`, `oal/`). The per-commit build and clang-tidy checks
cover the all-features configuration (`defconfig`; clang-tidy defines every
`IEGD_ENABLE_*` as 1); reduced configurations are built by the configurator
harness (Section 13.6). In a fresh CI clone whose kernel headers lack the Kconfig
`conf` tool, `.config` is seeded from `defconfig` before building.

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
- An EXEC in-fence timeout fails the ioctl with `-ETIME` by default, but a
  caller that sets `IEGD_EXEC_NOERROR_ON_FENCE_TIMEOUT` (intended for
  compositors, so that one slow client cannot stall the others) gets its batch
  submitted anyway, and the batch may read an incomplete producer surface. In
  that mode the timeout is not reported to userspace and is logged only via
  `DBG()`. Integrators who cannot accept this should not set the flag, or can
  disable `IEGD_ENABLE_OPENGL_FEATURES`. A fence whose producer seqno page no
  longer exists is skipped silently in both modes
- A ban of the producer queue is not reported through EXEC in-fences. The wait
  runs against the exported seqno page, which hangcheck's cancellation does not
  match, and cancelling the producer's pending jobs advances that page. A
  consumer waiting on a cancelled job's seqno therefore sees it reached and
  proceeds as if the producer had succeeded, so it may use output from work
  that failed. `WAIT_SEQNO` and submissions on the banned queue itself do
  return `-ECANCELED`
- Functional testing has been performed with IOMMU both enabled and disabled.
  A formal platform-level analysis of IOMMU impact (isolation, fault
  containment, and performance) is not included in this document.

### 15.7 Environmental Assumptions and Optional Hardening

The driver is meant for closed systems that run a fixed, tested software stack:
no untrusted code, no external input, and no removal of the GPU. It therefore
leaves out protections whose only trigger is a client behaviour or event that
such a system rules out. Every line of code in a certified system has a cost, so
each omission is listed here as an assumption: what the integration must
guarantee, what happens if it does not, and the shape of a mitigation with a
rough size. A port, or a use of the driver in a different system, should check
each assumption against its own software stack and add the mitigation for any
that does not hold. Names are the Linux driver's; the mitigations apply to any
OS that has the same hazard.

**The GPU is never removed while a client has it open.**
*If violated* (a PCI unbind or hot-unplug with a client connected), open files,
queues, in-flight jobs and async workers still hold a plain pointer to
`struct iegd_device`, which `iegd_pci_remove()` tears down and frees, so they
then use freed memory, including a destroyed mutex and the buffer accounting
counters. *Mitigation* (about 100 lines, plus OAL support for a completion, a
reference-counted lifetime object and parenting the character device to it):
count each per-file state at open and refuse new opens once removal has begun;
make removal wait until every per-file state has been freed, including those
kept alive by queues, jobs and workers; free the device structure only when the
OS no longer references objects embedded in it (on Linux, a lifetime object that
the cdev holds a reference on, which also covers an `open()` already in flight).
A client that never closes then keeps the removal pending instead of crashing
it. A port whose OS cannot unbind or unload a driver has nothing to add.

**The number of exec queues created per power cycle is bounded.**
A single-LRC GuC context ID is never returned to the allocator: from GuC 70.54.0
the GuC keeps per-ID scheduler state across DEREGISTER and REGISTER, and handing
a released ID back out gave the new context an unfair head start that starved a
co-scheduled context. The pool holds 61 439 IDs per module load. *If violated*,
`EXEC_QUEUE_CREATE` fails for every client once it is used up and stays failing
until the module is reloaded; a client that created and destroyed queues in a
loop used the pool up in about a minute. To check the assumption, count the
queues the stack creates over its longest operating period and show the count is
well below the pool; queues created at start-up and kept are fine, a queue per
frame or per request is not. *Mitigation* (about 30 lines and 122 KB of RAM):
keep released IDs in a FIFO ring, prefer never-used IDs, and reuse the least
recently released ID only once all of them have been handed out. FIFO order only
delays reuse. It does not clear the GuC's per-ID state, which has not been
confirmed with the GuC firmware team, and nothing drains the GuC-to-host event
ring before an ID is reused, so a notification still in flight for the old owner
could resolve to the new queue.

**A queue is not torn down with work in flight at the same moment as another
fault.** Section 6.1 describes how a hung job on a destroyed or closed queue is
cancelled. The following windows remain, and each needs a client that destroys a
queue with a job in flight, or a submission racing its own queue's destroy, in
the same instant as a fault or reset:

- A submission from another thread that has passed its ban check while its queue
  is destroyed can arm its fence after the cancel. That job's fence is never
  signalled and the job leaks as before. Mitigation: take `submit_lock` before
  cancelling, which waits for such a submission to finish arming its fence.
- A GuC reset or fault notification is handled by a per-queue worker. If an
  unrelated GT reset has replayed the queue before the worker runs, the late
  notification can ban a live job or cancel its fence while the GPU still uses
  its buffers. Mitigation: record the GT reset count when the notification is
  queued, drop it in the worker if the count has moved, and repeat the check
  under `submit_lock`.
- A CAT error or engine failure on a queue the client has already destroyed
  cancels its fences but does not request a GT reset, as the same fault on a
  live queue does. Mitigation: carry a hardware-fault flag from the G2H handler
  to the worker and request the reset for a banned queue when it is set.
- If the SCHED_DISABLE message cannot be sent while a job is still pending, no
  reset is requested and the fence is not cancelled. Mitigation: request a GT
  reset in that case, judging "pending" from the last seqno handed out against
  every lane of the queue.
- A job the hardware has finished but the IRQ worker has not yet retired is
  cancelled with `-ECANCELED` if its queue is destroyed at that moment, so a
  concurrent `WAIT_SEQNO` fails for a job that succeeded. Mitigation: signal the
  fence without an error when the hardware seqno has been reached, on a
  single-LRC queue only, since on a parallel job the first lane finishing says
  nothing about the others.

Together these mitigations are about 90 lines and change the recovery state
machine, so a port that adds them should repeat its hang and recovery tests.

---

*End of document — IEGD Porting & Certification Guide*
