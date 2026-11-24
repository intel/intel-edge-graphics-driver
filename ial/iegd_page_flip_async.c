/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

/*
 * IEGD_PAGE_FLIP_ASYNC: async page flip with read()/poll() completion
 * events. Built only when IEGD_ENABLE_OPENGL_FEATURES=1; otherwise the
 * __weak fallbacks in ial/iegd_ioctl.c and ial/iegd.c are linked instead.
 */

#include "oal.h"
#include "iegd.h"
#include "buffer.h"
#include "file_priv.h"
#include "display/init.h"
#include "display/fb.h"
#include "iegd_ioctl.h"

/**
 * iegd_queue_flip_event - enqueue a flip-complete event for read()/poll()
 * @ev:          event storage preallocated by display_page_flip_async(); ownership
 *               transfers to @file's event queue (freed by iegd_read())
 * @file:        recipient file (holds a ref for the caller)
 * @pipe:        pipe that completed
 * @event_flags: 0, or IEGD_FLIP_EVENT_INCOMPLETE if the flip did not latch
 * @sequence:    completed-flip counter
 * @user_data:   opaque value echoed from the flip request
 */
static void iegd_queue_flip_event(struct iegd_pending_event *ev, struct iegd_file_private *file, u32 pipe,
								  u32 event_flags, u64 sequence, u64 user_data)
{
	unsigned long flags = 0;

	ev->event.base.type = IEGD_EVENT_FLIP_COMPLETE;
	ev->event.base.length = (u32)sizeof(ev->event);
	ev->event.pipe = pipe;
	ev->event.flags = event_flags;
	ev->event.sequence = sequence;
	ev->event.user_data = user_data;

	oal_spin_lock_irqsave(&file->event_lock, flags);
	oal_list_add_tail(&ev->link, &file->events);
	oal_spin_unlock_irqrestore(&file->event_lock, flags);
	oal_wake_up_all(&file->event_wq);
}

/**
 * iegd_async_flip_work_fn - worker that performs an IEGD_PAGE_FLIP_ASYNC flip
 * @work: embedded in a dev->async_flip[pipe] slot
 *
 * Runs display_page_flip() and waits for the vblank latch off the ioctl path,
 * then delivers a completion event to the requesting file and releases that
 * pipe's in-flight slot.  Per-pipe slots let flips on different displays run
 * concurrently.
 */
void iegd_async_flip_work_fn(oal_work_t *work)
{
	struct iegd_async_flip *af = oal_container_of(work, struct iegd_async_flip, work);
	struct iegd_device *dev = af->dev;
	struct iegd_buffer_object *buffer = NULL;
	struct iegd_file_private *file = NULL;
	struct iegd_display_config *target_port = NULL;
	struct iegd_pending_event *ev = NULL;
	u64 user_data = 0;
	struct iegd_buffer_object *leftover = NULL;
	u64 target = 0;
	u64 sequence = 0;
	u8 pipe = 0;
	u8 port = 0;
	bool flipped = false;
	bool pipe_pending = false;
	unsigned long flags = 0;
	int ret = 0;

	oal_mutex_lock(&dev->display_lock);
	buffer = af->buffer;
	file = af->file;
	target_port = af->target_port;
	ev = af->ev;
	user_data = af->user_data;
	/* Capture the target pipe up front so an INCOMPLETE event (flip skipped for a
	 * stopping/closing/uninitialized target) still reports the pipe the request
	 * targeted rather than 0. */
	if (target_port && target_port->pipe < MAX_NUM_PIPES) {
		pipe = (u8)target_port->pipe;
	}
	if (!af->stopping && file && !file->scanout_closing && target_port && target_port->initialized &&
		target_port->pipe < MAX_NUM_PIPES) {
		oal_spin_lock_irqsave(&dev->irq.flip[pipe].lock, flags);
		pipe_pending = dev->irq.flip[pipe].pending;
		oal_spin_unlock_irqrestore(&dev->irq.flip[pipe].lock, flags);

		if (!pipe_pending) {
			/* Reserve and queue the event before first-scanout can touch hardware. */
			port = (u8)(target_port - dev->port_configs);
			ret = display_plane_enable_for_frame(dev, port, BUFFER_GGTT_ADDR(buffer), buffer->is_compressed);
			if (!ret) {
				/* Snapshot the completion counter immediately before arming the flip. */
				target = oal_read_once(dev->irq.flip[pipe].completed_seq);
				oal_spin_lock_irqsave(&dev->irq.flip[pipe].lock, flags);
				leftover = display_page_flip_locked(dev, buffer, pipe, BUFFER_GGTT_ADDR(buffer));
				flipped = true;
				oal_spin_unlock_irqrestore(&dev->irq.flip[pipe].lock, flags);
				/* free_buffer() may sleep; release the displaced buffer only after
				 * dropping the pipe spinlock (display_lock is a mutex, so this is
				 * still safe process context). */
				if (leftover) {
					free_buffer(leftover);
				}
			}
		}
	}
	oal_mutex_unlock(&dev->display_lock);

	if (flipped) {
		/* Bounded wait for the vblank latch (display may be off/suspended).
		 * wait_event_interruptible_timeout internally assigns its return
		 * value inside an if condition; that is intentional kernel idiom,
		 * not a bug here. */
		oal_wait_event_interruptible_timeout(/* NOLINT(bugprone-assignment-in-if-condition) */
											 dev->irq.flip[pipe].wq,
											 oal_read_once(dev->irq.flip[pipe].completed_seq) > target,
											 oal_msecs_to_jiffies(50));
		sequence = oal_read_once(dev->irq.flip[pipe].completed_seq);
	} else {
		/* Flip never programmed: release the ref the ioctl handed us. */
		free_buffer(buffer);
	}

	/*
	 * Release the slot before publishing the completion event: a client that
	 * reacts to the event by immediately queuing another async flip on this pipe
	 * must not see a spurious EBUSY. The event is built entirely from locals
	 * captured above, so clearing af->* first is safe.
	 */
	oal_mutex_lock(&dev->display_lock);
	af->buffer = NULL;
	af->file = NULL;
	af->target_port = NULL;
	af->ev = NULL;
	af->pending = false;
	oal_mutex_unlock(&dev->display_lock);

	/* Deliver exactly one event per queued async flip so the caller's event
	 * loop stays in lockstep even if the flip was rejected or timed out.
	 * af->ev was preallocated by display_page_flip_async(), so this cannot
	 * silently drop the event under memory pressure.  IEGD_FLIP_EVENT_INCOMPLETE
	 * tells the caller this event is not a real vblank completion, so it must
	 * not treat the buffer as displayed. */
	iegd_queue_flip_event(ev, file, pipe, flipped && sequence > target ? 0 : IEGD_FLIP_EVENT_INCOMPLETE, sequence,
						  user_data);
	file_priv_put(file);
}

