/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "iegd_render.h"
#include "hal.h"
#include "idr.h"
#include "vam.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "exec_queue.h"
#include "file_priv.h"
#include "pciids.h"
#include "platform.h"
#include "device_platform.h"
#include "iegd_sysfs.h"

/*
 * __weak fallbacks for iegd_sysfs_init/fini(): used when IEGD_ENABLE_SYSFS=0
 * excludes ial/iegd_sysfs.c from the build, mirroring the pattern used for
 * display_dp_get_ops() / display_hdmi_get_ops() in display_init.c.
 */
int __weak iegd_sysfs_init(struct iegd_device *dev) { return 0; }
void __weak iegd_sysfs_fini(struct iegd_device *dev) {}

static const oal_pci_device_id_t iegd_pci_ids[] = {
	// clang-format off
	IEGD_PLATFORM_PCI_IDS
	{ }
	// clang-format on
};

MODULE_DEVICE_TABLE(pci, iegd_pci_ids);

/*
 * iegd_devnode - set device node permissions to 0660 (root:group rw, others none)
 *
 * Without this callback, class_create() defaults to 0666 (world-accessible).
 * Restricting to 0660 means only root and members of the owning group (typically
 * assigned by udev, e.g. "video") can open /dev/iegd, matching DRM convention.
 */
static char *iegd_devnode(const struct device *dev, umode_t *mode)
{
	if (mode) {
		*mode = 0660;
	}
	return NULL;
}

static const oal_file_ops_t iegd_fops = {
	.owner = THIS_MODULE,
	.open = iegd_open,
	.release = iegd_release,
	.read = iegd_read,
	.poll = iegd_poll,
	.mmap = iegd_mmap,
	.unlocked_ioctl = iegd_ioctl,
	.llseek = oal_noop_llseek,
};

/* Global variables for driver management */
static oal_dev_t iegd_devt;
static oal_class_t *iegd_class;

/**
 * @brief Release all requested PCI regions for a device.
 *
 * @param pdev Pointer to the PCI device structure.
 * @param dev Pointer to the IEGD device structure.
 */
static void iegd_release_requested_regions(oal_pci_dev_t *pdev, struct iegd_device *dev)
{
	for (int i = 0; i < MAX_BARS; i++) {
		if (dev->bar[i]) {
			INFO("iegd: Releasing BAR%d\n", i);
			oal_pci_release_region(pdev, i);
			dev->bar[i] = false;
		}
	}
}

/**
 * @brief PCI probe function called when a matching device is found.
 *
 * @param pdev Pointer to the PCI device structure.
 * @param id Pointer to the PCI device ID structure.
 * @return 0 on success, negative value on failure.
 */
