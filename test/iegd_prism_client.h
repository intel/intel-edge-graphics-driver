/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */
#ifndef IEGD_PRISM_CLIENT_H
#define IEGD_PRISM_CLIENT_H

#include <stdint.h>

/* ── Prism compositor IPC protocol ───────────────────────────────────── */

#define PRISM_MQ_NAME "/iegd_prism_mq"
#define PRISM_MAX_APPS 16
#define PRISM_BUFS_PER_APP 3
#define PRISM_MSG_MAX_SIZE 256

#ifndef SURFACEFORMAT_B8G8R8A8_UNORM
#define SURFACEFORMAT_B8G8R8A8_UNORM 0x0C0
#endif

enum prism_msg_type
{
	PRISM_MSG_REGISTER = 1,
	PRISM_MSG_COMMIT,
	PRISM_MSG_UNREGISTER,
	/* Replies */
	PRISM_MSG_REGISTER_OK,
	PRISM_MSG_RELEASE,
	PRISM_MSG_ERROR,
};

/*
 * Wire format: first byte = msg_type, rest depends on type.
 * All multi-byte fields are native-endian (local IPC only).
 */
struct prism_msg
{
	uint8_t type;
	union
	{
		/* REGISTER: app → compositor (single-step connect) */
		struct
		{
			char mq_name[64];
			uint32_t x, y, w, h;
			uint32_t global_handles[PRISM_BUFS_PER_APP];
			uint32_t width, height;
			uint32_t format;
			uint32_t tiling;			 /* IEGD_TILING_* */
			uint32_t compression_format; /* 0 = uncompressed, CMF_* = flat-CCS */
			char display_name[IEGD_DISPLAY_NAME_LEN]; /* target output; "" = monitor 0 */
		} reg;

		/* COMMIT: app → compositor */
		struct
		{
			uint32_t id;
			uint32_t idx;
		} commit;

		/* UNREGISTER: app → compositor */
		struct
		{
			uint32_t id;
		} unreg;

		/* REGISTER_OK: compositor → app */
		struct
		{
			uint32_t id;
		} reg_ok;

		/* RELEASE: compositor → app */
		struct
		{
			uint8_t release_mask;
		} release;

		/* ERROR: compositor → app */
		struct
		{
			char reason[128];
		} error;
	};
};

/* ── Prism client-side helpers (inline, header-only) ─────────────────
 *
 * These require: <stdio.h>, <string.h>, <errno.h>, <unistd.h>,
 *   <sys/ioctl.h>, <sys/mman.h>, <mqueue.h>, <time.h>, <iegd_ioctl.h>
 *
 * Callers must include those headers before this one.
 */
#ifdef PRISM_CLIENT_IMPLEMENTATION

#include "iegd_ccs_helper.h"
#include "iegd_test_err.h"
#include "iegd_tiles_helper.h"

#define PRISM_BYTES_PER_PIXEL 4

/**
 * @brief Prism client connection state.
 *
 * Holds everything needed for a client's Prism session:
 * compositor MQ, app reply MQ, shared buffers, and window geometry.
 */
struct prism_client
{
	mqd_t prism_mq;		  /* compositor queue   */
	mqd_t app_mq;		  /* our reply queue    */
	char app_mq_name[64]; /* our MQ name        */
	uint32_t id;		  /* assigned by compositor */
	struct iegd_alloc_gpuvm bufs_alloc[PRISM_BUFS_PER_APP];
	void *bufs_map[PRISM_BUFS_PER_APP];
	uint32_t buf_size;				 /* per-buffer byte size */
	uint32_t buf_stride;			 /* per-buffer stride in bytes */
	uint32_t buf_tiling;			 /* IEGD_TILING_* */
	uint32_t buf_compression_format; /* 0 = plain, CMF_* = flat-CCS */
	uint32_t win_w, win_h;
	uint8_t avail_mask;		 /* bitmask of buffers available to render */
	uint8_t next_commit_idx; /* next buffer index to commit (circular) */
};

