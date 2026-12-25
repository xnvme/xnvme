// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <xnvme_cmd.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_dev.h>
#include <xnvme_queue.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_state.h>

int
xnvme_be_upcie_queue_init(struct xnvme_queue *queue, int opts)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;
	int err;

	if (opts & XNVME_QUEUE_P2P_CQ_MIRROR) {
		XNVME_DEBUG("FAILED: XNVME_QUEUE_P2P_CQ_MIRROR; only upcie-cuda and upcie-hip "
			    "have a GPU to put it in");
		return -ENOTSUP;
	}

	/* Only a client of a server creates queues; the process that serves uses its sync pair */
	if (!g_upcie_rte.connection.alive) {
		return -ENOTSUP;
	}

	err = xnvme_be_upcie_cplane_alloc_qpair(state->ctrlr, &upcie_queue->qpair,
						queue->base.capacity + 1, &upcie_queue->lost_seen);
	if (err) {
		XNVME_DEBUG("FAILED: creating a queue of %u; err(%d)", queue->base.capacity + 1,
			    err);
		return err;
	}

	return 0;
}

int
xnvme_be_upcie_queue_term(struct xnvme_queue *queue)
{
	struct xnvme_queue_upcie *upcie_queue = (void *)queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(queue->base.dev)->upcie_state;

	if (queue->base.opts & XNVME_QUEUE_EXTERNAL) {
		return xnvme_be_upcie_queue_term_external(queue);
	}
	xnvme_be_upcie_cplane_free_qpair(state->ctrlr, &upcie_queue->qpair);

	return 0;
}

int
xnvme_be_upcie_queue_poke(struct xnvme_queue *queue, uint32_t max)
{
	struct xnvme_queue_upcie *upcie_queue = (struct xnvme_queue_upcie *)queue;
	struct nvme_qpair *qp = &upcie_queue->qpair;
	struct nvme_completion *cq = qp->cq;
	unsigned int reaped = 0;

	if (!max) {
		max = queue->base.outstanding;
	}

	wmb();
	nvme_qpair_sqdb_update(qp);

	do {
		struct nvme_completion *cqe;

		cqe = &cq[qp->head];
		if (((*(const volatile uint16_t *)&(cqe->status)) & 0x1) != qp->phase) {
			break;
		}

		dma_rmb();

		if (++qp->head == qp->depth) {
			qp->head = 0;
			qp->phase ^= 1;
		}

		reaped++;

		{
			struct xnvme_cmd_ctx *ctx;
			struct nvme_request *req;

			req = nvme_request_get(qp->rpool, cqe->cid);
			if (!req) {
				XNVME_DEBUG("FAILED: nvme_request_get()");
				return -EIO;
			}

			ctx = req->user;
			memcpy(&ctx->cpl, cqe, sizeof(ctx->cpl));
			nvme_request_free(qp->rpool, req->cid);

			queue->base.outstanding -= 1;

			ctx->async.cb(ctx, ctx->async.cb_arg);
		}
	} while (reaped < max);

	if (reaped) {
		mmio_write32(qp->cqdb, 0, qp->head);
		upcie_queue->pokes_idle = 0;
		upcie_queue->served_gone_ns = 0;
		return reaped;
	}

	return xnvme_be_upcie_cplane_queue_poke_idle(upcie_queue);
}

/**
 * The queue state the loop advances is held in locals and written back once, as the compiler
 * reads state held in memory again after each dma_rmb()
 */
int
xnvme_be_upcie_queue_reap(struct xnvme_queue *queue, struct xnvme_cmd_ctx **completions,
			  uint32_t max, uint32_t *ncompleted)
{
	struct xnvme_queue_upcie *upcie_queue = (struct xnvme_queue_upcie *)queue;
	struct nvme_qpair *qp = &upcie_queue->qpair;
	struct nvme_request_pool *rpool = qp->rpool;
	struct nvme_completion *cq = qp->cq;
	const uint32_t depth = qp->depth;
	uint32_t head = qp->head;
	uint32_t phase = qp->phase;
	size_t top = rpool->top;
	unsigned int reaped = 0;

	wmb();
	nvme_qpair_sqdb_update(qp);

	do {
		struct nvme_completion *cqe = &cq[head];
		struct xnvme_cmd_ctx *ctx;
		uint16_t cid;

		if (((*(const volatile uint16_t *)&(cqe->status)) & 0x1) != phase) {
			break;
		}

		dma_rmb();

		if (++head == depth) {
			head = 0;
			phase ^= 1;
		}

		cid = cqe->cid;
		ctx = nvme_request_get(rpool, cid)->user;
		memcpy(&ctx->cpl, cqe, sizeof(ctx->cpl));
		rpool->stack[top++] = cid;

		completions[reaped++] = ctx;
	} while (reaped < max);

	if (reaped) {
		qp->head = head;
		qp->phase = phase;
		rpool->top = top;
		queue->base.outstanding -= reaped;
		mmio_write32(qp->cqdb, 0, head);
		upcie_queue->pokes_idle = 0;
		upcie_queue->served_gone_ns = 0;
		*ncompleted = reaped;
		return 0;
	}

	return xnvme_be_upcie_cplane_queue_reap_idle(upcie_queue, completions, max, ncompleted);
}

