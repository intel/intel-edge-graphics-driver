// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * GuC Command Transport (CT) layer for iegd.
 * Single-GT, single-tile, interrupt-driven CT implementation with MMIO bootstrap.
 *
 * Initialization sequence:
 *   iegd_ct_init()      — Allocate CT buffer and bind to GGTT
 *   iegd_ct_enable()    — Zero buffer, init descriptors, register via SELF_CFG MMIO
 *   iegd_ct_send_recv() — H2G write (REQUEST) + interrupt-driven G2H wait
 *   iegd_ct_send_fast() — H2G write (FAST_REQUEST, fire-and-forget)
 *
 * G2H interrupt path:
 *   GuC fires INTR_GUC (bit 25, GT_INTR_DW(0)) when G2H data is ready.
 *   iegd_guc_ct_irq_handler() wakes ct->g2h_wq directly and queues g2h_worker
 *   on the OAL high-priority system workqueue to drain unsolicited G2H messages.
 */

#include "oal.h"
#include <debug.h>
#include "iegd.h"
#include "ggtt.h"
#include "file_priv.h"
#include "buffer.h"
#include "guc_ct.h"
#include "guc.h"
#include "exec_types.h"
#include "regs/cmn_guc_regs.h"
#include "exec_internal.h"
#include "hangcheck.h"

#define MMIO_POLL_TIMEOUT_MS 50
#define MMIO_BUSY_TIMEOUT_MS 2000
#define G2H_POLL_TIMEOUT_MS 1000
#define H2G_SEND_TIMEOUT_MS 1000

/* Polling delays */
#define GUC_READY_POLL_MIN_US 500
#define GUC_READY_POLL_MAX_US 1000
#define MMIO_REPLY_POLL_US 10
#define MMIO_BUSY_POLL_US 100
#define H2G_SPACE_RETRY_MIN_US 100
#define H2G_SPACE_RETRY_MAX_US 200
#define G2H_POLL_RETRY_MIN_US 50
#define G2H_POLL_RETRY_MAX_US 100

/* CT response buffer size */
#define CT_RESP_BUF_LEN 32u

/* MMIO helpers */
static inline u32 ct_mmio_read(struct iegd_device *dev, u32 offset)
{
	return oal_mmio_read32_offset(dev->mmio_base, offset);
}

static inline void ct_mmio_write(struct iegd_device *dev, u32 offset, u32 val)
{
	oal_mmio_write32_offset(dev->mmio_base, offset, val);
}

/*
 * guc_mmio_send_recv() - Low-level MMIO send/receive via VF_SW_FLAG registers
 *
 * MMIO protocol for pre-CT communication:
 *  1. Write request DWORDs into VF_SW_FLAG(0..len-1)
 *  2. Flush with a read of last VF_SW_FLAG
 *  3. Write 0 to GUC_HOST_INTERRUPT (doorbell)
 *  4. Poll VF_SW_FLAG(0) bit 31 (GUC_HXG_ORIGIN_GUC), 50ms timeout
 *  5. Decode response type: BUSY → wait longer, RETRY → retry,
 *     FAILURE → error, SUCCESS → return DATA0
 *
 * VF_SW_FLAG base: 0x190240 (VF-accessible MMIO registers)
 * GUC_HOST_INTERRUPT: 0x1901f0, value must be 0
 */
#define VF_SW_FLAG_BASE 0x190240u
#define VF_SW_FLAG_ADDR(n) (VF_SW_FLAG_BASE + (n) * sizeof(u32))

/*
 * guc_mmio_wait_reply() - Poll for and decode GuC MMIO response
 *
 * After a request has been written to VF_SW_FLAG registers and the doorbell
 * rung, this function polls VF_SW_FLAG(0) for the GuC reply and decodes the
 * response type (BUSY, RETRY, FAILURE, SUCCESS).
 *
 * Returns:
 *   >= 0: DATA0 on SUCCESS
 *   -ENODATA:   no reply received (caller may retry)
 *   -EAGAIN:    GuC requests RETRY (caller should resend)
 *   -ETIMEDOUT: BUSY timeout
 *   -ENXIO:     FAILURE
 *   -EPROTO:    unexpected response type
 */
static int guc_mmio_wait_reply(struct iegd_device *dev, u32 request_header, u32 *response_buf)
{
	oal_ktime_t deadline = 0;
	u32 header = 0;
	int i = 0;

	/* Poll VF_SW_FLAG(0) for GuC reply (ORIGIN_GUC bit set) */
	deadline = oal_ktime_add_ms(oal_ktime_get(), MMIO_POLL_TIMEOUT_MS);
	do {
		header = ct_mmio_read(dev, VF_SW_FLAG_ADDR(0));

		if (FIELD_GET(GUC_HXG_MSG_0_ORIGIN, header) == GUC_HXG_ORIGIN_GUC) {
			break;
		}

		oal_udelay(MMIO_REPLY_POLL_US);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	/* No reply at all */
	if (FIELD_GET(GUC_HXG_MSG_0_ORIGIN, header) != GUC_HXG_ORIGIN_GUC) {
		return -ENODATA;
	}

	/* BUSY: poll up to 2s */
	if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
		deadline = oal_ktime_add_ms(oal_ktime_get(), MMIO_BUSY_TIMEOUT_MS);
		do {
			header = ct_mmio_read(dev, VF_SW_FLAG_ADDR(0));
			if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) != GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
				break;
			}
			oal_udelay(MMIO_BUSY_POLL_US);
		} while (oal_ktime_before(oal_ktime_get(), deadline));

		if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
			ERR("CT: MMIO send BUSY timeout: req[0]=0x%08x\n", request_header);
			return -ETIMEDOUT;
		}
	}

	/* RETRY: caller should resend */
	if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_NO_RESPONSE_RETRY) {
		return -EAGAIN;
	}

	/* FAILURE */
	if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_RESPONSE_FAILURE) {
		ERR("CT: MMIO send FAILURE: req[0]=0x%08x error=0x%lx hint=0x%lx\n", request_header,
			(unsigned long)FIELD_GET(GUC_HXG_FAILURE_MSG_0_ERROR, header),
			(unsigned long)FIELD_GET(GUC_HXG_FAILURE_MSG_0_HINT, header));
		return -ENXIO;
	}

	/* Must be SUCCESS */
	if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) != GUC_HXG_TYPE_RESPONSE_SUCCESS) {
		ERR("CT: MMIO send unexpected reply 0x%08x\n", header);
		return -EPROTO;
	}

	/* Copy response registers if caller wants them */
	if (response_buf) {
		response_buf[0] = header;
		for (i = 1; i < (int)VF_SW_FLAG_COUNT; i++) {
			response_buf[i] = ct_mmio_read(dev, VF_SW_FLAG_ADDR(i));
		}
	}

	return FIELD_GET(GUC_HXG_RESPONSE_MSG_0_DATA0, header);
}

/*
 * guc_mmio_send_recv() - Send MMIO request to GuC and wait for response
 *
 * @dev: the iegd device
 * @request: array of HXG request DWORDs to send
 * @len: number of DWORDs in @request (1..VF_SW_FLAG_COUNT)
 * @response_buf: optional buffer to receive VF_SW_FLAG response DWORDs
 *
 * Used for pre-CT bootstrap communication (SELF_CFG, CONTROL_CTB).
 * Validates request length, checks GuC readiness (reloading firmware if
 * the microkernel is not in READY state), writes request DWORDs into
 * VF_SW_FLAG registers, rings the doorbell, then calls
 * guc_mmio_wait_reply() to poll for the response.
 *
 * Handles lost-reply retry (once) and GuC-requested RETRY (resend).
 *
 * Return: DATA0 field from SUCCESS response (>= 0), or negative errno.
 */