/**
 * @brief Allocate a shared GPUVM (IEGD_ALLOC_GLOBAL) and mmap it.
 *
 * When @p *is_compressed is non-zero, adds IEGD_ALLOC_COMPRESSED and
 * IEGD_ALLOC_WB (WB + COMP_EN, PAT 9) so both the client's RCS writer and the
 * compositor's BCS/RCS reader can hit L3.
 *
 * If the kernel rejects the compressed request with EOPNOTSUPP — the
 * documented return when BIOS did not enable the flat-CCS metadata carveout
 * — the allocation transparently retries with plain shared flags and
 * writes back @p *is_compressed = 0 so the caller can adjust downstream
 * state (e.g. clear compression_format before REGISTER).
 *
 * Retries on EINTR so signal delivery does not spuriously fail setup.
 *
 * @param is_compressed In/out: 1 = try compressed; on EOPNOTSUPP fallback
 *                     the helper clears it to 0 so the caller sees the
 *                     downgrade.  Must be non-NULL.
 * @return 0 on success, -1 on failure.
 */
static inline int prism_alloc_shared_gpuvm(int fd, uint32_t size, int *is_compressed, struct iegd_alloc_gpuvm *alloc,
										   void **map_out)
{
	memset(alloc, 0, sizeof(*alloc));
	alloc->size = size;
	alloc->vma_alignment = 4096;
	/* Add IEGD_ALLOC_BIND so pin_ppgtt = BIND^SCANOUT = 1 -- pins the GPUVM in
	 * the client's PPGTT at alloc time.  Combined with the kernel-side pin
	 * at import (ial/iegd_ioctl.c: iegd_ioctl_import_gpuvm), both ends of the
	 * shared GPUVM stay bound for its lifetime, avoiding per-submit bind/unbind
	 * and TLB invalidate. */
	alloc->flags =
		IEGD_ALLOC_GLOBAL | IEGD_ALLOC_BIND | (*is_compressed ? (IEGD_ALLOC_COMPRESSED | IEGD_ALLOC_WB) : 0u);

	while (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, alloc) < 0) {
		int saved_errno = errno;
		if (saved_errno == EINTR) {
			continue;
		}
		/* Auto-downgrade to plain shared on EOPNOTSUPP: BIOS did not
		 * enable the flat-CCS metadata carveout.  Reflect the downgrade
		 * back through *is_compressed so the caller can clear the
		 * REGISTER-side compression_format. */
		if (*is_compressed && saved_errno == EOPNOTSUPP) {
			fprintf(stderr, "prism: flat-CCS unavailable (EOPNOTSUPP); falling back to plain shared buffer\n");
			*is_compressed = 0;
			alloc->flags = IEGD_ALLOC_GLOBAL | IEGD_ALLOC_BIND;
			continue;
		}
		fprintf(stderr, "ERROR: ALLOC_GPUVM (shared, %u%s) failed: %s\n", size, *is_compressed ? ", compressed" : "",
				IEGD_TEST_STRERR(saved_errno));
		return -1;
	}

	*map_out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)alloc->handle);
	if (*map_out == MAP_FAILED) {
		fprintf(stderr, "ERROR: mmap shared handle=0x%x failed: %s\n", alloc->handle, IEGD_TEST_STRERR(errno));
		struct iegd_close_gpuvm fh = {.handle = alloc->handle};
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
		return -1;
	}
	return 0;
}

/**
 * @brief Unmap and free a GPUVM.
 */
static inline void prism_free_gpuvm(int fd, void *addr, uint32_t size, uint32_t handle)
{
	if (addr && addr != MAP_FAILED) {
		munmap(addr, size);
	}
	struct iegd_close_gpuvm fh = {.handle = handle};
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &fh);
}

/**
 * @brief Initialize a prism_client struct to disconnected state.
 */
static inline void prism_client_init(struct prism_client *pc)
{
	memset(pc, 0, sizeof(*pc));
	pc->prism_mq = (mqd_t)-1;
	pc->app_mq = (mqd_t)-1;
}

