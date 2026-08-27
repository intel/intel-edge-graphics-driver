/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#include "oal.h"
#include "iegd.h"
#include "iegd_ioctl.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "buffer.h"
#include "file_priv.h"
#include "display/init.h"
#include "display/fb.h"
#include "hal.h"

/**
 * struct iegd_tiling_dpt_fill_ops - DPT fill strategy for a specific tiling mode
 * @name: Human-readable name of the tiling mode (for logging)
 * @fill_dpt_entries: Callback to fill DPT entries for this tiling mode
 *
 * Different tiling modes require different address translation when filling
 * the Display Page Table. Tile4 (super-tile) requires complex remapping,
 * while linear (and X-tile) use direct 1:1 mapping.
 *
 * Callback signature:
 *   void (*fill_dpt_entries)(const struct iegd_buffer *buffer, u32 stride,
 *                            u32 num_fb_pages, u64 *dpt_entries, size_t dpt_size)
 */
struct iegd_tiling_dpt_fill_ops
{
	const char *name;
	void (*fill_dpt_entries)(const struct iegd_buffer *buffer, u32 stride, u32 num_fb_pages, u64 *dpt_entries,
							 size_t dpt_size);
};

/**
 * struct iegd_display_bind_ops - Display surface binding strategy
 * @name: Human-readable name of the binding mode (for logging)
 * @bind: Callback to bind a framebuffer to display hardware
 * @unbind: Callback to unbind and cleanup a framebuffer
 *
 * Display surfaces can be bound through different paths depending on tiling mode:
 * - Tiled surfaces use DPT (Display Page Table) indirection
 * - Linear surfaces bind directly to GGTT
 *
 * Bind callback signature:
 *   int (*bind)(struct iegd_device *iegd_dev, struct iegd_buffer *buffer,
 *               u32 stride, enum display_tiling tiling)
 * Returns: 0 on success, negative error code on failure
 *
 * Unbind callback signature:
 *   void (*unbind)(struct iegd_device *iegd_dev, struct iegd_buffer *buffer)
 */
struct iegd_display_bind_ops
{
	const char *name;
	int (*bind)(struct iegd_device *iegd_dev, struct iegd_buffer *buffer, u32 stride, enum display_tiling tiling);
	void (*unbind)(struct iegd_device *iegd_dev, struct iegd_buffer *buffer);
};

/**
 * struct iegd_display_fb_lifecycle_ops - Unified framebuffer lifecycle strategy
 * @name: Human-readable lifecycle mode name (for logging)
 * @dpt_fill_ops: DPT fill strategy for this mode (NULL when not applicable)
 * @bind_ops: Surface bind/unbind strategy for this mode
 */
struct iegd_display_fb_lifecycle_ops
{
	const char *name;
	const struct iegd_tiling_dpt_fill_ops *dpt_fill_ops;
	const struct iegd_display_bind_ops *bind_ops;
};

/**
 * display_tile4_fill_dpt_entries - Fill DPT for Tile4 (super-tile) tiling mode
 * @buffer: Framebuffer buffer whose pages will be mapped
 * @stride: Framebuffer stride in bytes
 * @num_fb_pages: Total number of framebuffer pages to map
 * @dpt_entries: Pointer to DPT entry array (already allocated and vmap'd)
 * @dpt_size: Size of DPT in bytes
 *
 * Tile4 uses 64KB super-tiles (4x4 grid of 4KB sub-tiles = 16 pages per super-tile).
 * The GPU render engine writes pages in super-tile order, but the display engine
 * reads through the DPT in row-major 4KB tile order. This function remaps:
 *   DPT[row_major_idx] = phys_page[super_tile_idx]
 * so that GPU-rendered content displays correctly.
 *
 */
struct display_dpt_segment_context
{
	const struct iegd_buffer *buffer;
	u32 num_fb_pages;
	u64 *dpt_entries;
	u32 tiles_per_row;
	u32 stiles_per_row;
	u32 idx;
};