static int guc_mmio_send_recv(struct iegd_device *dev, const u32 *request, u32 len, u32 *response_buf)
{
	u32 status = 0;
	u32 ukernel = 0;
	bool lost = false;
	int i = 0;
	int ret = 0;

	if (!len || len > VF_SW_FLAG_COUNT) {
		ERR("CT: MMIO send: invalid len %u\n", len);
		return -EINVAL;
	}

retry:
	/*
	 * GuC ARAT watchdog causes microkernel crashes after MMIO commands.
	 * If GuC ukernel status shows not READY (0xf0), reload firmware
	 * before sending the next request.
	 */
	status = ct_mmio_read(dev, GUC_STATUS.addr);
	ukernel = (status >> 8) & 0xff;

	if (ukernel != GUC_LOAD_STATUS_READY) {
		INFO("CT: MMIO GuC not READY (ukernel=0x%02x), reloading firmware\n", ukernel);
		ret = iegd_guc_reload(dev);
		if (ret) {
			ERR("CT: MMIO GuC reload failed: %d\n", ret);
			return ret;
		}
	}

	/*
	 * After GuC crashes/reloads, the first MMIO can hang in 0x70 (handler state).
	 * Wait briefly for GuC to return to 0xf0 (READY).
	 */
	oal_usleep_range(GUC_READY_POLL_MIN_US, GUC_READY_POLL_MAX_US);

	/* Write request DWORDs into VF_SW_FLAG registers */
	for (i = 0; i < (int)len; i++) {
		ct_mmio_write(dev, VF_SW_FLAG_ADDR(i), request[i]);
	}

	/* Flush posted write */
	(void)ct_mmio_read(dev, VF_SW_FLAG_ADDR(len - 1));

	/* Doorbell: notify GuC */
	ct_mmio_write(dev, GUC_HOST_INTERRUPT.addr, 0);

	ret = guc_mmio_wait_reply(dev, request[0], response_buf);

	/* No reply: retry once */
	if (ret == -ENODATA) {
		if (!lost) {
			lost = true;
			goto retry;
		}
		ERR("CT: MMIO send timeout: req[0]=0x%08x\n", request[0]);
		return -ETIMEDOUT;
	}

	/* GuC asked to retry: resend */
	if (ret == -EAGAIN) {
		goto retry;
	}

	return ret;
}

/*
 * iegd_guc_mmio_send_recv() - Public interface for MMIO send/receive
 *
 * Sends a HXG request to GuC via VF_SW_FLAG MMIO registers and returns
 * the response. Used for pre-CT bootstrap commands (SELF_CFG, CONTROL_CTB).
 */
int iegd_guc_mmio_send_recv(struct iegd_device *dev, const u32 *request, u32 len, u32 *response_buf)
{
	return guc_mmio_send_recv(dev, request, len, response_buf);
}

/*
 * guc_self_cfg() - Send SELF_CFG KLV configuration command via MMIO
 *
 * Action 0x0508, 4 DWORDs:
 *   DW0: ORIGIN_HOST | TYPE_REQUEST | ACTION_SELF_CFG
 *   DW1: KLV_KEY<<16 | KLV_LEN
 *   DW2: lower_32_bits(value)
 *   DW3: upper_32_bits(value)  (0 for 32-bit keys)
 */
static int guc_self_cfg(struct iegd_device *dev, u16 key, u16 klv_len, u64 val)
{
	u32 request[HOST2GUC_SELF_CFG_MSG_LEN] = {
		FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) | FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
			FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION, GUC_ACTION_HOST2GUC_SELF_CFG),
		FIELD_PREP(HOST2GUC_SELF_CFG_MSG_1_KLV_KEY, key) | FIELD_PREP(HOST2GUC_SELF_CFG_MSG_1_KLV_LEN, klv_len),
		lower_32_bits(val),
		upper_32_bits(val),
	};
	int ret = 0;

	/*
	 * The SUCCESS response DATA0 carries the number of KLVs GuC actually
	 * applied.  GuC can ACK the command yet apply zero KLVs (e.g. after a
	 * reset, when it silently rejects the config) — treating that as
	 * success leaves the CTBs unregistered and the later CONTROL_CTB
	 * ENABLE then NACKs.  Mirror xe: a count of 0 is -ENOKEY, >1 is
	 * -EPROTO, exactly 1 is success.
	 */
	ret = guc_mmio_send_recv(dev, request, ARRAY_SIZE(request), NULL);
	if (ret < 0) {
		ERR("CT: SELF_CFG key=0x%04x failed: %d\n", key, ret);
		return ret;
	}
	if (ret > 1) {
		ERR("CT: SELF_CFG key=0x%04x applied %d KLVs (expected 1)\n", key, ret);
		return -EPROTO;
	}
	if (ret == 0) {
		ERR("CT: SELF_CFG key=0x%04x rejected by GuC (0 KLVs applied)\n", key);
		return -ENOKEY;
	}

	return 0;
}

/* guc_self_cfg32() - Send a 32-bit SELF_CFG KLV command to GuC */
static int guc_self_cfg32(struct iegd_device *dev, u16 key, u32 val) { return guc_self_cfg(dev, key, 1, val); }

/* guc_self_cfg64() - Send a 64-bit SELF_CFG KLV command to GuC */
static int guc_self_cfg64(struct iegd_device *dev, u16 key, u64 val) { return guc_self_cfg(dev, key, 2, val); }

/* GuC doorbell — ring after H2G write */
static void guc_notify(struct iegd_device *dev) { ct_mmio_write(dev, GUC_HOST_INTERRUPT.addr, 0); }

/*
 * Descriptor accessors — read/write fields in shared GPU-visible memory.
 * Use oal_read_once/oal_write_once for correct ordering against GuC updates.
 */

/* desc_read_head() - Read the head pointer from a CT buffer descriptor */
/* NOLINTNEXTLINE(clang-diagnostic-address-of-packed-member) */
static u32 desc_read_head(struct guc_ct_buffer_desc *desc) { return oal_read_once(desc->head); }

/* desc_read_tail() - Read the tail pointer from a CT buffer descriptor */
/* NOLINTNEXTLINE(clang-diagnostic-address-of-packed-member) */
static u32 desc_read_tail(struct guc_ct_buffer_desc *desc) { return oal_read_once(desc->tail); }

/* desc_read_status() - Read the status field from a CT buffer descriptor */
/* NOLINTNEXTLINE(clang-diagnostic-address-of-packed-member) */
static u32 desc_read_status(struct guc_ct_buffer_desc *desc) { return oal_read_once(desc->status); }

/* desc_write_head() - Update the head pointer in a CT buffer descriptor */
/* NOLINTNEXTLINE(clang-diagnostic-address-of-packed-member) */
static void desc_write_head(struct guc_ct_buffer_desc *desc, u32 val) { oal_write_once(desc->head, val); }

/*
 * ct_g2h_has_data() - Check if the G2H ring contains unread messages.
 *
 * Safe to call from any context (including IRQ and wait_event condition)
 * without holding ct_lock.  Uses READ_ONCE on both sides to avoid compiler
 * optimisation issues with concurrent ct_dispatch_g2h() updates.
 *
 * Return: true if GuC has written G2H data that the driver has not yet read.
 */
static inline bool ct_g2h_has_data(struct iegd_ct *ct)
{
	return oal_read_once(ct->g2h.info.head) != desc_read_tail(ct->g2h.desc);
}

/* desc_write_tail() - Update the tail pointer in a CT buffer descriptor */
/* NOLINTNEXTLINE(clang-diagnostic-address-of-packed-member) */
static void desc_write_tail(struct guc_ct_buffer_desc *desc, u32 val) { oal_write_once(desc->tail, val); }

/* Forward declaration — defined after the G2H ring parsing functions below */
static void ct_dispatch_g2h(struct iegd_ct *ct);

