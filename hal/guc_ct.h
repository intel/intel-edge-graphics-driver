/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * GuC Command Transport (CT) layer
 *
 * CT buffer layout in shared GGTT-pinned memory:
 *  - 0x0000: H2G descriptor (2KB)
 *  - 0x0800: G2H descriptor (2KB)
 *  - 0x1000: H2G ring buffer (4KB = 1024 DW)
 *  - 0x2000: G2H ring buffer (128KB = 32768 DW)
 *  Total: 136KB (0x22000)
 */

#ifndef IEGD_GUC_CT_H
#define IEGD_GUC_CT_H

#include "oal.h"

struct iegd_device;

/* CT buffer layout constants */

#define CT_DESC_SIZE 0x800 /* ALIGN(sizeof(guc_ct_buffer_desc), SZ_2K) */
#define CT_H2G_DESC_OFFSET 0x0000
#define CT_G2H_DESC_OFFSET 0x0800								/* CT_DESC_SIZE */
#define CT_H2G_BUF_OFFSET 0x1000								/* CT_DESC_SIZE * 2 */
#define CT_H2G_BUF_SIZE 0x1000									/* SZ_4K */
#define CT_H2G_BUF_DWORDS (CT_H2G_BUF_SIZE / sizeof(u32))		/* 1024 */
#define CT_G2H_BUF_OFFSET (CT_H2G_BUF_OFFSET + CT_H2G_BUF_SIZE) /* 0x2000 */
#define CT_G2H_BUF_SIZE 0x20000									/* SZ_128K */
#define CT_G2H_BUF_DWORDS (CT_G2H_BUF_SIZE / sizeof(u32))		/* 32768 */
#define CT_G2H_RESV_DWORDS (CT_G2H_BUF_DWORDS / 2)				/* reserved headroom */
#define CT_TOTAL_SIZE (CT_G2H_BUF_OFFSET + CT_G2H_BUF_SIZE)		/* 0x22000 */

/* HXG message field layout (abi/guc_messages_abi.h) */
#define GUC_HXG_MSG_0_ORIGIN BIT(31)
#define GUC_HXG_ORIGIN_HOST 0u
#define GUC_HXG_ORIGIN_GUC 1u
#define GUC_HXG_MSG_0_TYPE GENMASK(30, 28)
#define GUC_HXG_TYPE_REQUEST 0u
#define GUC_HXG_TYPE_EVENT 1u
#define GUC_HXG_TYPE_FAST_REQUEST 2u
#define GUC_HXG_TYPE_NO_RESPONSE_BUSY 3u
#define GUC_HXG_TYPE_NO_RESPONSE_RETRY 5u
#define GUC_HXG_TYPE_RESPONSE_FAILURE 6u
#define GUC_HXG_TYPE_RESPONSE_SUCCESS 7u
#define GUC_HXG_REQUEST_MSG_0_DATA0 GENMASK(27, 16)
#define GUC_HXG_REQUEST_MSG_0_ACTION GENMASK(15, 0)
#define GUC_HXG_MSG_MIN_LEN 1u
#define GUC_HXG_RESPONSE_MSG_0_DATA0 GENMASK(27, 0)
#define GUC_HXG_FAILURE_MSG_0_HINT GENMASK(27, 16)
#define GUC_HXG_FAILURE_MSG_0_ERROR GENMASK(15, 0)
#define GUC_HXG_RETRY_MSG_0_REASON GENMASK(27, 0)

/* CTB message header (abi/guc_communication_ctb_abi.h) */
#define GUC_CTB_HDR_LEN 1u /* one DW CTB header */
#define GUC_CTB_MSG_MAX_LEN (GUC_CTB_HDR_LEN + 255u)
#define GUC_CTB_MSG_0_FORMAT GENMASK(15, 12)
#define GUC_CTB_FORMAT_HXG 0u
#define GUC_CTB_MSG_0_NUM_DWORDS GENMASK(7, 0) /* HXG message length */
#define GUC_CTB_MSG_0_FENCE GENMASK(31, 16)

