// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __INTERNAL_XNVME_QUEUE_H
#define __INTERNAL_XNVME_QUEUE_H
#include <sys/queue.h>

/**
 * Internal command-context representation, the difference between this and the 'struct
 * xnvme_cmd_ctx' in the public API, are that the last eight bytes of 'struct xnvme_cmd_ctx_entry'
 * has a SLIST_ENTRY link. This is not provided in the public API to avoid issues with the
 * availability of queue.h on various platforms, when consuming the xNVMe headers.
 */
struct xnvme_cmd_ctx_entry {
	union xnvme_cmd_sqe cmd;
	struct xnvme_spec_base_completion_queue_entry cpl;

	struct xnvme_dev *dev;

	struct {
		struct xnvme_queue *queue;
		xnvme_queue_cb cb;
		void *cb_arg;
	} async;

	uint32_t opts;

	uint32_t id;

	SLIST_ENTRY(xnvme_cmd_ctx_entry) link;
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_cmd_ctx_entry) == 128, "Incorrect size")

/**
 * In xnvme_queue_base.opts beside the ::xnvme_queue_flags: the queue was created with 'external'
 * in its ::xnvme_queue_opts, and xNVMe submits and reaps nothing on it
 */
#define XNVME_QUEUE_EXTERNAL (0x1 << 15)

struct xnvme_queue_base {
	struct xnvme_dev *dev; ///< Device on which the queue operates
	uint16_t capacity;     ///< Maximum number of outstanding commands
	uint16_t opts;         ///< The ::xnvme_queue_flags, and ::XNVME_QUEUE_EXTERNAL
	uint32_t outstanding;  ///< Number of currently outstanding commands
	SLIST_HEAD(, xnvme_cmd_ctx_entry) pool;
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_queue_base) == 24, "Incorrect size")

struct xnvme_queue {
	struct xnvme_queue_base base;

	uint8_t be_rsvd[232]; ///< Auxilary backend data

	struct xnvme_cmd_ctx_entry pool_storage[];
};
XNVME_STATIC_ASSERT(sizeof(struct xnvme_queue) == XNVME_BE_QUEUE_STATE_NBYTES, "Incorrect size")

/**
 * Allocate a queue and its command contexts, without the backend's part of it
 *
 * xnvme_queue_init() and xnvme_queue_create() then initialize the backend's part; free() the
 * queue where that fails.
 */
int
xnvme_queue_alloc(struct xnvme_dev *dev, uint16_t capacity, int opts, struct xnvme_queue **queue);

#endif /* __INTERNAL_XNVME_QUEUE_H */
