/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "iegd_ioctl.h"
#include "iegd_opengl_caps.h"
#include "exec_queue.h"
#include "exec_types.h"
#include "hangcheck.h"
#include "telemetry.h"
#include "pmu/pmu.h"

/*
 * The GET_TELEMETRY handler copies PMU engine slots into the ABI engine array
 * by index, so the two enums must match in both length and per-engine order.
 */
static_assert((int)IEGD_ENGINE_MAX == (int)IEGD_PMU_ENGINE_MAX,
			  "ABI engine count (IEGD_ENGINE_MAX) must match PMU engine count (IEGD_PMU_ENGINE_MAX)");
static_assert((int)IEGD_ENGINE_RENDER == (int)IEGD_PMU_ENGINE_RENDER, "ABI and PMU render engine indices must match");
static_assert((int)IEGD_ENGINE_COPY == (int)IEGD_PMU_ENGINE_COPY, "ABI and PMU copy engine indices must match");

/**
 * @brief Handle IEGD_IOCTL_EXEC_QUEUE_CREATE to create an execution queue
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for queue state
 * @param arg User-space pointer to struct iegd_exec_queue_create in/out
 * @return 0 on success, negative errno on copy or creation failure
 */
long iegd_ioctl_exec_queue_create(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_exec_queue_create exec_queue_create;
	int ret = 0;

	DBG("iegd: IOCTL_EXEC_QUEUE_CREATE called\n");
	if (copy_from_user(&exec_queue_create, (void __user *)arg, sizeof(exec_queue_create))) {
		ERR("iegd: Failed to copy exec_queue_create from user space\n");
		return -EFAULT;
	}
	ret = iegd_exec_queue_create_ioctl(dev, &exec_queue_create, iegd_priv);
	if (ret < 0) {
		ERR("iegd: Failed to create exec queue\n");
		return ret;
	}
	if (copy_to_user((void __user *)arg, &exec_queue_create, sizeof(exec_queue_create))) {
		ERR("iegd: Failed to copy exec_queue_create to user space\n");
		return -EFAULT;
	}

	return 0;
}

/**
 * @brief Handle IEGD_IOCTL_EXEC_QUEUE_DESTROY to destroy an execution queue
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for queue state
 * @param arg User-space pointer to struct iegd_exec_queue_destroy input
 * @return 0 on success, negative errno on copy or destroy failure
 */
long iegd_ioctl_exec_queue_destroy(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_exec_queue_destroy exec_queue_destroy;
	int ret = 0;

	DBG("iegd: IOCTL_EXEC_QUEUE_DESTROY called\n");
	if (copy_from_user(&exec_queue_destroy, (void __user *)arg, sizeof(exec_queue_destroy))) {
		ERR("iegd: Failed to copy exec_queue_destroy from user space\n");
		return -EFAULT;
	}
	ret = iegd_exec_queue_destroy_ioctl(dev, &exec_queue_destroy, iegd_priv);
	if (ret < 0) {
		ERR("iegd: Failed to destroy exec queue\n");
		return ret;
	}

	return 0;
}

/**
 * @brief Validate batch/GPUVM handle arrays before execution.
 *
 * Rejects the submission with -EINVAL if:
 *   - Any handle in either array is zero (INVALID_HANDLE).
 *   - Any duplicate appears in gpuvm_handles.
 *   - Any batch handle is not present in gpuvm_handles.
 *
 * Duplicate batch_handles are intentionally permitted: MLRC (multi-LRC)
 * callers repeat the same batch GPUVM handle across multiple slots to match
 * the exec queue width.
 *
 * @param exec  Pointer to the exec_batchbuffer struct (gpuvm_handles and
 *              batch_handles fields must already point to kernel buffers).
 * @return 0 on success, -EINVAL on invalid input.
 */