/*
 * g2h_work_func() - Work item to drain the G2H ring after a GuC interrupt
 *
 * Scheduled by iegd_guc_ct_irq_handler() from hard-IRQ context.  Runs on
 * the OAL high-priority system workqueue where sleeping (mutex_lock) is allowed.  Acquires
 * ct_lock, dispatches all pending G2H messages, and wakes g2h_wq so any
 * remaining iegd_ct_send_recv() waiters re-check their fence.
 *
 * Primary use: drain unsolicited G2H messages (no matching fence waiter).
 * iegd_ct_send_recv() waiters also drain proactively on wakeup, so this
 * work item is a safety net rather than the critical path.
 */
static void g2h_work_func(oal_work_t *work)
{
	struct iegd_ct *ct = oal_container_of(work, struct iegd_ct, g2h_worker);

	oal_mutex_lock(&ct->ct_lock);
	ct_dispatch_g2h(ct);
	oal_mutex_unlock(&ct->ct_lock);

	oal_wake_up_all(&ct->g2h_wq);
}

/*
 * iegd_guc_ct_irq_handler() - Called from gt_irq_handler when INTR_GUC fires
 *
 * Safe to call from hard-IRQ context.  Wakes iegd_ct_send_recv() waiters
 * immediately (direct wake avoids workqueue scheduling latency) and also
 * queues g2h_worker on the OAL high-priority system workqueue for background draining of
 * unsolicited G2H messages.
 */
void iegd_guc_ct_irq_handler(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;

	if (!oal_read_once(ct->enabled)) {
		return;
	}

	/*
	 * Wake send_recv() waiters immediately so they can attempt to drain
	 * the G2H ring themselves (avoiding system workqueue scheduling
	 * latency which can be tens of ms on a loaded system).
	 * Also queue a high-priority worker for background draining of
	 * unsolicited G2H messages (those with no matching fence waiter).
	 */
	oal_wake_up_all(&ct->g2h_wq);
	oal_queue_highpri_system_work(&ct->g2h_worker);
}

/*
 * iegd_ct_init() - Allocate and bind the CT buffer
 *
 * @dev: the iegd device
 *
 * Allocates a single contiguous GPU-accessible buffer that holds both
 * the H2G and G2H CT descriptors (64 bytes each) and ring buffers.
 * The buffer is vmap'd for CPU access and bound into the GGTT so the
 * GuC can read/write it via its DMA engine.
 *
 * Buffer layout (CT_TOTAL_SIZE = 136KB):
 *   [H2G descriptor][G2H descriptor][H2G ring 4KB][G2H ring 128KB]
 *
 * Must be called before iegd_ct_enable(). Cleaned up by iegd_ct_fini().
 *
 * Return: 0 on success, negative errno on failure.
 */
int iegd_ct_init(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;
	struct iegd_buffer_object *buf = NULL;
	int ret = 0;

	OAL_BUILD_BUG_ON(sizeof(struct guc_ct_buffer_desc) != 64);
	OAL_BUILD_BUG_ON(CT_TOTAL_SIZE % PAGE_SIZE);

	buf = alloc_buffer(dev, CT_TOTAL_SIZE, PAGE_SIZE, false);
	if (oal_is_err(buf)) {
		ERR("CT: failed to alloc CT buffer\n");
		return (int)oal_ptr_err(buf);
	}

	/* Map CPU-side virtual address */
	if (!vmap_buffer(buf)) {
		ERR("CT: failed to vmap CT buffer\n");
		ret = -ENOMEM;
		goto err_free;
	}

	/* Bind CT buffer into GGTT */
	if (!bind_buffer_to_ggtt(&dev->ggtt, buf)) {
		ERR("CT: failed to bind CT buffer to GGTT\n");
		ret = -ENOMEM;
		goto err_free;
	}

	ct->buf = buf;
	ct->ggtt_addr = (u32)BUFFER_GGTT_ADDR(buf);
	ct->enabled = false;
	oal_mutex_init(&ct->ct_lock);
	ct->fence_seqno = 0;
	ct->fast_seqno = 0;
	oal_idr_init(&ct->fence_lookup);
	oal_atomic_set(&ct->sched_done_ctx_id, -1);
	oal_mutex_init(&ct->sched_done_lock);
	oal_init_waitqueue_head(&ct->g2h_wq);
	oal_init_work(&ct->g2h_worker, g2h_work_func);

	INFO("CT: buffer allocated at GGTT 0x%08x, size %u KB\n", ct->ggtt_addr, CT_TOTAL_SIZE / 1024);

	return 0;

err_free:
	free_buffer(buf);
	return ret;
}

/* ct_init_descriptors() - Zero the CT buffer and set up H2G/G2H channel state */
static void ct_init_descriptors(struct iegd_ct *ct)
{
	u8 *base = BUFFER_VIRT_ADDR(ct->buf);

	/* Zero entire buffer (descriptors + rings) */
	memset(base, 0, CT_TOTAL_SIZE);
	/* Ensure zeros are visible to GuC before descriptor init */
	oal_wmb();

	/* H2G channel */
	ct->h2g.desc = (struct guc_ct_buffer_desc *)(base + CT_H2G_DESC_OFFSET);
	ct->h2g.cmds = (u32 *)(base + CT_H2G_BUF_OFFSET);
	ct->h2g.info.size = CT_H2G_BUF_DWORDS;
	ct->h2g.info.head = 0;
	ct->h2g.info.tail = 0;
	/* CIRC_SPACE: available = size - 1 (one slot always kept empty) */
	ct->h2g.info.space = CT_H2G_BUF_DWORDS - 1;
	ct->h2g.info.broken = false;

	/* G2H channel */
	ct->g2h.desc = (struct guc_ct_buffer_desc *)(base + CT_G2H_DESC_OFFSET);
	ct->g2h.cmds = (u32 *)(base + CT_G2H_BUF_OFFSET);
	ct->g2h.info.size = CT_G2H_BUF_DWORDS;
	ct->g2h.info.head = 0;
	ct->g2h.info.tail = 0;
	ct->g2h.info.space = CT_G2H_BUF_DWORDS - 1 - CT_G2H_RESV_DWORDS;
	ct->g2h.info.broken = false;
}

/* ct_register_h2g() - Register H2G CT buffer with GuC via SELF_CFG MMIO */
static int ct_register_h2g(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;
	u32 desc_addr = ct->ggtt_addr + CT_H2G_DESC_OFFSET;
	u32 buf_addr = ct->ggtt_addr + CT_H2G_BUF_OFFSET;
	u32 buf_size = CT_H2G_BUF_SIZE;
	int ret = 0;

	/* H2G descriptor address (64-bit) */
	ret = guc_self_cfg64(dev, GUC_KLV_SELF_CFG_H2G_CTB_DESCRIPTOR_ADDR_KEY, desc_addr);
	if (ret) {
		return ret;
	}

	/* H2G ring buffer address (64-bit) */
	ret = guc_self_cfg64(dev, GUC_KLV_SELF_CFG_H2G_CTB_ADDR_KEY, buf_addr);
	if (ret) {
		return ret;
	}

	/* H2G ring buffer size (32-bit) */
	ret = guc_self_cfg32(dev, GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY, buf_size);
	if (ret) {
		return ret;
	}

	return 0;
}

/* ct_register_g2h() - Register G2H CT buffer with GuC via SELF_CFG MMIO */
static int ct_register_g2h(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;
	u32 desc_addr = ct->ggtt_addr + CT_G2H_DESC_OFFSET;
	u32 buf_addr = ct->ggtt_addr + CT_G2H_BUF_OFFSET;
	u32 buf_size = CT_G2H_BUF_SIZE;
	int ret = 0;

	/* G2H descriptor address (64-bit) */
	ret = guc_self_cfg64(dev, GUC_KLV_SELF_CFG_G2H_CTB_DESCRIPTOR_ADDR_KEY, desc_addr);
	if (ret) {
		return ret;
	}

	/* G2H ring buffer address (64-bit) */
	ret = guc_self_cfg64(dev, GUC_KLV_SELF_CFG_G2H_CTB_ADDR_KEY, buf_addr);
	if (ret) {
		return ret;
	}

	/* G2H ring buffer size (32-bit) */
	ret = guc_self_cfg32(dev, GUC_KLV_SELF_CFG_G2H_CTB_SIZE_KEY, buf_size);
	if (ret) {
		return ret;
	}

	return 0;
}