/**
 * @brief Send a message to the compositor MQ, retrying on EAGAIN.
 */
static inline int prism_mq_send(mqd_t mq, const struct prism_msg *msg)
{
	for (int retry = 0; retry < 50; retry++) {
		if (mq_send(mq, (const char *)msg, sizeof(*msg), 0) == 0) {
			return 0;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno != EAGAIN) {
			return -1;
		}
		usleep(10000); /* 10ms backoff */
	}
	errno = EAGAIN;
	return -1;
}

/**
 * @brief Receive a message from a MQ with timeout, retrying on EINTR.
 */
static inline ssize_t prism_mq_timedrecv(mqd_t mq, struct prism_msg *msg, const struct timespec *deadline)
{
	ssize_t n;
	do {
		n = mq_timedreceive(mq, (char *)msg, sizeof(*msg), NULL, deadline);
	} while (n < 0 && errno == EINTR);
	return n;
}

/**
 * @brief Connect to the Prism compositor.
 *
 * Opens the compositor MQ, creates an app reply MQ, allocates
 * shared buffers, and performs a single REGISTER handshake.
 *
 * @param fd       Open /dev/iegd file descriptor.
 * @param pc       Client state (must be prism_client_init'd).
 * @param mq_prefix Short name prefix for the app MQ (e.g. "rt", "prim").
 * @param win_x    Window X position.
 * @param win_y    Window Y position.
 * @param win_w    Window width.
 * @param win_h    Window height.
 * @param tiling   Buffer tiling mode (IEGD_TILING_LINEAR, IEGD_TILING_4, etc.).
 * @param compression_format 0 = plain shared buffers; CMF_* (e.g. CMF_R8_G8_B8_A8)
 *                 = flat-CCS-backed shared buffers (WB + COMP_EN, PAT 9 —
 *                 see prism_alloc_shared_gpuvm()).
 * @param display_name Target output name (e.g. "HDMI-0"); NULL/"" = monitor 0.
 * @return 0 on success, -1 on failure.
 */
