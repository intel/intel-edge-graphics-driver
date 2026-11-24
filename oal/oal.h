/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#ifndef OAL_H
#define OAL_H

#include <linux/types.h>
#include <linux/bits.h>
#include <linux/bitops.h>
#include <linux/compiler.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/cdev.h>
#include <linux/pci.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/vgaarb.h>
#include <linux/highmem.h>
#include <linux/vmalloc.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/ctype.h>
#include <linux/ktime.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/firmware.h>
#include <linux/circ_buf.h>
#include <linux/dma-mapping.h>
#include <linux/bitfield.h>
#include <linux/workqueue.h>
#include <linux/iopoll.h>
#include <linux/idr.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <asm/set_memory.h>
#include "iegd_types.h"
#include "cmn_reg_defs.h"
#include "debug.h"

/* OAL-owned type aliases used by HAL to avoid direct Linux type exposure. */
typedef struct mutex oal_mutex_t;
typedef struct kref oal_kref_t;
typedef struct page oal_page_t;
typedef struct oal_sg_table oal_sg_table_t;
typedef struct list_head oal_list_head_t;
typedef struct work_struct oal_work_t;
typedef struct delayed_work oal_delayed_work_t;
typedef struct pci_dev oal_pci_dev_t;
typedef struct device oal_device_t;
typedef struct vm_area_struct oal_vm_area_t;
typedef struct cdev oal_cdev_t;
typedef struct class oal_class_t;
typedef struct file oal_file_t;
typedef struct inode oal_inode_t;
typedef struct file_operations oal_file_ops_t;
typedef struct pci_device_id oal_pci_device_id_t;
typedef struct pci_driver oal_pci_driver_t;
typedef struct firmware oal_firmware_t;
typedef irqreturn_t oal_irqreturn_t;
typedef irq_handler_t oal_irq_handler_fn_t;
typedef dma_addr_t oal_dma_addr_t;
typedef enum oal_dma_direction
{
	OAL_DMA_TO_DEVICE,
	OAL_DMA_FROM_DEVICE,
	OAL_DMA_BIDIRECTIONAL,
} oal_dma_direction_t;
typedef int (*oal_sg_segment_callback_t)(oal_dma_addr_t dma_address, size_t length, void *data);
typedef resource_size_t oal_resource_size_t;
typedef loff_t oal_loff_t;
typedef dev_t oal_dev_t;
typedef void __iomem oal_iomem_t;
typedef ktime_t oal_ktime_t;
typedef wait_queue_head_t oal_waitqueue_head_t;
typedef spinlock_t oal_spinlock_t;
typedef unsigned long oal_timeout_deadline_t;
typedef __poll_t oal_poll_t;

#define UNUSED __maybe_unused
#define UNUSED_VAR(x) (void)(x)

#define oal_memcpy memcpy
#define oal_memset memset
#define oal_offsetof offsetof
#define oal_container_of container_of
#define oal_snprintf snprintf

#define oal_kcalloc kcalloc
#define oal_kmap kmap
#define oal_kunmap kunmap
#define oal_vmap vmap
#define oal_vunmap vunmap
#define oal_vmalloc_to_page vmalloc_to_page
#define oal_alloc_page alloc_page
#define oal_alloc_pages alloc_pages
#define oal___free_page __free_page
#define oal_page_to_phys page_to_phys
#define oal_dma_map_page dma_map_page
#define oal_dma_unmap_page dma_unmap_page
#define oal_dma_set_mask_and_coherent dma_set_mask_and_coherent
#define oal_set_pages_array_wc set_pages_array_wc
#define oal_set_pages_array_wb set_pages_array_wb
#define oal_split_page split_page
#define oal_get_order get_order
#define oal_fls __fls
#define oal_free_page __free_page

/*
 * Return true when a DMA mapping request failed for @dev.
 * Porting backends should keep DMA-error policy inside OAL.
 */
static inline bool oal_dma_mapping_error(oal_device_t *dev, oal_dma_addr_t addr)
{
	return dma_mapping_error(dev, addr);
}

/* Timing operations */
#define oal_ktime_get ktime_get
#define oal_ktime_add_ms ktime_add_ms
#define oal_ktime_add_us ktime_add_us
#define oal_ktime_before ktime_before
#define oal_ktime_after ktime_after
#define oal_ktime_sub ktime_sub
#define oal_ktime_to_ns ktime_to_ns
#define oal_nsecs_to_jiffies nsecs_to_jiffies
#define oal_max_schedule_timeout MAX_SCHEDULE_TIMEOUT

