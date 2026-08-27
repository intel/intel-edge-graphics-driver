/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/**
 * @file iegd_igt_kmod.h
 * @brief Kernel module lifecycle helpers for IEGD-IGT.
 *
 * Wraps the finit_module(2) and delete_module(2) Linux syscalls to provide
 * load, unload, and presence-check primitives for the iegd kernel module.
 *
 * Ko path resolution order:
 *   1. iegd_igt_set_ko_path()  — programmatic override
 *   2. IEGD_KO_PATH env var    — per-run override
 *   3. /proc/self/exe-relative — derived at runtime (falls back to
 *      ../../iegd.ko relative to CWD if /proc/self/exe fails)
 *
 * All functions return @c IEGD_IGT_RESULT_* codes.
 * Load and unload operations require root privileges (CAP_SYS_MODULE).
 */
#ifndef IEGD_IGT_KMOD_H
#define IEGD_IGT_KMOD_H

#include "iegd_igt_core.h"
#include "iegd_ioctl.h"

/**
 * @brief Module name used for delete_module(2) and /sys/module/ lookups.
 *
 * Derived from DEVICE_NAME in iegd_ioctl.h to avoid silent divergence
 * if the device name is ever renamed.
 */
#define IEGD_MODULE_NAME DEVICE_NAME

/**
 * @brief Return the current path to iegd.ko.
 *
 * The returned pointer is valid until the next call to iegd_igt_ko_path(),
 * iegd_igt_set_ko_path(), or any call to setenv()/putenv()/clearenv() on
 * "IEGD_KO_PATH". Do not free the returned pointer.
 * Non-reentrant: not safe to call from multiple threads simultaneously.
 *
 * @return Null-terminated path to iegd.ko
 */
const char *iegd_igt_ko_path(void);

/**
 * @brief Override the .ko path used for all subsequent load operations.
 *
 * @p path must remain valid for the lifetime of the test binary.
 * Do not pass a stack buffer or a short-lived string.
 *
 * @param path Null-terminated path to iegd.ko
 */
void iegd_igt_set_ko_path(const char *path);

/**
 * @brief Check whether the iegd kernel module is currently loaded.
 *
 * Probes /sys/module/iegd. Does not require root.
 *
 * @return 1 if loaded, 0 if not loaded
 */
int iegd_igt_module_is_loaded(void);

/**
 * @brief Ensure the iegd kernel module is loaded (idempotent).
 *
 * If the module is already present, returns SUCCESS immediately without
 * issuing finit_module(2). Use this in subtest setup that needs a
 * known-loaded state before cycling, as opposed to iegd_igt_module_load()
 * which SKIPs when the module is already loaded.
 *
 * @return IEGD_IGT_RESULT_SUCCESS on success (including already-loaded),
 *         IEGD_IGT_RESULT_SKIP if CAP_SYS_MODULE is absent,
 *         IEGD_IGT_RESULT_FAIL if finit_module(2) fails
 */
int iegd_igt_module_ensure_loaded(void);

/**
 * @brief Load the iegd kernel module via finit_module(2).
 *
 * Opens iegd.ko by path and passes the fd to finit_module.
 * Skips automatically if the module is already loaded.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS on successful load,
 *         IEGD_IGT_RESULT_SKIP if already loaded or no root,
 *         IEGD_IGT_RESULT_FAIL if the load fails
 */
int iegd_igt_module_load(void);

/**
 * @brief Unload the iegd kernel module via delete_module(2).
 *
 * Uses O_NONBLOCK: fails immediately with EWOULDBLOCK if the module
 * refcount is non-zero, rather than blocking until idle.
 * Skips automatically if the module is not loaded.
 * Requires root (CAP_SYS_MODULE).
 *
 * @return IEGD_IGT_RESULT_SUCCESS on successful unload,
 *         IEGD_IGT_RESULT_SKIP if not loaded or no root,
 *         IEGD_IGT_RESULT_FAIL if delete_module(2) fails
 */
int iegd_igt_module_unload(void);

/**
 * @brief Load iegd.ko with explicit parameters ("key=val ..." format).
 * NULL or empty @p params behaves identically to iegd_igt_module_load().
 * Module must not be loaded; call iegd_igt_module_unload() first.
 * Requires root (CAP_SYS_MODULE).
 */
int iegd_igt_module_load_with_params(const char *params);

#endif /* IEGD_IGT_KMOD_H */
