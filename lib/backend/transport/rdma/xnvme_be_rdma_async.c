// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <errno.h>

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>

#include <xnvme_transport_mem.h>
#include <xnvme_transport_debug.h>
#include <xnvme_transport_qpair.h>
#include <xnvme_transport_ns.h>

#include <xnvme_be_rdma.h>

#define TRANSPORT_DEBUG_CATEGORY TRANSPORT_DEBUG_CATEGORY_CMD_IO

static inline int
_rdma_async_cmd_submit(struct xnvme_transport_qpair *qpair, struct xnvme_cmd_ctx *ctx, void *dbuf,
		       size_t dbuf_nbytes)
{
	struct xnvme_transport_req *req;
	int err;

	err = xnvme_transport_cmd_set_sgl(ctx, dbuf, dbuf_nbytes);
	if (err) {
		return err;
	}

	err = xnvme_transport_qpair_submit(qpair, ctx, &req);
	if (err) {
		TRANSPORT_ERROR("FAILED: xnvme_transport_qpair_submit(), err: %d", err);
		xnvme_transport_hexdump_range(TRANSPORT_DEBUG_CATEGORY_CMD_IO, &ctx->cmd,
					      sizeof(ctx->cmd));
	}

	return err;
}

/**
 * Command queue for asynchronous submission and completion
 *
 * The queue is not thread-safe, the user initializes one per thread. Each queue owns an NVMe-oF
 * qpair, carried in xnvme_queue->be_rsvd.
 */
int
xnvme_be_rdma_queue_init(struct xnvme_queue *q, int opts)
{
	struct xnvme_dev *dev = q->base.dev;
	struct xnvme_be_rdma_state *state = TO_TRANSPORT_DEV_STATE(dev);
	struct xnvme_be_rdma_queue *queue = TO_RDMA_QUEUE(q);
	struct xnvme_transport_qpair *async_qpair;
	int capacity = q->base.capacity;
	int err;

	// Ensure the queue capacity is at least 2 to match NVMe IO queue size requirements
	// Queue capacity is adjusted to meet the xNVMe queue core initialization, since
	// the core queue initializes all queue entries and allocates 1 entry more than the
	// user requests.
	capacity = XNVME_MAX(q->base.capacity + 1, 2);

	err = xnvme_transport_qpair_create_io(state->ns, dev, capacity, &async_qpair);
	if (err) {
		XNVME_DEBUG("Failed to create qpair: %d", err);
		return err;
	}

	if (opts & XNVME_QUEUE_REAP) {
		err = xnvme_transport_cpl_ring_alloc(&async_qpair->cpl_ring,
						     async_qpair->attr.qsize);
		if (err) {
			XNVME_DEBUG("FAILED: xnvme_transport_cpl_ring_alloc(), err: %d", err);
			xnvme_transport_qpair_destroy(async_qpair, state->ns);
			return err;
		}
	}

	err = xnvme_transport_qpair_connect(async_qpair);
	if (err) {
		XNVME_DEBUG("Failed to connect qpair: %d", err);
		xnvme_transport_qpair_destroy(async_qpair, TO_TRANSPORT_DEV_STATE(dev)->ns);
		return err;
	}

	queue->qpair = async_qpair;
	return 0;
}

int
xnvme_be_rdma_queue_term(struct xnvme_queue *q)
{
	struct xnvme_transport_qpair *qpair = TO_RDMA_QUEUE_QPAIR(q);
	int err;

	err = xnvme_transport_qpair_destroy(qpair, TO_TRANSPORT_DEV_STATE(q->base.dev)->ns);
	if (err) {
		XNVME_DEBUG("Failed to destroy qpair: %d", err);
		return err;
	}

	return 0;
}

int
xnvme_be_rdma_queue_poke(struct xnvme_queue *q, uint32_t max)
{
	return xnvme_transport_qpair_poll(TO_RDMA_QUEUE_QPAIR(q), max);
}

/**
 * Hands back the contexts held in the ring of the qpair, oldest first. When the array has room
 * left it polls the qpair once, which moves what has completed since into the ring, and hands
 * those back as well.
 *
 * A qpair that failed has aborted its commands in flight into the ring. Their contexts are
 * handed back as any other, and the reap returns -EIO whatever error the poll reported. The poll
 * error is not returned for a failed qpair, since it may be one that xnvme_queue_reap() documents
 * with another meaning: -EINVAL for an unknown CID reads as an argument error, and -EINTR, -EAGAIN
 * or -EBUSY from a failed receive repost reads as an intact queue to reap again.
 */
int
xnvme_be_rdma_queue_reap(struct xnvme_queue *q, struct xnvme_cmd_ctx **completions, uint32_t max,
			 uint32_t *ncompleted)
{
	struct xnvme_transport_qpair *qpair = TO_RDMA_QUEUE_QPAIR(q);
	struct xnvme_transport_cpl_ring *ring = qpair->cpl_ring;
	uint32_t stored;
	int err = 0;

	stored = xnvme_transport_cpl_ring_pop(ring, completions, max);

	if (stored < max && !xnvme_transport_qpair_has_error(qpair)) {
		err = xnvme_transport_qpair_poll(qpair, max - stored);
		if (err < 0) {
			XNVME_DEBUG("FAILED: xnvme_transport_qpair_poll(), err: %d", err);
		}
		stored += xnvme_transport_cpl_ring_pop(ring, completions + stored, max - stored);
	}

	q->base.outstanding -= stored;
	*ncompleted = stored;

	if (xnvme_transport_qpair_has_error(qpair)) {
		return -EIO;
	}

	return err < 0 ? err : 0;
}

int
xnvme_be_rdma_async_cmd_io(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf,
			   size_t mbuf_nbytes)
{
	int err;

	if (mbuf || mbuf_nbytes) {
		XNVME_DEBUG("FAILED: metadata buffers are not supported");
		return -ENOSYS;
	}

	err = _rdma_async_cmd_submit(TO_RDMA_QUEUE_QPAIR(ctx->async.queue), ctx, dbuf,
				     dbuf_nbytes);
	if (err) {
		XNVME_DEBUG("Failed to submit IO command: %d", err);
		return err;
	}

	ctx->async.queue->base.outstanding++;

	return err;
}

int
xnvme_be_rdma_async_cmd_iov(struct xnvme_cmd_ctx *XNVME_UNUSED(ctx),
			    struct iovec *XNVME_UNUSED(dvec), size_t XNVME_UNUSED(dvec_cnt),
			    size_t XNVME_UNUSED(dvec_nbytes), void *XNVME_UNUSED(mbuf),
			    size_t XNVME_UNUSED(mbuf_nbytes))
{
	return -ENOSYS;
}

struct xnvme_be_async g_xnvme_be_rdma_async = {
	.id = "rdma",
	.cmd_io = xnvme_be_rdma_async_cmd_io,
	.cmd_iov = xnvme_be_rdma_async_cmd_iov,
	.poke = xnvme_be_rdma_queue_poke,
	.reap = xnvme_be_rdma_queue_reap,
	.wait = xnvme_be_nosys_queue_wait,
	.init = xnvme_be_rdma_queue_init,
	.term = xnvme_be_rdma_queue_term,
	.get_completion_fd = xnvme_be_nosys_queue_get_completion_fd,
};