/* Logging operations */
#define oal_err pr_err
#define oal_warn pr_warn
#define oal_info pr_info

/* Mutex operations */
#define oal_mutex struct mutex
#define oal_mutex_init mutex_init
#define oal_mutex_lock mutex_lock
#define oal_mutex_unlock mutex_unlock
#define oal_mutex_trylock mutex_trylock
#define oal_mutex_destroy mutex_destroy

/* Spinlock operations */
#define oal_spin_lock_init spin_lock_init
#define oal_spin_lock spin_lock
#define oal_spin_unlock spin_unlock
#define oal_spin_lock_irqsave spin_lock_irqsave
#define oal_spin_unlock_irqrestore spin_unlock_irqrestore

/* Waitqueue operations */
#define oal_init_waitqueue_head init_waitqueue_head
#define oal_wake_up wake_up
#define oal_wake_up_all wake_up_all
#define oal_wait_event_interruptible wait_event_interruptible
#define oal_wait_event_timeout wait_event_timeout
#define oal_msecs_to_jiffies msecs_to_jiffies

/* Poll operations */
#define oal_poll_wait poll_wait

/*
 * Firmware operations.
 *
 * Porting contract:
 * - oal_request_firmware() may block and must not be called from IRQ context.
 * - On success, @*fw points to an immutable image that remains valid until
 *   oal_release_firmware() is called.
 * - oal_release_firmware() must be safe to call with NULL.
 * - oal_firmware_data()/oal_firmware_size() are valid only while the
 *   firmware handle is held.
 */
static inline int oal_request_firmware(const oal_firmware_t **fw, const char *name, oal_device_t *dev)
{
	return request_firmware(fw, name, dev);
}

static inline void oal_release_firmware(const oal_firmware_t *fw)
{
	if (!fw) {
		return;
	}

	release_firmware(fw);
}

/* Return immutable firmware bytes for a valid firmware handle. */
static inline const void *oal_firmware_data(const oal_firmware_t *fw) { return fw->data; }

/* Return firmware image size in bytes for a valid firmware handle. */
static inline size_t oal_firmware_size(const oal_firmware_t *fw) { return fw->size; }

/*
 * Deadline helpers keep scheduler tick math inside OAL.
 *
 * Porting contract:
 * - These helpers operate in scheduler ticks and return values suitable
 *   for wait_event_timeout-like APIs.
 * - Deadlines are absolute and wrap-safe; callers should not perform
 *   direct tick subtraction in HAL code.
 */
static inline oal_timeout_deadline_t oal_timeout_deadline_ms(unsigned int timeout_ms)
{
	return jiffies + oal_msecs_to_jiffies(timeout_ms);
}

/* Return remaining ticks until @deadline, or 0 when expired. */
static inline long oal_timeout_remaining(oal_timeout_deadline_t deadline)
{
	if (time_after_eq(jiffies, deadline)) {
		return 0;
	}

	return (long)(deadline - jiffies);
}

/* Return remaining ticks clamped to @max_wait (for sub-timeout polling). */
static inline long oal_timeout_remaining_clamped(oal_timeout_deadline_t deadline, long max_wait)
{
	return min_t(long, oal_timeout_remaining(deadline), max_wait);
}

/* IDR operations
 * FIXME: These need to be removed once iegd_idr gains
 * equivalent ops such as idr_for_each_entry.
 */
#define oal_idr idr
#define oal_idr_init idr_init
#define oal_idr_alloc idr_alloc
#define oal_idr_find idr_find
#define oal_idr_remove idr_remove
#define oal_idr_destroy idr_destroy
#define oal_idr_replace idr_replace
#define oal_idr_for_each_entry idr_for_each_entry
#define oal_idr_get_next idr_get_next

/* IDA operations */
#define oal_ida ida
#define oal_ida_init ida_init
#define oal_ida_alloc_max ida_alloc_max
#define oal_ida_free ida_free
#define oal_ida_destroy ida_destroy

/* Bitmap operations */
#define oal_bitmap_zalloc bitmap_zalloc
#define oal_bitmap_free bitmap_free
#define oal_bitmap_find_free_region bitmap_find_free_region
#define oal_bitmap_release_region bitmap_release_region

/* List operations */
#define oal_init_list_head INIT_LIST_HEAD
#define oal_list_add_tail list_add_tail
#define oal_list_del_init list_del_init
#define oal_list_empty list_empty
#define oal_list_for_each_entry_safe list_for_each_entry_safe