int
xnvme_be_upcie_async_cmd_io(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf,
			    size_t mbuf_nbytes)
{
	struct xnvme_queue_upcie *upcie_queue = (struct xnvme_queue_upcie *)ctx->async.queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_command *cmd = (struct nvme_command *)&ctx->cmd;
	struct nvme_request *req;
	int err;

	if (upcie_queue->base.outstanding == ctx->async.queue->base.capacity) {
		XNVME_DEBUG("FAILED: queue is full");
		return -EBUSY;
	}

	switch (xnvme_cmd_sqe_get_opc(&ctx->cmd)) {
	case XNVME_SPEC_FS_OPC_READ:
		xnvme_cmd_sqe_set_cdw10_11(&ctx->cmd, xnvme_cmd_sqe_get_cdw10_11(&ctx->cmd) >>
							      ctx->dev->geo.ssw);
		xnvme_cmd_sqe_set_opc(&ctx->cmd, XNVME_SPEC_NVM_READ_OPCODE);
		break;

	case XNVME_SPEC_FS_OPC_WRITE:
		xnvme_cmd_sqe_set_cdw10_11(&ctx->cmd, xnvme_cmd_sqe_get_cdw10_11(&ctx->cmd) >>
							      ctx->dev->geo.ssw);
		xnvme_cmd_sqe_set_opc(&ctx->cmd, XNVME_SPEC_NVM_WRITE_OPCODE);
		break;
	}

	req = nvme_request_alloc(upcie_queue->qpair.rpool);
	if (!req) {
		XNVME_DEBUG("FAILED: nvme_request_alloc(); errno(%d)", errno);
		return -errno;
	}

	req->user = ctx;
	cmd->cid = req->cid;

	if (dbuf) {
		err = nvme_request_prep_command_prps_contig(
			req, xnvme_be_upcie_dmem_of(state->dmem, dbuf), dbuf, dbuf_nbytes, cmd);
		if (err) {
			XNVME_DEBUG("FAILED: prps_contig_dmamem(); err(%d)", err);
			nvme_request_free(upcie_queue->qpair.rpool, req->cid);
			return err;
		}
	}
	if (mbuf) {
		struct dmamem *mdmem = xnvme_be_upcie_dmem_of(state->dmem, mbuf);

		if (xnvme_be_upcie_mptr(mdmem, mbuf, mbuf_nbytes, &cmd->mptr)) {
			XNVME_DEBUG("FAILED: mbuf(%p) of %zu bytes is not in one contiguous "
				    "registration",
				    mbuf, mbuf_nbytes);
			nvme_request_free(upcie_queue->qpair.rpool, req->cid);
			return -EINVAL;
		}
	}

	/* The doorbells are of a controller that the server no longer holds, or of a queue that a
	 * reset or a removal took from the controller */
	if (__atomic_load_n(&g_upcie_rte.connection.gone, __ATOMIC_RELAXED) ||
	    (xnvme_be_upcie_ipc_client_lost((uint32_t)state->ctrlr->index) !=
	     upcie_queue->lost_seen)) {
		nvme_request_free(upcie_queue->qpair.rpool, req->cid);
		return -ENXIO;
	}
	err = nvme_qpair_enqueue(&upcie_queue->qpair, cmd);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_qpair_enqueue(); err(%d)", err);
		nvme_request_free(upcie_queue->qpair.rpool, req->cid);
		return err;
	}

	upcie_queue->base.outstanding += 1;
	return 0;
}