/* ct_control_toggle() - Enable or disable CT channel via CONTROL_CTB MMIO */
static int ct_control_toggle(struct iegd_device *dev, bool enable)
{
	u32 request[HOST2GUC_CONTROL_CTB_MSG_LEN] = {
		FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) | FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
			FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION, GUC_ACTION_HOST2GUC_CONTROL_CTB),
		FIELD_PREP(HOST2GUC_CONTROL_CTB_MSG_1_CONTROL, enable ? GUC_CTB_CONTROL_ENABLE : GUC_CTB_CONTROL_DISABLE),
	};
	int ret = 0;

	ret = guc_mmio_send_recv(dev, request, ARRAY_SIZE(request), NULL);
	if (ret < 0) {
		ERR("CT: CONTROL_CTB(%s) failed: %d\n", enable ? "ENABLE" : "DISABLE", ret);
		return ret;
	}

	return 0;
}

/*
 * iegd_ct_enable() - Initialize and enable CT communication
 *
 * @dev: the iegd device (must have ct.buf allocated via iegd_ct_init)
 *
 * Brings up the CT channel in three phases:
 *  1. Zero the shared buffer and initialize H2G/G2H descriptor state
 *  2. Register H2G and G2H buffers with GuC via six SELF_CFG MMIO
 *     commands (descriptor addr, ring addr, ring size for each channel)
 *  3. Send CONTROL_CTB ENABLE to activate the channel
 *
 * After success, ct->enabled is true and iegd_ct_send_recv() can be used.
 * All SELF_CFG and CONTROL_CTB commands use MMIO (guc_mmio_send_recv),
 * since CT is not yet available at this point.
 *
 * Return: 0 on success, negative errno on failure.
 */
int iegd_ct_enable(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;
	int ret = 0;

	/* Initialize descriptors and zero ring buffers */
	ct_init_descriptors(ct);

	/* Register H2G buffer (3 SELF_CFG KLV commands) */
	ret = ct_register_h2g(dev);
	if (ret) {
		goto err;
	}
	INFO("CT: H2G buffer registered (addr=0x%08x, size=%u)\n", ct->ggtt_addr + CT_H2G_BUF_OFFSET, CT_H2G_BUF_SIZE);

	/* Register G2H buffer (3 SELF_CFG KLV commands) */
	ret = ct_register_g2h(dev);
	if (ret) {
		goto err;
	}
	INFO("CT: G2H buffer registered (addr=0x%08x, size=%u)\n", ct->ggtt_addr + CT_G2H_BUF_OFFSET, CT_G2H_BUF_SIZE);
	/* Enable CT channel (CONTROL_CTB ENABLE) */
	ret = ct_control_toggle(dev, true);
	if (ret) {
		goto err;
	}

	ct->enabled = true;
	INFO("CT: H2G/G2H channel enabled\n");
	return 0;

err:
	ERR("CT: enable failed: %d\n", ret);
	return ret;
}

/*
 * h2g_write() - Write a message into the H2G ring buffer
 *
 * Ring layout written by h2g_write (full_len = len + 1 DW CTB hdr):
 *   cmds[tail+0]: CTB header  — FENCE<<16 | FORMAT<<12 | NUM_DWORDS
 *   cmds[tail+1]: HXG header  — ORIGIN | TYPE | ACTION
 *   cmds[tail+2..]: action payload DW[1..len-1]
 */
static int h2g_write(struct iegd_ct *ct, const u32 *action, u32 len, u16 fence, bool want_response)
{
	struct iegd_ctb *h2g = &ct->h2g;
	u32 full_len = len + GUC_CTB_HDR_LEN; /* total DWORDs in ring */
	u32 tail = h2g->info.tail;
	u32 i = 0;

	if (full_len > GUC_CTB_MSG_MAX_LEN) {
		ERR("CT: H2G message too large: %u DW\n", full_len);
		return -EINVAL;
	}

	/* Check descriptor status */
	if (desc_read_status(h2g->desc)) {
		ERR("CT: H2G desc status non-zero: 0x%08x\n", desc_read_status(h2g->desc));
		h2g->info.broken = true;
		return -EPIPE;
	}

	/* Wrap: if message would overflow, zero-pad (NOPs) and reset tail */
	if (tail + full_len > h2g->info.size) {
		DBG("CT: H2G ring wrap: tail=%u, msg_len=%u, ring_size=%u\n", tail, full_len, h2g->info.size);
		/* Fill remaining slots with zero (NOP) */
		memset(h2g->cmds + tail, 0, (h2g->info.size - tail) * sizeof(u32));
		/* Ensure NOPs are visible before updating tail pointer */
		oal_wmb();
		h2g->info.space -= (h2g->info.size - tail);
		h2g->info.tail = 0;
		desc_write_tail(h2g->desc, 0);
		tail = 0;
		/* Caller re-checks space and retries */
		return -EAGAIN;
	}

	/*
	 * DW0: CTB header
	 *   FENCE[31:16] | FORMAT[15:12]=HXG | reserved[11:8] | NUM_DWORDS[7:0]
	 *   NUM_DWORDS = length of HXG message (= len, which includes HXG DW0)
	 */
	h2g->cmds[tail] = FIELD_PREP(GUC_CTB_MSG_0_FENCE, fence) | FIELD_PREP(GUC_CTB_MSG_0_FORMAT, GUC_CTB_FORMAT_HXG) |
					  FIELD_PREP(GUC_CTB_MSG_0_NUM_DWORDS, len);

	/*
	 * DW1: HXG header
	 *   ORIGIN_HOST | TYPE_REQUEST (or FAST_REQUEST) | action[0]
	 *   action[0] carries ACTION[15:0] (and DATA0[27:16] if needed)
	 */
	h2g->cmds[tail + 1] =
		FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
		FIELD_PREP(GUC_HXG_MSG_0_TYPE, want_response ? GUC_HXG_TYPE_REQUEST : GUC_HXG_TYPE_FAST_REQUEST) |
		/* action[0] holds the action code in bits 15:0 */
		(action[0] & (GUC_HXG_REQUEST_MSG_0_DATA0 | GUC_HXG_REQUEST_MSG_0_ACTION));

	/* DW2+: remaining action payload */
	for (i = 1; i < len; i++) {
		h2g->cmds[tail + 1 + i] = action[i];
	}

	/* Ensure message is visible to GuC before updating tail */
	oal_wmb();

	/* Advance local tail */
	h2g->info.tail = (tail + full_len) % h2g->info.size;
	h2g->info.space -= full_len;

	/* Update descriptor tail (GuC reads this to find new messages) */
	desc_write_tail(h2g->desc, h2g->info.tail);

	return 0;
}

/* H2G space check - refresh from GuC-updated head if needed */
static bool h2g_has_room(struct iegd_ct *ct, u32 needed)
{
	struct iegd_ctb *h2g = &ct->h2g;

	if (needed <= h2g->info.space) {
		return true;
	}

	/* Refresh head from descriptor (GuC updates it as it consumes) */
	h2g->info.head = desc_read_head(h2g->desc);

	if (h2g->info.head >= h2g->info.size) {
		ERR("CT: H2G invalid head %u >= size %u\n", h2g->info.head, h2g->info.size);
		h2g->info.broken = true;
		return false;
	}

	/* Recalculate available space */
	h2g->info.space = CIRC_SPACE(h2g->info.tail, h2g->info.head, h2g->info.size);

	return needed <= h2g->info.space;
}