static int validate_batch_gpuvm_handles(struct iegd_exec_batchbuffer *exec)
{
	u32 *gpuvm_handles = (u32 *)(uintptr_t)exec->gpuvm_handles;
	u32 *batch_handles = (u32 *)(uintptr_t)exec->batch_handles;
	u32 i = 0, j = 0;

	/* Validate batch_handles: reject zero handles and verify membership in
	 * gpuvm_handles.  Duplicates are intentionally allowed — MLRC callers may
	 * repeat the same batch GPUVM handle across multiple LRC slots; in most
	 * cases each batchbuffer is different but there can be duplicates. */
	for (i = 0; i < exec->num_batchbuffers; i++) {
		bool found = false;

		if (batch_handles[i] == 0) {
			ERR("iegd: invalid batch_handle 0 at index %u\n", i);
			return -EINVAL;
		}
		for (j = 0; j < exec->gpuvm_handle_count; j++) {
			if (batch_handles[i] == gpuvm_handles[j]) {
				found = true;
				break;
			}
		}
		if (!found) {
			ERR("iegd: batch_handle %u not found in gpuvm_handles\n", batch_handles[i]);
			return -EINVAL;
		}
	}

	/* Validate gpuvm_handles: reject zero handles and duplicates. */
	for (i = 0; i < exec->gpuvm_handle_count; i++) {
		if (gpuvm_handles[i] == 0) {
			ERR("iegd: invalid gpuvm_handle 0 at index %u\n", i);
			return -EINVAL;
		}
		for (j = 0; j < i; j++) {
			if (gpuvm_handles[j] == gpuvm_handles[i]) {
				ERR("iegd: duplicate gpuvm_handle %u at indices %u and %u\n", gpuvm_handles[i], j, i);
				return -EINVAL;
			}
		}
	}

	return 0;
}

/**
 * @brief Pre-extracts all user-space nested data (gpuvm_handles array, batch buffer
 * addresses array) to kernel buffers BEFORE passing to HAL. This ensures
 * HAL functions never directly access user-space memory, maintaining proper
 * architectural separation between IAL (user boundary) and HAL (kernel).
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for execution state
 * @param arg User-space pointer to struct iegd_exec_batchbuffer in/out
 * @return 0 on success, negative errno on copy or execution failure
 */