int
xnvme_be_upcie_async_cmd_iov(struct xnvme_cmd_ctx *ctx, struct iovec *dvec, size_t dvec_cnt,
			     size_t XNVME_UNUSED(dvec_nbytes), void *mbuf, size_t mbuf_nbytes)
{
	struct xnvme_queue_upcie *upcie_queue = (struct xnvme_queue_upcie *)ctx->async.queue;
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_command *cmd = (struct nvme_command *)&ctx->cmd;
	struct nvme_request *req;
	int err;

	if (upcie_queue->base.outstanding == ctx->async.queue->base.capacity) {
		XNVME_DEBUG("FAILED: queue is full");
		return -EBUSY;
	}

	switch (xnvme_cmd_sqe_get_opc(&ctx->cmd)) {
	case XNVME_SPEC_FS_OPC_READ:
		xnvme_cmd_sqe_set_cdw10_11(&ctx->cmd, xnvme_cmd_sqe_get_cdw10_11(&ctx->cmd) >>
							      ctx->dev->geo.ssw);
		xnvme_cmd_sqe_set_opc(&ctx->cmd, XNVME_SPEC_NVM_READ_OPCODE);
		break;

	case XNVME_SPEC_FS_OPC_WRITE:
		xnvme_cmd_sqe_set_cdw10_11(&ctx->cmd, xnvme_cmd_sqe_get_cdw10_11(&ctx->cmd) >>
							      ctx->dev->geo.ssw);
		xnvme_cmd_sqe_set_opc(&ctx->cmd, XNVME_SPEC_NVM_WRITE_OPCODE);
		break;
	}

	req = nvme_request_alloc(upcie_queue->qpair.rpool);
	if (!req) {
		XNVME_DEBUG("FAILED: nvme_request_alloc(); errno(%d)", errno);
		return -errno;
	}

	req->user = ctx;
	cmd->cid = req->cid;

	if (dvec) {
		struct dmamem *ddmem = xnvme_be_upcie_dmem_of_iov(state->dmem, dvec, dvec_cnt);

		if (!ddmem) {
			XNVME_DEBUG("FAILED: dvec spans a registered dma-buf and other memory");
			nvme_request_free(upcie_queue->qpair.rpool, req->cid);
			return -EINVAL;
		}
		err = nvme_request_prep_command_prps_iov(req, ddmem, dvec, dvec_cnt, cmd);
		if (err) {
			XNVME_DEBUG("FAILED: prps_iov_dmamem(); err(%d)", err);
			nvme_request_free(upcie_queue->qpair.rpool, req->cid);
			return err;
		}
	}
	if (mbuf) {
		struct dmamem *mdmem = xnvme_be_upcie_dmem_of(state->dmem, mbuf);

		if (xnvme_be_upcie_mptr(mdmem, mbuf, mbuf_nbytes, &cmd->mptr)) {
			XNVME_DEBUG("FAILED: mbuf(%p) of %zu bytes is not in one contiguous "
				    "registration",
				    mbuf, mbuf_nbytes);
			nvme_request_free(upcie_queue->qpair.rpool, req->cid);
			return -EINVAL;
		}
	}

	/* The doorbells are of a controller that the server no longer holds, or of a queue that a
	 * reset or a removal took from the controller */
	if (__atomic_load_n(&g_upcie_rte.connection.gone, __ATOMIC_RELAXED) ||
	    (xnvme_be_upcie_ipc_client_lost((uint32_t)state->ctrlr->index) !=
	     upcie_queue->lost_seen)) {
		nvme_request_free(upcie_queue->qpair.rpool, req->cid);
		return -ENXIO;
	}
	err = nvme_qpair_enqueue(&upcie_queue->qpair, cmd);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_qpair_enqueue(); err(%d)", err);
		nvme_request_free(upcie_queue->qpair.rpool, req->cid);
		return err;
	}

	upcie_queue->base.outstanding += 1;
	return 0;
}

#endif

struct xnvme_be_async g_xnvme_be_upcie_async = {
	.id = "upcie",
#ifdef XNVME_BE_UPCIE_ENABLED
	.cmd_io = xnvme_be_upcie_async_cmd_io,
	.cmd_iov = xnvme_be_upcie_async_cmd_iov,
	.poke = xnvme_be_upcie_queue_poke,
	.reap = xnvme_be_upcie_queue_reap,
	.wait = xnvme_be_nosys_queue_wait,
	.init = xnvme_be_upcie_queue_init,
	.init_placed = xnvme_be_upcie_queue_init_placed,
	.get_info = xnvme_be_upcie_queue_get_info,
	.term = xnvme_be_upcie_queue_term,
	.get_completion_fd = xnvme_be_nosys_queue_get_completion_fd,
#else
	.cmd_io = xnvme_be_nosys_queue_cmd_io,
	.cmd_iov = xnvme_be_nosys_queue_cmd_iov,
	.poke = xnvme_be_nosys_queue_poke,
	.reap = xnvme_be_nosys_queue_reap,
	.wait = xnvme_be_nosys_queue_wait,
	.init = xnvme_be_nosys_queue_init,
	.term = xnvme_be_nosys_queue_term,
	.get_completion_fd = xnvme_be_nosys_queue_get_completion_fd,
#endif
};