static s32 iegd_pci_probe(oal_pci_dev_t *pdev, UNUSED const oal_pci_device_id_t *id)
{
	s32 ret = 0;
	struct iegd_device *iegd_dev = NULL;
	const struct iegd_platform_desc *platform_desc = NULL;

	INFO("iegd: Probing device %04x:%04x\n", oal_pci_vendor_id(pdev), oal_pci_device_id(pdev));

	/* Allocate device structure */
	iegd_dev = oal_zalloc(sizeof(struct iegd_device));
	if (!iegd_dev) {
		ERR("iegd: Failed to allocate device structure\n");
		return -ENOMEM;
	}
	oal_mutex_init(&iegd_dev->exec_queue_destroy_lock);
	iegd_dev->exec_queue_destroy_stopping = false;
	oal_atomic_set(&iegd_dev->exec_queue_destroy_count, 0);
	oal_init_waitqueue_head(&iegd_dev->exec_queue_destroy_wq);

	/* Initialize device structure */
	iegd_dev->pdev = pdev;

	/* Identify platform from PCI device ID table driver_data */
	platform_desc = (const struct iegd_platform_desc *)(uintptr_t)id->driver_data;
	if (!platform_desc) {
		ERR("iegd: Missing platform descriptor\n");
		ret = -ENODEV;
		goto err_free_dev;
	}
	iegd_dev->platform = platform_desc->platform;
	iegd_dev->platform_desc = platform_desc;
	iegd_dev->render_enabled = IEGD_ENABLE_RENDER && !platform_desc->device_ops->display_only;
	INFO("iegd: Platform: %s\n", platform_desc->name);

	/* Assume flat-CCS is disabled by default; flat_ccs_probe() enables
	 * or downgrades this as appropriate for flat-CCS platforms. */
	iegd_dev->has_flat_ccs = false;

	/* Enable PCI device */
	ret = oal_pci_enable_device(pdev);
	if (ret) {
		ERR("iegd: Failed to enable PCI device\n");
		goto err_free_dev;
	}

	/* Enable bus mastering for DMA operations */
	oal_pci_set_master(pdev);

	/* Set 46-bit DMA mask to match hardware address width and avoid
	 * SWIOTLB bounce buffering for pages above 4GB. */
	ret = oal_dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(46));
	if (ret) {
		ERR("iegd: Failed to set DMA mask: %d\n", ret);
		goto err_disable_device;
	}
	/* Request PCI regions */
	DBG("iegd: Requesting PCI regions for device %s\n", oal_pci_name(pdev));

	static const char *const bar_names[MAX_BARS] = {
		DRIVER_NAME "_bar0",
		DRIVER_NAME "_bar1",
		DRIVER_NAME "_bar2",
	};

	bool any_regions_obtained = false;
	for (int i = 0; i < MAX_BARS; i++) {
		if (oal_pci_resource_flags(pdev, i) & IORESOURCE_MEM) {
			ret = oal_pci_request_region(pdev, i, bar_names[i]);
			if (ret) {
				/* BAR 2 (LMEM) failure is non-fatal - may be reserved by firmware */
				if (i == 2) {
					INFO("iegd: BAR 2 (LMEM) already reserved (likely by firmware): %d\n", ret);
					INFO("iegd: Continuing anyway - display operations don't require BAR 2\n");
				} else {
					ERR("iegd: Failed to request BAR%d: %d\n", i, ret);
				}
				iegd_dev->bar[i] = false;
			} else {
				DBG("iegd: Successfully requested BAR%d\n", i);
				iegd_dev->bar[i] = true;
				any_regions_obtained = true;
			}
		} else {
			iegd_dev->bar[i] = false;
		}
	}

	/* If we couldn't get any regions, it's a failure */
	if (!any_regions_obtained) {
		ERR("iegd: Could not request any PCI regions\n");
		ret = -EBUSY;
		goto err_disable_device;
	}

	/* Map MMIO region (BAR0) - only if we successfully requested it */
	if (!iegd_dev->bar[GTTMMADR_BAR]) {
		ERR("iegd: Could not request MMIO region (BAR%d) - cannot continue\n", GTTMMADR_BAR);
		ret = -EBUSY;
		goto err_release_regions;
	}

	/* Deactivate VGA arbitration to prevent conflicts */
	oal_vga_disable_legacy_decoding(pdev);

	iegd_dev->mmio_size = oal_pci_resource_len(pdev, GTTMMADR_BAR);
	iegd_dev->mmio_base = oal_pci_iomap(pdev, GTTMMADR_BAR, 0);
	if (!iegd_dev->mmio_base) {
		ERR("iegd: Failed to map MMIO region\n");
		ret = -ENOMEM;
		goto err_release_regions;
	}

	INFO("iegd: MMIO BAR0: 0x%llx, size: 0x%llx\n", (unsigned long long)oal_pci_resource_start(pdev, GTTMMADR_BAR),
		 (unsigned long long)iegd_dev->mmio_size);

	/* display HAL register accessors must have MMIO base set before
	 * interrupt_install(), which now runs before device_init(). */
	hal_set_mmio_base(iegd_dev->mmio_base);

	/* Get BAR2 (LMEM) information - even if not exclusively reserved */
	if (oal_pci_resource_len(pdev, 2) > 0) {
		INFO("iegd: LMEM BAR2: 0x%llx, size: 0x%llx\n", (unsigned long long)oal_pci_resource_start(pdev, 2),
			 (unsigned long long)oal_pci_resource_len(pdev, 2));
	}

	/* Prepare cdev struct — not yet registered, so no userspace access yet */
	oal_cdev_init(&iegd_dev->cdev, &iegd_fops);
	oal_cdev_set_owner(&iegd_dev->cdev, THIS_MODULE);
	oal_mutex_init(&iegd_dev->display_lock);
	oal_mutex_init(&iegd_dev->scanout_owner_lock);
	iegd_dev->scanout_owner = NULL;
	oal_mutex_init(&iegd_dev->fw_lock);
	oal_spin_lock_init(&iegd_dev->rc6_lock);
	oal_spin_lock_init(&iegd_dev->freq_lock);

	/* Async page-flip offload: one in-flight slot per pipe + completion worker. */
	for (u32 pipe = 0; pipe < MAX_NUM_PIPES; pipe++) {
		iegd_dev->async_flip[pipe].dev = iegd_dev;
		iegd_dev->async_flip[pipe].pending = false;
		iegd_dev->async_flip[pipe].stopping = false;
		oal_init_work(&iegd_dev->async_flip[pipe].work, iegd_async_flip_work_fn);
	}

	/* initialize global idr */
	iegd_idr_init(&iegd_dev->global_idr);

	/* Set PCI driver data */
	oal_pci_set_drvdata(pdev, iegd_dev);

	/* Initialize GGTT before device_init */
	if (!ggtt_init(iegd_dev, &iegd_dev->ggtt)) {
		ERR("iegd: Failed to initialize GGTT\n");
		ret = -ENOMEM;
		goto err_unmap;
	}

	/* Initialize and install interrupts before device_init so that the
	 * vblank ISR is live when the splash screen runs its page-flips. */
	interrupt_init(iegd_dev);
	ret = interrupt_install(iegd_dev);
	if (ret) {
		ERR("iegd: Failed to install interrupts: %d\n", ret);
		goto err_device_init;
	}

	/* Initialize device (display hw init + splash screen).
	 * cdev is not yet registered, so no userspace ioctl can race
	 * against the splash screen page-flips happening here. */
	ret = device_init(iegd_dev);
	if (ret) {
		ERR("iegd: Failed to initialize device\n");
		goto err_after_interrupt_install;
	}

	/* Device fully initialized — now expose it to userspace */
	ret = oal_cdev_add(&iegd_dev->cdev, iegd_devt, 1);
	if (ret) {
		ERR("iegd: Failed to add character device\n");
		goto err_after_interrupt_install;
	}

	iegd_dev->device = oal_device_create(iegd_class, oal_pci_dev_to_device(pdev), iegd_devt, iegd_dev, DEVICE_NAME);
	if (oal_is_err(iegd_dev->device)) {
		ERR("iegd: Failed to create device\n");
		ret = (s32)oal_ptr_err(iegd_dev->device);
		goto err_cdev_del;
	}

	ret = iegd_sysfs_init(iegd_dev);
	if (ret) {
		ERR("iegd: Failed to create sysfs nodes: %d\n", ret);
		goto err_device_destroy;
	}

	INFO("iegd: Device initialized successfully\n");

	return 0;