static int display_tile4_fill_dpt_segment(oal_dma_addr_t dma_addr, size_t len, void *data)
{
	struct display_dpt_segment_context *context = data;
	unsigned int page_count = len >> PAGE_SHIFT;
	unsigned int j = 0;

	/* Remap each super-tile page to its row-major DPT entry. */
	for (j = 0; j < page_count && context->idx < context->num_fb_pages; j++, context->idx++) {
		u32 stile_idx = context->idx / 16;
		u32 sub_idx = context->idx % 16;
		u32 stile_row = stile_idx / context->stiles_per_row;
		u32 stile_col = stile_idx % context->stiles_per_row;
		u32 sub_row = sub_idx / 4;
		u32 sub_col = sub_idx % 4;
		u32 tile_row = stile_row * 4 + sub_row;
		u32 tile_col = stile_col * 4 + sub_col;
		u32 dpt_idx = tile_row * context->tiles_per_row + tile_col;

		if (dpt_idx < context->num_fb_pages) {
			context->dpt_entries[dpt_idx] = ggtt_encode(dma_addr, true, context->buffer->is_compressed);
		}
		dma_addr += PAGE_SIZE;
	}

	return 0;
}

static void display_tile4_fill_dpt_entries(const struct iegd_buffer *buffer, u32 stride, u32 num_fb_pages,
										   u64 *dpt_entries, size_t dpt_size)
{
	struct display_dpt_segment_context context = {
		.buffer = buffer,
		.num_fb_pages = num_fb_pages,
		.dpt_entries = dpt_entries,
		.tiles_per_row = stride / 128,
		.stiles_per_row = max(DIV_ROUND_UP(stride, 512U), 1U),
	};
	int ret = 0;
	u32 idx = 0;

	/* Pre-zero all entries (handles partial super-tiles automatically). */
	oal_memset(dpt_entries, 0, dpt_size);

	ret = oal_sg_table_for_each_dma_segment(buffer->sg_table, display_tile4_fill_dpt_segment, &context);
	OAL_WARN_ON(ret);

	/* Zero remaining entries. */
	for (idx = num_fb_pages; idx < dpt_size / sizeof(u64); idx++) {
		dpt_entries[idx] = 0;
	}
}

/**
 * display_linear_fill_dpt_entries - Fill DPT for linear (and X-tile) tiling modes
 * @buffer: Framebuffer buffer whose pages will be mapped
 * @stride: Framebuffer stride in bytes (unused for direct mapping)
 * @num_fb_pages: Total number of framebuffer pages to map
 * @dpt_entries: Pointer to DPT entry array (already allocated and vmap'd)
 * @dpt_size: Size of DPT in bytes
 *
 * For linear and X-tile modes, the DPT uses a simple 1:1 identity mapping:
 * DPT[i] = framebuffer_page[i]. No address translation is needed.
 *
 */
static int display_linear_fill_dpt_segment(oal_dma_addr_t dma_addr, size_t len, void *data)
{
	struct display_dpt_segment_context *context = data;
	unsigned int page_count = len >> PAGE_SHIFT;
	unsigned int j = 0;

	for (j = 0; j < page_count && context->idx < context->num_fb_pages; j++, context->idx++) {
		context->dpt_entries[context->idx] = ggtt_encode(dma_addr, true, context->buffer->is_compressed);
		dma_addr += PAGE_SIZE;
	}

	return 0;
}

static void display_linear_fill_dpt_entries(const struct iegd_buffer *buffer, u32 stride, u32 num_fb_pages,
											u64 *dpt_entries, size_t dpt_size)
{
	struct display_dpt_segment_context context = {
		.buffer = buffer,
		.num_fb_pages = num_fb_pages,
		.dpt_entries = dpt_entries,
	};
	int ret = 0;
	u32 idx = 0;

	(void)stride;

	ret = oal_sg_table_for_each_dma_segment(buffer->sg_table, display_linear_fill_dpt_segment, &context);
	OAL_WARN_ON(ret);

	/* Zero remaining entries. */
	for (idx = num_fb_pages; idx < dpt_size / sizeof(u64); idx++) {
		dpt_entries[idx] = 0;
	}
}

