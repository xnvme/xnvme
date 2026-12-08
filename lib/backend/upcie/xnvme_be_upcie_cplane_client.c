// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/*
 * The client side of the control plane: queues, buffers and admin commands of a
 * controller a server holds, asked for through xnvme_be_upcie_ipc_client.c.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>

#include <libxnvme.h>
#include <xnvme_be.h>
#include <xnvme_dev.h>
#include <xnvme_queue.h>

#ifdef XNVME_BE_UPCIE_ENABLED
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_cplane_client.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_state.h>

/* Keeps a queue's request pool off the cache lines of its neighbours */
#define XNVME_BE_UPCIE_CACHE_LINE 64

/* The stride nvme_request_pool_init_prps() carves the server's PRP scratch with */
#define XNVME_BE_UPCIE_PRP_NBYTES 4096

/* Idle pokes between looks at the server's socket; keeps recv() off the fast path */
#define XNVME_BE_UPCIE_POKES_IDLE_MAX 1024

/*
 * Held from writing a controller's admin PRP scratch until the reply, since
 * there is one scratch per controller. Its own lock rather than xnvme_lock(),
 * which would stop the process's other threads for as long as a Format runs.
 */
static pthread_mutex_t cplane_admin_lock = PTHREAD_MUTEX_INITIALIZER;

/* Whether `nbytes` from `offset` lies within the server's heap */
static bool
cplane_client_in_heap(uint64_t offset, uint64_t nbytes)
{
	uint64_t heap_nbytes = g_upcie_rte.connection.heap_nbytes;

	return (offset <= heap_nbytes) && (nbytes <= heap_nbytes - offset);
}

/**
 * A client's PRP scratch for admin payloads on `ctrlr`, allocated on first use
 *
 * @return The request carrying the scratch, NULL with errno set on error
 */
static struct nvme_request *
xnvme_be_upcie_ctrlr_admin_prp(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	if (!ctrlr) {
		errno = EINVAL;
		return NULL;
	}
	if (ctrlr->admin_prp.prp) {
		return &ctrlr->admin_prp;
	}

	ctrlr->admin_prp.prp =
		xnvme_be_upcie_cplane_buf_alloc(ctrlr, 4096, &ctrlr->admin_prp.prp_addr);
	if (!ctrlr->admin_prp.prp) {
		XNVME_DEBUG("FAILED: allocating admin PRP scratch; errno(%d)", errno);
		return NULL;
	}

	return &ctrlr->admin_prp;
}

int
xnvme_be_upcie_cplane_sync_cmd_admin(struct xnvme_cmd_ctx *ctx, void *dbuf, size_t dbuf_nbytes)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(ctx->dev)->upcie_state;
	struct nvme_command *cmd = (struct nvme_command *)&ctx->cmd;
	int err;

	pthread_mutex_lock(&cplane_admin_lock);
	if (dbuf) {
		struct nvme_request *prp = xnvme_be_upcie_ctrlr_admin_prp(state->ctrlr);

		if (!prp) {
			err = -errno;
			XNVME_DEBUG("FAILED: admin PRP scratch; err(%d)", err);
			pthread_mutex_unlock(&cplane_admin_lock);
			return err;
		}

		err = nvme_request_prep_command_prps_contig(
			prp, xnvme_be_upcie_dmem_of(state->dmem, dbuf), dbuf, dbuf_nbytes, cmd);
		if (err) {
			XNVME_DEBUG("FAILED: prps_contig_dmamem(); err(%d)", err);
			pthread_mutex_unlock(&cplane_admin_lock);
			return err;
		}
	}

	err = xnvme_be_upcie_ipc_client_admin(state->ctrlr, cmd,
					      (struct nvme_completion *)&ctx->cpl);
	pthread_mutex_unlock(&cplane_admin_lock);
	if (err) {
		XNVME_DEBUG("FAILED: submitting the admin command; err(%d)", err);
		return err;
	}

	if (xnvme_cmd_ctx_cpl_status(ctx)) {
		XNVME_DEBUG(
			"FAILED: command; sc(%d); sct(%d)",
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC),
			(int)xnvme_bits_get(ctx->cpl.status,
					    XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SCT));
		return -EIO;
	}

	return 0;
}