/**
 * iegd_async_flip_shutdown - stop async flips and release unstarted requests
 * @dev: IEGD device being removed
 *
 * The caller must invoke this before tearing down display or buffer state.
 * Every per-pipe slot is marked stopping under one lock first so no pipe can
 * accept a new flip once removal starts, then each slot is cancelled and
 * drained; a canceled, never-started request is completed with an incomplete
 * event so every accepted async flip still has exactly one completion
 * notification.
 */
void iegd_async_flip_shutdown(struct iegd_device *dev)
{
	/* Mark every pipe slot stopping in a single critical section before
	 * cancelling any worker. Doing this first means that once removal begins no
	 * pipe can accept a new async flip — even while a later slot's worker is
	 * still being cancelled below — so an ioctl on an already-open fd gets the
	 * documented -ENODEV instead of silently enqueueing. */
	oal_mutex_lock(&dev->display_lock);
	for (u32 slot = 0; slot < MAX_NUM_PIPES; slot++) {
		dev->async_flip[slot].stopping = true;
	}
	oal_mutex_unlock(&dev->display_lock);

	for (u32 slot = 0; slot < MAX_NUM_PIPES; slot++) {
		struct iegd_async_flip *af = &dev->async_flip[slot];
		struct iegd_buffer_object *buffer = NULL;
		struct iegd_file_private *file = NULL;
		struct iegd_display_config *target_port = NULL;
		struct iegd_pending_event *ev = NULL;
		u64 user_data = 0;
		u64 sequence = 0;
		u32 pipe = 0;
		bool pending = false;

		/* Never hold display_lock here: a running worker needs it to exit. */
		oal_cancel_work_sync(&af->work);

		oal_mutex_lock(&dev->display_lock);
		if (af->pending) {
			pending = true;
			buffer = af->buffer;
			file = af->file;
			target_port = af->target_port;
			ev = af->ev;
			user_data = af->user_data;
			af->buffer = NULL;
			af->file = NULL;
			af->target_port = NULL;
			af->ev = NULL;
			af->pending = false;
		}
		oal_mutex_unlock(&dev->display_lock);

		if (!pending) {
			continue;
		}

		if (buffer) {
			free_buffer(buffer);
		}
		if (target_port && target_port->pipe < MAX_NUM_PIPES) {
			pipe = target_port->pipe;
			sequence = oal_read_once(dev->irq.flip[pipe].completed_seq);
		}
		if (ev && file) {
			iegd_queue_flip_event(ev, file, pipe, IEGD_FLIP_EVENT_INCOMPLETE, sequence, user_data);
		} else if (ev) {
			oal_free(ev);
		}
		if (file) {
			file_priv_put(file);
		}
	}
}

/**
 * display_page_flip_async - queue an IEGD_PAGE_FLIP_ASYNC request
 * @dev: IEGD device
 * @iegd_priv: requesting file's private data
 * @buffer: scanout buffer; ownership transfers to the worker on success
 * @user_data: opaque value echoed back in the completion event
 *
 * Requires dev->display_lock. Selects the per-pipe slot for @target_port so
 * flips on different displays proceed concurrently. Returns -EBUSY if an
 * earlier async flip still owns that pipe's slot, or -ENOSPC if the file event
 * queue is full; otherwise hands the worker the caller's buffer reference and a
 * new file reference and queues it.
 *
 * Return: 0 on success, -ENODEV during device removal, -EINVAL for a bad pipe,
 * -EBUSY if a flip is already pending on that pipe, -ENOSPC if the event queue
 * is full, or -ENOMEM if the completion event could not be preallocated.
 */