/* Workqueue operations */
typedef struct workqueue_struct oal_workqueue_t;
#define oal_init_work INIT_WORK
#define oal_cancel_work_sync cancel_work_sync
#define oal_alloc_workqueue alloc_workqueue
#define oal_destroy_workqueue destroy_workqueue
#define oal_queue_work queue_work
#define oal_schedule_work schedule_work
#define oal_wait_event_interruptible_timeout wait_event_interruptible_timeout
#define oal_init_delayed_work INIT_DELAYED_WORK
#define oal_schedule_delayed_work schedule_delayed_work
#define oal_cancel_delayed_work_sync cancel_delayed_work_sync
#define oal_mod_delayed_work mod_delayed_work

/*
 * Queue work on the OAL high-priority system worker.
 *
 * Porting contract:
 * - Must be callable from IRQ and process context.
 * - Return true only when @work was queued by this call.
 * - Backend should provide low-latency deferred execution suitable for
 *   interrupt follow-up work.
 */
static inline bool oal_queue_highpri_system_work(oal_work_t *work) { return oal_queue_work(system_highpri_wq, work); }

/* Debug assertions */
#define oal_warn_on WARN_ON

/* Delay operations */
#include <linux/sched/clock.h>
#define oal_local_clock local_clock
#define oal_udelay udelay
#define oal_usleep_range usleep_range
#define oal_mdelay mdelay
#define oal_msleep msleep
#define oal_read_poll_timeout read_poll_timeout

/* Atomic operations */
#define oal_atomic_t atomic_t
#define oal_atomic_read atomic_read
#define oal_atomic_set atomic_set
#define oal_atomic_inc atomic_inc
#define oal_atomic_inc_return atomic_inc_return
#define oal_atomic_dec atomic_dec
#define oal_atomic_try_cmpxchg atomic_try_cmpxchg
#define oal_atomic_or atomic_or
#define oal_atomic_and atomic_and
#define oal_atomic_xchg atomic_xchg
#define oal_atomic64_t atomic64_t
#define oal_atomic64_set atomic64_set
#define oal_atomic64_read atomic64_read
#define oal_atomic64_sub atomic64_sub
#define oal_atomic64_try_cmpxchg atomic64_try_cmpxchg
#define oal_atomic64_inc_return atomic64_inc_return

/* Memory ordering and one-time access operations */
#define oal_read_once READ_ONCE
#define oal_write_once WRITE_ONCE
#define oal_mb mb
#define oal_rmb rmb
#define oal_wmb wmb

/* Assertion / debug macros */
#define OAL_BUG_ON(cond) BUG_ON(cond)
#define OAL_WARN_ON(cond) WARN_ON(cond)
#define OAL_WARN_ON_ONCE(cond) WARN_ON_ONCE(cond)
#define OAL_BUILD_BUG_ON(cond) BUILD_BUG_ON(cond)
#define OAL_BUILD_BUG_ON_ZERO(cond) BUILD_BUG_ON_ZERO(cond)

/* IRQ / MSI plumbing */
#define OAL_PCI_IRQ_MSI PCI_IRQ_MSI
#define OAL_PCI_IRQ_MSIX PCI_IRQ_MSIX
#define oal_noop_llseek noop_llseek

static inline bool oal_is_err(const void *ptr) { return IS_ERR(ptr); }

static inline long oal_ptr_err(const void *ptr) { return PTR_ERR(ptr); }

static inline void *oal_err_ptr(long error) { return ERR_PTR(error); }

static inline int oal_pci_alloc_irq_vectors(oal_pci_dev_t *pdev, unsigned int min_vecs, unsigned int max_vecs,
											unsigned int flags)
{
	return pci_alloc_irq_vectors(pdev, min_vecs, max_vecs, flags);
}

static inline void oal_pci_free_irq_vectors(oal_pci_dev_t *pdev) { pci_free_irq_vectors(pdev); }

static inline int oal_pci_irq_vector(oal_pci_dev_t *pdev, unsigned int nr) { return pci_irq_vector(pdev, nr); }

static inline bool oal_pci_msix_enabled(oal_pci_dev_t *pdev) { return pdev->msix_enabled; }

static inline int oal_request_irq(unsigned int irq, oal_irq_handler_fn_t handler, unsigned long flags, const char *name,
								  void *dev_id)
{
	return request_irq(irq, handler, flags, name, dev_id);
}

static inline void oal_free_irq(unsigned int irq, void *dev_id) { free_irq(irq, dev_id); }

static inline int oal_pci_enable_device(oal_pci_dev_t *pdev) { return pci_enable_device(pdev); }