void *
xnvme_be_upcie_cplane_buf_alloc(struct xnvme_be_upcie_ctrlr *ctrlr, size_t nbytes, uint64_t *phys)
{
	void *buf;

	if (!ctrlr) {
		errno = EINVAL;
		return NULL;
	}

	buf = xnvme_be_upcie_ipc_client_heap_alloc(nbytes);
	if (buf && phys) {
		*phys = dmamem_va_to_iova(g_upcie_rte.mem.dmem, buf);
	}

	return buf;
}

void
xnvme_be_upcie_cplane_buf_free(struct xnvme_be_upcie_ctrlr *XNVME_UNUSED(ctrlr), void *buf)
{
	if (xnvme_be_upcie_ipc_client_heap_free(buf)) {
		XNVME_DEBUG("FAILED: giving back buf(%p)", buf);
	}
}

int
xnvme_be_upcie_cplane_init_connection(uint32_t cplane_id, const char *bdf,
				      struct xnvme_be_upcie_ctrlr *ctrlr)
{
	return xnvme_be_upcie_ipc_client_init_connection(cplane_id, bdf, ctrlr);
}

int
xnvme_be_upcie_cplane_ctrlr_from_base(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	struct nvme_controller *ctrl;

	if (!ctrlr || !ctrlr->ctrl || !ctrlr->attached) {
		return -ENOTCONN;
	}

	ctrl = ctrlr->ctrl;

	memset(ctrl, 0, sizeof(*ctrl));
	ctrl->base = ctrlr->base;
	ctrl->dev.func.bars[0].region = ctrlr->bar0;
	ctrl->dev.func.bars[0].size = ctrlr->bar0_nbytes;
	ctrl->dev.func.bars[0].fd = -1; /* The server holds it */
	/* For xnvme_queue_info.doorbells.owner; left zero for a name that is no PCI address */
	if (pci_addr_from_text(ctrlr->bdf, &ctrl->dev.func.addr)) {
		XNVME_DEBUG("INFO: bdf(%s) is not a PCI address", ctrlr->bdf);
	}
	/* The server refuses such a name when it is shared; this guards against one of another
	 * build */
	if (snprintf(ctrl->dev.func.bdf, sizeof(ctrl->dev.func.bdf), "%s", ctrlr->bdf) >=
	    (int)sizeof(ctrl->dev.func.bdf)) {
		XNVME_DEBUG("FAILED: bdf(%s) does not fit", ctrlr->bdf);
		return -ENAMETOOLONG;
	}

	/* The admin queue is the server's, so it stays empty here */

	return 0;
}

int
xnvme_be_upcie_cplane_free_qpair_at(struct xnvme_be_upcie_ctrlr *ctrlr, uint32_t qid)
{
	if (!ctrlr) {
		return -EINVAL;
	}

	return xnvme_be_upcie_ipc_client_qpair_free(ctrlr, qid);
}

/* Map the queue pair the server allocated, with doorbells in this process's BAR0 mapping */
static int
cplane_client_qpair_from_allocation(struct xnvme_be_upcie_ctrlr *ctrlr,
				    const struct nvme_ioqpair *allocation,
				    struct nvme_qpair *qpair)
{
	char *base = g_upcie_rte.connection.heap_base;
	int dstrd = nvme_reg_cap_get_dstrd(nvme_mmio_cap_read(ctrlr->bar0));
	void *rpool = NULL;
	size_t nbytes;
	int err;

	memset(qpair, 0, sizeof(*qpair));
	if (!cplane_client_in_heap(allocation->sq_offset,
				   (uint64_t)allocation->depth * sizeof(struct nvme_command)) ||
	    !cplane_client_in_heap(allocation->cq_offset,
				   (uint64_t)allocation->depth * sizeof(struct nvme_completion)) ||
	    !cplane_client_in_heap(allocation->prp_offset,
				   (uint64_t)NVME_REQUEST_POOL_LEN * XNVME_BE_UPCIE_PRP_NBYTES)) {
		XNVME_DEBUG("FAILED: the server placed queue(%u) outside the heap",
			    allocation->qid);
		return -EPROTO;
	}
	qpair->qid = allocation->qid;
	qpair->depth = allocation->depth;
	qpair->sq = base + allocation->sq_offset;
	qpair->cq = base + allocation->cq_offset;
	if ((size_t)XNVME_BE_UPCIE_DOORBELL_OFFSET + ((2 * qpair->qid + 1) << (2 + dstrd)) + 4 >
	    ctrlr->bar0_nbytes) {
		XNVME_DEBUG("FAILED: the doorbells of queue(%u) lie outside BAR0", qpair->qid);
		return -EPROTO;
	}
	qpair->sqdb = (char *)ctrlr->bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET +
		      ((2 * qpair->qid) << (2 + dstrd));
	qpair->cqdb = (char *)ctrlr->bar0 + XNVME_BE_UPCIE_DOORBELL_OFFSET +
		      ((2 * qpair->qid + 1) << (2 + dstrd));
	qpair->tail_last_written = UINT16_MAX;
	qpair->phase = 1;