static const struct iegd_tiling_dpt_fill_ops display_tile4_dpt_fill_ops = {
	.name = "Tile4",
	.fill_dpt_entries = display_tile4_fill_dpt_entries,
};

static const struct iegd_tiling_dpt_fill_ops display_xtile_dpt_fill_ops = {
	.name = "X-Tile",
	.fill_dpt_entries = display_linear_fill_dpt_entries,
};

/**
 * display_bind_fb_tiled - Bind a tiled framebuffer through its Display Page Table
 * @iegd_dev: IEGD device structure
 * @buffer: Framebuffer buffer to bind via DPT
 * @stride: Framebuffer stride in bytes (already POT-aligned)
 * @tiling: Tiling mode (DISPLAY_TILING_X or DISPLAY_TILING_4)
 *
 * Allocates a DPT (Display Page Table), binds it to GGTT, and fills DPT entries
 * with framebuffer DMA addresses using the appropriate tiling-specific translation.
 * On success, buffer->is_tiled is set true and buffer->dpt points to the DPT buffer.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int display_bind_fb_tiled(struct iegd_device *iegd_dev, struct iegd_buffer *buffer, u32 stride,
								 enum display_tiling tiling)
{
	/* Delegate to existing display_bind_fb_to_dpt for DPT allocation/binding */
	bool result = display_bind_fb_to_dpt(iegd_dev, buffer, stride, tiling);
	return result ? 0 : -ENOMEM;
}

/**
 * display_unbind_fb_tiled - Unbind and cleanup a tiled framebuffer's DPT resources
 * @iegd_dev: IEGD device structure
 * @buffer: Framebuffer buffer to unbind (must have been bound via display_bind_fb_tiled)
 *
 * Releases the DPT buffer, unbinds it from GGTT, and releases the sg_ref taken
 * during binding. Assumes buffer->is_tiled is true and buffer->dpt is valid.
 */
static void display_unbind_fb_tiled(struct iegd_device *iegd_dev, struct iegd_buffer *buffer)
{
	if (!buffer->is_tiled || !buffer->dpt) {
		return;
	}

	/* Unbind DPT from GGTT */
	unbind_buffer_from_ggtt(&iegd_dev->ggtt, buffer->dpt);

	/* Free DPT buffer */
	free_buffer(buffer->dpt);

	/* Release the sg_ref taken in display_bind_fb_to_dpt */
	oal_mutex_lock(&buffer->lock);
	buffer_put_sg_ref(buffer);
	oal_mutex_unlock(&buffer->lock);

	buffer->dpt = NULL;
	buffer->is_tiled = false;
}

/**
 * display_bind_fb_linear - Bind a linear framebuffer directly to GGTT
 * @iegd_dev: IEGD device structure
 * @buffer: Framebuffer buffer to bind
 * @stride: Framebuffer stride in bytes (unused)
 * @tiling: Tiling mode (must be DISPLAY_TILING_LINEAR; parameter for ops interface)
 *
 * Linear framebuffers are bound directly to GGTT without DPT indirection.
 * On PTL (Display VER >= 14), the display engine reads linear FBs directly
 * from GGTT. PLANE_SURF points to the FB's GGTT address.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int display_bind_fb_linear(struct iegd_device *iegd_dev, struct iegd_buffer *buffer, UNUSED u32 stride,
								  UNUSED enum display_tiling tiling)
{
	if (!bind_buffer_to_ggtt(&iegd_dev->ggtt, buffer)) {
		ERR("iegd: display_bind_fb_linear: bind_buffer_to_ggtt failed\n");
		return -ENOMEM;
	}
	return 0;
}

/**
 * display_unbind_fb_linear - Unbind a linear framebuffer from GGTT
 * @iegd_dev: IEGD device structure
 * @buffer: Framebuffer buffer to unbind (must have been bound via display_bind_fb_linear)
 */