static inline int prism_connect(int fd, struct prism_client *pc, const char *mq_prefix, int win_x, int win_y, int win_w,
								int win_h, uint32_t tiling, uint32_t compression_format, const char *display_name)
{
	struct prism_msg msg, reply;
	ssize_t n;
	/* Window dimensions are caller-controlled test parameters, not untrusted
	 * input, so uint32_t overflow is not a practical concern here.
	 */
	uint32_t stride = compute_stride((uint32_t)win_w, tiling);
	uint32_t buf_size = compute_buf_size(stride, (uint32_t)win_h, tiling);
	uint32_t global_handles[PRISM_BUFS_PER_APP];
	int is_compressed = compression_format != 0;

	pc->win_w = (uint32_t)win_w;
	pc->win_h = (uint32_t)win_h;

	/* Open compositor MQ */
	pc->prism_mq = mq_open(PRISM_MQ_NAME, O_WRONLY | O_NONBLOCK);
	if (pc->prism_mq == (mqd_t)-1) {
		return -1;
	}

	/* Create app reply MQ */
	snprintf(pc->app_mq_name, sizeof(pc->app_mq_name), "/iegd_%s_%d", mq_prefix, getpid());
	mq_unlink(pc->app_mq_name);
	struct mq_attr mqa = {
		.mq_maxmsg = 8,
		.mq_msgsize = sizeof(struct prism_msg),
	};
	pc->app_mq = mq_open(pc->app_mq_name, O_CREAT | O_RDONLY, 0600, &mqa);
	if (pc->app_mq == (mqd_t)-1) {
		fprintf(stderr, "ERROR: mq_open(%s) failed: %s\n", pc->app_mq_name, IEGD_TEST_STRERR(errno));
		goto err_close_prism;
	}

	/* Allocate shared buffers before registering.
	 *
	 * prism_alloc_shared_gpuvm() may downgrade @is_compressed to 0 on the very
	 * first alloc if the kernel returns EOPNOTSUPP (BIOS did not enable
	 * flat-CCS).  Clear compression_format so REGISTER advertises plain
	 * buffers. */
	for (int i = 0; i < PRISM_BUFS_PER_APP; i++) {
		if (prism_alloc_shared_gpuvm(fd, buf_size, &is_compressed, &pc->bufs_alloc[i], &pc->bufs_map[i]) < 0) {
			for (int j = 0; j < i; j++) {
				prism_free_gpuvm(fd, pc->bufs_map[j], buf_size, pc->bufs_alloc[j].handle);
			}
			goto err_close_app;
		}
		global_handles[i] = pc->bufs_alloc[i].global_handle;
	}
	if (!is_compressed) {
		compression_format = 0;
	}
	pc->buf_size = buf_size;
	pc->buf_stride = stride;
	pc->buf_tiling = tiling;
	pc->buf_compression_format = compression_format;

	/* REGISTER: single message with geometry + shared buffer handles */
	memset(&msg, 0, sizeof(msg));
	msg.type = PRISM_MSG_REGISTER;
	strncpy(msg.reg.mq_name, pc->app_mq_name, sizeof(msg.reg.mq_name) - 1);
	msg.reg.x = (uint32_t)win_x;
	msg.reg.y = (uint32_t)win_y;
	msg.reg.w = (uint32_t)win_w;
	msg.reg.h = (uint32_t)win_h;
	for (int i = 0; i < PRISM_BUFS_PER_APP; i++) {
		msg.reg.global_handles[i] = global_handles[i];
	}
	msg.reg.width = (uint32_t)win_w;
	msg.reg.height = (uint32_t)win_h;
	msg.reg.format = SURFACEFORMAT_B8G8R8A8_UNORM;
	msg.reg.compression_format = compression_format;
	msg.reg.tiling = tiling;
	if (display_name && display_name[0] != '\0') {
		strncpy(msg.reg.display_name, display_name, sizeof(msg.reg.display_name) - 1);
	}

	if (prism_mq_send(pc->prism_mq, &msg) < 0) {
		fprintf(stderr, "ERROR: REGISTER send failed: %s\n", IEGD_TEST_STRERR(errno));
		goto err_free_bufs;
	}

	{
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 5;
		n = prism_mq_timedrecv(pc->app_mq, &reply, &deadline);
	}
	if (n < 0) {
		fprintf(stderr, "ERROR: REGISTER reply %s: %s\n", errno == ETIMEDOUT ? "timed out" : "failed",
				IEGD_TEST_STRERR(errno));
		goto err_free_bufs;
	}
	if (reply.type == PRISM_MSG_ERROR) {
		fprintf(stderr, "ERROR: REGISTER error: %s\n", reply.error.reason);
		goto err_free_bufs;
	}
	if (reply.type != PRISM_MSG_REGISTER_OK) {
		fprintf(stderr, "ERROR: Unexpected REGISTER reply type %d\n", reply.type);
		goto err_free_bufs;
	}
	pc->id = reply.reg_ok.id;

	/* All buffers start available to the app */
	pc->avail_mask = (1u << PRISM_BUFS_PER_APP) - 1;
	pc->next_commit_idx = 0;

	return 0;

err_free_bufs:
	/*
	 * If REGISTER_OK was received, the compositor allocated a window
	 * slot.  Send UNREGISTER so it can reclaim it.  Skip if id==0
	 * (REGISTER_OK never arrived) — the compositor either never
	 * allocated the slot or already sent ERROR and cleaned up.
	 */
	if (pc->id) {
		struct prism_msg unreg;
		memset(&unreg, 0, sizeof(unreg));
		unreg.type = PRISM_MSG_UNREGISTER;
		unreg.unreg.id = pc->id;
		prism_mq_send(pc->prism_mq, &unreg);
	}
	for (int i = 0; i < PRISM_BUFS_PER_APP; i++) {
		if (pc->bufs_map[i]) {
			prism_free_gpuvm(fd, pc->bufs_map[i], buf_size, pc->bufs_alloc[i].handle);
		}
		pc->bufs_map[i] = NULL;
	}
err_close_app:
	mq_close(pc->app_mq);
	mq_unlink(pc->app_mq_name);
	pc->app_mq = (mqd_t)-1;
err_close_prism:
	mq_close(pc->prism_mq);
	pc->prism_mq = (mqd_t)-1;
	return -1;
}