	/* The pool's top is written on every I/O; sharing its cache line with the
	 * next queue's header, as calloc() can, cost each queue a quarter of its
	 * throughput when two threads drive neighbouring queues. */
	nbytes = (sizeof(*qpair->rpool) + XNVME_BE_UPCIE_CACHE_LINE - 1) &
		 ~(size_t)(XNVME_BE_UPCIE_CACHE_LINE - 1);
	err = posix_memalign(&rpool, XNVME_BE_UPCIE_CACHE_LINE, nbytes);
	if (err) {
		return -err;
	}
	memset(rpool, 0, nbytes);
	qpair->rpool = rpool;
	nvme_request_pool_init(qpair->rpool);

	/* Strided as the server allocated; a client's runtime config is never filled in */
	for (uint16_t i = 0; i < NVME_REQUEST_POOL_LEN; ++i) {
		void *prp =
			base + allocation->prp_offset + ((size_t)i * XNVME_BE_UPCIE_PRP_NBYTES);

		qpair->rpool->reqs[i].prp = prp;
		qpair->rpool->reqs[i].prp_addr = dmamem_va_to_iova(g_upcie_rte.mem.dmem, prp);
	}
	qpair->rpool->prps = base + allocation->prp_offset;

	return 0;
}

static int
cplane_client_qpair_take(struct xnvme_be_upcie_ctrlr *ctrlr, const struct nvme_ioqpair *allocation,
			 struct nvme_qpair *qpair)
{
	int err;

	err = cplane_client_qpair_from_allocation(ctrlr, allocation, qpair);
	if (err) {
		if (xnvme_be_upcie_cplane_free_qpair_at(ctrlr, allocation->qid)) {
			XNVME_DEBUG("FAILED: handing back qid(%u)", allocation->qid);
		}
		/* A qid left behind would be handed back again when the device closes */
		memset(qpair, 0, sizeof(*qpair));
	}

	return err;
}

int
xnvme_be_upcie_cplane_alloc_qpair(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair,
				  uint16_t depth, uint32_t *lost)
{
	struct nvme_ioqpair allocation;
	int err;

	if (!qpair || !ctrlr || !ctrlr->bar0) {
		return -ENOTCONN;
	}

	err = xnvme_be_upcie_ipc_client_qpair_alloc(ctrlr, depth, &allocation, lost);
	if (err) {
		XNVME_DEBUG("FAILED: asking for a queue; err(%d)", err);
		return err;
	}

	return cplane_client_qpair_take(ctrlr, &allocation, qpair);
}

int
xnvme_be_upcie_cplane_alloc_qpair_at(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair,
				     uint16_t depth, const void *sq, const void *cq,
				     uint32_t *lost)
{
	struct nvme_ioqpair allocation;
	int err;

	if (!qpair || !ctrlr || !ctrlr->bar0) {
		return -ENOTCONN;
	}

	err = xnvme_be_upcie_ipc_client_qpair_alloc_at(ctrlr, depth, sq, cq, &allocation, lost);
	if (err) {
		XNVME_DEBUG("FAILED: asking for a placed queue; err(%d)", err);
		return err;
	}

	return cplane_client_qpair_take(ctrlr, &allocation, qpair);
}