long iegd_ioctl_exec_batchbuffer(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_exec_batchbuffer exec_batchbuffer;
	u32 *kernel_gpuvm_handles = NULL;
	u32 *kernel_batch_handles = NULL;
	struct iegd_exec_fence *kernel_fences = NULL;
	u64 original_gpuvm_handles = 0;
	u64 original_batch_handles = 0;
	u64 original_fences = 0;
	int ret = 0;

	DBG("iegd: IOCTL_EXEC_BATCHBUFFER called\n");
	if (copy_from_user(&exec_batchbuffer, (void __user *)arg, sizeof(exec_batchbuffer))) {
		ERR("iegd: Failed to copy exec_batchbuffer from user space\n");
		return -EFAULT;
	}

	/*
	 * Sanity-check userspace-supplied counts before any allocation or
	 * copy_from_user.  Without these, a malicious caller could request
	 * very large arrays and trigger memory pressure / DoS.
	 */
	if (exec_batchbuffer.gpuvm_handle_count == 0 || exec_batchbuffer.gpuvm_handle_count > IEGD_EXEC_MAX_GPUVM_HANDLES) {
		ERR("iegd: gpuvm_handle_count %u out of range (1..%u)\n", exec_batchbuffer.gpuvm_handle_count,
			IEGD_EXEC_MAX_GPUVM_HANDLES);
		return -EINVAL;
	}
	if (exec_batchbuffer.num_batchbuffers == 0 || exec_batchbuffer.num_batchbuffers > IEGD_HW_ENGINE_MAX_INSTANCE) {
		ERR("iegd: num_batchbuffers %u out of range (1..%u)\n", exec_batchbuffer.num_batchbuffers,
			IEGD_HW_ENGINE_MAX_INSTANCE);
		return -EINVAL;
	}
	if (!exec_batchbuffer.gpuvm_handles) {
		ERR("iegd: gpuvm_handles pointer is NULL\n");
		return -EINVAL;
	}
	if (!exec_batchbuffer.batch_handles) {
		ERR("iegd: batch_handles pointer is NULL\n");
		return -EINVAL;
	}
	if (exec_batchbuffer.flags & ~iegd_exec_batchbuffer_valid_flags_mask()) {
		ERR("iegd: invalid exec_batchbuffer flags 0x%x\n", exec_batchbuffer.flags);
		return -EINVAL;
	}
	if (exec_batchbuffer.num_fences > iegd_exec_batchbuffer_max_fences()) {
		ERR("iegd: num_fences %u out of range (0..%u)\n", exec_batchbuffer.num_fences,
			iegd_exec_batchbuffer_max_fences());
		return -EINVAL;
	}
	if (exec_batchbuffer.num_fences && !exec_batchbuffer.fences) {
		ERR("iegd: fences pointer is NULL with num_fences %u\n", exec_batchbuffer.num_fences);
		return -EINVAL;
	}

	/* Extract user-space arrays to kernel buffers before calling HAL. */
	kernel_gpuvm_handles = oal_malloc_array(exec_batchbuffer.gpuvm_handle_count, sizeof(u32));
	if (!kernel_gpuvm_handles) {
		return -ENOMEM;
	}
	if (copy_from_user(kernel_gpuvm_handles, u64_to_user_ptr(exec_batchbuffer.gpuvm_handles),
					   exec_batchbuffer.gpuvm_handle_count * sizeof(u32))) {
		ERR("iegd: Failed to copy gpuvm_handles from user space\n");
		ret = -EFAULT;
		goto err_gpuvm_handles;
	}
	original_gpuvm_handles = exec_batchbuffer.gpuvm_handles;
	exec_batchbuffer.gpuvm_handles = (u64)kernel_gpuvm_handles;

	kernel_batch_handles = oal_malloc_array(exec_batchbuffer.num_batchbuffers, sizeof(u32));
	if (!kernel_batch_handles) {
		ERR("iegd: Failed to allocate kernel buffer for batch_handles\n");
		ret = -ENOMEM;
		goto err_gpuvm_handles;
	}
	if (copy_from_user(kernel_batch_handles, u64_to_user_ptr(exec_batchbuffer.batch_handles),
					   exec_batchbuffer.num_batchbuffers * sizeof(u32))) {
		ERR("iegd: Failed to copy batch_handles from user space\n");
		ret = -EFAULT;
		goto err_batch_handles;
	}
	original_batch_handles = exec_batchbuffer.batch_handles;
	exec_batchbuffer.batch_handles = (u64)kernel_batch_handles;

	/* Extract the optional in-fence array (0..IEGD_EXEC_MAX_FENCES). */
	if (exec_batchbuffer.num_fences && exec_batchbuffer.fences) {
		kernel_fences = oal_malloc_array(exec_batchbuffer.num_fences, sizeof(struct iegd_exec_fence));
		if (!kernel_fences) {
			ret = -ENOMEM;
			goto err_batch_handles;
		}
		if (copy_from_user(kernel_fences, u64_to_user_ptr(exec_batchbuffer.fences),
						   exec_batchbuffer.num_fences * sizeof(struct iegd_exec_fence))) {
			ERR("iegd: Failed to copy fences from user space\n");
			ret = -EFAULT;
			goto err_fences;
		}
		original_fences = exec_batchbuffer.fences;
		exec_batchbuffer.fences = (u64)kernel_fences;
	} else {
		exec_batchbuffer.num_fences = 0;
		exec_batchbuffer.fences = 0;
	}

	ret = validate_batch_gpuvm_handles(&exec_batchbuffer);
	if (ret) {
		ERR("iegd: validate_batch_gpuvm_handles failed\n");
		goto err_fences;
	}

	ret = iegd_exec_batchbuffer_ioctl(dev, &exec_batchbuffer, iegd_priv);

	if (ret < 0) {
		ERR("iegd: Failed to execute batchbuffer\n");
		goto err_fences;
	}

	/* Restore original user pointers before copying results back */
	exec_batchbuffer.gpuvm_handles = original_gpuvm_handles;
	exec_batchbuffer.batch_handles = original_batch_handles;
	exec_batchbuffer.fences = original_fences;
	oal_free(kernel_gpuvm_handles);
	oal_free(kernel_batch_handles);
	oal_free(kernel_fences);

	if (copy_to_user((void __user *)arg, &exec_batchbuffer, sizeof(exec_batchbuffer))) {
		/* Submission succeeded; best-effort copy of results back to userspace */
		ERR("iegd: Failed to copy exec_batchbuffer results to user space\n");
		ret = -EFAULT;
	}

	return ret;
err_fences:
	oal_free(kernel_fences);
err_batch_handles:
	oal_free(kernel_batch_handles);
err_gpuvm_handles:
	oal_free(kernel_gpuvm_handles);
	return ret;
}

/**
 * @brief Handle IEGD_IOCTL_WAIT_SEQNO to wait for a job seqno
 * @param dev Pointer to the IEGD device
 * @param iegd_priv Per-file private data for the calling process
 * @param arg User-space pointer to struct iegd_wait_seqno in/out
 * @return 0 on success, -ETIME on timeout, negative errno otherwise
 */
long iegd_ioctl_wait_seqno(struct iegd_device *dev, struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_wait_seqno wait_seqno;
	int ret = 0;

	DBG("iegd: IOCTL_WAIT_SEQNO called\n");
	if (copy_from_user(&wait_seqno, (void __user *)arg, sizeof(wait_seqno))) {
		return -EFAULT;
	}

	ret = iegd_wait_seqno_ioctl(dev, &wait_seqno, iegd_priv);

	if (copy_to_user((void __user *)arg, &wait_seqno, sizeof(wait_seqno))) {
		return -EFAULT;
	}

	return ret;
}