/*
 * g2h_read_one() - Parse one G2H message from the ring if available
 *
 * Ring layout:
 *   cmds[head+0]: CTB header — FENCE<<16 | NUM_DWORDS
 *   cmds[head+1]: HXG header — ORIGIN_GUC | TYPE | DATA0
 *   cmds[head+2..]: HXG payload
 *
 * Returns: 1 if a message was consumed, 0 if ring empty, <0 on error
 */
static int g2h_read_one(struct iegd_ct *ct, u32 *fence_out, u32 *header_out, u32 *payload, u32 payload_max,
						u32 *payload_len_out)
{
	struct iegd_ctb *g2h = &ct->g2h;
	u32 tail = 0;
	u32 ctb_hdr = 0;
	u32 msg_len = 0;
	u32 hxg_hdr = 0;
	u32 head = g2h->info.head;
	u32 i = 0;

	/* Read GuC-updated tail */
	tail = desc_read_tail(g2h->desc);

	if (head == tail) {
		return 0; /* ring empty */
	}

	if (tail >= g2h->info.size) {
		ERR("CT: G2H tail %u out of range (size=%u)\n", tail, g2h->info.size);
		g2h->info.broken = true;
		return -EIO;
	}

	/* Read CTB header at current head */
	ctb_hdr = g2h->cmds[head];
	msg_len = FIELD_GET(GUC_CTB_MSG_0_NUM_DWORDS, ctb_hdr);

	if (msg_len == 0 || msg_len > GUC_CTB_MSG_MAX_LEN) {
		ERR("CT: G2H invalid msg_len=%u at head=%u\n", msg_len, head);
		g2h->info.broken = true;
		return -EIO;
	}

	/* Check this full message fits before the tail */
	if (CIRC_CNT(tail, head, g2h->info.size) < (1 + msg_len)) {
		ERR("CT: G2H ring underflow: head=%u tail=%u len=%u\n", head, tail, msg_len);
		g2h->info.broken = true;
		return -EIO;
	}

	/* Read HXG header (DW after CTB header) */
	hxg_hdr = g2h->cmds[(head + 1) % g2h->info.size];

	if (FIELD_GET(GUC_HXG_MSG_0_ORIGIN, hxg_hdr) != GUC_HXG_ORIGIN_GUC) {
		ERR("CT: G2H message not from GuC: hxg=0x%08x\n", hxg_hdr);
		g2h->info.broken = true;
		return -EIO;
	}

	/* Extract payload (msg_len - 1 DWORDs after the HXG header) */
	*fence_out = FIELD_GET(GUC_CTB_MSG_0_FENCE, ctb_hdr);
	*header_out = hxg_hdr;
	*payload_len_out = (msg_len > 1) ? (msg_len - 1) : 0;

	if (*payload_len_out > payload_max) {
		ERR("CT: G2H payload too large: %u > %u\n", *payload_len_out, payload_max);
		*payload_len_out = payload_max;
	}

	for (i = 0; i < *payload_len_out; i++) {
		payload[i] = g2h->cmds[(head + 2 + i) % g2h->info.size];
	}

	/* Advance head past this message (1 CTB hdr + msg_len HXG DWs) */
	g2h->info.head = (head + 1 + msg_len) % g2h->info.size;
	desc_write_head(g2h->desc, g2h->info.head);

	return 1;
}

/*
 * ct_handle_event() - Process a single unsolicited G2H EVENT message
 *
 * Called from ct_dispatch_g2h() when the HXG type is GUC_HXG_TYPE_EVENT.
 * Events are GuC-initiated notifications (no host-side fence is waiting):
 *
 *   CONTEXT_RESET_NOTIFICATION  — GuC reset a specific context (payload[0]
 *                                  carries guc_id).  We route this through
 *                                  the hangcheck ban + per-queue stop /
 *                                  GT reset escalation, same as a host-side
 *                                  hangcheck timeout would.
 *   ENGINE_FAILURE_NOTIFICATION — Engine-wide failure.  payload[0] is guc_id
 *                                  (or 0xffffffff); we ban the queue if we
 *                                  can identify it, otherwise full GT reset.
 *   NOTIFY_EXCEPTION            — GuC fatal exception.  Full GT reset.
 *   NOTIFY_CRASH_DUMP_POSTED    — GuC posted a crash dump.  Log only.
 *   NOTIFY_FLUSH_LOG_BUFFER     — GuC log buffer rolled over.  Log only.
 *   Other / unknown actions     — Log and drop.
 *
 * Caller must hold ct->ct_lock.  This is safe: the handler never sends a
 * CT message or re-acquires ct_lock inline.  Recovery actions are deferred
 * to work items (iegd_hangcheck_queue_guc_reset() takes a queue reference
 * and schedules guc_reset_work_fn(); exceptions schedule the GT-reset
 * worker), so the blocking CT round-trips run later off ct_lock and cannot
 * deadlock the poller.
 */
static void ct_handle_event(struct iegd_ct *ct, u32 hxg_hdr, const u32 *payload, u32 payload_len)
{
	struct iegd_device *dev = NULL;
	u32 action = FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, hxg_hdr);
	u32 guc_id = 0;

	dev = oal_container_of(ct, struct iegd_device, ct);

	switch (action) {
	case XE_GUC_ACTION_CONTEXT_RESET_NOTIFICATION:
		if (payload_len < 1) {
			ERR("CT: CONTEXT_RESET event truncated (len=%u)\n", payload_len);
			break;
		}
		guc_id = payload[0];
		ERR("iegd: GuC reported CONTEXT_RESET for guc_id=%u\n", guc_id);

		/*
		 * Defer the actual recovery: it issues blocking CT round-trips
		 * and must not run here (we hold ct_lock inside the G2H worker).
		 * Mirrors xe's reset handler, which kicks the TDR worker.
		 */
		iegd_hangcheck_queue_guc_reset(dev, guc_id, "GuC CONTEXT_RESET");
		break;

	case XE_GUC_ACTION_ENGINE_FAILURE_NOTIFICATION:
		if (payload_len >= 1) {
			guc_id = payload[0];
			ERR("iegd: GuC ENGINE_FAILURE guc_id=%u reason=0x%x\n", guc_id, payload_len >= 2 ? payload[1] : 0);
			iegd_hangcheck_queue_guc_reset(dev, guc_id, "GuC ENGINE_FAILURE");
		} else {
			ERR("iegd: GuC ENGINE_FAILURE (no payload) — full GT reset\n");
			iegd_hangcheck_request_gt_reset(dev, "engine failure");
		}
		break;

	case XE_GUC_ACTION_NOTIFY_EXCEPTION:
		ERR("iegd: GuC NOTIFY_EXCEPTION — GuC firmware is in trouble\n");
		iegd_hangcheck_request_gt_reset(dev, "GuC exception");
		break;

	case XE_GUC_ACTION_NOTIFY_MEMORY_CAT_ERROR:
		/*
		 * Payload: msg[0] = guc_id (0xFFFFFFFF if GuC couldn't map
		 *                   the fault to any context),
		 *          msg[1] = HW-defined error type (optional).
		 *
		 * A CAT (Catastrophic) memory error means the engine took an
		 * unrecoverable PPGTT/IOMMU fault while executing on behalf of
		 * this context.  Treat the same as a GuC-reported context
		 * reset: the offending queue is dead and must go through the
		 * recoverable-or-ban path (which marks the in-flight job
		 * -EIO, rewinds the LRC, and replays survivors).
		 *
		 * Without this handler the G2H was silently dropped, leaving
		 * userspace waiting forever on a fence that will never
		 * complete because the engine is wedged on this context.
		 */
		if (payload_len < 1) {
			ERR("CT: NOTIFY_MEMORY_CAT_ERROR truncated (len=%u)\n", payload_len);
			break;
		}
		guc_id = payload[0];
		if (guc_id == 0xFFFFFFFFu) {
			ERR("iegd: GuC CAT error reported with no context mapping — full GT reset\n");
			iegd_hangcheck_request_gt_reset(dev, "CAT error (unknown context)");
			break;
		}
		/*
		 * A CAT error for the same guc_id often follows a
		 * CONTEXT_RESET notification for the same context within
		 * microseconds: force-preemption mid-batch leaves the CS
		 * in an indeterminate state, so GuC raises both events.
		 * Log at ERR only when this is the first recovery event
		 * for this queue; log at DBG when the queue already has a
		 * reset pending (duplicate — no new information).
		 */
		if (iegd_hangcheck_queue_guc_reset(dev, guc_id, "GuC CAT error")) {
			ERR("iegd: GuC CAT error on guc_id=%u type=0x%x\n", guc_id, payload_len >= 2 ? payload[1] : 0);
		} else {
			DBG("iegd: GuC CAT error on guc_id=%u type=0x%x (reset already pending — expected after "
				"force-preemption)\n",
				guc_id, payload_len >= 2 ? payload[1] : 0);
		}
		break;

	case XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE:
		/*
		 * GuC notifies us that a SCHED_CONTEXT_MODE_SET completed.
		 * Capture the ctx_id so iegd_ct_wait_for_sched_done() can
		 * unblock the exec-queue stop/disable path.
		 *
		 * status=0  — context cleanly quiesced at a safe boundary
		 * status!=0 — context was forcibly preempted (e.g. via a 1µs
		 *             preemption timeout set by set_min_preemption_timeout
		 *             before DISABLE).  This is expected behaviour for
		 *             normal context teardown when the context was still
		 *             executing; it is NOT an error.
		 */
		if (payload_len >= 1) {
			u32 done_ctx_id = payload[0];
			u32 status = (payload_len >= 2) ? payload[1] : 0;

			DBG("CT: SCHED_CONTEXT_MODE_DONE ctx_id=%u status=0x%x\n", done_ctx_id, status);

			/*
			 * Always signal regardless of status so
			 * iegd_ct_wait_for_sched_done() unblocks promptly.
			 * The hang-recovery caller checks the DEREGISTER result
			 * to decide whether a GT reset is needed.
			 */
			oal_atomic_set(&ct->sched_done_ctx_id, (int)done_ctx_id);
		}
		break;

	case XE_GUC_ACTION_NOTIFY_CRASH_DUMP_POSTED:
		ERR("iegd: GuC posted a crash dump (action=0x%04x)\n", action);
		break;

	case XE_GUC_ACTION_NOTIFY_FLUSH_LOG_BUFFER_TO_FILE:
		DBG("iegd: GuC log buffer flush notification\n");
		break;

	default:
		DBG("CT: unhandled G2H event action=0x%04x len=%u\n", action, payload_len);
		break;
	}
}

