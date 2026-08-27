/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include <linux/slab.h>
#include <linux/scatterlist.h>
#include "oal.h"

struct oal_sg_table
{
	struct sg_table table;
	oal_device_t *dev;
	enum dma_data_direction direction;
	bool mapped;
};

static int oal_to_linux_dma_direction(oal_dma_direction_t direction, enum dma_data_direction *linux_direction)
{
	switch (direction) {
	case OAL_DMA_TO_DEVICE:
		*linux_direction = DMA_TO_DEVICE;
		return 0;
	case OAL_DMA_FROM_DEVICE:
		*linux_direction = DMA_FROM_DEVICE;
		return 0;
	case OAL_DMA_BIDIRECTIONAL:
		*linux_direction = DMA_BIDIRECTIONAL;
		return 0;
	default:
		return -EINVAL;
	}
}

/**
 * @brief Allocate kernel memory.
 *
 * @param size Size of memory to allocate in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 */
void *oal_malloc(size_t size) { return kmalloc(size, GFP_KERNEL); }

/**
 * @brief Allocate an array of kernel memory.
 *
 * @param nr_objects Number of objects to allocate.
 * @param size Size of each object in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 */
void *oal_malloc_array(size_t nr_objects, size_t size) { return kmalloc_array(nr_objects, size, GFP_KERNEL); }

/**
 * @brief Allocate an array backed by kmalloc or vmalloc as needed.
 *
 * @param nr_objects Number of objects to allocate.
 * @param size Size of each object to allocate.
 * @return Pointer to allocated memory, or NULL on failure.
 */
void *oal_kvmalloc_array(size_t nr_objects, size_t size) { return kvmalloc_array(nr_objects, size, GFP_KERNEL); }

/**
 * @brief Allocate zero-initialized kernel memory.
 *
 * @param size Size of memory to allocate in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 */
void *oal_zalloc(size_t size) { return kzalloc(size, GFP_KERNEL); }

/**
 * @brief Free kernel memory.
 *
 * @param ptr Pointer to memory to free.
 */
void oal_free(void *ptr) { kfree(ptr); }

/**
 * @brief Free kmalloc/vmalloc-backed kernel memory.
 *
 * @param ptr Pointer to memory to free.
 */
void oal_kvfree(void *ptr) { kvfree(ptr); }

int oal_sg_table_alloc_from_pages(oal_sg_table_t **table_out, oal_page_t **pages, unsigned int n_pages,
								  unsigned long size)
{
	oal_sg_table_t *table = NULL;
	int ret = 0;

	if (!table_out || !pages || !n_pages || !size) {
		return -EINVAL;
	}

	*table_out = NULL;
	table = kzalloc(sizeof(*table), GFP_KERNEL);
	if (!table) {
		return -ENOMEM;
	}

	ret = sg_alloc_table_from_pages(&table->table, pages, n_pages, 0, size, GFP_KERNEL);
	if (ret) {
		kfree(table);
		return ret;
	}

	*table_out = table;
	return 0;
}

int oal_sg_table_map(oal_device_t *dev, oal_sg_table_t *table, oal_dma_direction_t direction)
{
	enum dma_data_direction linux_direction = DMA_NONE;
	int ret = 0;

	if (!dev || !table) {
		return -EINVAL;
	}

	ret = oal_to_linux_dma_direction(direction, &linux_direction);
	if (ret) {
		return ret;
	}

	if (table->mapped) {
		if (table->dev != dev || table->direction != linux_direction) {
			return -EBUSY;
		}
		return 0;
	}

	ret = dma_map_sgtable(dev, &table->table, linux_direction, 0);
	if (ret) {
		return ret;
	}

	table->dev = dev;
	table->direction = linux_direction;
	table->mapped = true;
	return 0;
}

static void oal_sg_table_unmap(oal_sg_table_t *table)
{
	if (!table || !table->mapped) {
		return;
	}

	dma_unmap_sgtable(table->dev, &table->table, table->direction, 0);
	table->dev = NULL;
	table->direction = DMA_NONE;
	table->mapped = false;
}

void oal_sg_table_free(oal_sg_table_t **table_ptr)
{
	oal_sg_table_t *table = NULL;

	if (!table_ptr || !*table_ptr) {
		return;
	}

	table = *table_ptr;
	oal_sg_table_unmap(table);
	sg_free_table(&table->table);
	kfree(table);
	*table_ptr = NULL;
}

int oal_sg_table_for_each_dma_segment(oal_sg_table_t *table, oal_sg_segment_callback_t callback, void *data)
{
	struct scatterlist *sg = NULL;
	int i = 0;
	int ret = 0;

	if (!table || !table->mapped || !callback) {
		return -EINVAL;
	}

	for_each_sgtable_dma_sg(&table->table, sg, i)
	{
		ret = callback(sg_dma_address(sg), sg_dma_len(sg), data);
		if (ret) {
			return ret;
		}
	}

	return 0;
}
