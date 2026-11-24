/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _IEGD_RENDER_H_
#define _IEGD_RENDER_H_

struct iegd_device;
struct iegd_buffer_object;
struct iegd_gpuvm;
struct iegd_file_private;

#if IEGD_ENABLE_RENDER

#include "ppgtt.h"

int iegd_render_device_init(struct iegd_device *dev);
void iegd_render_device_fini(struct iegd_device *dev);
bool iegd_render_file_priv_init(struct iegd_file_private *priv);
void iegd_render_file_priv_close(struct iegd_file_private *priv);
void iegd_render_file_priv_pre_fini(struct iegd_file_private *priv);
void iegd_render_file_priv_post_fini(struct iegd_file_private *priv);
int iegd_render_gpuvm_init(struct iegd_file_private *priv, struct iegd_gpuvm *gpuvm, struct iegd_buffer_object *bo,
						   bool bind, bool alloc_va);
void iegd_render_gpuvm_fini(struct iegd_gpuvm *gpuvm);
void iegd_render_gpuvm_unpin(struct iegd_file_private *priv, struct iegd_gpuvm *gpuvm);
u64 iegd_render_gpuvm_gpu_addr(const struct iegd_gpuvm *gpuvm);
void iegd_render_irq_dispatch(struct iegd_device *dev, u32 master_ctl);
void iegd_render_irq_postinstall(struct iegd_device *dev);
void iegd_render_cancel_recovery_workers(struct iegd_device *dev);
long iegd_ioctl_exec_queue_create(struct iegd_device *dev, struct iegd_file_private *priv, unsigned long arg);
long iegd_ioctl_exec_queue_destroy(struct iegd_device *dev, struct iegd_file_private *priv, unsigned long arg);
long iegd_ioctl_exec_batchbuffer(struct iegd_device *dev, struct iegd_file_private *priv, unsigned long arg);
long iegd_ioctl_wait_seqno(struct iegd_device *dev, struct iegd_file_private *priv, unsigned long arg);
long iegd_ioctl_debug_wedge(struct iegd_device *dev, struct iegd_file_private *priv, unsigned long arg);
long iegd_ioctl_get_telemetry(struct iegd_device *dev, struct iegd_file_private *priv, unsigned long arg);

#define IEGD_RENDER_ONLY(...) __VA_ARGS__
#define IEGD_RENDER_DEVICE_INIT(dev)                                                                                   \
	((dev)->render_enabled ? iegd_render_device_init(dev) : ((dev)->has_flat_ccs = false, 0))
