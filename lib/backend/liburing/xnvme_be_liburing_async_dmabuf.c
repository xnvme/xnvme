// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <xnvme_be.h>

#ifdef XNVME_BE_LIBURING_DMABUF_ENABLED
#include <errno.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>
#include <xnvme_be_linux.h>
#include <xnvme_be_liburing.h>
#include <xnvme_be_liburing_dmabuf.h>
#include <xnvme_be_nosys.h>
#include <xnvme_be_state.h>

static int
cmd_io(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf, size_t mbuf_nbytes)
{
	struct xnvme_queue_liburing *queue = (void *)ctx->async.queue;
	uint64_t offset;
	uint16_t index;
	int err;

	err = xnvme_be_liburing_dmabuf_lookup(queue->dmabuf, dbuf, dbuf_nbytes, &index, &offset);
	if (err == -ENOENT) {
		// Not in a registered dma-buf, so regular io_uring IO, unless the payload runs
		// into one
		err = xnvme_be_liburing_dmabuf_untranslated(queue->dmabuf, dbuf, dbuf_nbytes);
		err = err ? err
			  : xnvme_be_liburing_dmabuf_untranslated(queue->dmabuf, mbuf,
								  mbuf_nbytes);

		return err ? err
			   : xnvme_be_liburing_cmd_io(ctx, dbuf, dbuf_nbytes, mbuf, mbuf_nbytes);
	}
	if (err) {
		return err;
	}

	if (mbuf || mbuf_nbytes) {
		XNVME_DEBUG("FAILED: mbuf or mbuf_nbytes provided");
		return -ENOTSUP;
	}

	return xnvme_be_liburing_cmd_io_fixed(ctx, index, offset, dbuf_nbytes);
}

static int
cmd_iov(struct xnvme_cmd_ctx *ctx, struct iovec *dvec, size_t dvec_cnt, size_t dvec_nbytes,
	void *mbuf, size_t mbuf_nbytes)
{
	struct xnvme_queue_liburing *queue = (void *)ctx->async.queue;
	int err = 0;

	for (size_t i = 0; (i < dvec_cnt) && !err; ++i) {
		err = xnvme_be_liburing_dmabuf_untranslated(queue->dmabuf, dvec[i].iov_base,
							    dvec[i].iov_len);
	}
	err = err ? err : xnvme_be_liburing_dmabuf_untranslated(queue->dmabuf, mbuf, mbuf_nbytes);

	return err ? err
		   : xnvme_be_liburing_cmd_iov(ctx, dvec, dvec_cnt, dvec_nbytes, mbuf,
					       mbuf_nbytes);
}

static int
queue_init(struct xnvme_queue *q, int opts)
{
	struct xnvme_be_linux_state *state = &xnvme_be_state(q->base.dev)->linux_state;
	int err;

	if ((opts & XNVME_QUEUE_IOPOLL) || (state->poll_io)) {
		XNVME_DEBUG("FAILED: dma-buf buffers are not supported on an IOPOLL queue");
		return -ENOTSUP;
	}

	err = xnvme_be_liburing_init(q, opts);
	if (err) {
		return err;
	}

	err = xnvme_be_liburing_dmabuf_attach((void *)q);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_liburing_dmabuf_attach(), err: %d", err);
		xnvme_be_liburing_term(q);
	}

	return err;
}

static int
queue_term(struct xnvme_queue *q)
{
	if (q) {
		xnvme_be_liburing_dmabuf_detach((void *)q);
	}

	return xnvme_be_liburing_term(q);
}

struct xnvme_be_async g_xnvme_be_liburing_async_dmabuf = {
	.id = "io_uring_dmabuf",
	.cmd_io = cmd_io,
	.cmd_iov = cmd_iov,
	.poke = xnvme_be_liburing_poke,
	.reap = xnvme_be_liburing_reap,
	.wait = xnvme_be_nosys_queue_wait,
	.init = queue_init,
	.term = queue_term,
	.get_completion_fd = xnvme_be_liburing_get_completion_fd,
};
#endif