static void display_unbind_fb_linear(struct iegd_device *iegd_dev, struct iegd_buffer *buffer)
{
	unbind_buffer_from_ggtt(&iegd_dev->ggtt, buffer);
}

/**
 * display_get_fb_lifecycle_ops - Get unified lifecycle ops for a tiling mode
 * @tiling: Tiling mode (DISPLAY_TILING_LINEAR, DISPLAY_TILING_X, DISPLAY_TILING_4)
 *
 * Returns: Pointer to lifecycle ops, or NULL if tiling mode is unsupported
 */
static const struct iegd_display_bind_ops display_tiled_bind_ops = {
	.name = "Tiled-DPT",
	.bind = display_bind_fb_tiled,
	.unbind = display_unbind_fb_tiled,
};

static const struct iegd_display_bind_ops display_linear_bind_ops = {
	.name = "Linear-GGTT",
	.bind = display_bind_fb_linear,
	.unbind = display_unbind_fb_linear,
};

static const struct iegd_display_fb_lifecycle_ops display_linear_fb_lifecycle_ops = {
	.name = "Linear",
	.dpt_fill_ops = NULL,
	.bind_ops = &display_linear_bind_ops,
};

static const struct iegd_display_fb_lifecycle_ops display_xtile_fb_lifecycle_ops = {
	.name = "X-Tile",
	.dpt_fill_ops = &display_xtile_dpt_fill_ops,
	.bind_ops = &display_tiled_bind_ops,
};

static const struct iegd_display_fb_lifecycle_ops display_tile4_fb_lifecycle_ops = {
	.name = "Tile4",
	.dpt_fill_ops = &display_tile4_dpt_fill_ops,
	.bind_ops = &display_tiled_bind_ops,
};

static const struct iegd_display_fb_lifecycle_ops *display_get_fb_lifecycle_ops(enum display_tiling tiling)
{
	switch (tiling) {
	case DISPLAY_TILING_LINEAR:
		return &display_linear_fb_lifecycle_ops;
	case DISPLAY_TILING_X:
		return &display_xtile_fb_lifecycle_ops;
	case DISPLAY_TILING_4:
		return &display_tile4_fb_lifecycle_ops;
	default:
		return NULL;
	}
}

/**
 * display_bind_fb_to_dpt - Allocate a DPT and bind framebuffer pages through it
 * @iegd_dev: IEGD device structure
 * @buffer: Framebuffer buffer to bind via DPT
 * @stride: Framebuffer stride in bytes (already POT-aligned)
 * @tiling: Tiling mode (DISPLAY_TILING_X or DISPLAY_TILING_4)
 *
 * A Display Page Table (DPT) is a 2MB-aligned flat array of 64-bit PTEs that
 * maps the framebuffer's physical pages for the display engine. The DPT itself
 * is bound to the GGTT; PLANE_SURF points to the DPT's GGTT base address.
 *
 * PTE format (per Xe xe_pt.c): bits[45:12] = page address, bits[53:52] = PAT
 * (UC non-coherent), bit[0] = present.
 *
 * On success, buffer->is_tiled is set true and buffer->dpt points to the
 * DPT buffer. BUFFER_GGTT_ADDR() then returns the DPT's GGTT address.
 *
 * Returns: true on success, false on failure (resources cleaned up)
 */
bool display_bind_fb_to_dpt(struct iegd_device *iegd_dev, struct iegd_buffer *buffer, u32 stride,
							enum display_tiling tiling)
{
	u32 num_fb_pages = BUFFER_PAGES(buffer);
	size_t dpt_size = ALIGN((size_t)num_fb_pages * sizeof(u64), SZ_2M);
	struct iegd_buffer *dpt_buf = NULL;
	u64 *dpt_entries = NULL;
	const struct iegd_display_fb_lifecycle_ops *lifecycle = display_get_fb_lifecycle_ops(tiling);

	if (tiling == DISPLAY_TILING_LINEAR) {
		ERR("iegd: display_bind_fb_to_dpt: linear tiling does not use DPT\n");
		return false;
	}