static inline void oal_pci_disable_device(oal_pci_dev_t *pdev) { pci_disable_device(pdev); }

static inline void oal_pci_set_master(oal_pci_dev_t *pdev) { pci_set_master(pdev); }

static inline int oal_device_uevent_change(oal_device_t *dev, char *envp[])
{
	return kobject_uevent_env(&dev->kobj, KOBJ_CHANGE, envp);
}

static inline u32 oal_pci_vendor_id(oal_pci_dev_t *pdev) { return pdev->vendor; }

static inline u32 oal_pci_device_id(oal_pci_dev_t *pdev) { return pdev->device; }

static inline const char *oal_pci_name(oal_pci_dev_t *pdev) { return pci_name(pdev); }

static inline oal_device_t *oal_pci_dev_to_device(oal_pci_dev_t *pdev) { return &pdev->dev; }

static inline unsigned long oal_pci_resource_flags(oal_pci_dev_t *pdev, int bar)
{
	return pci_resource_flags(pdev, bar);
}

static inline int oal_pci_request_region(oal_pci_dev_t *pdev, int bar, const char *name)
{
	return pci_request_region(pdev, bar, name);
}

static inline void oal_pci_release_region(oal_pci_dev_t *pdev, int bar) { pci_release_region(pdev, bar); }

static inline oal_resource_size_t oal_pci_resource_len(oal_pci_dev_t *pdev, int bar)
{
	return pci_resource_len(pdev, bar);
}

static inline oal_resource_size_t oal_pci_resource_start(oal_pci_dev_t *pdev, int bar)
{
	return pci_resource_start(pdev, bar);
}

static inline oal_iomem_t *oal_pci_iomap(oal_pci_dev_t *pdev, int bar, oal_resource_size_t maxlen)
{
	return pci_iomap(pdev, bar, maxlen);
}

static inline void oal_iounmap(oal_iomem_t *addr) { iounmap(addr); }

static inline void oal_pci_set_drvdata(oal_pci_dev_t *pdev, void *data) { pci_set_drvdata(pdev, data); }

static inline void *oal_pci_get_drvdata(oal_pci_dev_t *pdev) { return pci_get_drvdata(pdev); }

static inline void oal_vga_disable_legacy_decoding(oal_pci_dev_t *pdev)
{
	vga_set_legacy_decoding(pdev, VGA_RSRC_NONE);
}

static inline void oal_cdev_init(oal_cdev_t *cdev, const oal_file_ops_t *fops) { cdev_init(cdev, fops); }

static inline void oal_cdev_set_owner(oal_cdev_t *cdev, struct module *owner) { cdev->owner = owner; }

static inline int oal_cdev_add(oal_cdev_t *cdev, oal_dev_t devno, unsigned int count)
{
	return cdev_add(cdev, devno, count);
}

static inline void oal_cdev_del(oal_cdev_t *cdev) { cdev_del(cdev); }

static inline oal_class_t *oal_class_create(const char *name) { return class_create(name); }

static inline void oal_class_destroy(oal_class_t *classp) { class_destroy(classp); }

static inline oal_device_t *oal_device_create(oal_class_t *classp, oal_device_t *parent, oal_dev_t devno, void *drvdata,
											  const char *name)
{
	return device_create(classp, parent, devno, drvdata, "%s", name);
}

static inline void oal_device_destroy(oal_class_t *classp, oal_dev_t devno) { device_destroy(classp, devno); }

static inline int oal_alloc_chrdev_region(oal_dev_t *devt, unsigned int baseminor, unsigned int count, const char *name)
{
	return alloc_chrdev_region(devt, baseminor, count, name);
}

static inline void oal_unregister_chrdev_region(oal_dev_t devt, unsigned int count)
{
	unregister_chrdev_region(devt, count);
}

static inline int oal_pci_register_driver(oal_pci_driver_t *driver) { return pci_register_driver(driver); }

static inline void oal_pci_unregister_driver(oal_pci_driver_t *driver) { pci_unregister_driver(driver); }

/**
 * oal_for_each_if - conditionally execute the following statement
 * @condition: boolean expression; if false, the following statement is skipped
 *
 * Intended for use inside a for-loop body to skip iterations that don't match
 * a bitmask or predicate, without needing an explicit 'continue'.  Used by
 * for_each_cx0_lane_in_mask() in display_phy.c to skip lanes not set in the
 * lane_mask argument.
 *
 * Example:
 *   for (i = 0; i < N; i++)
 *       oal_for_each_if(mask & BIT(i))
 *           do_work(i);
 */