long iegd_ioctl_debug_wedge(struct iegd_device *dev, UNUSED struct iegd_file_private *iegd_priv,
							UNUSED unsigned long arg)
{
	/*
	 * Debug-only knob that force-wedges the device to exercise the
	 * recovery path.  Wedging is a device-wide denial of service, so
	 * restrict it to privileged callers — without this gate any process
	 * able to open /dev/iegd could take the GPU down.
	 */
	if (!oal_capable(OAL_CAP_SYS_ADMIN)) {
		return -EPERM;
	}

	INFO("iegd: IOCTL_DEBUG_WEDGE — forcing device wedge for recovery test\n");
	iegd_device_declare_wedged(dev);
	return 0;
}

/*
 * iegd_ioctl_get_telemetry - Return the full telemetry snapshot in one call:
 * device identity, GT frequency (+range), throttle reasons, GPU busy %,
 * per-engine utilization, GPU memory usage, and reset count.
 */
long iegd_ioctl_get_telemetry(struct iegd_device *dev, UNUSED struct iegd_file_private *iegd_priv, unsigned long arg)
{
	struct iegd_telemetry_snapshot_user out;
	struct iegd_telemetry_snapshot snapshot;
	struct iegd_gpu_utilization util;
	s64 used = 0;
	int ret = 0, i = 0;

	memset(&out, 0, sizeof(out));
	memset(&snapshot, 0, sizeof(snapshot));

	/* Fill identity, frequency (+range), and throttle fields. */
	ret = iegd_telemetry_get_snapshot(dev, &snapshot);
	if (ret < 0) {
		return ret;
	}

	strscpy(out.platform_name, snapshot.platform_name, sizeof(out.platform_name));
	strscpy(out.driver_version, DRIVER_VERSION, sizeof(out.driver_version));
	out.vendor_id = (u16)dev->pdev->vendor;
	out.device_id = snapshot.device_id;
	out.revision = dev->pdev->revision;
	out.num_gts = snapshot.num_gts;
	out.guc_fw_major = dev->guc.fw.major;
	out.guc_fw_minor = dev->guc.fw.minor;
	out.guc_fw_patch = dev->guc.fw.patch;
	out.freq_actual_mhz = snapshot.freq_actual_mhz;
	out.freq_requested_mhz = snapshot.freq_requested_mhz;
	out.freq_max_mhz = snapshot.freq_max_mhz;
	out.freq_min_mhz = snapshot.freq_min_mhz;
	out.freq_rpe_mhz = snapshot.freq_rpe_mhz;
	out.freq_rpa_mhz = snapshot.freq_rpa_mhz;
	out.freq_min_op_mhz = snapshot.freq_min_op_mhz;
	out.freq_max_op_mhz = snapshot.freq_max_op_mhz;
	out.rc6_residency_ms = snapshot.rc6_residency_ms;
	out.gt_cstate = (u8)snapshot.gt_cstate;
	out.num_dss = snapshot.num_dss;
	out.eus_per_dss = snapshot.eus_per_dss;
	out.total_eus = snapshot.total_eus;
	out.throttle_reasons = snapshot.throttle_reasons;

	/* Overall + per-engine utilization (submit/complete timing). */
	ret = iegd_pmu_get_utilization(dev, &util);
	if (ret == 0) {
		out.gpu_busy_pct = util.gpu_busy_pct;
		/* ABI and PMU engine tables must stay the same length (asserted below). */
		for (i = 0; i < IEGD_ENGINE_MAX; i++) {
			out.engines[i].active_ns = util.engines[i].active_ns;
			out.engines[i].total_ns = util.engines[i].total_ns;
			out.engines[i].utilization_pct = util.engines[i].utilization_pct;
			out.engines[i].timestamp_ns = util.engines[i].timestamp_ns;
		}
	}

	/*
	 * GPU memory: committed buffer-object bytes against the GGTT aperture span.
	 * No dedicated VRAM on the iGPU; both are reported for aperture occupancy.
	 */
	out.mem_total_bytes = dev->ggtt.size;
	used = atomic64_read(&dev->mem_committed_bytes);
	out.mem_used_bytes = used > 0 ? (u64)used : 0;

	out.reset_count = (u32)oal_atomic_read(&dev->gt_reset_count);

	/*
	 * Sample time of the cold-read GT state (residency, frequency, C-state),
	 * stamped inside iegd_telemetry_get_snapshot before the force-wake throttle
	 * read.  Userspace uses it for time-delta calculations (e.g. RC6 residency
	 * %) against those cold-sampled values.
	 */
	out.timestamp_ns = snapshot.timestamp_ns;

	if (copy_to_user((void __user *)arg, &out, sizeof(out))) {
		return -EFAULT;
	}

	return 0;
}
