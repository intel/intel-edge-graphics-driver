/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#ifndef _IEGD_EXEC_H_
#define _IEGD_EXEC_H_

struct iegd_device;
struct iegd_file_private;
struct iegd_guc;

int iegd_exec_queue_create_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);
int iegd_exec_queue_destroy_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);
int iegd_exec_batchbuffer_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);
int iegd_wait_seqno_ioctl(struct iegd_device *dev, void *data, struct iegd_file_private *iegd_priv);

int iegd_guc_submit_init(struct iegd_guc *guc);
void iegd_guc_submit_fini(struct iegd_guc *guc);
void iegd_guc_replay_inflight(struct iegd_device *dev);

#endif