	if (!lifecycle || !lifecycle->dpt_fill_ops) {
		ERR("iegd: display_bind_fb_to_dpt: unsupported tiling mode %d\n", tiling);
		return false;
	}

	/* Allocate DPT buffer — must be UC (is_wc=true) so the display engine
	 * reads current PTE values without cache coherency issues.
	 * Alignment: 2MB (512 * 4K) required for PLANE_SURF DPT addressing.
	 */
	dpt_buf = alloc_buffer(iegd_dev, dpt_size, SZ_2M, true);
	if (oal_is_err(dpt_buf)) {
		ERR("iegd: display_bind_fb_to_dpt: alloc DPT failed: %ld\n", oal_ptr_err(dpt_buf));
		return false;
	}

	/* Bind DPT buffer to GGTT */
	if (!bind_buffer_to_ggtt(&iegd_dev->ggtt, dpt_buf)) {
		ERR("iegd: display_bind_fb_to_dpt: bind DPT to GGTT failed\n");
		goto err_cleanup_dpt;
	}

	/* Invalidate GGTT TLB so the display engine sees the new DPT mapping */
	ggtt_invalidate_tlb(&iegd_dev->ggtt);

	/* Map DPT for CPU access */
	if (!vmap_buffer(dpt_buf)) {
		ERR("iegd: display_bind_fb_to_dpt: vmap DPT failed\n");
		goto err_unbind_dpt;
	}

	/*
	 * The DPT holds references to the FB's DMA addresses for as long as
	 * scanout is active.  Take an sg_ref via buffer_get_sg_ref() so that
	 * a later PPGTT unbind (which calls buffer_put_sg_ref()) does not
	 * tear down the DMA mapping while the display engine is still
	 * scanning through the DPT.
	 *
	 * buffer_get_sg_ref() internally calls prepare_buffer_for_bind(),
	 * which creates the DMA scatter-gather mapping if not already present.
	 */
	oal_mutex_lock(&buffer->lock);
	if (buffer_get_sg_ref(&iegd_dev->pdev->dev, buffer)) {
		oal_mutex_unlock(&buffer->lock);
		ERR("iegd: display_bind_fb_to_dpt: buffer_get_sg_ref failed\n");
		goto err_unmap_dpt;
	}
	oal_mutex_unlock(&buffer->lock);

	/* Fill DPT entries with framebuffer DMA page addresses using tiling-specific logic */
	dpt_entries = (u64 *)BUFFER_VIRT_ADDR(dpt_buf);
	lifecycle->dpt_fill_ops->fill_dpt_entries(buffer, stride, num_fb_pages, dpt_entries, dpt_size);

	oal_wmb(); /* Ensure DPT writes visible before display reads */

	/* Link: FB -> DPT */
	buffer->is_tiled = true;
	buffer->dpt = dpt_buf;

	oal_vunmap(dpt_buf->virt_addr);
	dpt_buf->virt_addr = NULL;

	return true;
err_unmap_dpt:
	oal_vunmap(dpt_buf->virt_addr);
	dpt_buf->virt_addr = NULL;
err_unbind_dpt:
	unbind_buffer_from_ggtt(&iegd_dev->ggtt, dpt_buf);
err_cleanup_dpt:
	free_buffer(dpt_buf);
	return false;
}

/**
 * @brief Queue a vblank-synchronized flip to a userspace buffer
 * @param iegd_dev IEGD device structure
 * @param buffer scanout buffer to flip to; caller passes an owned reference
 *
 * Programs PLANE_SURF to BUFFER_GGTT_ADDR(buffer) and queues a vblank-
 * synchronized flip. On the first call, enables the plane via
 * display_plane_enable_for_frame().
 *
 * Lifetime: on success, takes ownership of @buffer's reference as the new
 * scanout_fb. The previous scanout_fb (currently being scanned out by
 * hardware) is shifted to prev_fb and released by flip_put_work_fn()
 * after the next vblank latches @buffer, when hardware has switched its
 * scanout source. On failure the caller retains the reference.
 * @return 0 on success, negative error code on failure
 */