/* H2G write: CTB header (1 DW) + HXG header (1 DW) */
#define H2G_CT_HEADERS 2u

/* MMIO action codes (abi/guc_actions_abi.h) */

/* HOST2GUC_SELF_CFG (0x0508): KLV-based config via MMIO before CT up */
#define GUC_ACTION_HOST2GUC_SELF_CFG 0x0508u
#define HOST2GUC_SELF_CFG_MSG_LEN 4u /* 4 DWORDs total */
#define HOST2GUC_SELF_CFG_MSG_1_KLV_KEY GENMASK(31, 16)
#define HOST2GUC_SELF_CFG_MSG_1_KLV_LEN GENMASK(15, 0)

/* HOST2GUC_REGISTER_CTB (0x4505): final CTB enable via MMIO */
#define GUC_ACTION_HOST2GUC_REGISTER_CTB 0x4505u
#define HOST2GUC_REGISTER_CTB_MSG_LEN 4u

/* HOST2GUC_CONTROL_CTB (0x4509): enable/disable CT channel via MMIO */
#define GUC_ACTION_HOST2GUC_CONTROL_CTB 0x4509u
#define HOST2GUC_CONTROL_CTB_MSG_LEN 2u /* 2 DWORDs total */
#define HOST2GUC_CONTROL_CTB_MSG_1_CONTROL GENMASK(0, 0)
#define GUC_CTB_CONTROL_DISABLE 0u
#define GUC_CTB_CONTROL_ENABLE 1u

/* GET_HWCONFIG (0x4100): probe/fetch HW config table via MMIO.
 * DW0: HXG request header with action 0x4100
 * DW1: lower_32_bits(ggtt_addr) — 0 for size probe
 * DW2: upper_32_bits(ggtt_addr) — 0 for size probe
 * DW3: size in bytes            — 0 for size probe, byte_size for copy
 * Returns DATA0 = table size (bytes) on size probe; 0 on copy success.
 */
#define GUC_ACTION_GET_HWCONFIG 0x4100u
#define GET_HWCONFIG_MSG_LEN 4u

/* KLV keys for CT buffer registration (abi/guc_klvs_abi.h) */
#define GUC_KLV_SELF_CFG_SCHED_ENABLE_KEY 0x0101u
#define GUC_KLV_SELF_CFG_H2G_CTB_ADDR_KEY 0x0902u
#define GUC_KLV_SELF_CFG_H2G_CTB_DESCRIPTOR_ADDR_KEY 0x0903u
#define GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY 0x0904u
#define GUC_KLV_SELF_CFG_G2H_CTB_ADDR_KEY 0x0905u
#define GUC_KLV_SELF_CFG_G2H_CTB_DESCRIPTOR_ADDR_KEY 0x0906u
#define GUC_KLV_SELF_CFG_G2H_CTB_SIZE_KEY 0x0907u

/*
 * CT seqno encoding
 * Bit 15 = 1 means FAST_REQUEST (no G2H fence expected)
 */
#define CT_SEQNO_MASK GENMASK(14, 0)
#define CT_SEQNO_UNTRACKED BIT(15)

/**
 * iegd_guc_mmio_send_recv() - Low-level MMIO send/recv via VF_SW_FLAG registers.
 *
 * Used for pre-CT MMIO exchange (SELF_CFG, CONTROL_CTB, etc.).
 * Returns DATA0 from GuC's SUCCESS response, or negative errno.
 */
int iegd_guc_mmio_send_recv(struct iegd_device *dev, const u32 *request, u32 len, u32 *response_buf);

/**
 * iegd_ct_init() - Allocate and GGTT-bind the CT buffer
 *
 * Allocates the 136KB blob, vmaps it for CPU access, and binds it to GGTT.
 * Must be called after GGTT is ready and before iegd_ct_enable().
 */
int iegd_ct_init(struct iegd_device *dev);

/**
 * iegd_ct_enable() - Register CT buffers with GuC and enable the channel
 *
 * Zeros the buffer, inits H2G/G2H descriptors and info structs, issues 6
 * SELF_CFG KLV MMIO commands to register buffer addresses with GuC, then
 * sends HOST2GUC_CONTROL_CTB(enable) over MMIO to switch GuC to CT mode.
 */
