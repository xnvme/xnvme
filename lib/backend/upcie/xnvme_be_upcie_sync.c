// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <xnvme_cmd.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_dev.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_state.h>
#include <xnvme_lock.h>

/**
 * Submit cmd with the request req and wait for its completion, then free req; after -EAGAIN req
 * is marked as timed out instead, and the reap that takes its late completion frees it
 */
static int
_submit_sync(const struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qp,
	     struct nvme_request *req, struct nvme_command *cmd, uint32_t timeout_ms,
	     struct nvme_completion *cpl)
{
	int err;

	/* The doorbells are of a controller that the server no longer holds, or of a queue pair
	 * that a reset or a removal took from the controller */
	if (__atomic_load_n(&g_upcie_rte.connection.gone, __ATOMIC_RELAXED) ||
	    (ctrlr->sync_served &&
	     (xnvme_be_upcie_ipc_client_lost((uint32_t)ctrlr->index) != ctrlr->sync_lost_seen))) {
		nvme_request_free(qp->rpool, req->cid);
		return -ENXIO;
	}
	err = nvme_qpair_enqueue(qp, cmd);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_qpair_enqueue(); err(%d)", err);
		nvme_request_free(qp->rpool, req->cid);
		return err;
	}
	nvme_qpair_sqdb_update(qp);

	err = nvme_qpair_reap_cid(qp, req->cid, (int)timeout_ms, cpl);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_qpair_reap_cid(); err(%d)", err);
		req->timedout = 1;
		return err;
	}
	nvme_request_free(qp->rpool, req->cid);

	return 0;
}

static int
_cmd_io(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf, size_t mbuf_nbytes)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_controller *ctrl = state->ctrlr->ctrl;
	struct nvme_qpair *qp = xnvme_be_upcie_ctrlr_ioq(state->ctrlr);
	struct nvme_command *cmd = (struct nvme_command *)&ctx->cmd;
	struct nvme_completion *cpl = (struct nvme_completion *)&ctx->cpl;
	struct nvme_request *req;
	int err;

	if (!qp) {
		XNVME_DEBUG("FAILED: no I/O queue; errno(%d)", errno);
		return -errno;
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

	req = nvme_request_alloc(qp->rpool);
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
			nvme_request_free(qp->rpool, req->cid);
			return err;
		}
	}
	if (mbuf) {
		struct dmamem *mdmem = xnvme_be_upcie_dmem_of(state->dmem, mbuf);

		if (xnvme_be_upcie_mptr(mdmem, mbuf, mbuf_nbytes, &cmd->mptr)) {
			XNVME_DEBUG("FAILED: mbuf(%p) of %zu bytes is not in one contiguous "
				    "registration",
				    mbuf, mbuf_nbytes);
			nvme_request_free(qp->rpool, req->cid);
			return -EINVAL;
		}
	}

	err = _submit_sync(state->ctrlr, qp, req, cmd, ctrl->base.timeout_ms, cpl);

	if (err || xnvme_cmd_ctx_cpl_status(ctx)) {
		XNVME_DEBUG(
			"FAILED: sync_cmd_io(); err(%d); sc(%d); sct(%d)", err,
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC),
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT));
		return err;
	}

	return 0;
}

static int
_cmd_iov(struct xnvme_cmd_ctx *ctx, struct iovec *dvec, size_t dvec_cnt, void *mbuf,
	 size_t mbuf_nbytes)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_controller *ctrl = state->ctrlr->ctrl;
	struct nvme_qpair *qp = xnvme_be_upcie_ctrlr_ioq(state->ctrlr);
	struct nvme_command *cmd = (struct nvme_command *)&ctx->cmd;
	struct nvme_completion *cpl = (struct nvme_completion *)&ctx->cpl;
	struct nvme_request *req;
	int err;

	if (!qp) {
		XNVME_DEBUG("FAILED: no I/O queue; errno(%d)", errno);
		return -errno;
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

	req = nvme_request_alloc(qp->rpool);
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
			nvme_request_free(qp->rpool, req->cid);
			return -EINVAL;
		}
		err = nvme_request_prep_command_prps_iov(req, ddmem, dvec, dvec_cnt, cmd);
		if (err) {
			XNVME_DEBUG("FAILED: prps_iov_dmamem(); err(%d)", err);
			nvme_request_free(qp->rpool, req->cid);
			return err;
		}
	}
	if (mbuf) {
		struct dmamem *mdmem = xnvme_be_upcie_dmem_of(state->dmem, mbuf);

		if (xnvme_be_upcie_mptr(mdmem, mbuf, mbuf_nbytes, &cmd->mptr)) {
			XNVME_DEBUG("FAILED: mbuf(%p) of %zu bytes is not in one contiguous "
				    "registration",
				    mbuf, mbuf_nbytes);
			nvme_request_free(qp->rpool, req->cid);
			return -EINVAL;
		}
	}

	err = _submit_sync(state->ctrlr, qp, req, cmd, ctrl->base.timeout_ms, cpl);

	if (err || xnvme_cmd_ctx_cpl_status(ctx)) {
		XNVME_DEBUG(
			"FAILED: sync_cmd_iov(); err(%d); sc(%d); sct(%d)", err,
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC),
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT));
		return err;
	}

	return 0;
}

/*
 * The owner of a controller, the server, removes it and unmaps its BAR0 under xnvme_lock(), so
 * the owner submits under it too; a client's queue pairs are on its own mapping
 */
static int
_owner_removed(struct xnvme_cmd_ctx *ctx)
{
	if (g_upcie_rte.connection.alive) {
		return 0;
	}
	xnvme_lock();
	if (xnvme_be_state(ctx->dev)->upcie_state.ctrlr->ctrl->removed) {
		xnvme_unlock();
		return 1;
	}

	return 0;
}

static void
_owner_done(void)
{
	if (!g_upcie_rte.connection.alive) {
		xnvme_unlock();
	}
}

static int
xnvme_be_upcie_sync_cmd_io(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes, void *mbuf,
			   size_t mbuf_nbytes)
{
	int err;

	if (_owner_removed(ctx)) {
		return -ENODEV;
	}
	err = _cmd_io(ctx, dbuf, dbuf_nbytes, mbuf, mbuf_nbytes);
	_owner_done();

	return err;
}

static int
xnvme_be_upcie_sync_cmd_iov(struct xnvme_cmd_ctx *ctx, struct iovec *dvec, size_t dvec_cnt,
			    size_t XNVME_UNUSED(dvec_nbytes), void *mbuf, size_t mbuf_nbytes)
{
	int err;

	if (_owner_removed(ctx)) {
		return -ENODEV;
	}
	err = _cmd_iov(ctx, dvec, dvec_cnt, mbuf, mbuf_nbytes);
	_owner_done();

	return err;
}
#endif

struct xnvme_be_sync g_xnvme_be_upcie_sync = {
	.id = "upcie",
#ifdef XNVME_BE_UPCIE_ENABLED
	.cmd_io = xnvme_be_upcie_sync_cmd_io,
	.cmd_iov = xnvme_be_upcie_sync_cmd_iov,
#else
	.cmd_io = xnvme_be_nosys_sync_cmd_io,
	.cmd_iov = xnvme_be_nosys_sync_cmd_iov,
#endif
};