int display_page_flip(struct iegd_device *iegd_dev, struct iegd_buffer *buffer)
{
	struct iegd_display_config *active_port = display_hw_get_active_port(iegd_dev);
	unsigned long flags = 0;
	u8 pipe = 0;
	u8 port = 0;
	u64 ggtt_addr = 0;
	int ret = 0;
	struct iegd_buffer *leftover = NULL;

	if (!active_port || !active_port->initialized) {
		ERR("iegd: No active display port for page flip\n");
		return -EINVAL;
	}

	pipe = (u8)active_port->pipe;
	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid active pipe %u\n", active_port->pipe);
		return -EINVAL;
	}

	port = (u8)(active_port - iegd_dev->port_configs);
	ggtt_addr = BUFFER_GGTT_ADDR(buffer);
	ret = display_plane_enable_for_frame(iegd_dev, port, ggtt_addr, buffer->is_compressed);
	if (ret) {
		return ret;
	}

	oal_spin_lock_irqsave(&iegd_dev->irq.flip[pipe].lock, flags);
	if (iegd_dev->irq.flip[pipe].pending) {
		oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, flags);
		ERR("iegd: Page flip already pending on pipe %u\n", (unsigned int)pipe);
		return -EBUSY;
	}
	oal_wmb();
	ret = display_program_plane_surface(pipe, ggtt_addr);
	if (ret) {
		oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, flags);
		return ret;
	}

	/*
	 * Role shift: the buffer formerly in scanout_fb (currently being
	 * scanned out) becomes prev_fb; the new buffer takes its place.
	 * If the worker hasn't drained the previous prev_fb yet, that buffer
	 * was already displaced by an earlier vblank latch (HW is no longer
	 * scanning it out) and is safe to free inline after the spinlock is
	 * released.
	 */
	leftover = iegd_dev->irq.flip[pipe].prev_fb;
	iegd_dev->irq.flip[pipe].prev_fb = iegd_dev->irq.flip[pipe].scanout_fb;
	iegd_dev->irq.flip[pipe].scanout_fb = buffer;
	iegd_dev->irq.flip[pipe].pending = true;
	irq_enable_pipe_vblank(iegd_dev, pipe);
	oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, flags);

	if (leftover) {
		free_buffer(leftover);
	}

	return 0;
}

/**
 * @brief Complete a pending page flip at vblank time
 * @param iegd_dev IEGD device structure
 * @param pipe Pipe index (0=A, 1=B, 2=C)
 *
 * Called from the vblank interrupt handler (interrupt context).  If a flip
 * is pending for @pipe, clears the pending flag, increments completed_seq,
 * disables the per-pipe vblank, wakes any userspace threads blocked in
 * IEGD_IOCTL_WAIT_PAGE_FLIP, and queues flip_put_work_fn() to release the
 * displaced prev_fb (which the hardware has just stopped scanning out from)
 * in process context.
 */
void display_vblank_flip_complete(struct iegd_device *iegd_dev, u8 pipe)
{
	unsigned long flags = 0;
	bool pending = false;
	bool queue_put = false;

	oal_spin_lock_irqsave(&iegd_dev->irq.flip[pipe].lock, flags);
	pending = iegd_dev->irq.flip[pipe].pending;
	iegd_dev->irq.flip[pipe].pending = false;
	if (pending) {
		iegd_dev->irq.flip[pipe].completed_seq++;
		irq_disable_pipe_vblank(iegd_dev, pipe);
		queue_put = (iegd_dev->irq.flip[pipe].prev_fb != NULL);
	}
	oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, flags);
	if (!pending) {
		return;
	}

	oal_wake_up_all(&iegd_dev->irq.flip[pipe].wq);
	if (queue_put) {
		oal_queue_highpri_system_work(&iegd_dev->irq.flip[pipe].put_work);
	}
}