int iegd_ct_enable(struct iegd_device *dev);

/**
 * iegd_ct_send_recv() - Send an action over CT and wait for G2H response
 *
 * Writes a CTB HXG request into the H2G ring, rings the doorbell, then
 * sleeps on ct->g2h_wq until the GuC G2H interrupt wakes the waiter.
 * The interrupt handler drains the G2H ring and signals the per-fence
 * completion; this function then returns the DATA0 field from the
 * matching SUCCESS response.
 *
 * Requires the GuC G2H interrupt to be enabled (guc_enable_irq() must
 * have been called) and ct->g2h_wq to be initialised (iegd_ct_init()).
 * Callers must not hold any lock that the interrupt handler or g2h_worker
 * workqueue function might also acquire.
 *
 * @action:   array of DWORDs; action[0] is the action code, action[1..n-1]
 *            are the payload.
 * @len:      number of DWORDs in @action
 *
 * Returns DATA0 from SUCCESS response (>= 0), or negative errno.
 * -ETIMEDOUT is returned if the G2H response does not arrive within
 * G2H_POLL_TIMEOUT_MS (1000 ms).
 */
int iegd_ct_send_recv(struct iegd_device *dev, const u32 *action, u32 len);

/**
 * iegd_ct_send_fast() - Non-blocking H2G fire-and-forget send (FAST_REQUEST)
 *
 * Sends the message and returns immediately without waiting for a G2H
 * response.  Use for CONTEXT_POLICIES and SCHED_CONTEXT KICK where no
 * confirmation is needed.
 */
int iegd_ct_send_fast(struct iegd_device *dev, const u32 *action, u32 len);

/**
 * iegd_guc_ct_irq_handler() - Called from the GT IRQ handler when GuC fires
 *                              a G2H notification (INTR_GUC, bit 25 in
 *                              GT_INTR_DW(0) with GUC_INTR_GUC2HOST set).
 *
 * Wakes iegd_ct_send_recv() waiters immediately and queues g2h_worker on
 * system_highpri_wq for background draining.  Safe to call from hard-IRQ.
 */
void iegd_guc_ct_irq_handler(struct iegd_device *dev);

/**
 * iegd_ct_arm_sched_done_capture() - Arm the SCHED_CONTEXT_MODE_DONE event slot
 *
 * Must be called immediately before the SCHED_CONTEXT_MODE_SET DISABLE CT send
 * to clear any stale value left from a previous iteration.
 */
void iegd_ct_arm_sched_done_capture(struct iegd_device *dev);

/**
 * iegd_ct_wait_for_sched_done() - Wait for GUC2HOST_SCHED_CONTEXT_MODE_DONE
 *
 * @dev:    the iegd device
 * @ctx_id: GuC context ID that was disabled
 *
 * Spin-polls the G2H ring (up to 200 ms) for the async SCHED_CONTEXT_MODE_DONE
 * event that GuC sends after fully quiescing a disabled context.
 * iegd_ct_arm_sched_done_capture() must be called before the DISABLE send.
 *
 * Returns 0 on success, -ETIMEDOUT if the event was not received in time.
 */
int iegd_ct_wait_for_sched_done(struct iegd_device *dev, u32 ctx_id);

/**
 * iegd_ct_stop() - Quiesce the CT channel ahead of a GT reset
 *
 * Marks CT disabled, marks the H2G ring broken so any new sender bails
 * with -EPIPE, and fails every fence registered in fence_lookup with
 * -ENXIO so concurrent iegd_ct_send_recv() waiters wake up cleanly
 * instead of polling a GuC that is about to be reset.  iegd_ct_enable()
 * re-initialises descriptors and clears the broken flag.
 */
void iegd_ct_stop(struct iegd_device *dev);

/**
 * iegd_ct_fini() - Release CT buffer resources
 */
void iegd_ct_fini(struct iegd_device *dev);

#endif /* IEGD_GUC_CT_H */