/*
 * ct_dispatch_g2h() - Read all pending G2H messages and dispatch to waiters
 *
 * Caller must hold ct->ct_lock.  Reads G2H messages one at a time, looks up
 * the fence seqno in the IDR, fills in the g2h_fence result fields,
 * and marks the fence done so the polling waiter can proceed.  Messages
 * with unknown fences are logged and discarded (e.g. unsolicited events).
 */
static void ct_dispatch_g2h(struct iegd_ct *ct)
{
	u32 resp_payload[CT_RESP_BUF_LEN] = {0};
	u32 resp_fence = 0;
	u32 resp_hdr = 0;
	u32 resp_payload_len = 0;
	u32 resp_type = 0;
	struct g2h_fence *gf = NULL;
	int ret = 0;

	while ((ret = g2h_read_one(ct, &resp_fence, &resp_hdr, resp_payload, CT_RESP_BUF_LEN, &resp_payload_len)) > 0) {

		resp_type = FIELD_GET(GUC_HXG_MSG_0_TYPE, resp_hdr);

		/*
		 * Unsolicited GuC -> host event (no fence is waiting).
		 * Route to the event handler and continue.
		 */
		if (resp_type == GUC_HXG_TYPE_EVENT) {
			ct_handle_event(ct, resp_hdr, resp_payload, resp_payload_len);
			continue;
		}

		gf = oal_idr_remove(&ct->fence_lookup, resp_fence);
		if (!gf) {
			DBG("CT: G2H fence 0x%04x not found (unsolicited?)\n", resp_fence);
			continue;
		}

		if (resp_type == GUC_HXG_TYPE_NO_RESPONSE_RETRY) {
			gf->retry = true;
			gf->error = 0; /* distinguish from failure */
		} else if (resp_type == GUC_HXG_TYPE_RESPONSE_FAILURE) {
			gf->fail = true;
			gf->error = (u16)FIELD_GET(GUC_HXG_FAILURE_MSG_0_ERROR, resp_hdr);
			gf->hint = (u16)FIELD_GET(GUC_HXG_FAILURE_MSG_0_HINT, resp_hdr);
		} else if (resp_type == GUC_HXG_TYPE_RESPONSE_SUCCESS) {
			gf->response_data = FIELD_GET(GUC_HXG_RESPONSE_MSG_0_DATA0, resp_hdr);
		} else if (resp_type == GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
			/* Re-insert and let waiter retry */
			if (oal_idr_alloc(&ct->fence_lookup, gf, resp_fence, resp_fence + 1, GFP_ATOMIC) < 0) {
				ERR("CT: fence 0x%04x re-insert failed\n", resp_fence);
				gf->fail = true;
				gf->error = 0;
			} else {
				continue;
			}
		} else {
			ERR("CT: unexpected G2H type %u for fence 0x%04x\n", resp_type, resp_fence);
			gf->fail = true;
			gf->error = 0;
		}

		/* Signal completion */
		WRITE_ONCE(gf->done, true);
	}

	if (ret < 0) {
		ERR("CT: G2H dispatch halted: %d\n", ret);
	}
}

/*
 * iegd_ct_send_recv() - Blocking CT send + interrupt-driven receive
 *
 * @dev: the iegd device
 * @action: HXG action DWORDs (action[0] contains the action code)
 * @len: number of DWORDs in @action
 *
 * Primary CT communication path after ct_enable().  Writes the H2G message
 * as a REQUEST, rings the doorbell, then sleeps on ct->g2h_wq until
 * the G2H ring contains a matching response and the fence is marked done.
 *
 * Return: DATA0 from SUCCESS response (>= 0), or negative errno.
 */