err_device_destroy:
	oal_device_destroy(iegd_class, iegd_devt);
err_cdev_del:
	oal_cdev_del(&iegd_dev->cdev);
	IEGD_RENDER_EXEC_QUEUE_DRAIN(iegd_dev);
err_after_interrupt_install:
	interrupt_uninstall(iegd_dev);
	device_deinit(iegd_dev);
err_device_init:
	iegd_idr_fini(&iegd_dev->global_idr);
	ggtt_fini(&iegd_dev->ggtt);
err_unmap:
	oal_iounmap(iegd_dev->mmio_base);
err_release_regions:
	iegd_release_requested_regions(pdev, iegd_dev);
err_disable_device:
	oal_pci_disable_device(pdev);
err_free_dev:
	oal_mutex_destroy(&iegd_dev->exec_queue_destroy_lock);
	oal_free(iegd_dev);
	return ret;
}

/**
 * @brief PCI remove function called when the device is removed.
 *
 * @param pdev Pointer to the PCI device structure.
 */
static void iegd_pci_remove(oal_pci_dev_t *pdev)
{
	struct iegd_device *dev = oal_pci_get_drvdata(pdev);

	INFO("iegd: Removing device\n");

	if (dev) {
		/* Stop new opens and drain accepted queue teardown before device teardown. */
		oal_cdev_del(&dev->cdev);
		IEGD_RENDER_EXEC_QUEUE_DRAIN(dev);

		/* Remove sysfs callbacks before canceling workers they can request. */
		iegd_sysfs_fini(dev);

		/*
		 * Stop the async recovery/reset workers before tearing down.
		 * Either may be queued or running (e.g. a wedge recovery in
		 * flight); letting them run after we free dev would be a
		 * use-after-free.  cancel_work_sync waits for any in-flight
		 * worker to finish and prevents requeued ones from starting.
		 */
		IEGD_RENDER_CANCEL_RECOVERY_WORKERS(dev);

		/* Gate new async flips, drain a running worker, and release queued work. */
		iegd_async_flip_shutdown(dev);
		interrupt_uninstall(dev);
		device_deinit(dev);
		iegd_idr_fini(&dev->global_idr);
		oal_mutex_destroy(&dev->scanout_owner_lock);
		oal_mutex_destroy(&dev->display_lock);
		oal_mutex_destroy(&dev->fw_lock);
		oal_mutex_destroy(&dev->exec_queue_destroy_lock);

		ggtt_fini(&dev->ggtt);

		oal_device_destroy(iegd_class, iegd_devt);
		oal_iounmap(dev->mmio_base);
		iegd_release_requested_regions(pdev, dev);

		/*
		 * Gap 3 (teardown cleanliness): device_deinit() above already
		 * issues a full GT reset, which returns the GT/GuC to a known
		 * state for the next bind.  We deliberately do NOT issue a
		 * blocking pci_reset_function()/FLR here: on this integrated
		 * part an FLR in the detach path can stall indefinitely (the
		 * function never signals reset-complete once BARs are released),
		 * safe, bounded equivalent for handing back clean hardware.
		 */
		oal_pci_disable_device(pdev);

		/*
		 * Poison the cached-pointer lookup path before freeing so that
		 * any post-free access via pci_get_drvdata() returns NULL rather
		 * than a dangling pointer. (Ioctls from still-open file
		 * descriptors take dev from file->private_data, not this path,
		 * so they are unaffected by this clearing.)
		 */
		oal_pci_set_drvdata(pdev, NULL);
		oal_free(dev);
	}
}