#define IEGD_RENDER_DEVICE_FINI(dev)                                                                                   \
	do {                                                                                                               \
		if ((dev)->render_enabled) {                                                                                   \
			iegd_render_device_fini(dev);                                                                              \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_EXEC_QUEUE_DRAIN(dev)                                                                              \
	do {                                                                                                               \
		if ((dev)->render_enabled) {                                                                                   \
			iegd_exec_queue_destroy_work_drain(dev);                                                                   \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_FILE_PRIV_INIT(priv) ((priv)->dev->render_enabled ? iegd_render_file_priv_init(priv) : true)
#define IEGD_RENDER_FILE_PRIV_CLOSE(priv)                                                                              \
	do {                                                                                                               \
		if ((priv)->render) {                                                                                          \
			iegd_render_file_priv_close(priv);                                                                         \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_FILE_PRIV_PRE_FINI(priv)                                                                           \
	do {                                                                                                               \
		if ((priv)->render) {                                                                                          \
			iegd_render_file_priv_pre_fini(priv);                                                                      \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_FILE_PRIV_POST_FINI(priv)                                                                          \
	do {                                                                                                               \
		if ((priv)->render) {                                                                                          \
			iegd_render_file_priv_post_fini(priv);                                                                     \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_GPUVM_INIT(priv, gpuvm, bo, bind, alloc_va)                                                        \
	((priv)->render ? iegd_render_gpuvm_init(priv, gpuvm, bo, bind, alloc_va) : ((bind) ? -EOPNOTSUPP : 0))
#define IEGD_RENDER_GPUVM_FINI(gpuvm)                                                                                  \
	do {                                                                                                               \
		if ((gpuvm)->render) {                                                                                         \
			iegd_render_gpuvm_fini(gpuvm);                                                                             \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_GPUVM_UNPIN(priv, gpuvm)                                                                           \
	do {                                                                                                               \
		if ((gpuvm)->render) {                                                                                         \
			iegd_render_gpuvm_unpin(priv, gpuvm);                                                                      \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_GPUVM_GPU_ADDR(gpuvm) ((gpuvm)->render ? iegd_render_gpuvm_gpu_addr(gpuvm) : 0ULL)
#define IEGD_RENDER_IRQ_DISPATCH(dev, master_ctl)                                                                      \
	do {                                                                                                               \
		if ((dev)->render_enabled) {                                                                                   \
			iegd_render_irq_dispatch(dev, master_ctl);                                                                 \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_IRQ_POSTINSTALL(dev)                                                                               \
	do {                                                                                                               \
		if ((dev)->render_enabled) {                                                                                   \
			iegd_render_irq_postinstall(dev);                                                                          \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_CANCEL_RECOVERY_WORKERS(dev)                                                                       \
	do {                                                                                                               \
		if ((dev)->render_enabled) {                                                                                   \
			iegd_render_cancel_recovery_workers(dev);                                                                  \
		}                                                                                                              \
	} while (0)
#define IEGD_RENDER_IOCTL_ENTRIES                                                                                      \
	{IEGD_IOCTL_EXEC_QUEUE_CREATE, iegd_ioctl_exec_queue_create, true},                                                \
		{IEGD_IOCTL_EXEC_QUEUE_DESTROY, iegd_ioctl_exec_queue_destroy, true},                                          \
		{IEGD_IOCTL_EXEC_BATCHBUFFER, iegd_ioctl_exec_batchbuffer, true},                                              \
		{IEGD_IOCTL_WAIT_SEQNO, iegd_ioctl_wait_seqno, true}, {IEGD_IOCTL_DEBUG_WEDGE, iegd_ioctl_debug_wedge, true},  \
		{IEGD_IOCTL_GET_TELEMETRY, iegd_ioctl_get_telemetry, true},

#else

#define IEGD_RENDER_ONLY(...)
/* No flat_ccs_probe() in display-only builds; assume unsupported rather
 * than risk IEGD_ALLOC_COMPRESSED on hardware without the BIOS carveout. */
#define IEGD_RENDER_DEVICE_INIT(dev) ((dev)->has_flat_ccs = false, 0)
#define IEGD_RENDER_DEVICE_FINI(dev)                                                                                   \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_EXEC_QUEUE_DRAIN(dev)                                                                              \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_FILE_PRIV_INIT(priv) (true)
#define IEGD_RENDER_FILE_PRIV_CLOSE(priv)                                                                              \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_FILE_PRIV_PRE_FINI(priv)                                                                           \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_FILE_PRIV_POST_FINI(priv)                                                                          \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_GPUVM_INIT(priv, gpuvm, bo, bind, alloc_va) ((bind) ? -EOPNOTSUPP : 0)
#define IEGD_RENDER_GPUVM_FINI(gpuvm)                                                                                  \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_GPUVM_UNPIN(priv, gpuvm)                                                                           \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_GPUVM_GPU_ADDR(gpuvm) (0ULL)
#define IEGD_RENDER_IRQ_DISPATCH(dev, master_ctl)                                                                      \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_IRQ_POSTINSTALL(dev)                                                                               \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_CANCEL_RECOVERY_WORKERS(dev)                                                                       \
	do {                                                                                                               \
	} while (0)
#define IEGD_RENDER_IOCTL_ENTRIES

#endif

#endif /* _IEGD_RENDER_H_ */