int iegd_ct_send_recv(struct iegd_device *dev, const u32 *action, u32 len)
{
	struct iegd_ct *ct = &dev->ct;
	struct iegd_ctb *h2g = &ct->h2g;
	u32 full_len = len + GUC_CTB_HDR_LEN;
	struct g2h_fence g2h_fence;
	oal_ktime_t deadline = 0;
	u16 fence = 0;
	int ret = 0;

	if (!ct->enabled) {
		ERR("CT: send_recv called before CT is enabled\n");
		return -ENODEV;
	}

	if (h2g->info.broken) {
		ERR("CT: H2G channel broken\n");
		return -EPIPE;
	}

	/* Initialize stack-based fence */
	memset(&g2h_fence, 0, sizeof(g2h_fence));

	oal_mutex_lock(&ct->ct_lock);

	DBG("CT: Sending H2G action=0x%04x, len=%u\n", action[0], len);

retry:
	/* Allocate fence - bit 15 = 0 means tracked (expects G2H response) */
	fence = (u16)(ct->fence_seqno++ & CT_SEQNO_MASK);
	g2h_fence.done = false;
	g2h_fence.retry = false;
	g2h_fence.fail = false;

	/* Register fence in IDR before sending */
	ret = oal_idr_alloc(&ct->fence_lookup, &g2h_fence, fence, fence + 1, GFP_KERNEL);
	if (ret < 0) {
		ERR("CT: failed to store fence 0x%04x: %d\n", fence, ret);
		goto out;
	}

	/* Wait for H2G ring space */
	deadline = oal_ktime_add_ms(oal_ktime_get(), H2G_SEND_TIMEOUT_MS);
retry_write:
	while (!h2g_has_room(ct, full_len)) {
		if (oal_ktime_after(oal_ktime_get(), deadline)) {
			ERR("CT: H2G send timeout waiting for space\n");
			oal_idr_remove(&ct->fence_lookup, fence);
			ret = -EBUSY;
			goto out;
		}
		oal_mutex_unlock(&ct->ct_lock);
		oal_usleep_range(H2G_SPACE_RETRY_MIN_US, H2G_SPACE_RETRY_MAX_US);
		oal_mutex_lock(&ct->ct_lock);
	}

	ret = h2g_write(ct, action, len, fence, true /* want_response */);
	if (ret == -EAGAIN) {
		goto retry_write; /* wrapped - space recalculated, retry */
	}
	if (ret < 0) {
		oal_idr_remove(&ct->fence_lookup, fence);
		goto out;
	}

	/* Notify GuC */
	guc_notify(dev);

	/*
	 * Release lock so other threads can send while we wait.
	 * iegd_guc_ct_irq_handler() will wake g2h_wq when the GuC fires
	 * INTR_GUC; we also queue g2h_worker for background draining.
	 */
	oal_mutex_unlock(&ct->ct_lock);

	/*
	 * Wait for the G2H response.  The IRQ handler wakes g2h_wq as soon
	 * as the GuC interrupt fires; we check two conditions:
	 *   1. g2h_fence.done  — set by whoever dispatches our response
	 *   2. ct_g2h_has_data — G2H ring has data (GuC wrote something)
	 *
	 * When woken because of ct_g2h_has_data (condition 2), we drain the
	 * G2H ring ourselves under ct_lock, then loop back.  This removes the
	 * dependency on the system workqueue (which can add tens of ms when
	 * busy) and gives sub-millisecond response after the IRQ fires.
	 *
	 * The high-priority g2h_worker still runs concurrently; if it drains
	 * the ring first the proactive lock-and-dispatch below is a no-op.
	 *
	 * Use an absolute deadline so unrelated G2H wakeups — other threads
	 * generating traffic that makes ct_g2h_has_data() true — do not reset
	 * the per-request timeout. Pass only the remaining timeout ticks each
	 * iteration; once the deadline has passed tmo is forced to 0.
	 */
	oal_timeout_deadline_t g2h_deadline = oal_timeout_deadline_ms(G2H_POLL_TIMEOUT_MS);
	while (!oal_read_once(g2h_fence.done)) {
		long remaining = oal_timeout_remaining(g2h_deadline);
		long tmo = 0;
		if (remaining > 0) {
			/* wait_event_timeout internally uses an assignment inside an if
			 * condition (schedule_timeout return check); that is intentional
			 * kernel idiom, not a bug in this code.
			 */
			tmo = oal_wait_event_timeout(ct->g2h_wq, /* NOLINT(bugprone-assignment-in-if-condition) */
										 (oal_read_once(g2h_fence.done) || ct_g2h_has_data(ct)), remaining);
		} else {
			tmo = 0;
		}
		if (!tmo) {
			/* Timed out — drain the ring first (missed interrupt?) then re-check */
			oal_mutex_lock(&ct->ct_lock);
			ct_dispatch_g2h(ct);
			if (!oal_read_once(g2h_fence.done)) {
				ERR("CT: G2H timeout for action=0x%04x fence=0x%04x\n", action[0], fence);
				oal_idr_remove(&ct->fence_lookup, fence);
				oal_mutex_unlock(&ct->ct_lock);
				return -ETIMEDOUT;
			}
			oal_mutex_unlock(&ct->ct_lock);
			break;
		}

		/* Woken by IRQ (G2H data arrived). Drain ring proactively so
		 * we don't have to wait for the workqueue to be scheduled. */
		if (!oal_read_once(g2h_fence.done)) {
			oal_mutex_lock(&ct->ct_lock);
			ct_dispatch_g2h(ct);
			oal_mutex_unlock(&ct->ct_lock);
		}
	}

	/* Fence completed — check result */
	if (g2h_fence.retry) {
		oal_mutex_lock(&ct->ct_lock);
		goto retry;
	}

	if (g2h_fence.fail) {
		ERR("CT: G2H FAILURE action=0x%04x error=0x%04x hint=0x%04x\n", action[0], g2h_fence.error, g2h_fence.hint);
		return -ENXIO;
	}

	return (int)g2h_fence.response_data;

out:
	oal_mutex_unlock(&ct->ct_lock);
	return ret;
}

/**
 * iegd_ct_send_fast() - Non-blocking H2G fire-and-forget send
 *
 * Writes the H2G message as a FAST_REQUEST (GuC processes it but sends no
 * G2H response), rings the doorbell, and returns immediately.
 *
 * Use for commands that need no confirmation: CONTEXT_POLICIES and
 * SCHED_CONTEXT KICK.  For commands requiring a G2H response
 * (CONTEXT_REGISTRATION, SCHED_CONTEXT_MODE_SET ENABLE) use
 * iegd_ct_send_recv().
 *
 * Return: 0 on success, negative errno if the ring is full or broken.
 */
int iegd_ct_send_fast(struct iegd_device *dev, const u32 *action, u32 len)
{
	struct iegd_ct *ct = &dev->ct;
	struct iegd_ctb *h2g = &ct->h2g;
	u32 full_len = len + GUC_CTB_HDR_LEN;
	oal_ktime_t deadline = 0;
	int ret = 0;

	if (!ct->enabled) {
		ERR("CT: send_fast called before CT is enabled\n");
		return -ENODEV;
	}

	if (h2g->info.broken) {
		ERR("CT: H2G channel broken\n");
		return -EPIPE;
	}

	oal_mutex_lock(&ct->ct_lock);

	deadline = oal_ktime_add_ms(oal_ktime_get(), H2G_SEND_TIMEOUT_MS);
retry_fast:
	while (!h2g_has_room(ct, full_len)) {
		if (oal_ktime_after(oal_ktime_get(), deadline)) {
			ERR("CT: H2G send_fast timeout waiting for space\n");
			oal_mutex_unlock(&ct->ct_lock);
			return -EBUSY;
		}
		oal_mutex_unlock(&ct->ct_lock);
		oal_usleep_range(H2G_SPACE_RETRY_MIN_US, H2G_SPACE_RETRY_MAX_US);
		oal_mutex_lock(&ct->ct_lock);
	}

	/* FAST_REQUEST: GuC processes the message but sends no G2H response.
	 * Use bit 15 (CT_SEQNO_UNTRACKED) so this fence can never collide with
	 * a tracked REQUEST fence (which always has bit 15 clear). */
	{
		u16 fence = (u16)(CT_SEQNO_UNTRACKED | (ct->fast_seqno++ & CT_SEQNO_MASK));

		ret = h2g_write(ct, action, len, fence, false);
	}
	if (ret == -EAGAIN) {
		goto retry_fast;
	}
	if (ret < 0) {
		oal_mutex_unlock(&ct->ct_lock);
		return ret;
	}

	guc_notify(dev);
	oal_mutex_unlock(&ct->ct_lock);
	return 0;
}

/*
 * iegd_ct_arm_sched_done_capture() - Arm the SCHED_CONTEXT_MODE_DONE event slot
 *
 * Must be called (with no locks held) immediately before sending
 * SCHED_CONTEXT_MODE_SET DISABLE over CT.  Clears any stale value so that
 * iegd_ct_wait_for_sched_done() does not mistake a previous iteration's event
 * for the current one.
 */
void iegd_ct_arm_sched_done_capture(struct iegd_device *dev) { oal_atomic_set(&dev->ct.sched_done_ctx_id, -1); }