/* PCI driver structure */
static oal_pci_driver_t iegd_pci_driver = {
	.name = DRIVER_NAME,
	.id_table = iegd_pci_ids,
	.probe = iegd_pci_probe,
	.remove = iegd_pci_remove,
};

/**
 * @brief Initialize and load the IEGD kernel module.
 *
 * Allocates character device numbers, creates device class, and registers
 * the PCI driver.
 *
 * @return 0 on success, negative value on failure.
 */
static s32 __init iegd_init(void)
{
	s32 ret = 0;

	INFO("iegd: Loading Intel Edge Graphics Driver v%s\\n", DRIVER_VERSION);

	/* Allocate character device numbers */
	ret = oal_alloc_chrdev_region(&iegd_devt, 0, 1, DRIVER_NAME);
	if (ret) {
		ERR("iegd: Failed to allocate character device numbers\n");
		return ret;
	}

	/* Create device class */
	iegd_class = oal_class_create(DRIVER_NAME);
	if (oal_is_err(iegd_class)) {
		ERR("iegd: Failed to create device class\n");
		ret = (s32)oal_ptr_err(iegd_class);
		goto err_unregister_chrdev;
	}

	iegd_class->devnode = iegd_devnode;

	/* Register PCI driver */
	ret = oal_pci_register_driver(&iegd_pci_driver);
	if (ret) {
		ERR("iegd: Failed to register PCI driver\n");
		goto err_class_destroy;
	}

	DBG("iegd: Debug messages enabled via module parameter\n");

	INFO("iegd: Driver loaded successfully\n");
	return 0;

err_class_destroy:
	oal_class_destroy(iegd_class);
err_unregister_chrdev:
	oal_unregister_chrdev_region(iegd_devt, 1);
	return ret;
}

/**
 * @brief Cleanup and unload the IEGD kernel module.
 *
 * Unregisters the PCI driver, destroys device class, and releases
 * character device numbers.
 */
static void __exit iegd_exit(void)
{
	INFO("iegd: Unloading driver\n");

	oal_pci_unregister_driver(&iegd_pci_driver);
	oal_class_destroy(iegd_class);
	oal_unregister_chrdev_region(iegd_devt, 1);

	INFO("iegd: Driver unloaded\n");
}

module_init(iegd_init);
module_exit(iegd_exit);

MODULE_LICENSE("Dual MIT/GPL");
MODULE_AUTHOR("Intel corporation");
MODULE_DESCRIPTION("Intel Edge Graphics Driver");
MODULE_VERSION(DRIVER_VERSION);