struct nvme_qpair *
xnvme_be_upcie_ctrlr_ioq(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	int err;

	if (!ctrlr) {
		errno = EINVAL;
		return NULL;
	}
	if (ctrlr->sync.rpool) {
		if (!ctrlr->sync_served ||
		    (xnvme_be_upcie_ipc_client_lost((uint32_t)ctrlr->index) ==
		     ctrlr->sync_lost_seen)) {
			return &ctrlr->sync;
		}
		/* A reset or a removal took it from the controller; the server frees it without a
		 * delete, and a new one is created in its place */
		xnvme_be_upcie_cplane_free_qpair(ctrlr, &ctrlr->sync);
		ctrlr->sync_served = 0;
	}
	if (!g_upcie_rte.connection.alive) {
		/* The owner creates it at open, so missing means the controller never came up */
		errno = ENOTCONN;
		return NULL;
	}

	err = xnvme_be_upcie_cplane_alloc_qpair(ctrlr, &ctrlr->sync, 16, &ctrlr->sync_lost_seen);
	if (err) {
		XNVME_DEBUG("FAILED: xnvme_be_upcie_cplane_alloc_qpair(); err(%d)", err);
		errno = -err;
		return NULL;
	}
	ctrlr->sync_served = 1;

	return &ctrlr->sync;
}

void
xnvme_be_upcie_ctrlr_admin_prp_release(struct xnvme_be_upcie_ctrlr *ctrlr)
{
	if (!ctrlr || !ctrlr->admin_prp.prp) {
		return;
	}

	xnvme_be_upcie_cplane_buf_free(ctrlr, ctrlr->admin_prp.prp);
	memset(&ctrlr->admin_prp, 0, sizeof(ctrlr->admin_prp));
}

int
xnvme_be_upcie_cplane_free_qpair(struct xnvme_be_upcie_ctrlr *ctrlr, struct nvme_qpair *qpair)
{
	int err;

	if (!ctrlr || !qpair || !qpair->qid) {
		return -EINVAL;
	}

	err = xnvme_be_upcie_cplane_free_qpair_at(ctrlr, qpair->qid);
	if (err) {
		XNVME_DEBUG("FAILED: handing back qid(%u); err(%d)", qpair->qid, err);
	}

	free(qpair->rpool);
	memset(qpair, 0, sizeof(*qpair));

	return err;
}

/* Completes what is in flight with the status a deleted SQ gets; returns how many */
static int
cplane_client_queue_fail_inflight(struct xnvme_queue_upcie *upcie_queue)
{
	struct nvme_request_pool *rpool = upcie_queue->qpair.rpool;
	uint8_t inflight[NVME_REQUEST_POOL_LEN];
	int failed = 0;

	memset(inflight, 1, sizeof(inflight));
	for (size_t i = 0; i < rpool->top; ++i) {
		inflight[rpool->stack[i]] = 0;
	}

	for (uint16_t cid = 0; cid < NVME_REQUEST_POOL_LEN; ++cid) {
		struct xnvme_cmd_ctx *ctx;

		if (!inflight[cid]) {
			continue;
		}

		ctx = rpool->reqs[cid].user;
		nvme_request_free(rpool, cid);
		upcie_queue->base.outstanding -= 1;

		memset(&ctx->cpl, 0, sizeof(ctx->cpl));
		ctx->cpl.cid = cid;
		ctx->cpl.status = xnvme_bits_set(ctx->cpl.status,
						 XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC,
						 0x08); /* Command Aborted due to SQ Deletion */
		ctx->cpl.status = xnvme_bits_set(
			ctx->cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_DNR, 1);

		ctx->async.cb(ctx, ctx->async.cb_arg);
		failed++;
	}

	return failed;
}

int
xnvme_be_upcie_cplane_queue_poke_idle(struct xnvme_queue_upcie *upcie_queue)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(upcie_queue->base.dev)->upcie_state;
	struct timespec ts;
	uint64_t now_ns;

	/* A reset or a removal took the queue, so what is in flight never completes */
	if (upcie_queue->base.outstanding &&
	    (xnvme_be_upcie_ipc_client_lost((uint32_t)state->ctrlr->index) !=
	     upcie_queue->lost_seen)) {
		return cplane_client_queue_fail_inflight(upcie_queue);
	}

	if (++upcie_queue->pokes_idle < XNVME_BE_UPCIE_POKES_IDLE_MAX) {
		return 0;
	}
	upcie_queue->pokes_idle = 0;

	if (!upcie_queue->served_gone_ns) {
		if (!xnvme_be_upcie_ipc_client_server_gone()) {
			return 0;
		}

		clock_gettime(CLOCK_MONOTONIC, &ts);
		upcie_queue->served_gone_ns =
			(uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
		return 0;
	}

	clock_gettime(CLOCK_MONOTONIC, &ts);
	now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	if ((now_ns - upcie_queue->served_gone_ns) <
	    ((uint64_t)state->ctrlr->ctrl->base.timeout_ms * 1000000ULL)) {
		return 0;
	}

	return cplane_client_queue_fail_inflight(upcie_queue);
}