/*
 * iegd_ct_wait_for_sched_done() - Wait for GUC2HOST_SCHED_CONTEXT_MODE_DONE
 *
 * @dev:    the iegd device
 * @ctx_id: GuC context ID that was disabled
 *
 * After sending SCHED_CONTEXT_MODE_SET DISABLE as a CT REQUEST, GuC responds
 * with an immediate RESPONSE_SUCCESS (ACK) and later sends an unsolicited
 * GUC_ACTION_SCHED_CONTEXT_MODE_DONE G2H EVENT when the context is fully
 * quiesced.  This function sleeps on g2h_wq until that event is captured by
 * ct_dispatch_g2h() (up to 2 s — 3× the 640 ms default preemption timeout,
 * which is further reduced to 1 µs by set_min_preemption_timeout() before
 * DISABLE so SCHED_DONE typically arrives within ~200 ms on PTL firmware)
 * before the caller proceeds to DEREGISTER_CONTEXT.
 *
 * iegd_ct_arm_sched_done_capture() must be called before the DISABLE CT send.
 *
 * NOTE: only one concurrent DISABLE/wait is supported per device.  If two
 * exec queues are destroyed simultaneously the waiter for the first may
 * observe a spurious 2 s timeout (it will WARN once and continue; the
 * subsequent DEREGISTER is still sent and the context is eventually cleaned up).
 *
 * Returns: 0 if the event was received, -ETIMEDOUT on timeout.
 */
int iegd_ct_wait_for_sched_done(struct iegd_device *dev, u32 ctx_id)
{
	struct iegd_ct *ct = &dev->ct;
	/*
	 * set_min_preemption_timeout() reduces the context's preemption_timeout
	 * to 1 µs before DISABLE, so the context is always quiesced within
	 * ~200 ms on PTL firmware.  Use a 2 s safety margin (3× the default
	 * 640 ms preemption timeout) as a hard upper bound.
	 */
	oal_timeout_deadline_t deadline = oal_timeout_deadline_ms(2 * 1000);

	/*
	 * Wait for SCHED_CONTEXT_MODE_DONE using a hybrid approach:
	 *
	 *  - Sleep on g2h_wq with a short 4-tick sub-timeout so that
	 *    if the GuC interrupt fires we wake immediately; otherwise we wake
	 *    periodically to poll the G2H ring manually.
	 *
	 *  - After every wake (whether by IRQ or sub-timeout expiry) we call
	 *    ct_dispatch_g2h() under trylock to process any pending G2H
	 *    messages.  This handles firmware that does not raise a separate
	 *    host interrupt for EVENT messages (observed with ptl_guc_70.bin).
	 *
	 *  - The outer deadline is 2 s (3× the 640 ms default preemption timeout).
	 *    set_min_preemption_timeout() reduces it to 1 µs before DISABLE, so
	 *    SCHED_DONE has been observed to arrive in ~200 ms on PTL firmware.
	 */
	while (oal_atomic_read(&ct->sched_done_ctx_id) != (int)ctx_id) {
		long remaining = oal_timeout_remaining(deadline);

		if (remaining <= 0) {
			WARN_ONCE(1,
					  "iegd: SCHED_CONTEXT_MODE_DONE for ctx_id=%u not received "
					  "within 2 s; sending DEREGISTER anyway\n",
					  ctx_id);
			return -ETIMEDOUT;
		}

		oal_wait_event_timeout(ct->g2h_wq, /* NOLINT(bugprone-assignment-in-if-condition) */
							   (oal_atomic_read(&ct->sched_done_ctx_id) == (int)ctx_id || ct_g2h_has_data(ct)),
							   oal_timeout_remaining_clamped(deadline, 4L));

		if (oal_mutex_trylock(&ct->ct_lock)) {
			ct_dispatch_g2h(ct);
			oal_mutex_unlock(&ct->ct_lock);
		}
	}

	return 0;
}

/*
 * iegd_ct_stop() - Quiesce CT ahead of a GT reset
 *
 * Called from the GT-reset worker right before iegd_gt_reset() pokes
 * GDRST.  GuC is about to be killed, so any in-flight H2G fence will
 * never get a G2H response; the sender would spin to G2H_POLL_TIMEOUT_MS
 * (and worse, when iegd_ct_enable() re-initialises the rings post-reset,
 * orphaned fence pointers would still sit in fence_lookup).
 *
 * We therefore:
 *   1) take ct_lock to serialise against ct_dispatch_g2h() and senders,
 *   2) mark the channel disabled + the H2G ring broken so new senders
 *      fail fast (-ENODEV from the enabled check or -EPIPE from broken),
 *   3) walk fence_lookup and complete every outstanding fence with
 *      done=true, fail=true so any waiter currently polling g2h_fence.done
 *      wakes and returns -ENXIO,
 *   4) remove the fences from the IDR so iegd_ct_enable() starts clean.
 *
 * iegd_ct_enable() clears ->enabled, h2g.info.broken, and g2h.info.broken
 * during ct_init_descriptors().
 */
void iegd_ct_stop(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;
	struct g2h_fence *gf = NULL;
	int id = 0;

	oal_mutex_lock(&ct->ct_lock);

	ct->enabled = false;
	ct->h2g.info.broken = true;
	ct->g2h.info.broken = true;

	oal_idr_for_each_entry(&ct->fence_lookup, gf, id)
	{
		/*
		 * Safe to oal_idr_remove() the current entry while iterating:
		 * idr_for_each_entry() re-descends the tree via idr_get_next()
		 * every iteration (it does not cache a next pointer like the
		 * list_for_each macros), and the next lookup starts at id+1.
		 * Removing the already-visited entry therefore cannot skip a
		 * later fence or corrupt the walk.
		 *
		 * Senders poll gf->done via oal_read_once() in
		 * iegd_ct_send_recv(); publish it with WRITE_ONCE to match the
		 * normal G2H completion path and avoid a torn read.  fail is
		 * written first so a waiter that observes done==true also sees
		 * fail==true and returns -ENXIO.
		 */
		gf->fail = true;
		WRITE_ONCE(gf->done, true);
		oal_idr_remove(&ct->fence_lookup, id);
	}

	oal_mutex_unlock(&ct->ct_lock);

	/*
	 * Wake every sender blocked in iegd_ct_send_recv()'s
	 * oal_wait_event_timeout(g2h_wq, ...) so they re-check gf->done and
	 * return -ENXIO immediately, instead of sleeping out the remainder of
	 * their G2H poll slice.  Done after dropping ct_lock — wake-ups never
	 * need the lock held.
	 */
	oal_wake_up_all(&ct->g2h_wq);

	INFO("CT: stopped — fences failed, channel marked disabled\n");
}

/*
 * iegd_ct_fini() - Shut down CT channel and free the CT buffer
 *
 * @dev: the iegd device
 *
 * Marks CT as disabled, unbinds the CT buffer from GGTT, and frees it.
 * Safe to call if iegd_ct_init() was never called (ct->buf == NULL).
 */
void iegd_ct_fini(struct iegd_device *dev)
{
	struct iegd_ct *ct = &dev->ct;

	if (!ct->buf) {
		return;
	}

	INFO("CT: Shutting down CT channel\n");
	ct->enabled = false;

	/*
	 * Cancel any in-flight g2h_worker before destroying the mutex it
	 * acquires.  oal_cancel_work_sync() blocks until the work completes if
	 * it is currently running.
	 */
	oal_cancel_work_sync(&ct->g2h_worker);

	oal_mutex_destroy(&ct->sched_done_lock);
	oal_mutex_destroy(&ct->ct_lock);
	oal_idr_destroy(&ct->fence_lookup);

	unbind_buffer_from_ggtt(&dev->ggtt, ct->buf);
	free_buffer(ct->buf);
	ct->buf = NULL;
}