/**
 * display_shutdown_scanout - Disable the plane and release the parked scanout FBs
 * @iegd_dev: IEGD device structure
 *
 * Called when the scanout owner exits with an active display.  Waits for any
 * in-flight userspace flip to latch, arms a PLANE_ENABLE=0 update, waits one
 * vblank for the disable to latch (so the hardware stops fetching), then
 * releases the pipe's scanout_fb and prev_fb references.
 *
 * The pipe/transcoder/PHY remain enabled; a subsequent userspace flip on a
 * fresh scanout BO re-enables the plane via display_plane_enable_for_frame().
 *
 * Bounded runtime: two 50 ms vblank waits worst case.  If a vblank IRQ is
 * lost, the release still proceeds (the FBs are dropped anyway) but the
 * hardware may briefly fetch stale pages -- acceptable at teardown time.
 *
 * Caller must hold iegd_dev->display_lock.
 */
void display_shutdown_scanout(struct iegd_device *iegd_dev)
{
	struct iegd_display_config *active_port = display_hw_get_active_port(iegd_dev);
	unsigned long flags = 0;
	struct iegd_buffer *scanout_fb = NULL;
	struct iegd_buffer *prev_fb = NULL;
	u8 pipe = 0;

	if (!active_port || !active_port->initialized) {
		return;
	}
	if (active_port->pipe >= MAX_NUM_PIPES) {
		return;
	}
	pipe = (u8)active_port->pipe;

	/* Drain any already-armed userspace flip so we don't disable the plane
	 * on top of a pending PLANE_SURF write. */
	oal_wait_event_timeout(iegd_dev->irq.flip[pipe].wq, /* NOLINT(bugprone-assignment-in-if-condition) */
						   !oal_read_once(iegd_dev->irq.flip[pipe].pending), oal_msecs_to_jiffies(50));

	/* Arm the disable: mark a flip pending and unmask vblank so the ISR
	 * wakes us when PLANE_ENABLE=0 has latched. */
	oal_spin_lock_irqsave(&iegd_dev->irq.flip[pipe].lock, flags);
	iegd_dev->irq.flip[pipe].pending = true;
	irq_enable_pipe_vblank(iegd_dev, pipe);
	oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, flags);

	disable_plane(pipe);

	oal_wait_event_timeout(iegd_dev->irq.flip[pipe].wq, /* NOLINT(bugprone-assignment-in-if-condition) */
						   !oal_read_once(iegd_dev->irq.flip[pipe].pending), oal_msecs_to_jiffies(50));

	/* Drain the deferred release worker before clearing the FB slots. */
	oal_cancel_work_sync(&iegd_dev->irq.flip[pipe].put_work);

	oal_spin_lock_irqsave(&iegd_dev->irq.flip[pipe].lock, flags);
	scanout_fb = iegd_dev->irq.flip[pipe].scanout_fb;
	prev_fb = iegd_dev->irq.flip[pipe].prev_fb;
	iegd_dev->irq.flip[pipe].scanout_fb = NULL;
	iegd_dev->irq.flip[pipe].prev_fb = NULL;
	oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, flags);

	if (scanout_fb) {
		free_buffer(scanout_fb);
	}
	if (prev_fb) {
		free_buffer(prev_fb);
	}
}

/**
 * display_get_display_info - Query active display geometry without side effects
 * @iegd_dev: IEGD device structure
 * @info: Output structure to populate
 *
 * Returns the active port's scanout width, aligned height, stride, and format.
 * Does not allocate framebuffers or create any handles.
 *
 * Caller must hold iegd_dev->display_lock.
 *
 * Returns: 0 on success, -EINVAL if no active display is initialized.
 */
int display_get_display_info(struct iegd_device *iegd_dev, struct iegd_display_info *info)
{
	struct iegd_display_config *active_port = display_hw_get_active_port(iegd_dev);

	if (!active_port || !active_port->initialized) {
		return -EINVAL;
	}

	info->width = active_port->fbinfo.width;
	info->height = active_port->fbinfo.height;
	info->stride = active_port->fbinfo.stride;
	info->format = active_port->fbinfo.format;
	info->tiling = active_port->fbinfo.tiling;

	return 0;
}