#define oal_for_each_if(condition)                                                                                     \
	if (!(condition)) {                                                                                                \
	} else

/* Reference counting */
#define oal_kref_init kref_init
#define oal_kref_get kref_get
#define oal_kref_get_unless_zero kref_get_unless_zero
#define oal_kref_put kref_put

/* IRQ work */
#include <linux/irq_work.h>
#include <linux/capability.h>
typedef struct irq_work oal_irq_work_t;
#define oal_init_irq_work init_irq_work
#define oal_irq_work_queue irq_work_queue
#define oal_irq_work_sync irq_work_sync

/* Capability checks */
#define OAL_CAP_SYS_NICE CAP_SYS_NICE
#define OAL_CAP_SYS_ADMIN CAP_SYS_ADMIN
static inline bool oal_capable(int cap) { return capable(cap); }

/* Memory management */
void *oal_zalloc(size_t size);
void *oal_malloc(size_t size);
void *oal_kvmalloc_array(size_t nr_objects, size_t size);
void *oal_malloc_array(size_t nr_objects, size_t size);
void oal_free(void *ptr);
void oal_kvfree(void *ptr);
int oal_sg_table_alloc_from_pages(oal_sg_table_t **table, oal_page_t **pages, unsigned int n_pages, unsigned long size);
void oal_sg_table_free(oal_sg_table_t **table);
int oal_sg_table_map(oal_device_t *dev, oal_sg_table_t *table, oal_dma_direction_t direction);
int oal_sg_table_for_each_dma_segment(oal_sg_table_t *table, oal_sg_segment_callback_t callback, void *data);

/**
 * @brief Write a 32-bit value to a MMIO register at a raw byte offset.
 *
 * @param mmio_base Base address of MMIO region.
 * @param offset    Byte offset from mmio_base.
 * @param value     Value to write.
 */
static inline void oal_mmio_write32_offset(oal_iomem_t *mmio_base, u32 offset, u32 value)
{
	writel(value, mmio_base + offset);
}

/**
 * @brief Read a 32-bit value from a MMIO register at a raw byte offset.
 *
 * @param mmio_base Base address of MMIO region.
 * @param offset    Byte offset from mmio_base.
 * @return Value read from the register.
 */
static inline u32 oal_mmio_read32_offset(oal_iomem_t *mmio_base, u32 offset) { return readl(mmio_base + offset); }

/**
 * @brief Write a 32-bit value to a MMIO register.
 *
 * @param mmio_base Base address of MMIO region.
 * @param reg Register structure containing the offset.
 * @param value Value to write.
 */
static inline void mmio_write32(oal_iomem_t *mmio_base, struct xe_reg reg, u32 value)
{
	DBG("MMIO Write: Addr=0x%X, Value=0x%X\n", reg.addr, value);
	oal_mmio_write32_offset(mmio_base, reg.addr, value);
}

/**
 * @brief Read a 32-bit value from a MMIO register.
 *
 * @param mmio_base Base address of MMIO region.
 * @param reg Register structure containing the offset.
 * @return Value read from the register.
 */
static inline u32 mmio_read32(oal_iomem_t *mmio_base, struct xe_reg reg)
{
	u32 value = oal_mmio_read32_offset(mmio_base, reg.addr);
	DBG("MMIO Read: Addr=0x%X, Value=0x%X\n", reg.addr, value);
	return value;
}

/**
 * oal_hweight8() - Count set bits in an 8-bit value.
 * @val: Value whose bits are to be counted.
 *
 * Pure bitwise popcount; no kernel headers required.
 *
 * Return: Number of set bits (0–8).
 */
static inline int oal_hweight8(u8 val)
{
	val = val - ((val >> 1) & 0x55u);
	val = (val & 0x33u) + ((val >> 2) & 0x33u);
	return (int)((val + (val >> 4)) & 0x0Fu);
}

/**
 * oal_ilog2() - Integer base-2 logarithm (floor) of a positive value.
 * @val: Positive (non-zero) unsigned integer.
 *
 * Uses the GCC/Clang __builtin_clz() intrinsic; __builtin_clz(0) is undefined
 * behavior, so passing zero triggers WARN_ON_ONCE and returns 0 as a safe
 * fallback.
 *
 * Return: floor(log2(@val)), or 0 if @val is zero (with a kernel warning).
 */
static inline int oal_ilog2(unsigned int val)
{
	if (OAL_WARN_ON_ONCE(val == 0)) {
		return 0;
	}
	return (int)(sizeof(unsigned int) * 8) - 1 - __builtin_clz(val);
}

#endif /* OAL_H */
