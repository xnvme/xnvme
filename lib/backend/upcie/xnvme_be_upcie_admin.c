// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_be_nosys.h>
#ifdef XNVME_BE_UPCIE_ENABLED
#include <xnvme_cmd.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>
#include <xnvme_spec.h>
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_lock.h>
#include <xnvme_be_state.h>

int
xnvme_be_upcie_sync_cmd_admin(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes,
			      void *XNVME_UNUSED(mbuf), size_t XNVME_UNUSED(mbuf_nbytes))
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_controller *ctrl = state->ctrlr->ctrl;
	struct nvme_command *cmd = (struct nvme_command *)&ctx->cmd;
	struct nvme_completion *cpl = (struct nvme_completion *)&ctx->cpl;
	struct nvme_request *req;
	int err;

	if (g_upcie_rte.connection.alive) {
		return xnvme_be_upcie_cplane_sync_cmd_admin(ctx, dbuf, dbuf_nbytes);
	}

	/* Queue setup submits on the admin queue too, and the server removes a controller under it
	 */
	xnvme_lock();
	if (ctrl->removed) {
		xnvme_unlock();
		return -ENODEV;
	}

	req = nvme_request_alloc(ctrl->aq.rpool);
	if (!req) {
		XNVME_DEBUG("FAILED: nvme_request_alloc(); errno(%d)", errno);
		err = -errno;
		xnvme_unlock();
		return err;
	}

	req->user = ctx;
	cmd->cid = req->cid;

	if (dbuf) {
		err = nvme_request_prep_command_prps_contig(
			req, xnvme_be_upcie_dmem_of(state->dmem, dbuf), dbuf, dbuf_nbytes, cmd);
		if (err) {
			XNVME_DEBUG("FAILED: prps_contig_dmamem(); err(%d)", err);
			goto exit;
		}
	}

	err = nvme_qpair_enqueue(&ctrl->aq, cmd);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_qpair_enqueue(); err(%d)", err);
		goto exit;
	}

	nvme_qpair_sqdb_update(&ctrl->aq);

	err = nvme_qpair_reap_cid(&ctrl->aq, req->cid, ctrl->base.admin_timeout_ms, cpl);
	if (err) {
		XNVME_DEBUG("FAILED: nvme_qpair_reap_cid(); err(%d)", err);
		/* The command may still complete; the reap that takes its completion frees it */
		req->timedout = 1;
		xnvme_unlock();
		return err;
	}

	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		XNVME_DEBUG(
			"FAILED: command; sc(%d); sct(%d)",
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC),
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT));
		err = -EIO;
	}

exit:
	nvme_request_free(ctrl->aq.rpool, req->cid);
	xnvme_unlock();
	return err;
}

static int
xnvme_be_upcie_sync_cmd_pseudo(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes,
			       void *XNVME_UNUSED(mbuf), size_t XNVME_UNUSED(mbuf_nbytes))
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_controller *ctrl = state->ctrlr->ctrl;
	void *bar0;

	switch (xnvme_cmd_sqe_get_opc(&ctx->cmd)) {
	case XNVME_SPEC_PSEUDO_OPC_SHOW_REGS:
		if (dbuf_nbytes != sizeof(struct xnvme_spec_base_registers)) {
			XNVME_DEBUG("FAILED: dbuf_nbytes(%zu) != sizeof(struct "
				    "xnvme_spec_base_registers)",
				    dbuf_nbytes);
			return -EINVAL;
		}
		/* The server unmaps BAR0 of a controller it removes under this lock */
		xnvme_lock();
		bar0 = ctrl->dev.func.bars[0].region;
		if (bar0) {
			memcpy(dbuf, bar0, dbuf_nbytes);
		}
		xnvme_unlock();
		return bar0 ? 0 : -ENODEV;

	case XNVME_SPEC_PSEUDO_OPC_CONTROLLER_RESET:
		XNVME_DEBUG(
			"FAILED: controller-reset not supported (requires admin queue re-init)");
		return -ENOSYS;

	case XNVME_SPEC_PSEUDO_OPC_NAMESPACE_RESCAN:
		return 0;

	case XNVME_SPEC_PSEUDO_OPC_SUBSYSTEM_RESET:
		XNVME_DEBUG(
			"FAILED: subsystem-reset not supported (requires admin queue re-init)");
		return -ENOSYS;

	default:
		XNVME_DEBUG("FAILED: unsupported opcode: %d", xnvme_cmd_sqe_get_opc(&ctx->cmd));
		return -ENOSYS;
	}
}
#endif

struct xnvme_be_admin g_xnvme_be_upcie_admin = {
	.id = "upcie",
#ifdef XNVME_BE_UPCIE_ENABLED
	.cmd_admin = xnvme_be_upcie_sync_cmd_admin,
	.cmd_pseudo = xnvme_be_upcie_sync_cmd_pseudo,
#else
	.cmd_admin = xnvme_be_nosys_sync_cmd_admin,
	.cmd_pseudo = xnvme_be_nosys_sync_cmd_pseudo,
#endif
};