/**
 * @brief Drain pending RELEASE messages from the compositor.
 *
 * Non-blocking: reads all queued RELEASE messages and updates
 * the client's available buffer mask accordingly.
 */
static inline void prism_poll_release(struct prism_client *pc)
{
	struct prism_msg msg;
	struct timespec deadline;

	clock_gettime(CLOCK_REALTIME, &deadline);
	/* deadline is "now" — non-blocking drain */
	while (1) {
		ssize_t n = mq_timedreceive(pc->app_mq, (char *)&msg, sizeof(msg), NULL, &deadline);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		if (msg.type == PRISM_MSG_RELEASE) {
			pc->avail_mask |= msg.release.release_mask;
		}
	}
}

/**
 * @brief Get the next buffer to render into.
 *
 * Polls for RELEASE messages, then returns the next sequential buffer
 * if it is available. Buffers are always handed out in circular order
 * (0 → 1 → 2 → 0 → …) to match the compositor's COMMIT validation.
 *
 * @param pc        Connected prism_client.
 * @param out_idx   Receives the buffer index (0..PRISM_BUFS_PER_APP-1).
 * @return 0 on success, 1 if the next buffer is not yet released (retry).
 */
static inline int prism_next_buffer(struct prism_client *pc, int *out_idx)
{
	prism_poll_release(pc);

	uint8_t idx = pc->next_commit_idx;
	if (!(pc->avail_mask & (1u << idx))) {
		return 1; /* next sequential buffer not available yet */
	}

	pc->avail_mask &= ~(1u << idx);
	*out_idx = (int)idx;
	return 0;
}

/**
 * @brief Commit a rendered buffer to the compositor for presentation.
 *
 * Sends a COMMIT message and advances the next-commit index.
 *
 * @return 0 on success, -1 on error.
 */
static inline int prism_commit_buffer(struct prism_client *pc, int idx)
{
	struct prism_msg msg;

	memset(&msg, 0, sizeof(msg));
	msg.type = PRISM_MSG_COMMIT;
	msg.commit.id = pc->id;
	msg.commit.idx = (uint32_t)idx;

	if (prism_mq_send(pc->prism_mq, &msg) < 0) {
		fprintf(stderr, "ERROR: COMMIT send failed: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}

	pc->next_commit_idx = (uint8_t)((idx + 1) % PRISM_BUFS_PER_APP);
	return 0;
}

/**
 * @brief Disconnect from the Prism compositor.
 *
 * Sends UNREGISTER, frees shared buffers, closes message queues.
 */
static inline void prism_disconnect(int fd, struct prism_client *pc)
{
	if (pc->prism_mq != (mqd_t)-1 && pc->id) {
		struct prism_msg msg;
		memset(&msg, 0, sizeof(msg));
		msg.type = PRISM_MSG_UNREGISTER;
		msg.unreg.id = pc->id;
		prism_mq_send(pc->prism_mq, &msg);
	}

	for (int i = 0; i < PRISM_BUFS_PER_APP; i++) {
		if (pc->bufs_map[i]) {
			prism_free_gpuvm(fd, pc->bufs_map[i], pc->buf_size, pc->bufs_alloc[i].handle);
		}
		pc->bufs_map[i] = NULL;
	}

	if (pc->prism_mq != (mqd_t)-1) {
		mq_close(pc->prism_mq);
	}
	if (pc->app_mq != (mqd_t)-1) {
		mq_close(pc->app_mq);
		mq_unlink(pc->app_mq_name);
	}

	pc->prism_mq = (mqd_t)-1;
	pc->app_mq = (mqd_t)-1;
	pc->id = 0;
}

#endif /* PRISM_CLIENT_IMPLEMENTATION */

#endif /* IEGD_PRISM_CLIENT_H */