int display_page_flip_async(struct iegd_device *dev, struct iegd_file_private *iegd_priv,
							struct iegd_display_config *target_port, struct iegd_buffer_object *buffer, u64 user_data)
{
	struct iegd_async_flip *af = NULL;
	struct iegd_pending_event *ev = NULL;
	unsigned long flags = 0;

	if (!target_port || target_port->pipe >= MAX_NUM_PIPES) {
		return -EINVAL;
	}
	af = &dev->async_flip[target_port->pipe];

	if (af->stopping) {
		return -ENODEV;
	}
	if (af->pending) {
		return -EBUSY;
	}

	oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
	if (iegd_priv->event_space < sizeof(*ev)) {
		oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
		return -ENOSPC;
	}
	iegd_priv->event_space -= sizeof(*ev);
	oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);

	/*
	 * Preallocate the completion event before committing to the flip, so
	 * the worker (which has no channel back to userspace) can never fail
	 * to deliver it under memory pressure; fail the ioctl synchronously
	 * here instead, before any hardware state changes.
	 */
	ev = oal_zalloc(sizeof(*ev));
	if (!ev) {
		oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
		iegd_priv->event_space += sizeof(*ev);
		oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
		return -ENOMEM;
	}

	/*
	 * Hand off the caller's buffer ref and a new file ref to the worker;
	 * both are released when the flip latches (buffer ownership transfers
	 * to display_page_flip() on success, else the worker frees it).
	 */
	file_priv_get(iegd_priv);
	af->buffer = buffer;
	af->file = iegd_priv;
	af->target_port = target_port;
	af->ev = ev;
	af->user_data = user_data;
	af->pending = true;

	oal_queue_highpri_system_work(&af->work);
	return 0;
}

/**
 * @brief Read completion events (e.g. async page-flip) from the IEGD device.
 *
 * Copies whole struct iegd_event records out of the per-file event queue.
 * Blocks until at least one event is available unless the fd is O_NONBLOCK.
 *
 * @param file Pointer to the file structure.
 * @param buf User-space buffer to read event records into.
 * @param count Size of @buf in bytes.
 * @param ppos Unused.
 * @return Number of bytes copied, or negative errno.
 */
ssize_t iegd_read(oal_file_t *file, char __user *buf, size_t count, UNUSED oal_loff_t *ppos)
{
	struct iegd_file_private *iegd_priv = (struct iegd_file_private *)file->private_data;
	ssize_t total = 0;
	unsigned long flags = 0;

	if (!iegd_priv) {
		return -EINVAL;
	}

	oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
	while (oal_list_empty(&iegd_priv->events)) {
		oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
		if (file->f_flags & O_NONBLOCK) {
			return -EAGAIN;
		}
		/* wait_event_interruptible internally assigns its return value inside
		 * an if condition; that is intentional kernel idiom, not a bug here. */
		if (oal_wait_event_interruptible(/* NOLINT(bugprone-assignment-in-if-condition) */
										 iegd_priv->event_wq, !oal_list_empty(&iegd_priv->events))) {
			return -ERESTARTSYS;
		}
		oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
	}

	while (!oal_list_empty(&iegd_priv->events)) {
		struct iegd_pending_event *ev = list_first_entry(&iegd_priv->events, struct iegd_pending_event, link);
		size_t len = ev->event.base.length;
		bool copy_failed = false;

		if (len > count - (size_t)total) {
			if (total == 0) {
				/* Caller's buffer cannot hold even one event record. */
				oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
				return -EINVAL;
			}
			break;
		}
		oal_list_del_init(&ev->link);
		oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);

		if (copy_to_user(buf + total, &ev->event, len)) {
			copy_failed = true;
		} else {
			total += (ssize_t)len;
		}
		oal_free(ev);

		oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
		iegd_priv->event_space += sizeof(*ev);
		if (copy_failed) {
			oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
			return total ? total : -EFAULT;
		}
	}
	oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);

	return total;
}

/**
 * @brief poll()/select() support for IEGD completion events.
 *
 * @param file Pointer to the file structure.
 * @param wait Poll table.
 * @return POLLIN mask when events are queued.
 */
oal_poll_t iegd_poll(oal_file_t *file, struct poll_table_struct *wait)
{
	struct iegd_file_private *iegd_priv = (struct iegd_file_private *)file->private_data;
	oal_poll_t mask = 0;
	unsigned long flags = 0;

	if (!iegd_priv) {
		return EPOLLERR;
	}
	oal_poll_wait(file, &iegd_priv->event_wq, wait);
	oal_spin_lock_irqsave(&iegd_priv->event_lock, flags);
	if (!oal_list_empty(&iegd_priv->events)) {
		mask |= EPOLLIN | EPOLLRDNORM;
	}
	oal_spin_unlock_irqrestore(&iegd_priv->event_lock, flags);
	return mask;
}