/**
 * Reap variant of cplane_client_queue_fail_inflight(): stores at most 'max' of the commands in
 * flight, and later reaps store the rest
 */
static uint32_t
cplane_client_queue_fail_inflight_reap(struct xnvme_queue_upcie *upcie_queue,
				       struct xnvme_cmd_ctx **completions, uint32_t max)
{
	struct nvme_request_pool *rpool = upcie_queue->qpair.rpool;
	uint8_t inflight[NVME_REQUEST_POOL_LEN];
	uint32_t failed = 0;

	memset(inflight, 1, sizeof(inflight));
	for (size_t i = 0; i < rpool->top; ++i) {
		inflight[rpool->stack[i]] = 0;
	}

	for (uint16_t cid = 0; cid < NVME_REQUEST_POOL_LEN && failed < max; ++cid) {
		struct xnvme_cmd_ctx *ctx;

		if (!inflight[cid]) {
			continue;
		}

		ctx = rpool->reqs[cid].user;
		nvme_request_free(rpool, cid);
		upcie_queue->base.outstanding -= 1;

		memset(&ctx->cpl, 0, sizeof(ctx->cpl));
		ctx->cpl.cid = cid;
		ctx->cpl.status = xnvme_bits_set(ctx->cpl.status,
						 XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_SC,
						 0x08); /* Command Aborted due to SQ Deletion */
		ctx->cpl.status = xnvme_bits_set(
			ctx->cpl.status, XNVME_SPEC_BASE_COMPLETION_QUEUE_ENTRY_STATUS_DNR, 1);

		completions[failed++] = ctx;
	}

	return failed;
}

/* noinline: LTO otherwise inlines this stack frame and its canary into every reap */
__attribute__((noinline)) int
xnvme_be_upcie_cplane_queue_reap_idle(struct xnvme_queue_upcie *upcie_queue,
				      struct xnvme_cmd_ctx **completions, uint32_t max,
				      uint32_t *ncompleted)
{
	struct xnvme_be_upcie_state *state = &xnvme_be_state(upcie_queue->base.dev)->upcie_state;
	struct timespec ts;
	uint64_t now_ns;

	/* A reset or a removal took the queue, so what is in flight never completes */
	if (upcie_queue->base.outstanding &&
	    (xnvme_be_upcie_ipc_client_lost((uint32_t)state->ctrlr->index) !=
	     upcie_queue->lost_seen)) {
		*ncompleted =
			cplane_client_queue_fail_inflight_reap(upcie_queue, completions, max);
		return -ENXIO;
	}

	if (++upcie_queue->pokes_idle < XNVME_BE_UPCIE_POKES_IDLE_MAX) {
		return 0;
	}
	upcie_queue->pokes_idle = 0;

	if (!upcie_queue->served_gone_ns) {
		if (!xnvme_be_upcie_ipc_client_server_gone()) {
			return 0;
		}

		clock_gettime(CLOCK_MONOTONIC, &ts);
		upcie_queue->served_gone_ns =
			(uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
		return 0;
	}

	clock_gettime(CLOCK_MONOTONIC, &ts);
	now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	if ((now_ns - upcie_queue->served_gone_ns) <
	    ((uint64_t)state->ctrlr->ctrl->base.timeout_ms * 1000000ULL)) {
		return 0;
	}

	*ncompleted = cplane_client_queue_fail_inflight_reap(upcie_queue, completions, max);

	return -ENXIO;
}

void
xnvme_be_upcie_cplane_disconnect(void)
{
	if (!g_upcie_rte.connection.alive) {
		return;
	}

	xnvme_be_upcie_ipc_client_disconnect();
	memset(&g_upcie_rte.connection, 0, sizeof(g_upcie_rte.connection));
}
#endif
